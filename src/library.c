#include "library.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "tags.h"
#include "worker.h"

#define CACHE_MAGIC "dcamp-library-2"
#define CACHE_FIELDS 10
#define TOGETHER_NS ((int64_t)3600 * 1000000000) /* files added within an hour belong together */
#define CACHE_MAX ((size_t)512 << 20)
#define PUBLISH_NS 1000000000u /* how often a running scan shows its progress */

/* Immutable once it has been published. */
typedef struct {
    _Atomic int refs;
    char *path, *title, *artist, *album;
    char *fold; /* case-folded text that is searched */
    int number;
    float duration;
    int64_t mtime, size; /* to notice changes */
    int64_t added;       /* when a scan found it, or mtime if it was the first */
    bool tagged;         /* false: waits for its tags */
    bool playable;
} song;

typedef struct {
    song **v;
    size_t n, tagged;
    bool scanning;
} catalog;

static struct {
    pthread_t thread;
    pthread_mutex_t mx;
    pthread_cond_t cv;
    int event_fd;
    _Atomic bool stop; /* abandon the current scan */

    /* guarded by mx */
    bool quit;
    char *request; /* folder to scan next */
    catalog *fresh;

    catalog *shown; /* UI thread */

    /* library thread */
    catalog known; /* from the cache or the last scan */
    char *root;    /* that `known` was prepared for */
    bool complete; /* `known` covers all of it, so other files are new */
} L;

/* --------------------------------------------------------------- songs --- */

static void song_unref(song *s)
{
    if (!s || atomic_fetch_sub_explicit(&s->refs, 1, memory_order_acq_rel) > 1) return;
    free(s->path);
    free(s->title);
    free(s->artist);
    free(s->album);
    free(s->fold);
    free(s);
}

static song *song_ref(song *s)
{
    atomic_fetch_add_explicit(&s->refs, 1, memory_order_relaxed);
    return s;
}

static void catalog_clear(catalog *c)
{
    for (size_t i = 0; i < c->n; i++) song_unref(c->v[i]);
    free(c->v);
    *c = (catalog){0};
}

static const char *below(const char *path, const char *root)
{
    size_t n = strlen(root);
    while (n && root[n - 1] == '/') n--;
    return !strncmp(path, root, n) && path[n] == '/' ? path + n + 1 : NULL;
}

static song *song_new(const char *path)
{
    song *s = xcalloc(1, sizeof *s);
    atomic_init(&s->refs, 1);
    s->path = xstrdup(path);
    return s;
}

/* Lines keep a search word from matching across two fields. */
static void song_index(song *s, const char *root)
{
    buf b = {0};
    const char *const parts[] = {s->artist, s->album, s->title, below(s->path, root)};
    for (size_t i = 0; i < LEN(parts); i++) {
        if (!parts[i]) continue;
        str_fold(&b, parts[i]);
        buf_str(&b, "\n");
    }
    free(s->fold);
    s->fold = b.p ? b.p : xstrdup("");
}

static void song_read_tags(song *s)
{
    tags t;
    tags_read(s->path, &t);
    s->title = t.title;
    s->artist = t.artist;
    s->album = t.album;
    s->number = t.track;
    s->duration = t.duration;
    s->playable = t.playable;
    s->tagged = true;
}

/* --------------------------------------------------------------- cache --- */

static char *cache_path(void)
{
    char *dir = dir_cache(), *p = path_join(dir, "library");
    mkdir_p(dir);
    free(dir);
    return p;
}

/* The file is a sequence of NUL-terminated strings: the magic, the folder if
 * it has been scanned completely, and CACHE_FIELDS per song. */
