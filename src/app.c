#include "app.h"

#include <dirent.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Shuffle keys: history grows from 1, "play next" sits between, the rest is
 * random above UNPLAYED. */
#define HISTORY_END (1ull << 31)
#define UNPLAYED (1ull << 32)

app A;

static strlist list_targets; /* playlists that background walks add to */

/* ------------------------------------------------------------ messages --- */

static void show_toast(bool error, const char *fmt, va_list ap)
{
    vsnprintf(A.toast, sizeof A.toast, fmt, ap);
    A.toast_error = error;
    A.toast_until = now_ns() + (error ? 5000000000u : 2500000000u);
    A.dirty = true;
}

void toast(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    show_toast(false, fmt, ap);
    va_end(ap);
}

void toast_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    show_toast(true, fmt, ap);
    va_end(ap);
}

/* --------------------------------------------------------------- views --- */

void view_sync(view *v, int total, unsigned version, bool (*match)(int, const char *))
{
    if (v->map && !v->stale && v->version == version) return;
    int keep = view_index(v); /* stay on the same item when a filter changes */
    if (total + 1 > v->cap) {
        v->cap = total + 64;
        v->map = xrealloc(v->map, sizeof(int) * (size_t)v->cap);
    }
    bool filtered = v->filter[0] != 0;
    int n = 0, cur = -1;
    for (int i = 0; i < total; i++) {
        if (filtered && !match(i, v->filter)) continue;
        if (v->stale && i == keep) cur = n;
        v->map[n++] = i;
    }
    v->n = n;
    if (cur >= 0) v->cur = cur;
    v->cur = CLAMP(v->cur, 0, MAX(n - 1, 0));
    v->version = version;
    v->stale = false;
}

void view_scroll(view *v, int rows)
{
    int margin = MIN(2, (rows - 1) / 2);
    v->cur = CLAMP(v->cur, 0, MAX(v->n - 1, 0));
    v->top = MIN(v->top, v->cur - margin);
    v->top = MAX(v->top, v->cur - rows + 1 + margin);
    v->top = CLAMP(v->top, 0, MAX(v->n - rows, 0));
}

int view_index(const view *v)
{
    return v->map && v->cur >= 0 && v->cur < v->n ? v->map[v->cur] : -1;
}

void view_show(view *v, int index)
{
    for (int i = 0; i < v->n; i++)
        if (v->map[i] == index) {
            v->cur = i;
            return;
        }
}

static bool match_track(const track *t, const char *f)
{
    return (t->title && str_contains_fold(t->title, f)) || (t->artist && str_contains_fold(t->artist, f)) ||
           (t->album && str_contains_fold(t->album, f)) || str_contains_fold(path_base(t->path), f);
}

static bool match_file(int i, const char *f)
{
    return A.files.v[i].type == ENTRY_UP || str_contains_fold(A.files.v[i].name, f);
}
static bool match_list(int i, const char *f) { return str_contains_fold(A.lists.v[i].name, f); }
static bool match_edit(int i, const char *f) { return match_track(A.edit.v[i], f); }
static bool match_found(int i, const char *f) { return match_track(A.found.v[i], f); }
static bool match_queue(int i, const char *f) { return match_track(A.queue.v[i], f); }

void app_sync_views(void)
{
    view_sync(&A.files_view, A.files.n, A.files.version, match_file);
    view_sync(&A.lists_view, A.lists.n, A.lists.version, match_list);
    view_sync(&A.edit_view, A.edit.n, A.edit.version, match_edit);
    view_sync(&A.found_view, A.found.n, A.found.version, match_found);
    view_sync(&A.queue_view, A.queue.n, A.queue.version, match_queue);
}

view *app_view(void)
{
    if (A.focus == FOCUS_QUEUE) return &A.queue_view;
    view *const left[] = {&A.files_view, &A.lists_view, &A.edit_view, &A.found_view};
    return left[A.left];
}

