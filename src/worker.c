#include "worker.h"

#include <dirent.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>

#include "decoder.h"

#define MAX_DEPTH 48
#define COUNT_ENTRIES 20000     /* a folder is not counted further than this */
#define COUNT_NS 150000000u     /* or longer than this */

typedef struct job {
    struct job *next;
    track *t;      /* scan or lyrics */
    bool lyrics;
    bool outputs;
    strlist paths; /* walk */
    char *count;   /* folder */
    unsigned version;
    int tag;
} job;

typedef struct {
    job *head, **tail;
} job_queue;

static struct {
    pthread_t thread;
    pthread_mutex_t mx;
    pthread_cond_t cv;
    int event_fd;
    _Atomic bool quit; /* also polled while walking */
    bool busy;
    job_queue urgent, scans, counts; /* the user is waiting for walks and lyrics */
    result *done, **done_tail;
} W;

static void enqueue(job_queue *q, job *j)
{
    pthread_mutex_lock(&W.mx);
    *q->tail = j;
    q->tail = &j->next;
    pthread_cond_signal(&W.cv);
    pthread_mutex_unlock(&W.mx);
}

static job *dequeue(job_queue *q)
{
    job *j = q->head;
    if (j && !(q->head = j->next)) q->tail = &q->head;
    return j;
}

/* --------------------------------------------------------------- walking --- */

typedef struct parent {
    const struct parent *up;
    dev_t dev;
    ino_t ino;
    int depth;
} parent;

static int by_name(const void *a, const void *b)
{
    return natural_cmp(*(char *const *)a, *(char *const *)b);
}

/* Files of a directory come before those of its subdirectories. */
static void walk(const char *path, const parent *up, strlist *out, const _Atomic bool *stop)
{
    struct stat st;
    if (*stop || stat(path, &st) || !S_ISDIR(st.st_mode)) return;
    parent me = {up, st.st_dev, st.st_ino, up ? up->depth + 1 : 0};
    if (me.depth > MAX_DEPTH) return;
    for (const parent *p = up; p; p = p->up)
        if (p->dev == me.dev && p->ino == me.ino) return; /* symlink loop */
    DIR *d = opendir(path);
    if (!d) return;
    strlist files = {0}, dirs = {0};
    for (struct dirent *e; (e = readdir(d));) {
        if (e->d_name[0] == '.') continue;
        char *full = path_join(path, e->d_name);
        bool is_dir = e->d_type == DT_DIR;
        if (e->d_type == DT_LNK || e->d_type == DT_UNKNOWN) is_dir = path_is_dir(full);
        if (is_dir) strlist_push(&dirs, full);
        else if (format_is_audio_name(e->d_name)) strlist_push(&files, full);
        else free(full);
    }
    closedir(d);
    if (files.n) qsort(files.v, files.n, sizeof *files.v, by_name);
    if (dirs.n) qsort(dirs.v, dirs.n, sizeof *dirs.v, by_name);
    for (size_t i = 0; i < files.n; i++) strlist_push(out, files.v[i]);
    free(files.v);
    for (size_t i = 0; i < dirs.n; i++) walk(dirs.v[i], &me, out, stop);
    strlist_free(&dirs);
}

typedef struct {
    int left; /* directory entries that may still be read */
    uint64_t until;
    int found;
} census;

/* Like walk(). Returns false if it had to give up. */
static bool count_audio(const char *path, const parent *up, census *c)
{
    struct stat st;
    if (stat(path, &st) || !S_ISDIR(st.st_mode)) return true;
    parent me = {up, st.st_dev, st.st_ino, up ? up->depth + 1 : 0};
    for (const parent *p = up; p; p = p->up)
        if (p->dev == me.dev && p->ino == me.ino) return true;
    DIR *d = me.depth > MAX_DEPTH ? NULL : opendir(path);
    if (!d) return true;
    strlist dirs = {0};
    bool all = true;
    for (struct dirent *e; all && (e = readdir(d));) {
        all = --c->left > 0 && !W.quit && (c->left % 64 || now_ns() < c->until);
        if (e->d_name[0] == '.') continue;
        bool is_dir = e->d_type == DT_DIR;
        char *full = is_dir || e->d_type == DT_LNK || e->d_type == DT_UNKNOWN ? path_join(path, e->d_name) : NULL;
        if (full && !is_dir) is_dir = path_is_dir(full);
        if (is_dir) strlist_push(&dirs, full);
        else c->found += format_is_audio_name(e->d_name), free(full);
    }
    closedir(d);
    for (size_t i = 0; all && i < dirs.n; i++) all = now_ns() < c->until && count_audio(dirs.v[i], &me, c);
    strlist_free(&dirs);
    return all;
}

void walk_audio(const char *path, strlist *out, const _Atomic bool *stop) { walk(path, NULL, out, stop); }

/* ---------------------------------------------------------------- thread --- */