static void cache_load(catalog *c)
{
    L.complete = false;
    size_t len = 0, cap = 0;
    char *path = cache_path(), *text = read_file(path, CACHE_MAX, &len);
    free(path);
    if (!text) return;
    const char *p = text, *end = text + len;
    if (len > sizeof CACHE_MAGIC && !strcmp(p, CACHE_MAGIC)) {
        p += sizeof CACHE_MAGIC;
        L.complete = !strcmp(p, L.root); /* the buffer ends with a NUL */
        p = MIN(p + strlen(p) + 1, end);
        for (;;) {
            const char *f[CACHE_FIELDS];
            int k = 0;
            for (; k < CACHE_FIELDS && p < end; k++) {
                const char *z = memchr(p, 0, (size_t)(end - p));
                if (!z) break;
                f[k] = p;
                p = z + 1;
            }
            if (k < CACHE_FIELDS) break;
            song *s = song_new(f[0]);
            s->mtime = strtoll(f[1], NULL, 10);
            s->size = strtoll(f[2], NULL, 10);
            s->playable = f[3][0] == '1';
            s->number = atoi(f[4]);
            s->duration = strtof(f[5], NULL);
            if (!(s->duration > 0 && s->duration < 1e7f)) s->duration = 0;
            if (*f[6]) s->title = xstrdup(f[6]);
            if (*f[7]) s->artist = xstrdup(f[7]);
            if (*f[8]) s->album = xstrdup(f[8]);
            s->added = strtoll(f[9], NULL, 10);
            s->tagged = true;
            if (c->n == cap) c->v = xrealloc(c->v, (cap = cap ? cap * 2 : 1024) * sizeof *c->v);
            c->v[c->n++] = s;
        }
    }
    free(text);
}

static void cache_save(const catalog *c)
{
    buf b = {0};
    const char *root = L.complete ? L.root : "";
    buf_add(&b, CACHE_MAGIC, sizeof CACHE_MAGIC);
    buf_add(&b, root, strlen(root) + 1);
    for (size_t i = 0; i < c->n; i++) {
        const song *s = c->v[i];
        if (!s->tagged) continue;
        buf_add(&b, s->path, strlen(s->path) + 1);
        buf_printf(&b, "%lld%c%lld%c%d%c%d%c%.2f%c", (long long)s->mtime, 0, (long long)s->size, 0, s->playable, 0,
                   s->number, 0, (double)s->duration, 0);
        const char *const text[] = {s->title, s->artist, s->album};
        for (size_t k = 0; k < LEN(text); k++) buf_add(&b, text[k] ? text[k] : "", text[k] ? strlen(text[k]) + 1 : 1);
        buf_printf(&b, "%lld%c", (long long)s->added, 0);
    }
    char *path = cache_path();
    write_file(path, b.p, b.n); /* losing it only costs time */
    free(path);
    free(b.p);
}

/* ------------------------------------------------------------ scanning --- */

/* Open-addressing table from paths to indexes into a catalog. */
typedef struct {
    uint32_t *slot; /* index + 1, 0 if free */
    size_t mask;
} path_map;


static path_map map_build(const catalog *c)
{
    size_t size = 16;
    while (size < c->n * 2) size *= 2;
    path_map m = {xcalloc(size, sizeof(uint32_t)), size - 1};
    for (size_t i = 0; i < c->n; i++) {
        size_t h = str_hash(c->v[i]->path) & m.mask;
        while (m.slot[h]) h = (h + 1) & m.mask;
        m.slot[h] = (uint32_t)i + 1;
    }
    return m;
}

static song *map_find(const path_map *m, const catalog *c, const char *path)
{
    for (size_t h = str_hash(path) & m->mask; m->slot[h]; h = (h + 1) & m->mask)
        if (!strcmp(c->v[m->slot[h] - 1]->path, path)) return c->v[m->slot[h] - 1];
    return NULL;
}

static void catalog_free(catalog *c)
{
    if (!c) return;
    catalog_clear(c);
    free(c);
}