tracklist *app_tracks(void)
{
    if (A.focus == FOCUS_QUEUE) return &A.queue;
    return A.left == LEFT_EDIT ? &A.edit : A.left == LEFT_SEARCH ? &A.found : NULL;
}

/* ------------------------------------------------------------ playback --- */

static void set_current(track *t)
{
    track_ref(t);
    track_unref(A.current);
    A.current = t;
}

/*
 * Shuffle keeps a key per track: played tracks have small, increasing keys and
 * unplayed ones large random keys. "Next" is the smallest key above the
 * current one, so going back and forth follows the history, and every track
 * is heard once before any repeats.
 */
static void mark_played(track *t, bool rekey)
{
    if (rekey || t->order >= HISTORY_END) t->order = ++A.play_seq;
}

static void reshuffle(void)
{
    for (int i = 0; i < A.queue.n; i++) A.queue.v[i]->order = UNPLAYED + rng_next();
    if (A.current) A.current->order = ++A.play_seq;
}

static track *next_by_order(void)
{
    uint64_t now = A.current ? A.current->order : 0;
    track *best = NULL;
    for (int i = 0; i < A.queue.n; i++) {
        track *t = A.queue.v[i];
        if (!t->bad && t != A.current && t->order > now && (!best || t->order < best->order)) best = t;
    }
    return best;
}

/* The track that follows the current one; stable until something changes. */
static track *peek_next(bool manual)
{
    if (!manual && A.repeat == REPEAT_ONE && A.current && !A.current->bad) return A.current;
    int n = A.queue.n, at = tl_index(&A.queue, A.current);
    if (A.shuffle) {
        track *t = next_by_order();
        if (t || A.repeat != REPEAT_ALL) return t;
        reshuffle();
        t = next_by_order();
        return t ? t : at >= 0 && !A.current->bad ? A.current : NULL;
    }
    if (at < 0) at = A.current ? A.gone_at - 1 : -1;
    for (int k = 1; k <= n; k++) {
        int j = at + k;
        if (j >= n && A.repeat != REPEAT_ALL) break;
        track *t = A.queue.v[j % n];
        if (!t->bad) return t;
    }
    return NULL;
}

static void sync_next(void)
{
    if (!A.current || !A.want_play) return;
    track *t = peek_next(false);
    uint32_t id = t ? t->id : 0;
    if (A.sent_valid && id == A.sent_next) return;
    A.sent_next = id;
    A.sent_valid = true;
    player_set_next(t ? t->path : NULL, id);
}

void app_play(track *t, double start, bool rekey)
{
    bool follow = view_index(&A.queue_view) == tl_index(&A.queue, A.current);
    t->bad = false;
    set_current(t);
    mark_played(t, rekey);
    A.want_play = true;
    A.resume_at = 0;
    A.sent_valid = false;
    worker_scan(t);
    player_play(t->path, t->id, start, false);
    if (start > 0) A.jumps++;
    sync_next();
    if (follow) view_show(&A.queue_view, tl_index(&A.queue, t));
    A.dirty = true;
}

void app_toggle_pause(void)
{
    if (A.st.state == PLAYER_STOPPED) {
        track *t = A.current;
        if (!t) {
            int i = view_index(&A.queue_view);
            t = i >= 0 ? A.queue.v[i] : peek_next(true);
        }
        if (t) app_play(t, t == A.current ? A.resume_at : 0, false);
        else toast("The queue is empty: select music and press Enter, or 'a' to add");
        return;
    }
    player_set_paused(A.st.state == PLAYER_PLAYING);
    player_get_status(&A.st);
    A.dirty = true;
}

void app_set_playing(bool on)
{
    if (on == (A.st.state == PLAYER_PLAYING || A.st.busy)) return;
    if (on) {
        app_toggle_pause();
        return;
    }
    player_set_paused(true);
    player_get_status(&A.st);
    A.dirty = true;
}

void app_stop(void)
{
    A.want_play = false;
    A.resume_at = 0;
    player_stop();
    A.dirty = true;
}

void app_next(void)
{
    track *t = peek_next(true);
    if (t) app_play(t, 0, false);
    else toast("End of the queue");
}

