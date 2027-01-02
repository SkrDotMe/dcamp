#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------ memory --- */

static void *check(void *p)
{
    if (!p) {
        static const char msg[] = APP_NAME ": out of memory\n";
        ssize_t r = write(STDERR_FILENO, msg, sizeof msg - 1);
        (void)r;
        abort();
    }
    return p;
}

void *xmalloc(size_t n) { return check(malloc(n ? n : 1)); }
void *xcalloc(size_t n, size_t size) { return check(calloc(n ? n : 1, size ? size : 1)); }
void *xrealloc(void *p, size_t n) { return check(realloc(p, n ? n : 1)); }
char *xstrdup(const char *s) { return check(strdup(s)); }
char *xstrndup(const char *s, size_t n) { return check(strndup(s, n)); }

char *xasprintf(const char *fmt, ...)
{
    char *s = NULL;
    va_list ap;
    va_start(ap, fmt);
    if (vasprintf(&s, fmt, ap) < 0) s = NULL;
    va_end(ap);
    return check(s);
}

void strlist_push(strlist *l, char *owned)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->v = xrealloc(l->v, l->cap * sizeof *l->v);
    }
    l->v[l->n++] = owned;
}

void strlist_free(strlist *l)
{
    for (size_t i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
    *l = (strlist){0};
}

void buf_add(buf *b, const void *data, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        b->cap = MAX(b->cap * 2, b->n + n + 256);
        b->p = xrealloc(b->p, b->cap);
    }
    if (n) memcpy(b->p + b->n, data, n);
    b->n += n;
    b->p[b->n] = 0;
}

void buf_str(buf *b, const char *s) { buf_add(b, s, strlen(s)); }

void buf_printf(buf *b, const char *fmt, ...)
{
    char *s = NULL;
    va_list ap;
    va_start(ap, fmt);
    int n = vasprintf(&s, fmt, ap);
    va_end(ap);
    if (n < 0) check(NULL);
    buf_add(b, s, (size_t)n);
    free(s);
}

uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

uint32_t rng_next(void)
{
    static uint64_t s;
    if (!s) s = now_ns() ^ ((uint64_t)getpid() << 32) ^ 0x9e3779b97f4a7c15u;
    s ^= s >> 12; /* xorshift64* */
    s ^= s << 25;
    s ^= s >> 27;
    return (uint32_t)((s * 0x2545f4914f6cdd1du) >> 32);
}

/* ------------------------------------------------------------- UTF-8 --- */

uint32_t utf8_next(const char **ps)
{
    const unsigned char *s = (const unsigned char *)*ps;
    uint32_t c = s[0];
    if (c < 0x80) {
        if (c) *ps += 1;
        return c;
    }
    int extra = c >= 0xf0 && c < 0xf5 ? 3 : c >= 0xe0 && c < 0xf0 ? 2 : c >= 0xc2 && c < 0xe0 ? 1 : 0;
    if (!extra) {
        *ps += 1;
        return 0xfffd;
    }
    c &= 0x3fu >> extra;
    for (int i = 1; i <= extra; i++) {
        if ((s[i] & 0xc0) != 0x80) {
            *ps += i;
            return 0xfffd;
        }
        c = c << 6 | (s[i] & 0x3f);
    }
    *ps += extra + 1;
    if ((extra == 2 && c < 0x800) || (extra == 3 && c < 0x10000) || c > 0x10ffff ||
        (c >= 0xd800 && c < 0xe000))
        return 0xfffd;
    return c;
}

int utf8_put(char *out, uint32_t cp)
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xc0 | cp >> 6);
        out[1] = (char)(0x80 | (cp & 0x3f));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xe0 | cp >> 12);
        out[1] = (char)(0x80 | (cp >> 6 & 0x3f));
        out[2] = (char)(0x80 | (cp & 0x3f));
        return 3;
    }
    out[0] = (char)(0xf0 | cp >> 18);
    out[1] = (char)(0x80 | (cp >> 12 & 0x3f));
    out[2] = (char)(0x80 | (cp >> 6 & 0x3f));
    out[3] = (char)(0x80 | (cp & 0x3f));
    return 4;
}

