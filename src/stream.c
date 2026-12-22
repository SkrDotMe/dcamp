#include "stream.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include "tags.h"

/* What the program calls itself towards servers. */
#ifndef USER_AGENT
#define USER_AGENT APP_NAME "/" APP_VERSION
#endif

#define OPEN_NS 15000000000u   /* limit for everything up to the first audio */
#define SINGLE_NS 4000000000u  /* for one of several addresses of a host */
#define STALL_NS 15000000000u  /* silence after which a connection counts as dead */
#define MAX_HOPS 8             /* redirects and playlists */
#define MAX_HEADER 32768
#define MAX_PLAYLIST 65536
#define PEEK_BYTES 4096

const char stream_cancelled[] = "cancelled";
static _Thread_local char message[400];

typedef struct ssl_st SSL;
typedef struct ssl_ctx_st SSL_CTX;

typedef struct {
    bool tls;
    char host[256], port[8];
    char *path;
} address;

struct stream {
    int fd, cancel_fd;
    SSL *ssl;
    uint64_t deadline; /* while opening, else 0 */
    const char *err;

    uint8_t in[16384]; /* as received */
    size_t at, have;

    /* framing */
    bool chunked, first_chunk, ended;
    int64_t left;         /* bytes in this chunk or in the whole body, -1 if unlimited */
    size_t meta_interval; /* audio bytes between metadata, 0 for none */
    size_t meta_left;

    uint8_t head[PEEK_BYTES]; /* looked at, but not read yet */
    size_t head_at, head_n;

    bool station;
    bool sized;
    uint32_t kbps;
    char type[96];
    char *location;
    char name[128];
    char title[256];
};

/* ---------------------------------------------------------------- TLS --- */

/* The few functions that are needed. Their binary interface has not changed
 * between OpenSSL 1.1 and 3. */
static struct {
    bool ok;
    SSL_CTX *ctx;
    const void *(*TLS_client_method)(void);
    SSL_CTX *(*SSL_CTX_new)(const void *);
    int (*SSL_CTX_set_default_verify_paths)(SSL_CTX *);
    void (*SSL_CTX_set_verify)(SSL_CTX *, int, void *);
    long (*SSL_CTX_ctrl)(SSL_CTX *, int, long, void *);
    SSL *(*SSL_new)(SSL_CTX *);
    void (*SSL_free)(SSL *);
    long (*SSL_ctrl)(SSL *, int, long, void *);
    int (*SSL_set_fd)(SSL *, int);
    int (*SSL_set1_host)(SSL *, const char *);
    void *(*SSL_get0_param)(SSL *);
    int (*SSL_connect)(SSL *);
    int (*SSL_read)(SSL *, void *, int);
    int (*SSL_write)(SSL *, const void *, int);
    int (*SSL_get_error)(const SSL *, int);
    long (*SSL_get_verify_result)(const SSL *);
    int (*X509_VERIFY_PARAM_set1_ip_asc)(void *, const char *);
    const char *(*X509_verify_cert_error_string)(long);
    void (*ERR_clear_error)(void);
} T;

enum { WANT_READ = 2, WANT_WRITE = 3 };

