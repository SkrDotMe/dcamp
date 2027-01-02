#include "playlist.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "tags.h"

track *track_new(const char *path)
{
    static uint32_t next_id;
    track *t = xcalloc(1, sizeof *t);
    atomic_init(&t->refs, 1);
    if (!++next_id) ++next_id;
    t->id = next_id;
    t->path = xstrdup(path);
    t->order = (1ull << 32) + rng_next();
    return t;
}

track *track_clone(const track *t)
{
    track *c = track_new(t->path);
    if (t->title) c->title = xstrdup(t->title);
    if (t->artist) c->artist = xstrdup(t->artist);
    if (t->album) c->album = xstrdup(t->album);
    c->number = t->number;
    c->duration = t->duration;
    return c;
}

track *track_ref(track *t)
{
    if (t) atomic_fetch_add_explicit(&t->refs, 1, memory_order_relaxed);
    return t;
}

void track_unref(track *t)
{
    if (!t || atomic_fetch_sub_explicit(&t->refs, 1, memory_order_acq_rel) > 1) return;
    free(t->path);
    free(t->title);
    free(t->artist);
    free(t->album);
    free(t);
}

void track_label(const track *t, char *out, size_t n)
{
    if (t->title && t->artist) {
        snprintf(out, n, "%s - %s", t->artist, t->title);
    } else if (t->title) {
        snprintf(out, n, "%s", t->title);
    } else if (path_is_url(t->path)) {
        snprintf(out, n, "%s", strstr(t->path, "//") + 2);
    } else {
        const char *b = path_base(t->path), *e = path_ext(b);
        snprintf(out, n, "%.*s", (int)(*e ? (size_t)(e - b - 1) : strlen(b)), b);
    }
}

/* ------------------------------------------------------------- history --- */

static void snap_free(snapshot *s)
{
    for (int i = 0; i < s->n; i++) track_unref(s->v[i]);
    free(s->v);
    *s = (snapshot){0};
}

static void push(snapshot *stack, int *n, snapshot s)
{
    if (*n == UNDO_LEVELS) {
        snap_free(&stack[0]);
        memmove(stack, stack + 1, sizeof *stack * (UNDO_LEVELS - 1));
        --*n;
    }
    stack[(*n)++] = s;
}

static snapshot take(const tracklist *l)
{
    snapshot s = {xmalloc(sizeof(track *) * (size_t)l->n), l->n};
    for (int i = 0; i < l->n; i++) s.v[i] = track_ref(l->v[i]);
    return s;
}

static void restore(tracklist *l, snapshot s)
{
    for (int i = 0; i < l->n; i++) track_unref(l->v[i]);
    free(l->v);
    l->v = s.v;
    l->n = l->cap = s.n;
    l->version++;
}

void tl_checkpoint(tracklist *l)
{
    while (l->nredo) snap_free(&l->redo[--l->nredo]);
    push(l->undo, &l->nundo, take(l));
}

bool tl_undo(tracklist *l)
{
    if (!l->nundo) return false;
    push(l->redo, &l->nredo, take(l));
    restore(l, l->undo[--l->nundo]);
    return true;
}

bool tl_redo(tracklist *l)
{
    if (!l->nredo) return false;
    push(l->undo, &l->nundo, take(l));
    restore(l, l->redo[--l->nredo]);
    return true;
}

/* ------------------------------------------------------------- editing --- */

void tl_clear(tracklist *l)
{
    for (int i = 0; i < l->n; i++) track_unref(l->v[i]);
    l->n = 0;
    l->version++;
}

void tl_free(tracklist *l)
{
    tl_clear(l);
    while (l->nundo) snap_free(&l->undo[--l->nundo]);
    while (l->nredo) snap_free(&l->redo[--l->nredo]);
    free(l->v);
    *l = (tracklist){.version = l->version};
}

void tl_insert(tracklist *l, int at, track *t)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 32;
        l->v = xrealloc(l->v, sizeof(track *) * (size_t)l->cap);
    }
    at = CLAMP(at, 0, l->n);
    memmove(l->v + at + 1, l->v + at, sizeof(track *) * (size_t)(l->n - at));
    l->v[at] = track_ref(t);
    l->n++;
    l->version++;
}

void tl_append(tracklist *l, track *t) { tl_insert(l, l->n, t); }

void tl_copy(tracklist *dst, const tracklist *src)
{
    snapshot s = take(src);
    restore(dst, s);
}