void app_prev(void)
{
    if (A.st.state != PLAYER_STOPPED && A.st.position > 3) {
        app_seek_to(0);
        return;
    }
    track *best = NULL;
    if (A.shuffle) {
        uint64_t now = A.current ? A.current->order : HISTORY_END;
        for (int i = 0; i < A.queue.n; i++) {
            track *t = A.queue.v[i];
            if (!t->bad && t->order < now && (!best || t->order > best->order)) best = t;
        }
    } else {
        int at = tl_index(&A.queue, A.current);
        if (at < 0) at = A.gone_at;
        for (int k = 1; k <= A.queue.n && !best; k++) {
            int j = at - k;
            if (j < 0 && A.repeat != REPEAT_ALL) break;
            j = (j + A.queue.n) % A.queue.n;
            if (!A.queue.v[j]->bad) best = A.queue.v[j];
        }
    }
    if (best) app_play(best, 0, false);
    else if (A.current) app_seek_to(0);
}

void app_seek_to(double s)
{
    if (A.st.state == PLAYER_STOPPED) return;
    if (A.st.duration > 0) s = MIN(s, A.st.duration - 0.2);
    player_seek(MAX(s, 0));
    A.jumps++;
    player_get_status(&A.st);
    A.dirty = true;
}

void app_seek_by(double s)
{
    if (A.st.state == PLAYER_STOPPED) return;
    if (A.st.duration > 0 && A.st.position + s >= A.st.duration) app_next();
    else app_seek_to(A.st.position + s);
}

static void apply_volume(void)
{
    /* A cubic curve makes equal steps sound about equally large. */
    float v = A.muted ? 0.0f : (float)A.volume / 100.0f;
    player_set_volume(v * v * v);
    A.dirty = true;
}

void app_set_volume(int percent)
{
    A.volume = CLAMP(percent, 0, 100);
    A.muted = false;
    apply_volume();
}

void app_toggle_mute(void)
{
    A.muted = !A.muted;
    apply_volume();
}

void app_set_shuffle(bool on)
{
    A.shuffle = on;
    if (on) reshuffle();
    sync_next();
    toast("Shuffle %s", on ? "on" : "off");
}

void app_set_gain(gain_mode mode)
{
    static const char *const names[] = {"off", "every track equally loud", "every album equally loud"};
    A.gain = mode;
    player_set_gain_mode(mode);
    toast("Volume levelling: %s", names[mode]);
}

void app_set_repeat(repeat_mode mode)
{
    static const char *const names[] = {"off", "all", "one track"};
    A.repeat = mode;
    sync_next();
    toast("Repeat: %s", names[A.repeat]);
}

/* -------------------------------------------------------- list changes --- */

void app_edit_begin(tracklist *l) { tl_checkpoint(l); }

void app_edit_end(tracklist *l)
{
    for (int i = 0; i < l->n; i++) worker_scan(l->v[i]);
    if (l == &A.queue) {
        sync_next();
    } else if (A.edit_path && !playlist_save(l, A.edit_path)) {
        toast_error("Cannot save %s", A.edit_path);
    }
    A.dirty = true;
}

void app_add_tracks(const tracklist *src, int how)
{
    if (!src->n) return;
    app_edit_begin(&A.queue);
    int at = A.queue.n;
    if (how == ADD_NEXT) {
        int cur = tl_index(&A.queue, A.current);
        at = cur >= 0 ? cur + 1 : A.current ? MIN(A.gone_at, A.queue.n) : 0;
    }
    int first = at;
    for (int i = 0; i < src->n; i++) {
        track *t = src->v[i];
        /* An object carries its mark and shuffle key, so one that is also in
         * another list, or in the queue already, must be copied. */
        track *add = atomic_load(&t->refs) > 1 ? track_clone(t) : track_ref(t);
        tl_insert(&A.queue, at++, add);
        track_unref(add);
    }
    if (how == ADD_NEXT && A.shuffle)
        for (int i = first; i < at; i++) A.queue.v[i]->order = UNPLAYED - (uint64_t)(at - i);
    app_edit_end(&A.queue);
    app_sync_views();
    if (how == ADD_PLAY) {
        app_play(A.queue.v[first], 0, true);
        view_show(&A.queue_view, first);
        return;
    }
    char label[200];
    track_label(src->v[0], label, sizeof label);
    const char *verb = how == ADD_NEXT ? "Playing next" : "Added";
    if (src->n == 1) toast("%s: %s", verb, label);
    else toast("%s: %d tracks", verb, src->n);
}