static void tls_load(void)
{
    static const char *const names[] = {"libssl.so.3", "libssl.so.1.1", "libssl.so"};
    void *lib = NULL;
    for (size_t i = 0; i < LEN(names) && !lib; i++) lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;
    /* Symbols of libcrypto are found too, because libssl depends on it. */
#define LOAD(f) if (!(*(void **)&T.f = dlsym(lib, #f))) return
    LOAD(TLS_client_method);
    LOAD(SSL_CTX_new);
    LOAD(SSL_CTX_set_default_verify_paths);
    LOAD(SSL_CTX_set_verify);
    LOAD(SSL_CTX_ctrl);
    LOAD(SSL_new);
    LOAD(SSL_free);
    LOAD(SSL_ctrl);
    LOAD(SSL_set_fd);
    LOAD(SSL_set1_host);
    LOAD(SSL_get0_param);
    LOAD(SSL_connect);
    LOAD(SSL_read);
    LOAD(SSL_write);
    LOAD(SSL_get_error);
    LOAD(SSL_get_verify_result);
    LOAD(X509_VERIFY_PARAM_set1_ip_asc);
    LOAD(X509_verify_cert_error_string);
    LOAD(ERR_clear_error);
#undef LOAD
    T.ctx = T.SSL_CTX_new(T.TLS_client_method());
    if (!T.ctx) return;
    enum { SET_MIN_PROTO_VERSION = 123, TLS1_2 = 0x0303, VERIFY_PEER = 1 };
    T.SSL_CTX_set_default_verify_paths(T.ctx);
    T.SSL_CTX_set_verify(T.ctx, VERIFY_PEER, NULL);
    T.SSL_CTX_ctrl(T.ctx, SET_MIN_PROTO_VERSION, TLS1_2, NULL);
    T.ok = true;
}

/* ------------------------------------------------------------- waiting --- */

static bool failed(stream *s, const char *err)
{
    if (!s->err) s->err = err; /* the first reason is the interesting one */
    return false;
}

/* Waits for one descriptor, but not beyond `until`. */
static bool wait_for(stream *s, int fd, short events, uint64_t until)
{
    if (s->deadline) until = MIN(until, s->deadline);
    for (;;) {
        uint64_t now = now_ns();
        if (now >= until) return failed(s, "the server does not answer");
        struct pollfd p[2] = {{fd, events, 0}, {s->cancel_fd, POLLIN, 0}};
        int r = poll(p, 2, (int)((until - now) / 1000000) + 1);
        if (r < 0 && errno != EINTR) return failed(s, strerror(errno));
        if (r <= 0) continue;
        if (p[1].revents) return failed(s, stream_cancelled);
        if (p[0].revents) return true;
    }
}

/* ---------------------------------------------------------- connecting --- */

/* getaddrinfo cannot be interrupted, so it runs on a thread of its own that
 * may outlive the caller. Whoever finishes last cleans up. */
typedef struct {
    _Atomic int refs;
    int fd;
    int error;
    struct addrinfo *list;
    char host[256], port[8];
} lookup;

static void lookup_unref(lookup *l)
{
    if (atomic_fetch_sub(&l->refs, 1) > 1) return;
    if (l->list) freeaddrinfo(l->list);
    close(l->fd);
    free(l);
}

static void *lookup_main(void *arg)
{
    lookup *l = arg;
    struct addrinfo hint = {.ai_socktype = SOCK_STREAM, .ai_flags = AI_ADDRCONFIG};
    l->error = getaddrinfo(l->host, l->port, &hint, &l->list);
    uint64_t one = 1;
    ssize_t r = write(l->fd, &one, sizeof one);
    (void)r;
    lookup_unref(l);
    return NULL;
}

static lookup *resolve(stream *s, const address *a)
{
    lookup *l = xcalloc(1, sizeof *l);
    atomic_init(&l->refs, 2);
    snprintf(l->host, sizeof l->host, "%s", a->host);
    snprintf(l->port, sizeof l->port, "%s", a->port);
    l->fd = eventfd(0, EFD_CLOEXEC);
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    bool started = l->fd >= 0 && pthread_create(&thread, &attr, lookup_main, l) == 0;
    pthread_attr_destroy(&attr);
    if (!started) {
        atomic_store(&l->refs, 1);
        failed(s, "out of system resources");
    } else if (wait_for(s, l->fd, POLLIN, UINT64_MAX)) {
        uint64_t n;
        ssize_t r = read(l->fd, &n, sizeof n); /* also orders the memory accesses */
        (void)r;
        if (!l->error && l->list) return l;
        snprintf(message, sizeof message, "cannot find %s", a->host);
        failed(s, message);
    }
    lookup_unref(l);
    return NULL;
}