/* Hands a copy of the list to the UI thread; the songs are shared. */
static void publish(const catalog *c, bool scanning)
{
    catalog *copy = xcalloc(1, sizeof *copy);
    copy->v = xmalloc(c->n * sizeof *copy->v);
    for (size_t i = 0; i < c->n; i++) {
        copy->v[i] = song_ref(c->v[i]);
        copy->tagged += c->v[i]->tagged;
    }
    copy->n = c->n;
    copy->scanning = scanning;
    pthread_mutex_lock(&L.mx);
    catalog *unseen = L.fresh;
    L.fresh = copy;
    pthread_mutex_unlock(&L.mx);
    catalog_free(unseen);
    uint64_t one = 1;
    ssize_t r = write(L.event_fd, &one, sizeof one);
    (void)r;
}

/* Forgets songs outside of the folder and prepares the others for searching. */
static void restrict_to(catalog *c, const char *root)
{
    size_t o = 0;
    for (size_t i = 0; i < c->n; i++) {
        if (!below(c->v[i]->path, root)) {
            song_unref(c->v[i]);
            continue;
        }
        if (!c->v[i]->fold) song_index(c->v[i], root);
        c->v[o++] = c->v[i];
    }
    c->n = o;
}

static void scan(const char *root)
{
    if (!L.root || strcmp(L.root, root)) {
        catalog_clear(&L.known);
        free(L.root);
        L.root = xstrdup(root);
        cache_load(&L.known);
    }
    restrict_to(&L.known, root);
    publish(&L.known, true);

    strlist files = {0};
    walk_audio(root, &files, &L.stop);
    if (L.stop || (!files.n && !path_is_dir(root))) {
        /* Abandoned, or the drive is not mounted: keep what is known. */
        strlist_free(&files);
        if (!L.stop) publish(&L.known, false);
        return;
    }
    path_map map = map_build(&L.known);
    catalog now = {.v = xmalloc(files.n * sizeof *now.v)};
    size_t waiting = 0, reused = 0;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    int64_t today = (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
    for (size_t i = 0; i < files.n && !L.stop; i++) {
        struct stat st;
        if (stat(files.v[i], &st)) continue;
        int64_t mtime = (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
        song *s = map_find(&map, &L.known, files.v[i]);
        if (s && s->tagged && s->mtime == mtime && s->size == (int64_t)st.st_size) {
            song_ref(s);
            reused++;
        } else {
            int64_t added = s ? s->added : L.complete ? today : mtime;
            s = song_new(files.v[i]);
            s->added = added;
            s->mtime = mtime;
            s->size = (int64_t)st.st_size;
            song_index(s, root); /* can be found by its name already */
            waiting++;
        }
        now.v[now.n++] = s;
    }
    strlist_free(&files);
    free(map.slot);
    if (L.stop) {
        catalog_clear(&now);
        return;
    }
    if (waiting) publish(&now, true);

    uint64_t shown = now_ns();
    for (size_t i = 0; i < now.n && !L.stop; i++) {
        if (now.v[i]->tagged) continue;
        song *s = song_new(now.v[i]->path); /* the old one may be in use */
        s->added = now.v[i]->added;
        s->mtime = now.v[i]->mtime;
        s->size = now.v[i]->size;
        song_read_tags(s);
        song_index(s, root);
        song_unref(now.v[i]);
        now.v[i] = s;
        if (now_ns() - shown > PUBLISH_NS) {
            publish(&now, true);
            shown = now_ns();
        }
    }
    bool changed = waiting || reused != L.known.n || !L.complete;
    if (!L.stop) L.complete = true;
    catalog_clear(&L.known);
    L.known = now;
    if (!L.stop) publish(&L.known, false);
    if (changed) cache_save(&L.known); /* an interrupted scan continues from here */
}

static void *library_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&L.mx);
    while (!L.quit) {
        if (!L.request) {
            pthread_cond_wait(&L.cv, &L.mx);
            continue;
        }
        char *root = L.request;
        L.request = NULL;
        L.stop = false;
        pthread_mutex_unlock(&L.mx);
        scan(root);
        free(root);
        pthread_mutex_lock(&L.mx);
    }
    pthread_mutex_unlock(&L.mx);
    catalog_clear(&L.known);
    free(L.root);
    return NULL;
}

/* ------------------------------------------------------------ interface --- */