typedef struct {
    uint32_t lo, hi;
} range;

static bool in_ranges(const range *r, size_t n, uint32_t cp)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (cp > r[mid].hi) lo = mid + 1;
        else if (cp < r[mid].lo) hi = mid;
        else return true;
    }
    return false;
}

/* Combining marks, joiners and invisible formatting (incl. bidi controls). */
static const range zero_width[] = {
    {0x0300, 0x036f}, {0x0483, 0x0489}, {0x0591, 0x05bd}, {0x05bf, 0x05bf},
    {0x05c1, 0x05c2}, {0x0610, 0x061a}, {0x061c, 0x061c}, {0x064b, 0x065f},
    {0x06d6, 0x06dc}, {0x06df, 0x06e4}, {0x093c, 0x093c}, {0x0941, 0x0948},
    {0x094d, 0x094d}, {0x0e31, 0x0e31}, {0x0e34, 0x0e3a}, {0x0e47, 0x0e4e},
    {0x1ab0, 0x1aff}, {0x1dc0, 0x1dff}, {0x200b, 0x200f}, {0x202a, 0x202e},
    {0x2060, 0x206f}, {0x20d0, 0x20ff}, {0x3099, 0x309a}, {0xfe00, 0xfe0f},
    {0xfe20, 0xfe2f}, {0xfeff, 0xfeff}, {0x1f3fb, 0x1f3ff}, {0xe0000, 0xe01ef},
};

/* East Asian Wide/Fullwidth and emoji presentation. */
static const range wide[] = {
    {0x1100, 0x115f}, {0x231a, 0x231b}, {0x2329, 0x232a}, {0x23e9, 0x23ec},
    {0x23f0, 0x23f0}, {0x23f3, 0x23f3}, {0x25fd, 0x25fe}, {0x2614, 0x2615},
    {0x2648, 0x2653}, {0x267f, 0x267f}, {0x2693, 0x2693}, {0x26a1, 0x26a1},
    {0x26aa, 0x26ab}, {0x26bd, 0x26be}, {0x26c4, 0x26c5}, {0x26ce, 0x26ce},
    {0x26d4, 0x26d4}, {0x26ea, 0x26ea}, {0x26f2, 0x26f3}, {0x26f5, 0x26f5},
    {0x26fa, 0x26fa}, {0x26fd, 0x26fd}, {0x2705, 0x2705}, {0x270a, 0x270b},
    {0x2728, 0x2728}, {0x274c, 0x274c}, {0x274e, 0x274e}, {0x2753, 0x2755},
    {0x2757, 0x2757}, {0x2795, 0x2797}, {0x27b0, 0x27b0}, {0x27bf, 0x27bf},
    {0x2b1b, 0x2b1c}, {0x2b50, 0x2b50}, {0x2b55, 0x2b55}, {0x2e80, 0x303e},
    {0x3041, 0x33ff}, {0x3400, 0x4dbf}, {0x4e00, 0x9fff}, {0xa000, 0xa4cf},
    {0xa960, 0xa97f}, {0xac00, 0xd7a3}, {0xf900, 0xfaff}, {0xfe30, 0xfe6f},
    {0xff00, 0xff60}, {0xffe0, 0xffe6}, {0x16fe0, 0x18cff}, {0x1b000, 0x1b2ff},
    {0x1f004, 0x1f004}, {0x1f0cf, 0x1f0cf}, {0x1f18e, 0x1f18e}, {0x1f191, 0x1f19a},
    {0x1f200, 0x1f320}, {0x1f32d, 0x1f335}, {0x1f337, 0x1f37c}, {0x1f37e, 0x1f393},
    {0x1f3a0, 0x1f3ca}, {0x1f3cf, 0x1f3d3}, {0x1f3e0, 0x1f3f0}, {0x1f3f4, 0x1f3f4},
    {0x1f3f8, 0x1f3fa}, {0x1f400, 0x1f43e}, {0x1f440, 0x1f440}, {0x1f442, 0x1f4fc},
    {0x1f4ff, 0x1f53d}, {0x1f54b, 0x1f54e}, {0x1f550, 0x1f567}, {0x1f57a, 0x1f57a},
    {0x1f595, 0x1f596}, {0x1f5a4, 0x1f5a4}, {0x1f5fb, 0x1f64f}, {0x1f680, 0x1f6c5},
    {0x1f6cc, 0x1f6cc}, {0x1f6d0, 0x1f6d2}, {0x1f6d5, 0x1f6d7}, {0x1f6dc, 0x1f6df},
    {0x1f6eb, 0x1f6ec}, {0x1f6f4, 0x1f6fc}, {0x1f7e0, 0x1f7eb}, {0x1f7f0, 0x1f7f0},
    {0x1f90c, 0x1f93a}, {0x1f93c, 0x1f945}, {0x1f947, 0x1f9ff}, {0x1fa70, 0x1faff},
    {0x20000, 0x3fffd},
};