static void add_files(strlist *files, int how)
{
    tracklist t = {0};
    for (size_t i = 0; i < files->n; i++) {
        if (playlist_is_name(files->v[i])) {
            playlist_load(&t, files->v[i]);
            continue;
        }
        track *n = track_new(files->v[i]);
        tl_append(&t, n);
        track_unref(n);
    }
    if (!t.n) toast("No supported audio files found");
    else if (how < ADD_TO_LIST) app_add_tracks(&t, how);
    else app_append_to_playlist(list_targets.v[how - ADD_TO_LIST], &t);
    tl_free(&t);
}

void app_add_paths(strlist paths, int how)
{
    bool slow = false;
    for (size_t i = 0; i < paths.n; i++) slow |= path_is_dir(paths.v[i]);
    if (slow) {
        toast("Scanning folders...");
        worker_walk(paths, how);
        return;
    }
    add_files(&paths, how);
    strlist_free(&paths);
}

static int count_kept_before(const tracklist *l, int at)
{
    int n = 0;
    for (int i = 0; i < at; i++) n += !l->v[i]->marked;
    return n;
}

void app_remove_selected(void)
{
    tracklist *l = app_tracks();
    int i = view_index(app_view());
    if (!l || i < 0) return;
    app_edit_begin(l);
    if (!tl_marked(l)) l->v[i]->marked = true;
    int removed = tl_marked(l);
    if (l == &A.queue) {
        int at = tl_index(l, A.current);
        if (at >= 0 && A.current->marked) A.gone_at = count_kept_before(l, at);
        else if (at < 0) A.gone_at = count_kept_before(l, MIN(A.gone_at, l->n));
    }
    tl_remove_marked(l);
    app_edit_end(l);
    if (removed > 1) toast("Removed %d tracks, press u to undo", removed);
}

/* --------------------------------------------------------------- files --- */

static void entries_clear(entries *e)
{
    for (int i = 0; i < e->n; i++) free(e->v[i].name);
    e->n = 0;
    e->version++;
}

static void entries_push(entries *e, const char *name, entry_type type)
{
    if (e->n == e->cap) {
        e->cap = e->cap ? e->cap * 2 : 64;
        e->v = xrealloc(e->v, sizeof *e->v * (size_t)e->cap);
    }
    e->v[e->n++] = (entry){xstrdup(name), type, false};
}

static int by_type_and_name(const void *pa, const void *pb)
{
    const entry *a = pa, *b = pb;
    if (a->type != b->type) return (int)a->type - (int)b->type;
    return natural_cmp(a->name, b->name);
}

static void entries_select(const entries *e, view *v, const char *name)
{
    for (int i = 0; name && i < e->n; i++)
        if (!strcmp(e->v[i].name, name)) view_show(v, i);
}