static bool connect_to(stream *s, const address *a)
{
    lookup *l = resolve(s, a);
    if (!l) return false;
    int reason = 0;
    for (struct addrinfo *i = l->list; i; i = i->ai_next) {
        s->fd = socket(i->ai_family, i->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, i->ai_protocol);
        if (s->fd < 0) {
            reason = errno;
            continue;
        }
        socklen_t n = sizeof reason;
        if (connect(s->fd, i->ai_addr, i->ai_addrlen) == 0) break;
        reason = errno;
        s->err = NULL;
        if (reason == EINPROGRESS) {
            if (!wait_for(s, s->fd, POLLOUT, i->ai_next ? now_ns() + SINGLE_NS : UINT64_MAX)) reason = ETIMEDOUT;
            else if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &reason, &n)) reason = errno;
        }
        if (!reason) break;
        close(s->fd);
        s->fd = -1;
        if (s->err == stream_cancelled || (s->deadline && now_ns() >= s->deadline)) break;
    }
    lookup_unref(l);
    if (s->fd >= 0) {
        s->err = NULL;
        return true;
    }
    snprintf(message, sizeof message, "cannot connect to %s: %s", a->host, strerror(reason));
    return failed(s, message);
}

/* Handles the result of a TLS call: true if it should be repeated. */
static bool tls_again(stream *s, int result)
{
    int e = T.SSL_get_error(s->ssl, result);
    return (e == WANT_READ || e == WANT_WRITE) &&
           wait_for(s, s->fd, e == WANT_READ ? POLLIN : POLLOUT, now_ns() + STALL_NS);
}

static bool start_tls(stream *s, const address *a)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, tls_load);
    if (!T.ok) return failed(s, "https needs OpenSSL (libssl), which is not installed");
    if (!(s->ssl = T.SSL_new(T.ctx))) return failed(s, "out of memory");
    struct in6_addr ip;
    if (inet_pton(AF_INET, a->host, &ip) == 1 || inet_pton(AF_INET6, a->host, &ip) == 1) {
        if (!T.X509_VERIFY_PARAM_set1_ip_asc(T.SSL_get0_param(s->ssl), a->host)) return failed(s, "invalid address");
    } else {
        enum { SET_TLSEXT_HOSTNAME = 55, NAMETYPE_HOST = 0 };
        T.SSL_ctrl(s->ssl, SET_TLSEXT_HOSTNAME, NAMETYPE_HOST, (void *)a->host);
        /* Without a name to compare with, any valid certificate would do. */
        if (!T.SSL_set1_host(s->ssl, a->host)) return failed(s, "invalid address");
    }
    T.SSL_set_fd(s->ssl, s->fd);
    for (;;) {
        T.ERR_clear_error();
        int r = T.SSL_connect(s->ssl);
        if (r == 1) return true;
        if (tls_again(s, r)) continue;
        long why = T.SSL_get_verify_result(s->ssl);
        if (why) snprintf(message, sizeof message, "the certificate is not valid: %s", T.X509_verify_cert_error_string(why));
        else snprintf(message, sizeof message, "no secure connection to %s", a->host);
        return failed(s, message);
    }
}

static void disconnect(stream *s)
{
    if (s->ssl) T.SSL_free(s->ssl);
    if (s->fd >= 0) close(s->fd);
    s->ssl = NULL;
    s->fd = -1;
}

/* ----------------------------------------------------------- transport --- */

static bool send_all(stream *s, const char *p, size_t n)
{
    while (n) {
        ssize_t r;
        if (s->ssl) {
            T.ERR_clear_error();
            r = T.SSL_write(s->ssl, p, (int)n);
            if (r <= 0 && tls_again(s, (int)r)) continue;
        } else {
            r = send(s->fd, p, n, MSG_NOSIGNAL);
            if (r < 0 && errno == EINTR) continue;
            if (r < 0 && errno == EAGAIN && wait_for(s, s->fd, POLLOUT, now_ns() + STALL_NS)) continue;
        }
        if (r <= 0) return failed(s, "the connection was closed");
        p += r;
        n -= (size_t)r;
    }
    return true;
}