int tl_index(const tracklist *l, const track *t)
{
    if (t)
        for (int i = 0; i < l->n; i++)
            if (l->v[i] == t) return i;
    return -1;
}

int tl_marked(const tracklist *l)
{
    int n = 0;
    for (int i = 0; i < l->n; i++) n += l->v[i]->marked;
    return n;
}

void tl_unmark(tracklist *l)
{
    for (int i = 0; i < l->n; i++) l->v[i]->marked = false;
}

void tl_remove_marked(tracklist *l)
{
    int o = 0;
    for (int i = 0; i < l->n; i++) {
        if (l->v[i]->marked) {
            l->v[i]->marked = false;
            track_unref(l->v[i]);
        } else {
            l->v[o++] = l->v[i];
        }
    }
    l->n = o;
    l->version++;
}

bool tl_move_marked(tracklist *l, int dir)
{
    int first = dir < 0 ? 0 : l->n - 1;
    if (!l->n || l->v[first]->marked) return false;
    for (int i = first - dir; i >= 0 && i < l->n; i -= dir) {
        if (!l->v[i]->marked) continue;
        track *t = l->v[i];
        l->v[i] = l->v[i + dir];
        l->v[i + dir] = t;
    }
    l->version++;
    return true;
}

void tl_gather_marked(tracklist *l, int at)
{
    track **tmp = xmalloc(sizeof(track *) * (size_t)l->n);
    int o = 0;
    for (int i = 0; i < at && i < l->n; i++)
        if (!l->v[i]->marked) tmp[o++] = l->v[i];
    for (int i = 0; i < l->n; i++)
        if (l->v[i]->marked) tmp[o++] = l->v[i];
    for (int i = MAX(at, 0); i < l->n; i++)
        if (!l->v[i]->marked) tmp[o++] = l->v[i];
    free(l->v);
    l->v = tmp;
    l->cap = l->n;
    l->version++;
}

double tl_duration(const tracklist *l)
{
    double d = 0;
    for (int i = 0; i < l->n; i++) d += l->v[i]->duration;
    return d;
}

/* ------------------------------------------------------------- sorting --- */

static const char *title_of(const track *t) { return t->title ? t->title : path_base(t->path); }

static int cmp_text(const char *a, const char *b)
{
    if (!a || !b) return !a - !b; /* missing values last */
    return natural_cmp(a, b);
}

static int by_path(const void *a, const void *b)
{
    return natural_cmp((*(track *const *)a)->path, (*(track *const *)b)->path);
}

static int by_title(const void *a, const void *b)
{
    int c = natural_cmp(title_of(*(track *const *)a), title_of(*(track *const *)b));
    return c ? c : by_path(a, b);
}

static int by_album(const void *pa, const void *pb)
{
    const track *a = *(track *const *)pa, *b = *(track *const *)pb;
    int c = cmp_text(a->album, b->album);
    if (!c) c = (a->number > b->number) - (a->number < b->number);
    return c ? c : by_path(pa, pb);
}

static int by_artist(const void *a, const void *b)
{
    int c = cmp_text((*(track *const *)a)->artist, (*(track *const *)b)->artist);
    return c ? c : by_album(a, b);
}

static int by_duration(const void *pa, const void *pb)
{
    float a = (*(track *const *)pa)->duration, b = (*(track *const *)pb)->duration;
    return a != b ? (a > b) - (a < b) : by_path(pa, pb);
}

void tl_sort(tracklist *l, sort_mode mode)
{
    static int (*const cmp[])(const void *, const void *) = {by_title, by_artist, by_album, by_path, by_duration};
    if (mode == SORT_RANDOM) {
        for (int i = l->n - 1; i > 0; i--) {
            int j = (int)(rng_next() % (uint32_t)(i + 1));
            track *t = l->v[i];
            l->v[i] = l->v[j];
            l->v[j] = t;
        }
    } else if (mode == SORT_REVERSE) {
        for (int i = 0, j = l->n - 1; i < j; i++, j--) {
            track *t = l->v[i];
            l->v[i] = l->v[j];
            l->v[j] = t;
        }
    } else if (l->n) {
        qsort(l->v, (size_t)l->n, sizeof *l->v, cmp[mode]);
    }
    l->version++;
}

static int by_path_then_index(const void *a, const void *b, void *list)
{
    const tracklist *l = list;
    int i = *(const int *)a, j = *(const int *)b;
    int c = strcmp(l->v[i]->path, l->v[j]->path);
    return c ? c : i - j;
}