void app_open_dir(const char *path, const char *select)
{
    char *full = path_normalize(path, A.dir);
    DIR *d = opendir(full);
    if (!d) {
        toast_error("Cannot open %s", full);
        free(full);
        return;
    }
    char *was = select ? xstrdup(select) : NULL;
    free(A.dir);
    A.dir = full;
    entries_clear(&A.files);
    A.files_view.filter[0] = 0;
    A.files_view.cur = A.files_view.top = 0;
    if (strcmp(full, "/")) entries_push(&A.files, "..", ENTRY_UP);
    for (struct dirent *e; (e = readdir(d));) {
        const char *n = e->d_name;
        if (!strcmp(n, ".") || !strcmp(n, "..") || (n[0] == '.' && !A.show_hidden)) continue;
        bool dir = e->d_type == DT_DIR;
        if (e->d_type == DT_LNK || e->d_type == DT_UNKNOWN) {
            char *p = path_join(full, n);
            dir = path_is_dir(p);
            free(p);
        }
        if (dir) entries_push(&A.files, n, ENTRY_DIR);
        else if (format_is_audio_name(n)) entries_push(&A.files, n, ENTRY_AUDIO);
        else if (playlist_is_name(n)) entries_push(&A.files, n, ENTRY_LIST);
    }
    closedir(d);
    if (A.files.n) qsort(A.files.v, (size_t)A.files.n, sizeof(entry), by_type_and_name);
    app_sync_views();
    entries_select(&A.files, &A.files_view, was);
    free(was);
    A.dirty = true;
}

void app_open_path(const char *path)
{
    char *full = path_normalize(path, A.dir);
    if (path_is_dir(full)) {
        app_open_dir(full, NULL);
        A.left = LEFT_FILES;
        A.focus = FOCUS_LEFT;
    } else if (path_is_file(full)) {
        strlist l = {0};
        strlist_push(&l, xstrdup(full));
        app_add_paths(l, ADD_PLAY);
    } else {
        toast_error("Not found: %s", full);
    }
    free(full);
}

static void replace_queue(const tracklist *src, int from)
{
    app_edit_begin(&A.queue);
    tl_copy(&A.queue, src);
    app_edit_end(&A.queue);
    A.queue_view.filter[0] = 0;
    A.queue_view.stale = true;
    app_sync_views();
    if (A.shuffle) reshuffle();
    from = CLAMP(from, 0, A.queue.n - 1);
    app_play(A.queue.v[from], 0, true);
    view_show(&A.queue_view, from);
}

void app_play_folder(int from)
{
    tracklist t = {0};
    int start = 0;
    for (int i = 0; i < A.files.n; i++) {
        if (A.files.v[i].type != ENTRY_AUDIO) continue;
        if (i == from) start = t.n;
        char *p = path_join(A.dir, A.files.v[i].name);
        track *n = track_new(p);
        tl_append(&t, n);
        track_unref(n);
        free(p);
    }
    if (t.n) replace_queue(&t, start);
    else toast("No audio files in this folder");
    tl_free(&t);
}

/* ----------------------------------------------------------- playlists --- */

char *app_list_path(const char *name)
{
    char *file = xasprintf("%s%s", name, playlist_is_name(name) ? "" : ".m3u8");
    char *p = path_join(A.list_dir, file);
    free(file);
    return p;
}

void app_reload_lists(const char *select)
{
    char *was = select ? xstrdup(select) : NULL;
    entries_clear(&A.lists);
    DIR *d = opendir(A.list_dir);
    for (struct dirent *e; d && (e = readdir(d));)
        if (e->d_name[0] != '.' && playlist_is_name(e->d_name)) entries_push(&A.lists, e->d_name, ENTRY_LIST);
    if (d) closedir(d);
    if (A.lists.n) qsort(A.lists.v, (size_t)A.lists.n, sizeof(entry), by_type_and_name);
    app_sync_views();
    entries_select(&A.lists, &A.lists_view, was);
    free(was);
    A.dirty = true;
}

void app_load_playlist(const char *path, int from)
{
    tracklist t = {0};
    if (!playlist_load(&t, path)) toast_error("Cannot read %s", path);
    else if (!t.n) toast("The playlist is empty");
    else replace_queue(&t, from);
    tl_free(&t);
}

void app_edit_playlist(const char *path)
{
    tracklist t = {0};
    char *own = xstrdup(path);
    if (!playlist_load(&t, own)) {
        toast_error("Cannot read %s", own);
        free(own);
        return;
    }
    app_close_edit();
    t.version = A.edit.version + 1;
    A.edit = t;
    A.edit_path = own;
    A.edit_view.cur = A.edit_view.top = 0;
    A.edit_view.filter[0] = 0;
    for (int i = 0; i < A.edit.n; i++) worker_scan(A.edit.v[i]);
    A.left = LEFT_EDIT;
    A.focus = FOCUS_LEFT;
    A.dirty = true;
}