/* Makes at least one received byte available. */
static bool fill(stream *s)
{
    while (s->at == s->have) {
        ssize_t r;
        if (s->err) return false;
        if (s->ssl) {
            T.ERR_clear_error();
            r = T.SSL_read(s->ssl, s->in, sizeof s->in);
            if (r <= 0 && tls_again(s, (int)r)) continue;
        } else {
            r = recv(s->fd, s->in, sizeof s->in, 0);
            if (r < 0 && errno == EINTR) continue;
            if (r < 0 && errno == EAGAIN && wait_for(s, s->fd, POLLIN, now_ns() + STALL_NS)) continue;
        }
        if (r <= 0) return failed(s, "the connection was closed");
        s->at = 0;
        s->have = (size_t)r;
    }
    return true;
}

/* Reads a line without its end. Returns false at the end of the data. */
static bool read_line(stream *s, char *out, size_t size, size_t *budget)
{
    size_t n = 0;
    while (fill(s)) {
        char c = (char)s->in[s->at++];
        if (!*budget || !--*budget) return failed(s, "not an answer of a web server");
        if (c == '\n') {
            if (n && out[n - 1] == '\r') n--;
            out[n] = 0;
            return true;
        }
        if (n + 1 < size) out[n++] = c;
    }
    return false;
}

/* Reads body data: the transfer coding has been removed. */
static size_t read_body(stream *s, uint8_t *out, size_t n)
{
    if (s->ended) return 0;
    if (s->chunked && !s->left) {
        char line[64];
        size_t budget = 1024;
        if (!s->first_chunk && !read_line(s, line, sizeof line, &budget)) return 0;
        s->first_chunk = false;
        if (!read_line(s, line, sizeof line, &budget)) return 0;
        char *end;
        errno = 0;
        long long size = strtoll(line, &end, 16);
        if (end == line || size < 0 || errno) {
            failed(s, "damaged data");
            return 0;
        }
        s->left = size;
    }
    if (!s->left) {
        s->ended = true;
        return 0;
    }
    if (!fill(s)) return 0;
    n = MIN(n, s->have - s->at);
    if (s->left > 0) n = (size_t)MIN((uint64_t)n, (uint64_t)s->left);
    memcpy(out, s->in + s->at, n);
    s->at += n;
    if (s->left > 0) s->left -= (int64_t)n;
    return n;
}

/* ------------------------------------------------------------- content --- */

/* Copies text of unknown encoding without control characters and outer spaces. */
static void set_text(char *out, size_t size, const char *s, size_t n)
{
    while (n && isspace((unsigned char)*s)) s++, n--;
    while (n && isspace((unsigned char)s[n - 1])) n--;
    char *text = text_to_utf8((const uint8_t *)s, n);
    const char *p = text ? text : "";
    size_t o = 0;
    while (*p) {
        const char *q = p;
        uint32_t cp = utf8_next(&q);
        if (o + (size_t)(q - p) + 1 > size) break;
        if (cp < 0x20 || (cp >= 0x7f && cp < 0xa0)) out[o++] = ' ';
        else memcpy(out + o, p, (size_t)(q - p)), o += (size_t)(q - p);
        p = q;
    }
    out[o] = 0;
    free(text);
}

/* StreamTitle='Artist - Title';StreamUrl='...'; */
static void parse_metadata(stream *s, char *meta)
{
    static const char key[] = "StreamTitle='";
    char *t = strstr(meta, key);
    if (!t) return;
    t += sizeof key - 1;
    /* Titles contain quotes, so only a quote with a semicolon ends them. */
    char *end = strstr(t, "';");
    if (!end) end = strrchr(t, '\'');
    set_text(s->title, sizeof s->title, t, end ? (size_t)(end - t) : strlen(t));
    if (!strcmp(s->title, "-")) s->title[0] = 0; /* "artist - title" with both empty */
}

