#include "stats.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAGIC "# dcamp history 1: plays, last played, favourite since, file (or address and name)\n"
#define MAX_BYTES ((size_t)256 << 20)

typedef struct {
    char *path, *name; /* the name is only set for stations */
    int plays;
    int64_t last, liked; /* Unix time, 0 for never */
} item;

static struct {
    char *file;
    dev_t dev; /* what has been read of which file, as another player may write to it */
    ino_t ino;
    off_t seen;
    item *v;
    size_t n, cap;
    uint32_t *slot; /* open addressing: index + 1, 0 if free */
    size_t mask;
} S;

/* --------------------------------------------------------------- table --- */

static size_t slot_of(const char *path)
{
    size_t h = str_hash(path) & S.mask;
    while (S.slot[h] && strcmp(S.v[S.slot[h] - 1].path, path)) h = (h + 1) & S.mask;
    return h;
}

static item *find(const char *path)
{
    uint32_t i = S.slot ? S.slot[slot_of(path)] : 0;
    return i ? &S.v[i - 1] : NULL;
}

static item *obtain(const char *path)
{
    item *it = find(path);
    if (it) return it;
    if (S.n == S.cap) {
        S.cap = S.cap ? S.cap * 2 : 256;
        S.v = xrealloc(S.v, S.cap * sizeof *S.v);
        free(S.slot);
        S.slot = xcalloc(S.cap * 2, sizeof *S.slot);
        S.mask = S.cap * 2 - 1;
        for (size_t i = 0; i < S.n; i++) S.slot[slot_of(S.v[i].path)] = (uint32_t)i + 1;
    }
    S.v[S.n] = (item){.path = xstrdup(path)};
    S.slot[slot_of(path)] = (uint32_t)S.n + 1;
    return &S.v[S.n++];
}

/* ---------------------------------------------------------------- file --- */

static void put(buf *b, const item *it)
{
    if (strpbrk(it->path, "\r\n")) return; /* cannot be written as a line */
    buf_printf(b, "%d\t%lld\t%lld\t%s%s%s\n", it->plays, (long long)it->last, (long long)it->liked, it->path,
               it->name ? "\t" : "", it->name ? it->name : "");
}

static void rewrite(void)
{
    buf b = {0};
    buf_str(&b, MAGIC);
    for (size_t i = 0; i < S.n; i++)
        if (S.v[i].plays || S.v[i].liked) put(&b, &S.v[i]);
    write_file(S.file, b.p, b.n);
    free(b.p);
}