void app_close_edit(void)
{
    tl_free(&A.edit);
    free(A.edit_path);
    A.edit_path = NULL;
    if (A.left == LEFT_EDIT) A.left = LEFT_PLAYLISTS;
    A.dirty = true;
}

void app_append_to_playlist(const char *path, const tracklist *src)
{
    bool ok = true;
    if (A.edit_path && !strcmp(A.edit_path, path)) {
        app_edit_begin(&A.edit);
        for (int i = 0, n = src->n; i < n; i++) { /* src may be the open list */
            track *t = track_new(src->v[i]->path);
            t->duration = src->v[i]->duration;
            tl_append(&A.edit, t);
            track_unref(t);
        }
        app_edit_end(&A.edit);
    } else {
        tracklist t = {0};
        if (access(path, F_OK) == 0 && !playlist_load(&t, path)) {
            /* Never overwrite a list that could not be read. */
            toast_error("Cannot read %s", path);
            return;
        }
        for (int i = 0; i < src->n; i++) tl_append(&t, src->v[i]);
        mkdir_p(A.list_dir);
        ok = playlist_save(&t, path);
        tl_free(&t);
        app_reload_lists(path_base(path));
    }
    if (ok) toast("Added %d track%s to %s", src->n, src->n == 1 ? "" : "s", path_base(path));
    else toast_error("Cannot save %s", path);
}

void app_dirs_to_playlist(const char *path, strlist dirs)
{
    strlist_push(&list_targets, xstrdup(path));
    toast("Scanning folders...");
    worker_walk(dirs, ADD_TO_LIST + (int)list_targets.n - 1);
}

/* -------------------------------------------------------------- search --- */

#define SEARCH_MAX 5000              /* tracks shown */
#define RESCAN_NS 60000000000u       /* reuse an index that is younger */

static void refresh_found(bool keep_cursor)
{
    int i = view_index(&A.found_view);
    char *at = keep_cursor && i >= 0 && i < A.found.n ? xstrdup(A.found.v[i]->path) : NULL;
    unsigned version = A.found.version;
    tl_free(&A.found);
    A.found_total = library_search(A.query, &A.found, SEARCH_MAX);
    A.found.version = version + 1;
    A.found_stale = false;
    if (!keep_cursor) A.found_view.cur = A.found_view.top = 0;
    app_sync_views();
    for (i = 0; at && i < A.found.n; i++)
        if (!strcmp(A.found.v[i]->path, at)) view_show(&A.found_view, i);
    free(at);
    A.dirty = true;
}

void app_search(const char *query)
{
    snprintf(A.query, sizeof A.query, "%s", query);
    refresh_found(false);
}

void app_open_search(void)
{
    A.vis_full = false;
    A.left = LEFT_SEARCH;
    A.focus = FOCUS_LEFT;
    A.dirty = true;
    size_t done, total;
    uint64_t now = now_ns();
    if (!A.library) return;
    if (A.scan_time && (now - A.scan_time < RESCAN_NS || library_progress(&done, &total))) return;
    A.scan_time = now;
    library_scan(A.library);
}

void app_set_library(const char *path)
{
    char *full = path_normalize(path, A.dir);
    if (!path_is_dir(full)) {
        toast_error("Not a folder: %s", full);
        free(full);
        return;
    }
    free(A.library);
    A.library = full;
    A.scan_time = now_ns();
    library_scan(full);
    toast("Press 5 to search everything below %s", full);
}

static void poll_library(void)
{
    if (library_poll()) A.found_stale = true;
    /* Marks would be lost, so a new index waits until they are gone. */
    if (A.found_stale && A.left == LEFT_SEARCH && !tl_marked(&A.found)) refresh_found(true);
}

/* -------------------------------------------------------------- events --- */