static result *run(job *j)
{
    result *r = xcalloc(1, sizeof *r);
    if (j->t) {
        r->type = j->lyrics ? RESULT_LYRICS : RESULT_TAGS;
        r->t = j->t;
        if (j->lyrics) lyrics_load(&r->lyrics, j->t->path);
        else tags_read(j->t->path, &r->tags);
        return r;
    }
    if (j->outputs) {
        r->type = RESULT_OUTPUTS;
        output_read(&r->outputs, false); /* empty if it fails */
        return r;
    }
    r->tag = j->tag;
    if (j->count) {
        census c = {COUNT_ENTRIES, now_ns() + COUNT_NS, 0};
        r->type = RESULT_COUNT;
        r->version = j->version;
        r->more = !count_audio(j->count, NULL, &c);
        r->count = c.found;
        free(j->count);
        return r;
    }
    r->type = RESULT_FILES;
    for (size_t i = 0; i < j->paths.n; i++) {
        const char *p = j->paths.v[i];
        if (path_is_dir(p)) walk(p, NULL, &r->files, &W.quit);
        else strlist_push(&r->files, xstrdup(p));
    }
    strlist_free(&j->paths);
    return r;
}

static void *worker_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&W.mx);
    while (!W.quit) {
        job *j = dequeue(&W.urgent);
        if (!j) j = dequeue(&W.scans);
        if (!j) j = dequeue(&W.counts);
        if (!j) {
            W.busy = false;
            pthread_cond_wait(&W.cv, &W.mx);
            continue;
        }
        W.busy = !j->count;
        pthread_mutex_unlock(&W.mx);
        result *r = run(j);
        free(j);
        pthread_mutex_lock(&W.mx);
        bool first = W.done == NULL;
        *W.done_tail = r;
        W.done_tail = &r->next;
        if (first) { /* one wakeup per batch */
            uint64_t one = 1;
            ssize_t n = write(W.event_fd, &one, sizeof one);
            (void)n;
        }
    }
    pthread_mutex_unlock(&W.mx);
    return NULL;
}

void worker_init(void)
{
    pthread_mutex_init(&W.mx, NULL);
    pthread_cond_init(&W.cv, NULL);
    W.event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    W.urgent.tail = &W.urgent.head;
    W.scans.tail = &W.scans.head;
    W.counts.tail = &W.counts.head;
    W.done_tail = &W.done;
    pthread_create(&W.thread, NULL, worker_main, NULL);
}

void worker_shutdown(void)
{
    pthread_mutex_lock(&W.mx);
    W.quit = true;
    pthread_cond_signal(&W.cv);
    pthread_mutex_unlock(&W.mx);
    pthread_join(W.thread, NULL);
    worker_forget_counts();
    for (job *j; (j = dequeue(&W.urgent)) || (j = dequeue(&W.scans));) {
        track_unref(j->t);
        strlist_free(&j->paths);
        free(j);
    }
    for (result *r; (r = worker_take());) result_free(r);
    close(W.event_fd);
}

int worker_event_fd(void) { return W.event_fd; }

void worker_scan(track *t)
{
    if (t->scanned || path_is_url(t->path)) return;
    t->scanned = true; /* requested; avoids duplicate jobs */
    job *j = xcalloc(1, sizeof *j);
    j->t = track_ref(t);
    enqueue(&W.scans, j);
}

void worker_find_lyrics(track *t)
{
    job *j = xcalloc(1, sizeof *j);
    j->t = track_ref(t);
    j->lyrics = true;
    enqueue(&W.urgent, j);
}

void worker_list_outputs(void)
{
    job *j = xcalloc(1, sizeof *j);
    j->outputs = true;
    enqueue(&W.urgent, j);
}

void worker_walk(strlist paths, int tag)
{
    job *j = xcalloc(1, sizeof *j);
    j->paths = paths;
    j->tag = tag;
    enqueue(&W.urgent, j);
}

void worker_count(char *path, unsigned version, int tag)
{
    job *j = xcalloc(1, sizeof *j);
    j->count = path;
    j->version = version;
    j->tag = tag;
    enqueue(&W.counts, j);
}

void worker_forget_counts(void)
{
    pthread_mutex_lock(&W.mx);
    for (job *j; (j = dequeue(&W.counts));) {
        free(j->count);
        free(j);
    }
    pthread_mutex_unlock(&W.mx);
}

result *worker_take(void)
{
    pthread_mutex_lock(&W.mx);
    result *r = W.done;
    if (r && !(W.done = r->next)) W.done_tail = &W.done;
    pthread_mutex_unlock(&W.mx);
    return r;
}

void result_free(result *r)
{
    track_unref(r->t);
    tags_free(&r->tags);
    lyrics_free(&r->lyrics);
    strlist_free(&r->files);
    output_list_free(&r->outputs);
    free(r);
}

bool worker_busy(void)
{
    pthread_mutex_lock(&W.mx);
    bool b = W.busy || W.urgent.head || W.scans.head;
    pthread_mutex_unlock(&W.mx);
    return b;
}