int cp_width(uint32_t cp)
{
    if (cp < 0x300) return 1;
    if (in_ranges(zero_width, LEN(zero_width), cp)) return 0;
    if (cp >= 0x1100 && in_ranges(wide, LEN(wide), cp)) return 2;
    return 1;
}

int str_width(const char *s)
{
    int w = 0;
    while (*s) w += cp_width(utf8_next(&s));
    return w;
}

uint32_t cp_fold(uint32_t c)
{
    if (c < 0x80) return c >= 'A' && c <= 'Z' ? c + 32 : c;
    if ((c >= 0xc0 && c <= 0xde && c != 0xd7) || (c >= 0x391 && c <= 0x3a9) ||
        (c >= 0x410 && c <= 0x42f))
        return c + 32;
    if (c >= 0x400 && c <= 0x40f) return c + 80;
    if (c == 0x130) return 'i'; /* the Turkish capital with a dot */
    if ((c >= 0x100 && c <= 0x137) || (c >= 0x14a && c <= 0x177) || (c >= 0x1e00 && c <= 0x1eff))
        return c | 1;
    if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17e)) return c + (c & 1);
    return c;
}

void str_fold(buf *b, const char *s)
{
    while (*s) {
        char c[4];
        buf_add(b, c, (size_t)utf8_put(c, cp_fold(utf8_next(&s))));
    }
}

bool str_contains_fold(const char *hay, const char *needle)
{
    if (!*needle) return true;
    for (; *hay; utf8_next(&hay)) {
        const char *h = hay, *n = needle;
        while (*n && *h) {
            const char *h0 = h;
            if (cp_fold(utf8_next(&h)) != cp_fold(utf8_next(&n))) {
                h = h0;
                break;
            }
            if (!*n) return true;
        }
    }
    return false;
}

bool str_same_fold(const char *a, const char *b)
{
    while (*a && *b)
        if (cp_fold(utf8_next(&a)) != cp_fold(utf8_next(&b))) return false;
    return !*a && !*b;
}

int find_name(const strlist *names, const char *text)
{
    /* From the strictest meaning to the loosest. */
    for (int how = 0; how < 3 && *text; how++) {
        int found = -1;
        for (size_t i = 0; i < names->n; i++) {
            const char *name = names->v[i];
            if (how == 0 ? strcmp(name, text) : how == 1 ? !str_same_fold(name, text) : !str_contains_fold(name, text)) continue;
            if (found >= 0) return -2;
            found = (int)i;
        }
        if (found >= 0) return found;
    }
    return -1;
}

size_t str_hash(const char *s)
{
    uint64_t h = 14695981039346656037u; /* FNV-1a */
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211u;
    return (size_t)(h ^ h >> 32);
}

