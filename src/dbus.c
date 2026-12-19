#include "dbus.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define NATIVE_ORDER (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ ? 'l' : 'B')
#define FIXED_HEADER 16 /* up to and including the length of the field array */

enum {
    FIELD_PATH = 1, FIELD_INTERFACE, FIELD_MEMBER, FIELD_ERROR, FIELD_REPLY_TO, FIELD_DESTINATION,
    FIELD_SENDER, FIELD_SIGNATURE,
};

static size_t align_up(size_t v, size_t n) { return (v + n - 1) & ~(n - 1); }

/* ------------------------------------------------------------- writing --- */

void dbus_align(buf *b, size_t n)
{
    static const char zero[8];
    buf_add(b, zero, align_up(b->n, n) - b->n);
}

void dbus_put_u32(buf *b, uint32_t v)
{
    dbus_align(b, 4);
    buf_add(b, &v, 4);
}

void dbus_put_bool(buf *b, bool v) { dbus_put_u32(b, v); }

void dbus_put_i64(buf *b, int64_t v)
{
    dbus_align(b, 8);
    buf_add(b, &v, 8);
}

void dbus_put_double(buf *b, double v)
{
    dbus_align(b, 8);
    buf_add(b, &v, 8);
}

void dbus_put_string(buf *b, const char *s)
{
    dbus_put_u32(b, 0);
    size_t at = b->n;
    while (*s) {
        char c[4];
        int n = utf8_put(c, utf8_next(&s));
        buf_add(b, c, (size_t)n);
    }
    uint32_t len = (uint32_t)(b->n - at);
    memcpy(b->p + at - 4, &len, 4);
    buf_add(b, "", 1);
}

void dbus_put_signature(buf *b, const char *s)
{
    uint8_t n = (uint8_t)strlen(s);
    buf_add(b, &n, 1);
    buf_add(b, s, (size_t)n + 1);
}

dbus_array dbus_array_begin(buf *b, size_t element_alignment)
{
    dbus_put_u32(b, 0);
    size_t at = b->n - 4;
    dbus_align(b, element_alignment);
    return (dbus_array){at, b->n};
}

void dbus_array_end(buf *b, dbus_array a)
{
    uint32_t len = (uint32_t)(b->n - a.start); /* without the initial padding */
    memcpy(b->p + a.at, &len, 4);
}

static void put_field(buf *b, uint8_t code, const char *type, const char *value)
{
    if (!value) return;
    dbus_align(b, 8);
    buf_add(b, &code, 1);
    dbus_put_signature(b, type);
    if (*type == 'g') dbus_put_signature(b, value);
    else dbus_put_string(b, value);
}

void dbus_put_message(buf *out, const dbus_header *h, const buf *body)
{
    buf b = {0}; /* alignment counts from the start of the message */
    const uint8_t first[4] = {NATIVE_ORDER, h->type, h->flags, 1}, reply_code = FIELD_REPLY_TO;
    buf_add(&b, first, 4);
    dbus_put_u32(&b, body ? (uint32_t)body->n : 0);
    dbus_put_u32(&b, h->serial);
    dbus_array fields = dbus_array_begin(&b, 8);
    put_field(&b, FIELD_PATH, "o", h->path);
    put_field(&b, FIELD_INTERFACE, "s", h->interface);
    put_field(&b, FIELD_MEMBER, "s", h->member);
    put_field(&b, FIELD_ERROR, "s", h->error);
    put_field(&b, FIELD_DESTINATION, "s", h->destination);
    put_field(&b, FIELD_SIGNATURE, "g", h->signature);
    if (h->reply_to) {
        dbus_align(&b, 8);
        buf_add(&b, &reply_code, 1);
        dbus_put_signature(&b, "u");
        dbus_put_u32(&b, h->reply_to);
    }
    dbus_array_end(&b, fields);
    dbus_align(&b, 8);
    if (body) buf_add(&b, body->p, body->n);
    buf_add(out, b.p, b.n);
    free(b.p);
}

/* ------------------------------------------------------------- reading --- */

static const uint8_t *take(dbus_reader *r, size_t n)
{
    if (r->bad || n > r->n - r->i) {
        r->bad = true;
        return NULL;
    }
    const uint8_t *p = r->p + r->i;
    r->i += n;
    return p;
}

static void skip_to(dbus_reader *r, size_t alignment)
{
    size_t i = align_up(r->i, alignment);
    if (i > r->n) r->bad = true;
    else r->i = i;
}

static uint32_t load32(const uint8_t *p, bool swap)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return swap ? __builtin_bswap32(v) : v;
}

uint32_t dbus_get_u32(dbus_reader *r)
{
    skip_to(r, 4);
    const uint8_t *p = take(r, 4);
    return p ? load32(p, r->swap) : 0;
}

int64_t dbus_get_i64(dbus_reader *r)
{
    uint64_t v;
    skip_to(r, 8);
    const uint8_t *p = take(r, 8);
    if (!p) return 0;
    memcpy(&v, p, 8);
    return (int64_t)(r->swap ? __builtin_bswap64(v) : v);
}

double dbus_get_double(dbus_reader *r)
{
    int64_t bits = dbus_get_i64(r);
    double v;
    memcpy(&v, &bits, 8);
    return v;
}

static const char *text(dbus_reader *r, size_t n)
{
    const uint8_t *p = n < DBUS_MAX_MESSAGE ? take(r, n + 1) : NULL;
    if (p && !p[n]) return (const char *)p;
    r->bad = true;
    return "";
}