int tl_remove_duplicates(tracklist *l)
{
    int *idx = xmalloc(sizeof(int) * (size_t)l->n), removed = 0;
    for (int i = 0; i < l->n; i++) idx[i] = i;
    qsort_r(idx, (size_t)l->n, sizeof *idx, by_path_then_index, l);
    tl_unmark(l);
    for (int i = 1; i < l->n; i++)
        if (!strcmp(l->v[idx[i]]->path, l->v[idx[i - 1]]->path)) l->v[idx[i]]->marked = true, removed++;
    free(idx);
    tl_remove_marked(l);
    return removed;
}

int tl_remove_missing(tracklist *l)
{
    int removed = 0;
    for (int i = 0; i < l->n; i++) {
        bool gone = !path_is_url(l->v[i]->path) && (l->v[i]->bad || access(l->v[i]->path, R_OK));
        l->v[i]->marked = gone;
        removed += gone;
    }
    tl_remove_marked(l);
    return removed;
}

/* ----------------------------------------------------------- M3U files --- */

bool playlist_is_name(const char *name)
{
    const char *e = path_ext(name);
    return !strcasecmp(e, "m3u") || !strcasecmp(e, "m3u8");
}

/* The name in "#EXTINF:-1 logo="a,b",Name", or NULL. */
static const char *entry_name(const char *line)
{
    bool quoted = false;
    for (; *line; line++) {
        if (*line == '"') quoted = !quoted;
        if (*line == ',' && !quoted) break;
    }
    if (!*line) return NULL;
    line += 1 + strspn(line + 1, " \t");
    return *line ? line : NULL;
}

bool playlist_load(tracklist *l, const char *path)
{
    size_t len;
    char *text = read_file(path, 64u << 20, &len);
    if (!text) return false;
    char *dir = path_dir(path), *p = text;
    if (!strncmp(p, "\xef\xbb\xbf", 3)) p += 3;
    float secs = 0;
    const char *name = NULL;
    char *save;
    for (char *line = strtok_r(p, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        if (!strncmp(line, "#EXTINF:", 8)) {
            secs = strtof(line + 8, NULL);
            name = entry_name(line + 8);
            continue;
        }
        if (*line == '#' || !*line) continue;
        bool net = path_is_url(line);
        if (!strncmp(line, "file://", 7)) {
            line += 7;
            percent_decode(line);
        } else if (!net && strstr(line, "://")) {
            secs = 0;
            name = NULL;
            continue; /* another kind of network stream */
        }
        char *full = net ? xstrdup(line) : path_normalize(line, dir);
        track *t = track_new(full);
        if (net && name) t->title = text_to_utf8((const uint8_t *)name, strlen(name));
        if (!net && secs > 0) t->duration = secs; /* shown until the tags are read */
        tl_append(l, t);
        track_unref(t);
        free(full);
        secs = 0;
        name = NULL;
    }
    free(dir);
    free(text);
    return true;
}

bool playlist_summary(const char *path, int *tracks, double *seconds)
{
    char *text = read_file(path, 64u << 20, NULL), *save;
    if (!text) return false;
    double secs = 0, sum = 0;
    bool all = true;
    *tracks = 0;
    for (char *line = strtok_r(text, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        if (!strncmp(line, "#EXTINF:", 8)) secs = strtod(line + 8, NULL);
        if (*line == '#' || (strstr(line, "://") && !path_is_url(line) && strncmp(line, "file://", 7))) continue;
        ++*tracks;
        all &= secs > 0;
        sum += secs;
        secs = 0;
    }
    *seconds = all ? sum : 0;
    free(text);
    return true;
}

bool playlist_save(const tracklist *l, const char *path)
{
    buf b = {0};
    buf_str(&b, "#EXTM3U\n");
    for (int i = 0; i < l->n; i++) {
        const track *t = l->v[i];
        if (strpbrk(t->path, "\r\n")) continue; /* not representable in M3U */
        char label[512] = "";
        /* A station that has not told its name yet should still get it later. */
        if (t->title || !path_is_url(t->path)) track_label(t, label, sizeof label);
        for (char *c = label; *c; c++)
            if (*c == '\n' || *c == '\r') *c = ' ';
        buf_printf(&b, "#EXTINF:%d,%s\n%s\n", t->duration > 0 ? (int)(t->duration + 0.5f) : -1, label, t->path);
    }
    bool ok = write_file(path, b.p, b.n);
    free(b.p);
    return ok;
}