static void append(const item *it)
{
    buf b = {0};
    int fd = open(S.file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    if (lseek(fd, 0, SEEK_END) == 0) buf_str(&b, MAGIC);
    put(&b, it);
    /* One write, so that two running players do not mix their lines. */
    ssize_t r = b.n ? write(fd, b.p, b.n) : 0;
    (void)r;
    close(fd);
    free(b.p);
}

static void take_line(char *l)
{
    char *p;
    long plays = strtol(l, &p, 10);
    if (*l == '#' || p == l || *p != '\t') return;
    long long last = strtoll(p + 1, &p, 10);
    if (*p != '\t') return;
    long long liked = strtoll(p + 1, &p, 10);
    bool net = *p == '\t' && path_is_url(p + 1);
    if (*p != '\t' || (p[1] != '/' && !net)) return;
    char *name = net ? strchr(p + 1, '\t') : NULL;
    if (name) *name++ = 0;
    item *it = obtain(p + 1); /* later lines replace earlier ones */
    if (name) {
        free(it->name);
        it->name = xstrdup(name);
    }
    it->plays = (int)CLAMP(plays, 0L, 1000000000L);
    it->last = last;
    it->liked = liked;
}

/* Reads the lines that are new in the file, and returns how many. Every change
 * begins with this: a line replaces the whole item, so what another player has
 * counted or liked meanwhile would be lost. cut: an unfinished line remains. */
static size_t refresh(bool *cut)
{
    struct stat st;
    size_t lines = 0, len = 0;
    *cut = false;
    int fd = open(S.file, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        if (st.st_dev != S.dev || st.st_ino != S.ino || st.st_size < S.seen) S.seen = 0; /* written anew */
        S.dev = st.st_dev, S.ino = st.st_ino;
        size_t want = (size_t)MIN((uint64_t)(st.st_size - S.seen), (uint64_t)MAX_BYTES);
        char *text = xmalloc(want + 1);
        for (ssize_t r; len < want && (r = pread(fd, text + len, want - len, S.seen + (off_t)len)) > 0;) len += (size_t)r;
        text[len] = 0;
        char *l = text;
        for (char *end; (end = memchr(l, '\n', len - (size_t)(l - text))); l = end + 1, lines++) {
            *end = 0;
            take_line(l);
        }
        S.seen += l - text;
        *cut = (size_t)(l - text) < len;
        free(text);
    }
    close(fd);
    return lines;
}

void stats_init(const char *file)
{
    bool cut; /* the machine crashed while writing */
    S.file = xstrdup(file);
    char *dir = path_dir(file);
    mkdir_p(dir);
    free(dir);
    size_t lines = refresh(&cut);
    if (cut || lines > S.n * 2 + 200) rewrite();
}

void stats_free(void)
{
    for (size_t i = 0; i < S.n; i++) {
        free(S.v[i].path);
        free(S.v[i].name);
    }
    free(S.v);
    free(S.slot);
    free(S.file);
    memset(&S, 0, sizeof S);
}

/* ------------------------------------------------------------- changes --- */

void stats_add_play(const char *path)
{
    refresh(&(bool){0});
    item *it = obtain(path);
    it->plays++;
    it->last = (int64_t)time(NULL);
    append(it);
}

void stats_like(const char *path, bool on)
{
    refresh(&(bool){0});
    if (on == stats_liked(path)) return;
    item *it = obtain(path);
    it->liked = on ? (int64_t)time(NULL) : 0;
    append(it);
}

void stats_name(const char *url, const char *name)
{
    if (!path_is_url(url) || !name || !*name) return;
    refresh(&(bool){0});
    item *it = obtain(url);
    if (it->name && !strcmp(it->name, name)) return;
    free(it->name);
    it->name = xstrdup(name);
    for (char *c = it->name; *c; c++)
        if ((unsigned char)*c < ' ') *c = ' ';
    if (it->plays || it->liked) append(it);
}

bool stats_liked(const char *path)
{
    const item *it = find(path);
    return it && it->liked;
}

int stats_plays(const char *path)
{
    const item *it = find(path);
    return it ? it->plays : 0;
}

/* --------------------------------------------------------------- lists --- */

static int by_plays(const void *pa, const void *pb)
{
    const item *a = *(item *const *)pa, *b = *(item *const *)pb;
    if (a->plays != b->plays) return a->plays < b->plays ? 1 : -1;
    if (a->last != b->last) return a->last < b->last ? 1 : -1;
    return natural_cmp(a->path, b->path);
}

static int by_liked(const void *pa, const void *pb)
{
    const item *a = *(item *const *)pa, *b = *(item *const *)pb;
    if (a->liked != b->liked) return a->liked < b->liked ? 1 : -1;
    return natural_cmp(a->path, b->path); /* an album marked at once stays in order */
}

static void collect(tracklist *out, bool liked, int max)
{
    item **v = xmalloc(S.n * sizeof *v);
    size_t n = 0;
    for (size_t i = 0; i < S.n; i++)
        if (liked ? S.v[i].liked != 0 : S.v[i].plays > 0) v[n++] = &S.v[i];
    if (n) qsort(v, n, sizeof *v, liked ? by_liked : by_plays);
    for (size_t i = 0; i < n && out->n < max; i++) {
        if (!path_is_url(v[i]->path) && !path_is_file(v[i]->path)) continue;
        track *t = track_new(v[i]->path);
        if (v[i]->name) t->title = xstrdup(v[i]->name);
        tl_append(out, t);
        track_unref(t);
    }
    free(v);
}

void stats_most_played(tracklist *out, int max) { collect(out, false, max); }
void stats_favourites(tracklist *out) { collect(out, true, 1 << 30); }