static bool read_metadata(stream *s)
{
    uint8_t blocks;
    char meta[255 * 16 + 1];
    if (!read_body(s, &blocks, 1)) return false;
    size_t want = blocks * (size_t)16, got = 0;
    for (size_t r; got < want; got += r)
        if (!(r = read_body(s, (uint8_t *)meta + got, want - got))) return false;
    meta[got] = 0;
    if (got) parse_metadata(s, meta);
    return true;
}

static size_t read_audio(stream *s, uint8_t *out, size_t n)
{
    if (s->meta_interval) {
        if (!s->meta_left) {
            if (!read_metadata(s)) return 0;
            s->meta_left = s->meta_interval;
        }
        n = MIN(n, s->meta_left);
    }
    n = read_body(s, out, n);
    if (s->meta_interval) s->meta_left -= n;
    return n;
}

size_t stream_read(stream *s, void *out, size_t n)
{
    if (s->head_at < s->head_n) {
        n = MIN(n, s->head_n - s->head_at);
        memcpy(out, s->head + s->head_at, n);
        s->head_at += n;
        return n;
    }
    return n ? read_audio(s, out, n) : 0;
}

size_t stream_peek(stream *s, void *out, size_t n)
{
    n = MIN(n, sizeof s->head);
    for (size_t r; s->head_n < n; s->head_n += r)
        if (!(r = read_audio(s, s->head + s->head_n, n - s->head_n))) break;
    n = MIN(n, s->head_n);
    memcpy(out, s->head, n);
    return n;
}

/* ----------------------------------------------------------- addresses --- */

static bool parse_url(address *a, const char *url)
{
    *a = (address){.tls = !strncasecmp(url, "https:", 6)};
    if (!path_is_url(url)) return false;
    const char *p = strstr(url, "//") + 2, *end = p + strcspn(p, "/?#");
    for (const char *q = p; q < end; q++)
        if (*q == '@') p = q + 1; /* names and passwords are not supported */
    const char *colon = NULL, *host_end;
    if (*p == '[') {
        host_end = memchr(p, ']', (size_t)(end - p));
        if (!host_end) return false;
        p++;
        if (host_end[1] == ':') colon = host_end + 1;
    } else {
        colon = memchr(p, ':', (size_t)(end - p));
        host_end = colon ? colon : end;
    }
    size_t n = (size_t)(host_end - p);
    if (!n || n >= sizeof a->host) return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)p[i] <= ' ' || p[i] == 0x7f) return false;
    memcpy(a->host, p, n);
    if (colon && colon + 1 < end) {
        char *stop;
        long port = strtol(colon + 1, &stop, 10);
        if (stop != end || port < 1 || port > 65535) return false;
        snprintf(a->port, sizeof a->port, "%ld", port);
    } else {
        strcpy(a->port, a->tls ? "443" : "80");
    }
    /* Nothing that would end the request line may get through. */
    buf b = {0};
    if (*end != '/') buf_str(&b, "/");
    for (; *end && *end != '#'; end++) {
        unsigned char c = (unsigned char)*end;
        if (c <= ' ' || c >= 0x7f) buf_printf(&b, "%%%02X", c);
        else buf_add(&b, end, 1);
    }
    a->path = b.p;
    return true;
}

/* Turns the target of a redirect or playlist into a complete address. */
static char *join_url(const char *base, const char *to)
{
    if (path_is_url(to)) return xstrdup(to);
    size_t scheme = (size_t)(strstr(base, "//") - base), root = scheme + 2 + strcspn(base + scheme + 2, "/?#");
    if (!strncmp(to, "//", 2)) return xasprintf("%.*s%s", (int)scheme, base, to);
    if (*to == '/') return xasprintf("%.*s%s", (int)root, base, to);
    if (strstr(to, "://")) return NULL;
    size_t dir = root;
    for (size_t i = root; base[i] && base[i] != '?' && base[i] != '#'; i++)
        if (base[i] == '/') dir = i;
    return xasprintf("%.*s/%s", (int)dir, base, to);
}

