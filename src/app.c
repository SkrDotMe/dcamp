#include "app.h"

#include <dirent.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "sound.h"
#include "stats.h"

/* Shuffle keys: history grows from 1, "play next" sits between, the rest is
 * random above UNPLAYED. */
#define HISTORY_END (1ull << 31)
#define UNPLAYED (1ull << 32)

#define SLEEP_FADE_NS 30000000000u
#define FOLLOW_NS 6000000000u /* lyrics follow the music again after scrolling */
#define THEME_NS 500000000u /* how often a new shared theme is looked for */
#define VIS_SAVE_NS 1000000000u /* from a change of the visualizer to saving it */
#define AUTO_LENGTH 200       /* tracks in a generated list */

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
           (t->album && str_contains_fold(t->album, f)) ||
           str_contains_fold(path_is_url(t->path) ? t->path : path_base(t->path), f);
}

static bool match_file(int i, const char *f)
{
    const entry *e = &A.files.v[i];
    return e->type == ENTRY_UP || str_contains_fold(e->name, f) || (e->t && match_track(e->t, f));
}
static bool match_group(int i, const char *f)
{
    const entry *e = &A.groups.v[i];
    return e->type == ENTRY_UP || str_contains_fold(e->name, f) || (e->artist && str_contains_fold(e->artist, f));
}
static bool match_song(int i, const char *f) { return match_track(A.songs.v[i], f); }
static bool match_list(int i, const char *f) { return str_contains_fold(A.lists.v[i].name, f); }
static bool match_edit(int i, const char *f) { return match_track(A.edit.v[i], f); }
static bool match_found(int i, const char *f) { return match_track(A.found.v[i], f); }
static bool match_radio(int i, const char *f) { return match_track(A.radio.v[i], f); }
static bool match_queue(int i, const char *f) { return match_track(A.queue.v[i], f); }
static bool match_lyrics(int i, const char *f) { return str_contains_fold(A.lyrics.v[i].text, f); }

void app_sync_views(void)
{
    view_sync(&A.files_view, A.files.n, A.files.version, match_file);
    view_sync(&A.lists_view, A.lists.n, A.lists.version, match_list);
    view_sync(&A.edit_view, A.edit.n, A.edit.version, match_edit);
    view_sync(&A.found_view, A.found.n, A.found.version, match_found);
    view_sync(&A.queue_view, A.queue.n, A.queue.version, match_queue);
    view_sync(&A.lyrics_view, A.lyrics.n, A.lyrics_version, match_lyrics);
    view_sync(&A.radio_view, A.radio.n, A.radio.version, match_radio);
    view_sync(&A.groups_view, A.groups.n, A.groups.version, match_group);
    view_sync(&A.songs_view, A.songs.n, A.songs.version, match_song);
}

view *app_view(void)
{
    if (A.focus == FOCUS_RIGHT) return A.list_shown ? &A.edit_view : &A.queue_view;
    view *const left[] = {
        [LEFT_FILES] = &A.files_view,   [LEFT_PLAYLISTS] = &A.lists_view, [LEFT_SEARCH] = &A.found_view,
        [LEFT_LYRICS] = &A.lyrics_view, [LEFT_RADIO] = &A.radio_view,
        [LEFT_LIBRARY] = A.lib_level == LIB_TRACKS ? &A.songs_view : &A.groups_view,
    };
    return left[A.left];
}

tracklist *app_right(void) { return A.list_shown ? &A.edit : &A.queue; }

tracklist *app_tracks(void)
{
    if (A.focus == FOCUS_RIGHT) return app_right();
    if (A.left == LEFT_LIBRARY) return A.lib_level == LIB_TRACKS ? &A.songs : NULL;
    return A.left == LEFT_SEARCH ? &A.found : A.left == LEFT_RADIO ? &A.radio : NULL;
}

bool app_list_open(void) { return A.edit_path || A.edit_auto; }
const char *app_target(void) { return A.list_shown ? A.edit_path : NULL; }

/* Asked for every visible row of every frame, so the paths are kept in a hash
 * table: indexes + 1, 0 if free. */
static struct {
    uint32_t *slot;
    size_t mask;
    unsigned version; /* of A.edit */
} target_paths;

bool app_in_target(const char *path)
{
    const tracklist *l = &A.edit;
    if (!app_target() || !l->n) return false;
    if (!target_paths.slot || target_paths.version != l->version) {
        size_t size = 16;
        while (size < (size_t)l->n * 2) size *= 2;
        free(target_paths.slot);
        target_paths.slot = xcalloc(size, sizeof *target_paths.slot);
        target_paths.mask = size - 1;
        target_paths.version = l->version;
        for (int i = 0; i < l->n; i++) {
            size_t h = str_hash(l->v[i]->path) & target_paths.mask;
            while (target_paths.slot[h]) h = (h + 1) & target_paths.mask;
            target_paths.slot[h] = (uint32_t)i + 1;
        }
    }
    for (size_t h = str_hash(path) & target_paths.mask; target_paths.slot[h]; h = (h + 1) & target_paths.mask)
        if (!strcmp(l->v[target_paths.slot[h] - 1]->path, path)) return true;
    return false;
}

/* ------------------------------------------------------------ playback --- */

bool app_on_air(void) { return A.current && path_is_url(A.current->path); }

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
    track *t = A.sleep_track ? NULL : peek_next(false);
    uint32_t id = t ? t->id : 0;
    if (A.sent_valid && id == A.sent_next) return;
    A.sent_next = id;
    A.sent_valid = true;
    player_set_next(t ? t->path : NULL, id);
}