const char *dbus_get_string(dbus_reader *r)
{
    uint32_t n = dbus_get_u32(r);
    return text(r, n);
}

const char *dbus_get_signature(dbus_reader *r)
{
    const uint8_t *n = take(r, 1);
    return n ? text(r, *n) : "";
}

size_t dbus_message_size(const uint8_t *p, size_t n)
{
    if (n < FIXED_HEADER) return 0;
    if ((p[0] != 'l' && p[0] != 'B') || p[3] != 1) return SIZE_MAX;
    bool swap = p[0] != NATIVE_ORDER;
    uint32_t body = load32(p + 4, swap), fields = load32(p + 12, swap);
    if (body > DBUS_MAX_MESSAGE || fields > DBUS_MAX_MESSAGE) return SIZE_MAX;
    size_t size = align_up(FIXED_HEADER + (size_t)fields, 8) + body;
    return size > DBUS_MAX_MESSAGE ? SIZE_MAX : size;
}

bool dbus_parse(const uint8_t *p, size_t n, dbus_header *h, dbus_reader *body)
{
    *h = (dbus_header){.type = p[1], .flags = p[2]};
    bool swap = p[0] != NATIVE_ORDER;
    h->serial = load32(p + 8, swap);
    size_t end = FIXED_HEADER + (size_t)load32(p + 12, swap), start = align_up(end, 8);
    if (start > n) return false;
    dbus_reader r = {.p = p, .n = end, .i = FIXED_HEADER, .swap = swap};
    while (r.i < r.n && !r.bad) {
        skip_to(&r, 8);
        const uint8_t *code = take(&r, 1);
        const char *type = dbus_get_signature(&r), *s = NULL;
        uint32_t v = 0;
        if (!strcmp(type, "s") || !strcmp(type, "o")) s = dbus_get_string(&r);
        else if (!strcmp(type, "g")) s = dbus_get_signature(&r);
        else if (!strcmp(type, "u")) v = dbus_get_u32(&r);
        else return false;
        if (!code || r.bad) return false;
        switch (*code) {
        case FIELD_PATH: h->path = s; break;
        case FIELD_INTERFACE: h->interface = s; break;
        case FIELD_MEMBER: h->member = s; break;
        case FIELD_ERROR: h->error = s; break;
        case FIELD_REPLY_TO: h->reply_to = v; break;
        case FIELD_DESTINATION: h->destination = s; break;
        case FIELD_SENDER: h->sender = s; break;
        case FIELD_SIGNATURE: h->signature = s; break;
        default: break;
        }
    }
    *body = (dbus_reader){.p = p + start, .n = n - start, .swap = swap};
    return !r.bad;
}

/* ---------------------------------------------------------- connection --- */

/* Connects to one address such as "unix:path=/run/user/1000/bus,guid=..". */
static int connect_address(char *spec)
{
    if (strncmp(spec, "unix:", 5)) return -1;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    socklen_t len = 0;
    char *save;
    for (char *kv = strtok_r(spec + 5, ",", &save); kv; kv = strtok_r(NULL, ",", &save)) {
        bool abstract = !strncmp(kv, "abstract=", 9);
        if (!abstract && strncmp(kv, "path=", 5)) continue;
        char *name = strchr(kv, '=') + 1;
        percent_decode(name);
        size_t n = strlen(name);
        if (!n || n + 1 >= sizeof a.sun_path) return -1;
        memcpy(a.sun_path + abstract, name, n); /* abstract names start with NUL */
        len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n + 1);
    }
    int fd = len ? socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0) : -1;
    if (fd >= 0 && connect(fd, (struct sockaddr *)&a, len)) {
        close(fd);
        fd = -1;
    }
    return fd;
}

/* The bus identifies us by the credentials of the socket. */
static bool authenticate(int fd)
{
    struct timeval limit = {0, 500000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    char uid[16], line[256] = "";
    buf b = {0};
    snprintf(uid, sizeof uid, "%u", (unsigned)geteuid());
    buf_add(&b, "", 1);
    buf_str(&b, "AUTH EXTERNAL ");
    for (const char *c = uid; *c; c++) buf_printf(&b, "%02x", (unsigned)(unsigned char)*c);
    buf_str(&b, "\r\n");
    bool ok = send(fd, b.p, b.n, MSG_NOSIGNAL) == (ssize_t)b.n;
    free(b.p);
    for (size_t n = 0; ok && !strstr(line, "\r\n");) {
        ssize_t r = n + 1 < sizeof line ? recv(fd, line + n, sizeof line - 1 - n, 0) : 0;
        if (r <= 0) ok = false;
        else line[n += (size_t)r] = 0;
    }
    return ok && !strncmp(line, "OK ", 3) && send(fd, "BEGIN\r\n", 7, MSG_NOSIGNAL) == 7;
}

int dbus_connect_session(void)
{
    const char *env = getenv("DBUS_SESSION_BUS_ADDRESS"), *run = getenv("XDG_RUNTIME_DIR");
    char *list = env && *env ? xstrdup(env) : run && *run ? xasprintf("unix:path=%s/bus", run) : NULL, *save;
    int fd = -1;
    for (char *a = list ? strtok_r(list, ";", &save) : NULL; a && fd < 0; a = strtok_r(NULL, ";", &save)) {
        fd = connect_address(a);
        if (fd >= 0 && !authenticate(fd)) {
            close(fd);
            fd = -1;
        }
    }
    free(list);
    if (fd >= 0) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return fd;
}