static track *find_track(uint32_t id)
{
    if (A.current && A.current->id == id) return A.current;
    for (int i = 0; i < A.queue.n; i++)
        if (A.queue.v[i]->id == id) return A.queue.v[i];
    return NULL;
}

static void take_text(char **dst, char **src)
{
    free(*dst);
    *dst = *src;
    *src = NULL;
}

static void poll_worker(void)
{
    bool tags_changed = false;
    for (result *r; (r = worker_take()); result_free(r)) {
        if (r->type == RESULT_FILES) {
            add_files(&r->files, r->tag);
            continue;
        }
        track *t = r->t;
        take_text(&t->title, &r->tags.title);
        take_text(&t->artist, &r->tags.artist);
        take_text(&t->album, &r->tags.album);
        t->number = r->tags.track;
        if (r->tags.duration > 0) t->duration = r->tags.duration;
        if (!r->tags.playable) t->bad = true;
        tags_changed = true;
    }
    if (!tags_changed) return;
    A.tags_version++;
    if (A.queue_view.filter[0]) A.queue_view.stale = true;
    if (A.edit_view.filter[0]) A.edit_view.stale = true;
    sync_next(); /* the next track may have turned out to be unplayable */
    A.dirty = true;
}

static void poll_player(void)
{
    uint32_t id;
    char msg[200];
    bool device_error = false;
    while (player_take_error(&id, msg, sizeof msg)) {
        track *t = id ? find_track(id) : NULL;
        if (t) {
            t->bad = true;
            toast_error("Cannot play %s: %s", path_base(t->path), msg);
            sync_next();
        } else if (!id) {
            device_error = true;
            toast_error("Audio: %s", msg);
        }
    }
    player_state before = A.st.state;
    player_get_status(&A.st);
    if (A.st.state != before) A.dirty = true;

    if (A.st.id && !A.st.busy && A.st.serial != A.serial) {
        /* The audible track changed. */
        A.serial = A.st.serial;
        track *t = find_track(A.st.id);
        if (t) {
            bool follow = view_index(&A.queue_view) == tl_index(&A.queue, A.current);
            mark_played(t, false);
            set_current(t);
            if (A.st.duration > 0) t->duration = (float)A.st.duration;
            if (follow) view_show(&A.queue_view, tl_index(&A.queue, t));
        }
        A.sent_valid = false;
        sync_next();
        A.dirty = true;
    }
    if (A.st.state == PLAYER_STOPPED && !A.st.busy && A.want_play) {
        track *t = device_error ? NULL : peek_next(false);
        if (t) {
            app_play(t, 0, false);
        } else {
            A.want_play = false;
            A.resume_at = 0;
            A.dirty = true;
        }
    }
}

void app_poll(void)
{
    poll_worker();
    poll_library();
    poll_player();
    if (A.toast_until && now_ns() > A.toast_until) {
        A.toast_until = 0;
        A.dirty = true;
    }
}

/* --------------------------------------------------------- persistence --- */

static char *state_path(const char *name)
{
    char *dir = dir_state(), *p = path_join(dir, name);
    free(dir);
    return p;
}

void app_init(void)
{
    char *data = dir_data();
    A.list_dir = path_join(data, "playlists");
    free(data);
    A.vis_strip = true;
    A.volume = 70;
    A.fps = 30;
    A.gain = GAIN_ALBUM;
    A.dirty = true;
}

static int clamp_int(const char *s, int lo, int hi)
{
    long v = strtol(s, NULL, 10);
    return (int)CLAMP(v, (long)lo, (long)hi);
}