void library_init(void)
{
    pthread_mutex_init(&L.mx, NULL);
    pthread_cond_init(&L.cv, NULL);
    L.event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    pthread_create(&L.thread, NULL, library_main, NULL);
}

void library_shutdown(void)
{
    pthread_mutex_lock(&L.mx);
    L.quit = true;
    L.stop = true;
    pthread_cond_signal(&L.cv);
    pthread_mutex_unlock(&L.mx);
    pthread_join(L.thread, NULL);
    free(L.request);
    catalog_free(L.fresh);
    catalog_free(L.shown);
    close(L.event_fd);
    memset(&L, 0, sizeof L);
}

int library_event_fd(void) { return L.event_fd; }

void library_scan(const char *root)
{
    pthread_mutex_lock(&L.mx);
    free(L.request);
    L.request = xstrdup(root);
    L.stop = true;
    pthread_cond_signal(&L.cv);
    pthread_mutex_unlock(&L.mx);
}

bool library_poll(void)
{
    pthread_mutex_lock(&L.mx);
    catalog *c = L.fresh;
    L.fresh = NULL;
    pthread_mutex_unlock(&L.mx);
    if (!c) return false;
    catalog_free(L.shown);
    L.shown = c;
    return true;
}

bool library_progress(size_t *done, size_t *total)
{
    *done = L.shown ? L.shown->tagged : 0;
    *total = L.shown ? L.shown->n : 0;
    return L.shown && L.shown->scanning;
}

static void append_song(tracklist *out, const song *s)
{
    track *t = track_new(s->path);
    if (s->title) t->title = xstrdup(s->title);
    if (s->artist) t->artist = xstrdup(s->artist);
    if (s->album) t->album = xstrdup(s->album);
    t->number = s->number;
    t->duration = s->duration;
    tl_append(out, t);
    track_unref(t);
}

static int by_added(const void *pa, const void *pb)
{
    const song *a = *(song *const *)pa, *b = *(song *const *)pb;
    if (a->added != b->added) return a->added < b->added ? 1 : -1;
    return natural_cmp(a->path, b->path);
}

static int by_path(const void *a, const void *b)
{
    return natural_cmp((*(song *const *)a)->path, (*(song *const *)b)->path);
}

static bool same_folder(const char *a, const char *b)
{
    size_t n = (size_t)(path_base(a) - a);
    return n == (size_t)(path_base(b) - b) && !memcmp(a, b, n);
}

void library_recent(tracklist *out, int max)
{
    size_t n = 0;
    song **v = xmalloc((L.shown ? L.shown->n : 0) * sizeof *v);
    for (size_t i = 0; L.shown && i < L.shown->n; i++)
        if (L.shown->v[i]->tagged && L.shown->v[i]->playable) v[n++] = L.shown->v[i];
    if (n) qsort(v, n, sizeof *v, by_added);
    n = MIN(n, (size_t)max);
    for (size_t i = 0, k; i < n; i = k) {
        for (k = i + 1; k < n && same_folder(v[i]->path, v[k]->path) && v[k - 1]->added - v[k]->added < TOGETHER_NS;) k++;
        qsort(v + i, k - i, sizeof *v, by_path);
        for (size_t j = i; j < k; j++) append_song(out, v[j]);
    }
    free(v);
}

int library_search(const char *query, tracklist *out, int max)
{
    buf words = {0};
    str_fold(&words, query);
    const char *word[32];
    int nwords = 0, hits = 0;
    char *save;
    for (char *w = words.p ? strtok_r(words.p, " \t", &save) : NULL; w && nwords < (int)LEN(word);
         w = strtok_r(NULL, " \t", &save))
        word[nwords++] = w;
    for (size_t i = 0; L.shown && i < L.shown->n; i++) {
        const song *s = L.shown->v[i];
        if (s->tagged && !s->playable) continue;
        int k = 0;
        while (k < nwords && strstr(s->fold, word[k])) k++;
        if (k < nwords || hits++ >= max) continue;
        append_song(out, s);
    }
    free(words.p);
    return hits;
}