/* ---------------------------------------------------------------- HTTP --- */

static bool is_header(const char *line, const char *name, const char **value)
{
    size_t n = strlen(name);
    if (strncasecmp(line, name, n) || line[n] != ':') return false;
    *value = line + n + 1 + strspn(line + n + 1, " \t");
    return true;
}

/* Sends the request and reads the head of the answer. Returns the status. */
static int request(stream *s, const address *a)
{
    bool usual = !strcmp(a->port, a->tls ? "443" : "80"), v6 = strchr(a->host, ':') != NULL;
    buf b = {0};
    buf_printf(&b, "GET %s HTTP/1.1\r\nHost: %s%s%s%s%s\r\n", a->path, v6 ? "[" : "", a->host, v6 ? "]" : "",
               usual ? "" : ":", usual ? "" : a->port);
    buf_str(&b, "User-Agent: " USER_AGENT "\r\nAccept: */*\r\nIcy-MetaData: 1\r\nConnection: close\r\n\r\n");
    bool ok = send_all(s, b.p, b.n);
    free(b.p);
    char line[2048];
    size_t budget = MAX_HEADER;
    if (!ok || !read_line(s, line, sizeof line, &budget)) return 0;
    int status = 0;
    /* Old SHOUTcast servers answer "ICY 200 OK". */
    bool icy = !strncmp(line, "ICY ", 4);
    const char *sp = strchr(line, ' '), *v;
    if ((icy || !strncmp(line, "HTTP/", 5)) && sp) status = atoi(sp);
    if (!status) {
        failed(s, "not an answer of a web server");
        return 0;
    }
    s->station = icy;
    s->left = -1;
    while (read_line(s, line, sizeof line, &budget) && *line) {
        if (!strncasecmp(line, "icy-", 4) || !strncasecmp(line, "ice-", 4)) s->station = true;
        if (is_header(line, "location", &v)) {
            free(s->location);
            s->location = xstrdup(v);
        } else if (is_header(line, "content-type", &v)) {
            snprintf(s->type, sizeof s->type, "%.*s", (int)MIN(strcspn(v, "; \t"), sizeof s->type - 1), v);
            for (char *c = s->type; *c; c++) *c = (char)tolower((unsigned char)*c);
        } else if (is_header(line, "content-length", &v)) {
            if (isdigit((unsigned char)*v)) s->left = MAX(strtoll(v, NULL, 10), 0), s->sized = true;
        } else if (is_header(line, "transfer-encoding", &v)) {
            s->chunked = strcasestr(v, "chunked") != NULL;
        } else if (is_header(line, "icy-metaint", &v)) {
            s->meta_interval = s->meta_left = (size_t)CLAMP(strtol(v, NULL, 10), 0L, 1L << 24);
        } else if (is_header(line, "icy-name", &v)) {
            set_text(s->name, sizeof s->name, v, strlen(v));
        } else if (is_header(line, "icy-br", &v)) {
            s->kbps = (uint32_t)CLAMP(strtol(v, NULL, 10), 0L, 10000L);
        } else if (is_header(line, "ice-audio-info", &v) && !s->kbps && (v = strstr(v, "bitrate="))) {
            s->kbps = (uint32_t)CLAMP(strtol(v + 8, NULL, 10), 0L, 10000L);
        }
    }
    if (s->err) return 0;
    if (s->chunked) {
        s->left = 0;
        s->first_chunk = true;
        s->sized = false;
    }
    return status;
}