int natural_cmp(const char *a, const char *b)
{
    const char *a0 = a, *b0 = b;
    while (*a && *b) {
        if (*a >= '0' && *a <= '9' && *b >= '0' && *b <= '9') {
            while (*a == '0') a++;
            while (*b == '0') b++;
            size_t na = strspn(a, "0123456789"), nb = strspn(b, "0123456789");
            if (na != nb) return na < nb ? -1 : 1;
            int c = memcmp(a, b, na);
            if (c) return c;
            a += na;
            b += nb;
            continue;
        }
        uint32_t ca = cp_fold(utf8_next(&a)), cb = cp_fold(utf8_next(&b));
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    if (*a || *b) return *a ? 1 : -1;
    return strcmp(a0, b0); /* stable order for names that only differ in case */
}

/* ------------------------------------------------------------- paths --- */

char *path_join(const char *dir, const char *name)
{
    size_t n = strlen(dir);
    return xasprintf("%s%s%s", dir, n && dir[n - 1] == '/' ? "" : "/", name);
}

const char *path_base(const char *path)
{
    const char *s = strrchr(path, '/');
    return s && s[1] ? s + 1 : path;
}

char *path_dir(const char *path)
{
    const char *s = strrchr(path, '/');
    if (!s) return xstrdup(".");
    return s == path ? xstrdup("/") : xstrndup(path, (size_t)(s - path));
}

const char *path_ext(const char *path)
{
    const char *b = path_base(path), *d = strrchr(b, '.');
    return d && d != b ? d + 1 : "";
}

char *path_normalize(const char *path, const char *base)
{
    char *full;
    const char *home = getenv("HOME");
    if (path[0] == '~' && (path[1] == '/' || !path[1]) && home) full = xasprintf("%s%s", home, path + 1);
    else if (path[0] == '/') full = xstrdup(path);
    else if (base) full = path_join(base, path);
    else {
        char *cwd = getcwd(NULL, 0);
        full = path_join(cwd ? cwd : "/", path);
        free(cwd);
    }
    /* The result never grows, so it can be rebuilt in place. */
    char *out = full, *in = full;
    size_t n = 0;
    while (*in) {
        while (*in == '/') in++;
        size_t len = strcspn(in, "/");
        if (!len) break;
        if (len == 1 && in[0] == '.') {
            /* skip */
        } else if (len == 2 && in[0] == '.' && in[1] == '.') {
            while (n && out[n - 1] != '/') n--;
            if (n) n--;
        } else {
            out[n++] = '/';
            memmove(out + n, in, len);
            n += len;
        }
        in += len;
    }
    if (!n) return free(full), xstrdup("/");
    out[n] = 0;
    return out;
}

bool path_is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool path_is_file(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

bool path_is_url(const char *path)
{
    size_t n = !strncasecmp(path, "http://", 7) ? 7 : !strncasecmp(path, "https://", 8) ? 8 : 0;
    return n && path[n] && !strchr("/?# ", path[n]);
}

bool mkdir_p(const char *path)
{
    char *p = xstrdup(path);
    for (char *s = p + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        mkdir(p, 0755);
        *s = '/';
    }
    bool ok = mkdir(p, 0755) == 0 || errno == EEXIST;
    free(p);
    return ok;
}

char *read_file(const char *path, size_t max, size_t *len)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        close(fd);
        return NULL;
    }
    size_t cap = MIN((size_t)st.st_size, max), n = 0;
    char *p = xmalloc(cap + 1);
    while (n < cap) {
        ssize_t r = read(fd, p + n, cap - n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        n += (size_t)r;
    }
    close(fd);
    p[n] = 0;
    if (len) *len = n;
    return p;
}

bool write_file(const char *path, const char *data, size_t len)
{
    char *tmp = xasprintf("%s.tmp%d", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bool ok = fd >= 0;
    while (ok && len) {
        ssize_t w = write(fd, data, len);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) ok = false;
        else data += w, len -= (size_t)w;
    }
    if (fd >= 0) {
        if (ok && fsync(fd)) ok = false;
        if (close(fd)) ok = false;
        if (ok && rename(tmp, path)) ok = false;
        if (!ok) unlink(tmp);
    }
    free(tmp);
    return ok;
}

static char *xdg(const char *var, const char *fallback)
{
    const char *v = getenv(var), *home = getenv("HOME");
    if (v && v[0] == '/') return path_join(v, APP_NAME);
    return xasprintf("%s/%s/" APP_NAME, home && *home ? home : "/tmp", fallback);
}

char *dir_config(void) { return xdg("XDG_CONFIG_HOME", ".config"); }
char *dir_data(void) { return xdg("XDG_DATA_HOME", ".local/share"); }
char *dir_cache(void) { return xdg("XDG_CACHE_HOME", ".cache"); }

static char player[MAX_PLAYER_NAME + 1];

void player_rename(const char *name) { snprintf(player, sizeof player, "%s", name); }
const char *player_name(void) { return player; }
const char *player_title(void) { return *player ? player : APP_NAME; }

bool player_name_ok(const char *name)
{
    size_t n = strlen(name);
    if (!n || n > MAX_PLAYER_NAME || *name == '.' || *name == ' ' || name[n - 1] == ' ') return false;
    for (const char *s = name; *s;) {
        uint32_t c = utf8_next(&s);
        if (c < ' ' || c == 127 || c == '/' || c == 0xfffd) return false;
    }
    return true;
}

char *dir_state_of(const char *name)
{
    char *base = xdg("XDG_STATE_HOME", ".local/state");
    if (!*name) return base;
    char *p = xasprintf("%s/players/%s", base, name);
    free(base);
    return p;
}

char *dir_state(void) { return dir_state_of(player); }

char *dir_music(void)
{
    const char *home = getenv("HOME"), *config = getenv("XDG_CONFIG_HOME");
    if (!home || !*home) return NULL;
    /* Desktops translate the folder name and record it in this file. */
    char *file = config && config[0] == '/' ? path_join(config, "user-dirs.dirs")
                                            : path_join(home, ".config/user-dirs.dirs");
    char *text = read_file(file, 1 << 16, NULL), *found = NULL, *save;
    free(file);
    static const char key[] = "XDG_MUSIC_DIR=\"";
    for (char *l = text ? strtok_r(text, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
        if (strncmp(l, key, sizeof key - 1)) continue;
        l += sizeof key - 1;
        l[strcspn(l, "\"")] = 0;
        free(found);
        if (!strncmp(l, "$HOME/", 6) && l[6]) found = path_join(home, l + 6); /* bare $HOME: disabled */
        else found = l[0] == '/' ? xstrdup(l) : NULL;
    }
    free(text);
    if (!found || !path_is_dir(found)) {
        free(found);
        found = path_join(home, "Music");
        if (!path_is_dir(found)) {
            free(found);
            found = NULL;
        }
    }
    return found;
}

void percent_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        unsigned v;
        if (*s == '%' && s[1] && s[2] && sscanf(s + 1, "%2x", &v) == 1 && v) {
            *o++ = (char)v;
            s += 2;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}

void format_time(char *out, size_t n, double seconds)
{
    long s = seconds > 0 ? (long)seconds : 0;
    if (s >= 3600) snprintf(out, n, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    else snprintf(out, n, "%ld:%02ld", s / 60, s % 60);
}

bool parse_time(const char *s, double *seconds)
{
    double total = 0;
    for (int part = 0; part < 3; part++) {
        char *end;
        if (*s < '0' || *s > '9') return false;
        double v = strtod(s, &end);
        if (part && v >= 60) return false;
        total = total * 60 + v;
        if (!*end) {
            *seconds = total;
            return total < 1e7;
        }
        if (*end != ':') return false;
        s = end + 1;
    }
    return false;
}