void app_play(track *t, double start, bool rekey)
{
    bool follow = view_index(&A.queue_view) == tl_index(&A.queue, A.current);
    if (path_is_url(t->path)) start = 0;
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
    if (A.st.absent) { /* it would go on by itself otherwise */
        app_set_playing(false);
        return;
    }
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
    if (on == (A.st.state == PLAYER_PLAYING || A.st.busy || A.st.absent)) return;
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
    if (A.st.state != PLAYER_STOPPED && A.st.position > 3 && !app_on_air()) {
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
    if (app_on_air()) {
        toast("There is nothing to skip on the radio");
        return;
    }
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
    float v = (A.system_volume ? 1.0f : A.muted ? 0.0f : (float)A.volume / 100.0f) * A.sleep_gain;
    player_set_volume(v * v * v);
    A.dirty = true;
}

void app_set_volume(int percent)
{
    if (A.system_volume) {
        /* It can be over 100 already: then it can come down, but not go up. */
        int most = MAX(MIN(A.volume, percent), 100);
        A.volume = CLAMP(percent, 0, most);
        A.muted = false;
        sound_set(A.volume, A.muted);
        A.dirty = true;
        return;
    }
    A.volume = A.own_volume = CLAMP(percent, 0, 100);
    A.muted = false;
    apply_volume();
}

void app_toggle_mute(void)
{
    A.muted = !A.muted;
    if (A.system_volume) sound_set(A.volume, A.muted);
    apply_volume();
}

static void set_text(char **dst, const char *src)
{
    char *copy = src ? xstrdup(src) : NULL;
    free(*dst);
    *dst = copy;
}

void app_set_output(const char *name, const char *id, bool keep)
{
    set_text(&A.output, name);
    set_text(&A.output_id, name ? id : NULL);
    if (keep) {
        set_text(&A.kept_output, A.output);
        set_text(&A.kept_output_id, A.output_id);
    }
    player_set_output(A.output, A.output_id);
    sound_target(A.output_id);
    A.dirty = true;
}

/* The chosen output has come back under another id. */
static void follow_output(void)
{
    char id[256];
    A.outputs_seen = A.st.outputs;
    player_get_output(id, sizeof id);
    if (!A.output || !*id || (A.output_id && !strcmp(A.output_id, id))) return;
    bool kept = A.kept_output && !strcmp(A.kept_output, A.output);
    set_text(&A.output_id, id);
    if (kept) set_text(&A.kept_output_id, id);
    sound_target(id);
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

void app_apply_eq(void)
{
    player_set_eq(&A.eq);
    A.dirty = true;
}

void app_set_crossfade(int seconds)
{
    A.crossfade = CLAMP(seconds, 0, MAX_CROSSFADE);
    player_set_crossfade(A.crossfade);
    if (A.crossfade) toast("Crossfade: %d seconds, albums stay gapless", A.crossfade);
    else toast("Crossfade: off");
}

void app_set_repeat(repeat_mode mode)
{
    static const char *const names[] = {"off", "all", "one track"};
    A.repeat = mode;
    sync_next();
    toast("Repeat: %s", names[A.repeat]);
}

/* --------------------------------------------------------- sleep timer --- */

static void set_sleep_gain(float g)
{
    if (g == A.sleep_gain) return;
    A.sleep_gain = g;
    apply_volume();
}

void app_set_sleep(int minutes)
{
    if (minutes == SLEEP_AFTER_TRACK && app_on_air()) {
        toast("A radio station never ends, choose a time instead");
        return;
    }
    A.sleep_track = minutes == SLEEP_AFTER_TRACK;
    A.sleep_at = minutes > 0 ? now_ns() + (uint64_t)minutes * 60000000000u : 0;
    set_sleep_gain(1);
    sync_next();
    if (A.sleep_track) toast("Sleep timer: stops after this track");
    else if (minutes > 0) toast("Sleep timer: %d minute%s", minutes, minutes == 1 ? "" : "s");
    else toast("Sleep timer: off");
}

int app_sleep_minutes(void)
{
    uint64_t now = now_ns();
    return A.sleep_at > now ? (int)((A.sleep_at - now + 59999999999u) / 60000000000u) : 0;
}

static void poll_sleep(void)
{
    if (!A.sleep_at) return;
    uint64_t now = now_ns();
    int minutes = app_sleep_minutes();
    if (minutes != A.sleep_shown) A.dirty = true;
    A.sleep_shown = minutes;
    if (now < A.sleep_at) {
        uint64_t left = A.sleep_at - now;
        set_sleep_gain(left < SLEEP_FADE_NS ? (float)((double)left / SLEEP_FADE_NS) : 1);
        return;
    }
    A.sleep_at = 0;
    /* Pausing keeps the position. The volume only returns once the engine
     * knows about the pause, so nothing is heard of it. */
    player_set_paused(true);
    player_get_status(&A.st);
    set_sleep_gain(1);
    toast("The sleep timer has paused the music, Space continues");
}

/* The track has ended and the timer waited for it. */
static bool sleep_after_track(void)
{
    if (!A.sleep_track || (A.current && A.current->bad)) return false;
    A.sleep_track = false;
    track *t = peek_next(false);
    if (t && A.current) set_current(t); /* Space continues there */
    toast("The sleep timer has stopped the music");
    return true;
}

/* -------------------------------------------------------- list changes --- */

/* Shows the length of the open playlist in the list of playlists. */
static void count_open_list(void)
{
    if (!A.edit_path) return;
    for (int i = 0; i < A.lists.n; i++) {
        entry *e = &A.lists.v[i];
        if (e->type != ENTRY_LIST || strcmp(e->name, path_base(A.edit_path))) continue;
        e->count = A.edit.n;
        e->duration = 0;
        for (int k = 0; k < A.edit.n; k++) {
            if (!(A.edit.v[k]->duration > 0)) {
                e->duration = 0;
                break;
            }
            e->duration += (double)A.edit.v[k]->duration;
        }
    }
}

static void save_open_list(void)
{
    A.edit_unsaved = false;
    if (!A.edit_path) return;
    if (!playlist_save(&A.edit, A.edit_path)) toast_error("Cannot save %s", A.edit_path);
    for (int i = 0; i < A.edit.n; i++) A.edit_unsaved |= !(A.edit.v[i]->duration > 0) && !path_is_url(A.edit.v[i]->path);
    count_open_list();
}

void app_edit_begin(tracklist *l) { tl_checkpoint(l); }

void app_edit_end(tracklist *l)
{
    for (int i = 0; i < l->n; i++) worker_scan(l->v[i]);
    if (l == &A.queue) sync_next();
    else save_open_list();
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
    const char *verb = how == ADD_NEXT ? "Playing next" : "Added to the queue";
    if (src->n == 1) toast("%s: %s", verb, label);
    else toast("%s: %d tracks", verb, src->n);
}

static void add_files(strlist *files, int how)
{
    tracklist t = {0};
    for (size_t i = 0; i < files->n; i++) {
        if (playlist_is_name(files->v[i]) && !path_is_url(files->v[i])) {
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
    for (int i = 0; i < e->n; i++) {
        free(e->v[i].name);
        free(e->v[i].artist);
        track_unref(e->v[i].t);
    }
    e->n = 0;
    e->version++;
}

static entry *entries_push(entries *e, const char *name, entry_type type)
{
    if (e->n == e->cap) {
        e->cap = e->cap ? e->cap * 2 : 64;
        e->v = xrealloc(e->v, sizeof *e->v * (size_t)e->cap);
    }
    e->v[e->n] = (entry){.name = xstrdup(name), .type = type, .count = -1};
    return &e->v[e->n++];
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
    worker_forget_counts();
    A.files_mixed = false;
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
        else if (format_is_audio_name(n)) {
            char *p = path_join(full, n);
            entries_push(&A.files, n, ENTRY_AUDIO)->t = track_new(p);
            free(p);
        }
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
    path += strspn(path, " ");
    if (strstr(path, "://")) {
        char *url = xstrndup(path, strcspn(path, " "));
        int i = 0;
        while (i < A.queue.n && strcmp(A.queue.v[i]->path, url)) i++;
        if (!path_is_url(url)) {
            toast_error("Only http and https addresses are supported");
        } else if (i < A.queue.n) {
            app_play(A.queue.v[i], 0, true);
            view_show(&A.queue_view, i);
        } else {
            strlist l = {0};
            strlist_push(&l, xstrdup(url));
            app_add_paths(l, ADD_PLAY);
        }
        free(url);
        return;
    }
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

void app_play_tracks(const tracklist *src, int from)
{
    tracklist t = {0};
    for (int i = 0; i < src->n; i++) {
        track *c = track_clone(src->v[i]);
        tl_append(&t, c);
        track_unref(c);
    }
    if (t.n) replace_queue(&t, from);
    tl_free(&t);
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

static char *lists_dir(void)
{
    char *data = dir_data(), *p = path_join(data, "playlists");
    free(data);
    return p;
}

void app_list_name(const char *path, char *out, size_t n)
{
    const char *b = path_base(path), *e = path_ext(b);
    snprintf(out, n, "%.*s", (int)(strcmp(e, "m3u8") ? strlen(b) : (size_t)(e - b - 1)), b);
}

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
    for (auto_list a = AUTO_NONE + 1; a < AUTO_COUNT; a++) entries_push(&A.lists, app_auto_name(a), ENTRY_AUTO);
    DIR *d = opendir(A.list_dir);
    for (struct dirent *e; d && (e = readdir(d));) {
        if (e->d_name[0] == '.' || !playlist_is_name(e->d_name)) continue;
        entry *n = entries_push(&A.lists, e->d_name, ENTRY_LIST);
        char *p = path_join(A.list_dir, e->d_name);
        if (!playlist_summary(p, &n->count, &n->duration)) n->count = -1;
        free(p);
    }
    if (d) closedir(d);
    count_open_list();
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
    A.list_shown = true;
    A.dirty = true;
}

void app_list_renamed(const char *from, const char *to)
{
    if (!A.edit_path || strcmp(A.edit_path, from)) return;
    free(A.edit_path);
    A.edit_path = to ? xstrdup(to) : NULL;
    if (!to) app_close_edit();
}

void app_close_edit(void)
{
    A.auto_play = false;
    if (A.edit_unsaved) save_open_list();
    A.edit_unsaved = false;
    unsigned version = A.edit.version;
    tl_free(&A.edit);
    A.edit.version = version + 1;
    free(A.edit_path);
    A.edit_path = NULL;
    A.edit_auto = AUTO_NONE;
    if (A.list_shown && A.focus == FOCUS_RIGHT) A.focus = FOCUS_LEFT;
    A.list_shown = false;
    A.dirty = true;
}

void app_append_to_playlist(const char *path, const tracklist *src)
{
    bool ok = true;
    if (A.edit_path && !strcmp(A.edit_path, path)) {
        app_edit_begin(&A.edit);
        for (int i = 0, n = src->n; i < n; i++) { /* src may be the open list */
            track *t = track_clone(src->v[i]);
            tl_append(&A.edit, t);
            track_unref(t);
        }
        app_edit_end(&A.edit);
        app_sync_views();
        if (A.focus == FOCUS_LEFT) view_show(&A.edit_view, A.edit.n - 1);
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
    char name[256], label[200];
    app_list_name(path, name, sizeof name);
    if (src->n == 1) track_label(src->v[0], label, sizeof label);
    else snprintf(label, sizeof label, "%d tracks", src->n);
    if (ok) toast("Added to %s: %s", name, label);
    else toast_error("Cannot save %s", path);
}

void app_paths_to_playlist(const char *path, strlist paths)
{
    size_t i = 0;
    while (i < list_targets.n && strcmp(list_targets.v[i], path)) i++;
    if (i == list_targets.n) strlist_push(&list_targets, xstrdup(path));
    app_add_paths(paths, ADD_TO_LIST + (int)i);
}

/* -------------------------------------------------------------- search --- */

#define SEARCH_MAX 5000              /* tracks shown */
#define RESCAN_NS 60000000000u       /* reuse an index that is younger */

/* Exchanges the content of a generated list, optionally staying on the same
 * track. Takes over `now`. */
static void regenerate(tracklist *l, view *v, tracklist now, bool keep_cursor)
{
    int i = view_index(v);
    char *at = keep_cursor && i >= 0 && i < l->n ? xstrdup(l->v[i]->path) : NULL;
    now.version = l->version + 1;
    tl_free(l);
    *l = now;
    if (!keep_cursor) v->cur = v->top = 0;
    app_sync_views();
    for (i = 0; at && i < l->n; i++)
        if (!strcmp(l->v[i]->path, at)) view_show(v, i);
    free(at);
    A.dirty = true;
}

static void refresh_found(bool keep_cursor)
{
    tracklist now = {0};
    A.found_total = library_search(A.query, &now, SEARCH_MAX);
    A.found_stale = false;
    regenerate(&A.found, &A.found_view, now, keep_cursor);
}

void app_search(const char *query)
{
    snprintf(A.query, sizeof A.query, "%s", query);
    refresh_found(false);
}

static void update_library(void)
{
    size_t done, total;
    uint64_t now = now_ns();
    if (!A.library) return;
    if (A.scan_time && (now - A.scan_time < RESCAN_NS || library_progress(&done, &total))) return;
    A.scan_time = now;
    library_scan(A.library);
}

void app_open_search(void)
{
    A.vis_full = false;
    A.left = LEFT_SEARCH;
    A.focus = FOCUS_LEFT;
    A.dirty = true;
    update_library();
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
    toast("Press 8 for the artists and albums below %s, 5 to search", full);
}

/* The choice of an artist or album lasts, its index does not. */
static void set_choice(char **dst, const char *s)
{
    char *own = s ? xstrdup(s) : NULL;
    free(*dst);
    *dst = own;
}

static int by_album_name(const void *pa, const void *pb)
{
    const library_group *a = *(library_group *const *)pa, *b = *(library_group *const *)pb;
    if (!*a->album != !*b->album) return *a->album ? -1 : 1;
    int c = natural_cmp(a->album, b->album);
    return c ? c : (a->first > b->first) - (a->first < b->first);
}

static void push_group(const library_group *g)
{
    entry *e = entries_push(&A.groups, g->album ? g->album : g->artist, g->album ? ENTRY_ALBUM : ENTRY_ARTIST);
    if (g->album) e->artist = xstrdup(g->artist);
    e->count = g->tracks;
    e->duration = g->duration;
    e->year = g->year;
}

static void list_artists(void)
{
    const library_group *v;
    size_t n = library_artists(&v);
    if (n > 1) entries_push(&A.groups, "All albums", ENTRY_ALL);
    for (size_t i = 0; i < n; i++) push_group(&v[i]);
}

static void list_albums(void)
{
    const library_group *v;
    size_t n = library_albums(&v), k = 0;
    const library_group **mine = xmalloc(n * sizeof *mine);
    for (size_t i = 0; i < n; i++)
        if (A.lib_all || !strcmp(v[i].artist, A.lib_artist)) mine[k++] = &v[i];
    if (A.lib_all && k) qsort(mine, k, sizeof *mine, by_album_name);
    entries_push(&A.groups, "..", ENTRY_UP);
    if (!A.lib_all && k > 1) entries_push(&A.groups, "All tracks", ENTRY_ALL);
    for (size_t i = 0; i < k; i++) push_group(mine[i]);
    free(mine);
}

static void select_group(const char *name, const char *artist)
{
    for (int i = 0; name && i < A.groups.n; i++) {
        const entry *e = &A.groups.v[i];
        if (!strcmp(e->name, name) && (!artist || !e->artist || !strcmp(e->artist, artist))) view_show(&A.groups_view, i);
    }
}

static void refresh_library(bool keep_cursor)
{
    A.lib_stale = false;
    A.dirty = true;
    if (A.lib_level == LIB_TRACKS) {
        tracklist now = {0};
        library_tracks(A.lib_artist, A.lib_album, &now);
        if (now.n) {
            regenerate(&A.songs, &A.songs_view, now, keep_cursor);
            return;
        }
        A.lib_level = LIB_ARTISTS; /* the files are gone */
    }
    int i = view_index(&A.groups_view);
    char *name = keep_cursor && i >= 0 && i < A.groups.n ? xstrdup(A.groups.v[i].name) : NULL;
    char *artist = name && A.groups.v[i].artist ? xstrdup(A.groups.v[i].artist) : NULL;
    entries_clear(&A.groups);
    if (!keep_cursor) A.groups_view.cur = A.groups_view.top = 0;
    if (A.lib_level == LIB_ALBUMS) {
        list_albums();
        if (A.groups.n < 2) {
            entries_clear(&A.groups);
            A.lib_level = LIB_ARTISTS;
        }
    }
    if (A.lib_level == LIB_ARTISTS) list_artists();
    app_sync_views();
    select_group(name, artist);
    free(name);
    free(artist);
}

void app_open_library(void)
{
    A.vis_full = false;
    A.left = LEFT_LIBRARY;
    A.focus = FOCUS_LEFT;
    update_library();
    if (!A.groups.n) refresh_library(false);
    A.dirty = true;
}

void app_library_enter(const entry *e)
{
    if (e->type == ENTRY_UP) {
        app_library_up();
        return;
    }
    if (A.lib_level == LIB_ARTISTS) {
        A.lib_all = e->type == ENTRY_ALL;
        set_choice(&A.lib_artist, A.lib_all ? NULL : e->name);
        set_choice(&A.lib_album, NULL);
        const library_group *v;
        size_t n = library_artists(&v);
        A.lib_level = LIB_ALBUMS;
        for (size_t i = 0; i < n && !A.lib_all; i++) {
            if (v[i].albums != 1 || strcmp(v[i].artist, e->name)) continue;
            size_t first = v[i].first; /* nothing to choose from */
            library_albums(&v);
            set_choice(&A.lib_album, v[first].album);
            A.lib_level = LIB_TRACKS;
            break;
        }
    } else {
        if (e->type == ENTRY_ALBUM) set_choice(&A.lib_artist, e->artist);
        set_choice(&A.lib_album, e->type == ENTRY_ALBUM ? e->name : NULL);
        A.lib_level = LIB_TRACKS;
    }
    A.groups_view.filter[0] = A.songs_view.filter[0] = 0;
    A.groups_view.stale = A.songs_view.stale = true;
    refresh_library(false);
}

void app_library_up(void)
{
    if (A.lib_level == LIB_ARTISTS) return;
    const library_group *v;
    size_t n = library_artists(&v);
    bool single = false;
    for (size_t i = 0; i < n && !A.lib_all; i++) single |= v[i].albums == 1 && !strcmp(v[i].artist, A.lib_artist);
    bool artists = A.lib_level == LIB_ALBUMS || single;
    const char *name = artists ? A.lib_all ? "All albums" : A.lib_artist : A.lib_album ? A.lib_album : "All tracks";
    A.lib_level = artists ? LIB_ARTISTS : LIB_ALBUMS;
    A.groups_view.filter[0] = 0;
    A.groups_view.stale = true;
    refresh_library(false);
    select_group(name, artists ? NULL : A.lib_artist);
}

void app_library_collect(const entry *e, tracklist *out)
{
    if (e->type == ENTRY_ALL) library_tracks(A.lib_level == LIB_ARTISTS ? NULL : A.lib_artist, NULL, out);
    else if (e->type == ENTRY_ARTIST) library_tracks(e->name, NULL, out);
    else if (e->type == ENTRY_ALBUM) library_tracks(e->artist, e->name, out);
}

static bool group_marked(void)
{
    bool any = false;
    for (int i = 0; i < A.groups.n; i++) any |= A.groups.v[i].marked;
    return any;
}

static void poll_library(void)
{
    if (library_poll()) {
        A.found_stale = A.lib_stale = true;
        if (A.edit_auto == AUTO_RECENT) A.auto_stale = true;
    }
    /* Marks would be lost, so a new index waits until they are gone. */
    if (A.found_stale && A.left == LEFT_SEARCH && !tl_marked(&A.found)) refresh_found(true);
    if (A.lib_stale && A.left == LEFT_LIBRARY && !(A.lib_level == LIB_TRACKS ? tl_marked(&A.songs) > 0 : group_marked()))
        refresh_library(true);
}

/* ------------------------------------------------------------ stations --- */

void app_open_radio(void)
{
    A.vis_full = false;
    A.left = LEFT_RADIO;
    A.focus = FOCUS_LEFT;
    A.dirty = true;
}

void app_find_stations(const char *query)
{
    /* The answer to the same question would be the same. */
    if (A.radio_asked && !strcmp(query, A.radio_query) && (A.radio.n || stations_busy())) return;
    snprintf(A.radio_query, sizeof A.radio_query, "%s", query);
    A.radio_asked = true;
    stations_search(A.radio_query);
    A.dirty = true;
}

static void poll_stations(void)
{
    station_list l;
    if (!stations_poll(&l)) return;
    station_list_free(&A.stations);
    A.stations = l;
    tracklist now = {0};
    for (size_t i = 0; i < l.n; i++) {
        track *t = track_new(l.v[i].url);
        t->title = xstrdup(l.v[i].name);
        tl_append(&now, t);
        track_unref(t);
    }
    regenerate(&A.radio, &A.radio_view, now, false);
}

/* ------------------------------------------------- automatic playlists --- */

static const char *const auto_names[] = {"", "Favourites", "Most played", "Recently added"};

const char *app_auto_name(auto_list a) { return auto_names[a]; }

auto_list app_auto_find(const entry *e)
{
    auto_list a = e->type == ENTRY_AUTO ? AUTO_COUNT - 1 : AUTO_NONE;
    while (a > AUTO_NONE && strcmp(e->name, auto_names[a])) a--;
    return a;
}

void app_auto_collect(auto_list a, tracklist *out)
{
    if (a == AUTO_FAVOURITES) stats_favourites(out);
    if (a == AUTO_MOST_PLAYED) stats_most_played(out, AUTO_LENGTH);
    if (a == AUTO_RECENT) {
        update_library();
        library_recent(out, AUTO_LENGTH);
    }
}

static void refresh_auto(bool keep_cursor)
{
    tracklist now = {0};
    app_auto_collect(A.edit_auto, &now);
    /* The tags of tracks that stay need not be read again. */
    for (int i = 0; i < now.n && now.n <= 1000; i++)
        for (int k = 0; k < A.edit.n; k++) {
            if (strcmp(now.v[i]->path, A.edit.v[k]->path) || !A.edit.v[k]->title) continue;
            track_unref(now.v[i]);
            now.v[i] = track_clone(A.edit.v[k]);
            break;
        }
    A.auto_stale = false;
    regenerate(&A.edit, &A.edit_view, now, keep_cursor);
    for (int i = 0; i < A.edit.n; i++)
        if (!A.edit.v[i]->title) worker_scan(A.edit.v[i]);
}

void app_open_auto(auto_list a)
{
    app_close_edit();
    A.edit_auto = a;
    A.edit_view.filter[0] = 0;
    refresh_auto(false);
    A.list_shown = true;
}

void app_play_auto(auto_list a, int from)
{
    tracklist t = {0};
    size_t done, total;
    if (a == A.edit_auto && A.edit.n) { /* exactly what the user sees */
        app_play_tracks(&A.edit, from);
        return;
    }
    app_auto_collect(a, &t);
    if (t.n) replace_queue(&t, from);
    else if (a == AUTO_FAVOURITES) toast("No favourites yet: press * on a track");
    else if (a == AUTO_MOST_PLAYED) toast("Nothing has been played long enough yet");
    else if (!A.library) toast("Choose a music folder first: L in the files");
    else toast(library_progress(&done, &total) || !total ? "Scanning the library, try again soon" : "The library is empty");
    tl_free(&t);
}

static int by_name(const void *a, const void *b)
{
    return natural_cmp(*(char *const *)a, *(char *const *)b);
}

char *app_find_list(const char *text, strlist *names, bool *several)
{
    char *dir = lists_dir(), *found = NULL;
    strlist files = {0};
    *several = false;
    strlist_free(names);
    if (playlist_is_name(text)) {
        found = path_join(dir, text);
        if (access(found, F_OK)) {
            free(found);
            found = path_normalize(text, NULL);
            if (access(found, F_OK)) {
                free(found);
                found = NULL;
            }
        }
    }
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));)
        if (e->d_name[0] != '.' && playlist_is_name(e->d_name)) strlist_push(&files, xstrdup(e->d_name));
    if (d) closedir(d);
    if (files.n) qsort(files.v, files.n, sizeof *files.v, by_name);
    for (size_t i = 0; i < files.n; i++) {
        char name[256];
        app_list_name(files.v[i], name, sizeof name);
        strlist_push(names, xstrdup(name));
    }
    for (auto_list a = AUTO_NONE + 1; a < AUTO_COUNT; a++) strlist_push(names, xstrdup(app_auto_name(a)));
    if (!found) {
        int i = find_name(names, text);
        *several = i == -2;
        if (i >= 0) found = (size_t)i < files.n ? path_join(dir, files.v[i]) : xstrdup(names->v[i]);
    }
    strlist_free(&files);
    free(dir);
    return found;
}

void app_show_list(const char *list, bool play)
{
    app_reload_lists(*list == '/' ? path_base(list) : list);
    if (*list == '/') {
        if (!A.edit_path || strcmp(A.edit_path, list)) app_edit_playlist(list);
        if (!A.edit_path || strcmp(A.edit_path, list)) return;
        A.list_shown = true;
        if (play) app_load_playlist(list, 0);
    } else {
        entry e = {.name = (char *)list, .type = ENTRY_AUTO};
        auto_list a = app_auto_find(&e);
        if (!a) return;
        app_open_auto(a);
        /* At the start the library has not been read yet. */
        A.auto_play = play && a == AUTO_RECENT && !A.edit.n && A.library;
        if (play && !A.auto_play) app_play_auto(a, 0);
    }
    if (!play) A.vis_full = false;
    A.left = LEFT_PLAYLISTS;
    A.focus = FOCUS_RIGHT;
    app_sync_views();
    A.dirty = true;
}

static void like_all(const tracklist *l, bool on)
{
    for (int i = 0; i < l->n; i++) {
        if (on) stats_name(l->v[i]->path, l->v[i]->title);
        stats_like(l->v[i]->path, on);
    }
    if (A.edit_auto == AUTO_FAVOURITES) A.auto_stale = true;
    char label[200];
    if (l->n == 1) track_label(l->v[0], label, sizeof label);
    else snprintf(label, sizeof label, "%d tracks", l->n);
    toast("%s: %s", on ? "Favourite" : "No longer a favourite", label);
}

void app_like(const tracklist *l)
{
    bool all = true;
    for (int i = 0; i < l->n; i++) all &= stats_liked(l->v[i]->path);
    if (l->n) like_all(l, !all);
}

void app_unlike(const tracklist *l)
{
    if (l->n) like_all(l, false);
}

static void poll_auto(void)
{
    size_t done, total;
    if (!A.auto_stale || !A.edit_auto || tl_marked(&A.edit)) return;
    refresh_auto(true);
    if (!A.auto_play || (!A.edit.n && library_progress(&done, &total))) return;
    A.auto_play = false;
    if (A.st.state == PLAYER_STOPPED && !A.st.busy) app_play_auto(A.edit_auto, 0);
}

/* -------------------------------------------------------------- lyrics --- */

void app_open_lyrics(void)
{
    A.vis_full = false;
    A.left = LEFT_LYRICS;
    A.focus = FOCUS_LEFT;
    A.lyrics_moved = 0;
    if (A.lyrics_ready && !A.lyrics.n) A.lyrics_id = 0; /* a file may have been added since */
    A.dirty = true;
}

static bool lyrics_visible(void) { return A.left == LEFT_LYRICS && !A.vis_full; }

static void replace_lyrics(lyrics *l)
{
    lyrics_free(&A.lyrics);
    if (l) {
        A.lyrics = *l;
        *l = (lyrics){0};
    }
    A.lyrics_version++;
    A.lyrics_line = -1;
    A.lyrics_moved = 0;
    A.lyrics_view.cur = A.lyrics_view.top = 0;
    A.lyrics_view.filter[0] = 0;
    app_sync_views();
    A.dirty = true;
}

static void poll_lyrics(void)
{
    if (!lyrics_visible()) return;
    uint32_t id = A.current ? A.current->id : 0;
    if (id != A.lyrics_id) {
        A.lyrics_id = id;
        A.lyrics_ready = false;
        replace_lyrics(NULL);
        if (app_on_air()) A.lyrics_ready = true; /* there are none */
        else if (id) worker_find_lyrics(A.current);
    }
    if (!A.lyrics.synced) return;
    int line = lyrics_at(&A.lyrics, A.st.state == PLAYER_STOPPED ? A.resume_at : A.st.position);
    if (line != A.lyrics_line) A.dirty = true;
    A.lyrics_line = line;
    if (A.lyrics_moved && now_ns() - A.lyrics_moved > FOLLOW_NS) A.lyrics_moved = 0;
    if (!A.lyrics_moved) view_show(&A.lyrics_view, MAX(line, 0));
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

/* Without this the artist would be repeated on every row of an album. */
static void compare_file_artists(void)
{
    const char *first = NULL;
    A.files_mixed = false;
    for (int i = 0; i < A.files.n && !A.files_mixed; i++) {
        const char *artist = A.files.v[i].t ? A.files.v[i].t->artist : NULL;
        if (artist && first && strcmp(artist, first)) A.files_mixed = true;
        if (artist) first = artist;
    }
}

static void poll_worker(void)
{
    bool tags_changed = false;
    for (result *r; (r = worker_take()); result_free(r)) {
        if (r->type == RESULT_FILES) {
            add_files(&r->files, r->tag);
            continue;
        }
        if (r->type == RESULT_COUNT) {
            if (r->version != A.files.version || r->tag >= A.files.n) continue; /* of another folder */
            A.files.v[r->tag].count = r->count;
            A.files.v[r->tag].more = r->more;
            A.dirty = true;
            continue;
        }
        if (r->type == RESULT_OUTPUTS) {
            output_list_free(&A.outputs);
            A.outputs = r->outputs;
            r->outputs = (output_list){0};
            A.toast_until = 0;
            A.dirty = true;
            if (A.modal == MODAL_NONE) input_choose_output();
            continue;
        }
        if (r->type == RESULT_LYRICS) {
            if (r->t->id != A.lyrics_id) continue; /* the track has changed since */
            replace_lyrics(&r->lyrics);
            A.lyrics_ready = true;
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
    compare_file_artists();
    count_open_list();
    if (A.files_view.filter[0]) A.files_view.stale = true;
    if (A.queue_view.filter[0]) A.queue_view.stale = true;
    if (A.edit_view.filter[0]) A.edit_view.stale = true;
    sync_next(); /* the next track may have turned out to be unplayable */
    A.dirty = true;
}

/* Counts a track once half of it, or four minutes, has really been heard. */
static void count_play(player_state before)
{
    uint64_t now = now_ns();
    double passed = (double)(now - A.heard_at) * 1e-9;
    A.heard_at = now;
    if (A.st.serial != A.heard_serial) {
        A.heard_serial = A.st.serial;
        A.heard = 0;
        A.counted = false;
        return;
    }
    if (A.counted || before != PLAYER_PLAYING || A.st.state != PLAYER_PLAYING) return;
    A.heard += MIN(passed, 2.0);
    if (A.heard < (A.st.duration > 0 ? MIN(A.st.duration / 2, 240) : 60)) return;
    A.counted = true;
    track *t = find_track(A.st.id);
    if (!t) return;
    stats_name(t->path, t->title);
    stats_add_play(t->path);
    if (A.edit_auto == AUTO_MOST_PLAYED) A.auto_stale = true;
}

/* Keeps the name that a station gives itself, unless a playlist has given it
 * another one. */
static void name_station(void)
{
    track *t = A.st.station[0] ? find_track(A.st.id) : NULL;
    if (!t || t->title) return;
    t->title = xstrdup(A.st.station);
    stats_name(t->path, t->title);
    A.tags_version++;
    A.dirty = true;
}

static void poll_player(void)
{
    uint32_t id;
    char msg[500];
    bool device_error = false;
    while (player_take_error(&id, msg, sizeof msg)) {
        track *t = id ? find_track(id) : NULL;
        if (t) {
            t->bad = true;
            char label[200];
            track_label(t, label, sizeof label);
            toast_error("Cannot play %s: %s", path_is_url(t->path) ? label : path_base(t->path), msg);
            sync_next();
        } else if (!id) {
            device_error = true;
            toast_error("Audio: %s", msg);
        }
    }
    player_state before = A.st.state;
    bool waiting = A.st.waiting, absent = A.st.absent;
    char song[sizeof A.st.title];
    memcpy(song, A.st.title, sizeof song);
    player_get_status(&A.st);
    if (A.st.state != before || A.st.waiting != waiting) A.dirty = true;
    if (strcmp(song, A.st.title)) {
        A.tags_version++;
        A.dirty = true;
    }
    if (A.st.outputs != A.outputs_seen) follow_output();
    if (A.st.absent != absent && A.output) {
        A.dirty = true;
        if (A.st.absent) toast("%s is not connected. The music goes on when it is; D chooses another output", A.output);
        else if (A.st.state == PLAYER_PLAYING) toast("Playing through %s", A.output);
        sound_again();
    }
    count_play(before);
    name_station();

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
        track *t = device_error || sleep_after_track() ? NULL : peek_next(false);
        if (t) {
            app_play(t, 0, false);
        } else {
            A.want_play = false;
            A.resume_at = 0;
            A.dirty = true;
        }
    }
}

/* Somebody is more likely to change the volume while there is something to hear. */
static int sound_every(void) { return A.st.state == PLAYER_PLAYING ? 1000 : 2000; }

/* The keys of the keyboard and other programs change it too, and so do headphones. */
static void poll_sound(void)
{
    int volume;
    bool muted;
    sound_poll(sound_every());
    if (!sound_get(&volume, &muted)) {
        if (A.system_volume && sound_lost()) { /* the output that was chosen last does not tell it */
            A.system_volume = A.muted = false;
            A.volume = A.own_volume;
            apply_volume();
        }
        return;
    }
    if (A.system_volume && volume == A.volume && muted == A.muted) return;
    A.volume = volume;
    A.muted = muted;
    if (!A.system_volume) {
        A.system_volume = true;
        apply_volume();
    }
    A.dirty = true;
}

static uint64_t theme_at;

/* Another dc program, such as dcos around this one, may save a theme for all. */
static bool follows_theme(void) { return theme_current() < 0 && !input_choosing_theme(); }

static void poll_theme(void)
{
    if (!follows_theme() || now_ns() < theme_at) return;
    theme_at = now_ns() + THEME_NS;
    if (theme_follow()) A.dirty = true;
}

/* The visualizer is saved soon after a change and not only on exit, so that the
 * choice holds even if the program is killed. */
static int vis_seen;
static uint64_t vis_save_at;

static int vis_state(void) { return A.vis * 4 + A.vis_full * 2 + A.vis_strip; }

static void poll_vis(void)
{
    if (vis_seen != vis_state()) {
        vis_seen = vis_state();
        vis_save_at = now_ns() + VIS_SAVE_NS;
    } else if (vis_save_at && now_ns() >= vis_save_at) {
        app_save_state();
    }
}

void app_poll(void)
{
    poll_theme();
    poll_vis();
    poll_sound();
    poll_worker();
    poll_library();
    poll_stations();
    poll_player();
    poll_sleep();
    poll_auto();
    poll_lyrics();
    if (A.toast_until && now_ns() > A.toast_until) {
        A.toast_until = 0;
        A.dirty = true;
    }
}

int app_timeout(void)
{
    uint64_t now = now_ns(), at = UINT64_MAX;
    if (A.toast_until) at = A.toast_until;
    if (A.sleep_at) {
        uint64_t left = A.sleep_at > now ? A.sleep_at - now : 0;
        uint64_t minute = left % 60000000000u; /* until the number changes */
        at = MIN(at, left <= SLEEP_FADE_NS ? now + 100000000 : now + MIN(minute, left - SLEEP_FADE_NS));
    }
    if (lyrics_visible() && A.lyrics.synced) {
        int next = A.lyrics_line + 1;
        if (A.st.state == PLAYER_PLAYING && next < A.lyrics.n)
            at = MIN(at, now + (uint64_t)(MAX(A.lyrics.v[next].time - A.st.position, 0) * 1e9));
        if (A.lyrics_moved) at = MIN(at, A.lyrics_moved + FOLLOW_NS);
    }
    if (vis_save_at) at = MIN(at, vis_save_at);
    int sound = sound_timeout(sound_every());
    if (sound >= 0) at = MIN(at, now + (uint64_t)sound * 1000000);
    if (follows_theme()) at = MIN(at, theme_at);
    if (at == UINT64_MAX) return -1;
    return at > now ? (int)MIN((at - now) / 1000000, (uint64_t)3600000) + 1 : 0;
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
    A.list_dir = lists_dir();
    A.vis_strip = true;
    A.volume = A.own_volume = 70;
    A.fps = 30;
    A.gain = GAIN_ALBUM;
    A.eq.on = true;
    A.sleep_gain = 1;
    A.lyrics_line = -1;
    A.dirty = true;
}

static int clamp_int(const char *s, int lo, int hi)
{
    long v = strtol(s, NULL, 10);
    return (int)CLAMP(v, (long)lo, (long)hi);
}

static void load_bands(const char *s)
{
    for (int i = 0; i < EQ_BANDS; i++) {
        char *end;
        long v = strtol(s, &end, 10);
        if (end == s) return;
        A.eq.db[i] = (int8_t)CLAMP(v, -EQ_MAX_DB, EQ_MAX_DB);
        s = end;
    }
}

void app_load_state(void)
{
    char *path = state_path("state"), *text = read_file(path, 1 << 20, NULL), *save;
    char *dir = NULL, *library = NULL;
    bool fresh = false; /* a player with a name starts with the settings of the ordinary one */
    if (*player_name()) {
        char *base = dir_state_of(""), *file = path_join(base, "state"), *theirs = read_file(file, 1 << 20, NULL);
        const char *at = !theirs ? NULL : !strncmp(theirs, "library=", 8) ? theirs - 1 : strstr(theirs, "\nlibrary=");
        if (at && at[9] == '/') A.shared_library = xstrndup(at + 9, strcspn(at + 9, "\n"));
        fresh = !text;
        if (fresh) text = theirs;
        else free(theirs);
        free(base), free(file);
    }
    int index = -1;
    double pos = 0;
    free(path);
    for (char *l = text ? strtok_r(text, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
        char *v = strchr(l, '=');
        if (!v) continue;
        *v++ = 0;
        if (fresh && (!strcmp(l, "output") || !strcmp(l, "output_id") || !strcmp(l, "track"))) continue;
        if (!strcmp(l, "theme")) {
            theme_restore(v, true);
        } else if (!strcmp(l, "own_theme")) {
            theme_restore(v, false);
        } else if (!strcmp(l, "visualizer")) {
            A.vis = (vis_mode)MAX(vis_find(v), 0);
        } else if (!strcmp(l, "visualizer_panel")) {
            A.vis_strip = clamp_int(v, 0, 1);
        } else if (!strcmp(l, "visualizer_full")) {
            A.vis_full = clamp_int(v, 0, 1);
        } else if (!strcmp(l, "volume")) {
            A.volume = A.own_volume = clamp_int(v, 0, 100);
        } else if (!strcmp(l, "repeat")) {
            A.repeat = (repeat_mode)clamp_int(v, 0, 2);
        } else if (!strcmp(l, "shuffle")) {
            A.shuffle = clamp_int(v, 0, 1);
        } else if (!strcmp(l, "hidden_files")) {
            A.show_hidden = clamp_int(v, 0, 1);
        } else if (!strcmp(l, "file_names")) {
            A.file_names = clamp_int(v, 0, 1);
        } else if (!strcmp(l, "album_headings")) {
            A.headings = clamp_int(v, 0, 1);
        } else if (!strcmp(l, "fps")) {
            A.fps = clamp_int(v, 5, 60);
        } else if (!strcmp(l, "replaygain")) {
            A.gain = (gain_mode)clamp_int(v, 0, 2);
        } else if (!strcmp(l, "equalizer")) {
            A.eq.on = clamp_int(v, 0, 1);
        } else if (!strcmp(l, "equalizer_bands")) {
            load_bands(v);
        } else if (!strcmp(l, "crossfade")) {
            A.crossfade = clamp_int(v, 0, MAX_CROSSFADE);
        } else if (!strcmp(l, "output")) {
            set_text(&A.kept_output, *v ? v : NULL);
        } else if (!strcmp(l, "output_id")) {
            set_text(&A.kept_output_id, *v ? v : NULL);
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
    vis_seen = vis_state();
    apply_volume();
    player_set_gain_mode(A.gain);
    player_set_eq(&A.eq);
    player_set_crossfade(A.crossfade);

    path = state_path("history");
    stats_init(path);
    free(path);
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
    if (!library) library = A.shared_library;
    A.library = library && *library == '/' ? xstrdup(library) : music ? xstrdup(music) : NULL;
    free(music);
    free(text);
    app_reload_lists(NULL);
}

void app_save_state(void)
{
    vis_save_at = 0;
    if (A.edit_unsaved) save_open_list();
    if (A.guest) return;
    char *dir = dir_state();
    mkdir_p(dir);
    free(dir);
    buf b = {0};
    buf_printf(&b, "own_theme=%s\nvisualizer=%s\nvisualizer_panel=%d\nvisualizer_full=%d\n",
               theme_current() < 0 ? "shared" : TH.name, vis_name(A.vis), A.vis_strip, A.vis_full);
    buf_printf(&b, "volume=%d\nrepeat=%d\nshuffle=%d\n", A.own_volume, (int)A.repeat, A.shuffle);
    buf_printf(&b, "hidden_files=%d\nfps=%d\nreplaygain=%d\n", A.show_hidden, A.fps, (int)A.gain);
    buf_printf(&b, "file_names=%d\nalbum_headings=%d\n", A.file_names, A.headings);
    buf_printf(&b, "crossfade=%d\nequalizer=%d\nequalizer_bands=", A.crossfade, A.eq.on);
    for (int i = 0; i < EQ_BANDS; i++) buf_printf(&b, "%d%c", A.eq.db[i], i + 1 < EQ_BANDS ? ' ' : '\n');
    if (A.kept_output && !strchr(A.kept_output, '\n'))
        buf_printf(&b, "output=%s\noutput_id=%s\n", A.kept_output, A.kept_output_id ? A.kept_output_id : "");
    bool shared = A.library && A.shared_library && !strcmp(A.library, A.shared_library);
    if (A.library && !shared && !strchr(A.library, '\n')) buf_printf(&b, "library=%s\n", A.library);
    if (A.dir && !strchr(A.dir, '\n')) buf_printf(&b, "directory=%s\n", A.dir);
    int at = tl_index(&A.queue, A.current);
    if (at >= 0)
        buf_printf(&b, "track=%d\nposition=%d\n", at,
                   (int)(app_on_air() ? 0 : A.st.state == PLAYER_STOPPED ? A.resume_at : A.st.position));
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
    tl_free(&A.radio);
    station_list_free(&A.stations);
    tl_free(&A.pending);
    strlist_free(&A.pending_dirs);
    strlist_free(&A.menu.items);
    strlist_free(&list_targets);
    entries_clear(&A.files);
    entries_clear(&A.lists);
    entries_clear(&A.groups);
    tl_free(&A.songs);
    free(target_paths.slot);
    free(A.shared_library);
    free(A.lib_artist);
    free(A.lib_album);
    free(A.files.v);
    free(A.lists.v);
    free(A.groups.v);
    free(A.groups_view.map);
    free(A.songs_view.map);
    free(A.files_view.map);
    free(A.lists_view.map);
    free(A.edit_view.map);
    free(A.queue_view.map);
    free(A.found_view.map);
    free(A.radio_view.map);
    free(A.lyrics_view.map);
    lyrics_free(&A.lyrics);
    stats_free();
    free(A.output), free(A.output_id);
    free(A.kept_output), free(A.kept_output_id);
    output_list_free(&A.outputs);
    free(A.library);
    free(A.dir);
    free(A.list_dir);
    free(A.edit_path);
}