/* The first address in an M3U or PLS file, owned, or NULL. */
static char *first_entry(stream *s, const char *base)
{
    char *text = xmalloc(MAX_PLAYLIST + 1), *found = NULL, *save;
    size_t n = 0;
    for (size_t r; n < MAX_PLAYLIST && (r = stream_read(s, text + n, MAX_PLAYLIST - n)); n += r) {}
    text[n] = 0;
    if (s->err == stream_cancelled) {
        free(text);
        return NULL;
    }
    if (strstr(text, "#EXT-X-")) {
        s->err = "HLS streams are not supported";
        free(text);
        return NULL;
    }
    char *p = !strncmp(text, "\xef\xbb\xbf", 3) ? text + 3 : text;
    bool pls = !strncasecmp(p, "[playlist]", 10);
    for (char *l = strtok_r(p, "\r\n", &save); l && !found; l = strtok_r(NULL, "\r\n", &save)) {
        l += strspn(l, " \t");
        l[strcspn(l, " \t")] = 0;
        if (pls) {
            char *eq = strchr(l, '=');
            if (!eq || strncasecmp(l, "file", 4)) continue;
            l = eq + 1;
        }
        if (*l && *l != '#') found = join_url(base, l);
    }
    free(text);
    if (!found) s->err = "the playlist of the station is empty";
    return found;
}

static bool is_playlist(stream *s)
{
    if (strstr(s->type, "mpegurl") || strstr(s->type, "scpls") || strstr(s->type, "pls+xml")) return true;
    char h[11] = "";
    if (!strncmp(s->type, "audio/mp", 8) || !strcmp(s->type, "audio/ogg")) return false;
    stream_peek(s, h, 10);
    return !strncasecmp(h, "[playlist]", 10) || !strncmp(h, "#EXTM3U", 7);
}

static stream *fresh(int cancel_fd, uint64_t deadline)
{
    stream *s = xcalloc(1, sizeof *s);
    s->fd = -1;
    s->cancel_fd = cancel_fd;
    s->deadline = deadline;
    return s;
}

/* One request. On success *next is the address to go on with, or NULL if this
 * is the audio already. */
static bool visit(stream *s, const char *url, char **next)
{
    address a;
    *next = NULL;
    if (!parse_url(&a, url)) return failed(s, "not a valid http or https address");
    int status = connect_to(s, &a) && (!a.tls || start_tls(s, &a)) ? request(s, &a) : 0;
    free(a.path);
    if (!status) return false;
    if (status >= 300 && status < 400 && s->location) {
        *next = join_url(url, s->location);
        return *next || failed(s, "the station has moved to an unsupported address");
    }
    if (status != 200) {
        snprintf(message, sizeof message, status == 404 ? "there is no such station (404)" : "the server refuses (%d)", status);
        return failed(s, message);
    }
    if (!strcmp(s->type, "text/html")) return failed(s, "this is a web page, not a station");
    if (is_playlist(s)) return (*next = first_entry(s, url)) != NULL;
    return true;
}

stream *stream_open(const char *url, int cancel_fd, const char **err)
{
    uint64_t deadline = now_ns() + OPEN_NS;
    char *at = xstrdup(url), *next;
    stream *s = NULL;
    *err = "too many redirects";
    for (int hop = 0; hop < MAX_HOPS; hop++) {
        s = fresh(cancel_fd, deadline);
        bool ok = visit(s, at, &next);
        if (ok && !next) break;
        if (!ok) {
            *err = s->err ? s->err : "the connection was closed";
            hop = MAX_HOPS;
        }
        stream_close(s);
        s = NULL;
        free(at);
        at = next;
    }
    free(at);
    if (s) s->deadline = 0;
    return s;
}

void stream_close(stream *s)
{
    if (!s) return;
    disconnect(s);
    free(s->location);
    free(s);
}

bool stream_live(const stream *s) { return s->station || (!s->sized && !s->chunked); }
const char *stream_name(const stream *s) { return s->name; }
const char *stream_title(const stream *s) { return s->title; }
const char *stream_type(const stream *s) { return s->type; }
uint32_t stream_kbps(const stream *s) { return s->kbps; }