void app_load_state(void)
{
    char *path = state_path("state"), *text = read_file(path, 1 << 20, NULL), *save;
    char *dir = NULL, *library = NULL;
    int index = -1;
    double pos = 0;
    free(path);
    for (char *l = text ? strtok_r(text, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
        char *v = strchr(l, '=');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(l, "theme")) {
            int i = theme_find(v);
            if (i >= 0) theme_select(i);
        } else if (!strcmp(l, "visualizer")) {
            A.vis = (vis_mode)MAX(vis_find(v), 0);
        } else if (!strcmp(l, "visualizer_panel")) {
            A.vis_strip = clamp_int(v, 0, 1);
        } else if (!strcmp(l, "volume")) {
            A.volume = clamp_int(v, 0, 100);
        } else if (!strcmp(l, "repeat")) {
            A.repeat = (repeat_mode)clamp_int(v, 0, 2);
        } else if (!strcmp(l, "shuffle")) {
            A.shuffle = clamp_int(v, 0, 1);
        } else if (!strcmp(l, "hidden_files")) {
            A.show_hidden = clamp_int(v, 0, 1);
        } else if (!strcmp(l, "fps")) {
            A.fps = clamp_int(v, 5, 60);
        } else if (!strcmp(l, "replaygain")) {
            A.gain = (gain_mode)clamp_int(v, 0, 2);
        } else if (!strcmp(l, "library")) {
            library = v;
        } else if (!strcmp(l, "directory")) {
            dir = v;
        } else if (!strcmp(l, "track")) {
            index = clamp_int(v, 0, 1 << 30);
        } else if (!strcmp(l, "position")) {
            pos = strtod(v, NULL);
        }
    }
    apply_volume();
    player_set_gain_mode(A.gain);

    path = state_path("queue.m3u8");
    playlist_load(&A.queue, path);
    free(path);
    for (int i = 0; i < A.queue.n; i++) worker_scan(A.queue.v[i]);
    if (index >= 0 && index < A.queue.n) {
        set_current(A.queue.v[index]);
        mark_played(A.current, true);
        A.resume_at = pos > 0 && isfinite(pos) ? pos : 0;
        A.queue_view.cur = index;
    }

    const char *home = getenv("HOME");
    char *music = dir_music();
    if (dir && path_is_dir(dir)) app_open_dir(dir, NULL);
    if (!A.dir) app_open_dir(music ? music : home && path_is_dir(home) ? home : "/", NULL);
    A.library = library && *library == '/' ? xstrdup(library) : music ? xstrdup(music) : NULL;
    free(music);
    free(text);
    app_reload_lists(NULL);
}

void app_save_state(void)
{
    char *dir = dir_state();
    mkdir_p(dir);
    free(dir);
    buf b = {0};
    buf_printf(&b, "theme=%s\nvisualizer=%s\nvisualizer_panel=%d\nvolume=%d\nrepeat=%d\nshuffle=%d\n", TH.name,
               vis_name(A.vis), A.vis_strip, A.volume, (int)A.repeat, A.shuffle);
    buf_printf(&b, "hidden_files=%d\nfps=%d\nreplaygain=%d\n", A.show_hidden, A.fps, (int)A.gain);
    if (A.library && !strchr(A.library, '\n')) buf_printf(&b, "library=%s\n", A.library);
    if (A.dir && !strchr(A.dir, '\n')) buf_printf(&b, "directory=%s\n", A.dir);
    int at = tl_index(&A.queue, A.current);
    if (at >= 0)
        buf_printf(&b, "track=%d\nposition=%d\n", at,
                   (int)(A.st.state == PLAYER_STOPPED ? A.resume_at : A.st.position));
    char *path = state_path("state");
    write_file(path, b.p, b.n);
    free(path);
    free(b.p);
    path = state_path("queue.m3u8");
    playlist_save(&A.queue, path);
    free(path);
}

void app_free(void)
{
    track_unref(A.current);
    tl_free(&A.queue);
    tl_free(&A.edit);
    tl_free(&A.found);
    tl_free(&A.pending);
    strlist_free(&A.pending_dirs);
    strlist_free(&A.menu.items);
    strlist_free(&list_targets);
    entries_clear(&A.files);
    entries_clear(&A.lists);
    free(A.files.v);
    free(A.lists.v);
    free(A.files_view.map);
    free(A.lists_view.map);
    free(A.edit_view.map);
    free(A.queue_view.map);
    free(A.found_view.map);
    free(A.library);
    free(A.dir);
    free(A.list_dir);
    free(A.edit_path);
}
