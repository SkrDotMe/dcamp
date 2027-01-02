/* Track lists: the play queue and saved playlists, with undo and M3U files. */
#ifndef PLAYLIST_H
#define PLAYLIST_H

#include <stdatomic.h>

#include "common.h"

/*
 * Tracks are shared by the queue, undo snapshots and background jobs, so they
 * are reference counted. Everything but `refs` and `path` belongs to the UI
 * thread; `path` never changes.
 */
typedef struct {
    _Atomic int refs;
    uint32_t id; /* unique, never 0 */
    char *path;
    char *title, *artist, *album;
    int number;
    float duration;
    bool scanned; /* tags have been read */
    bool bad;     /* could not be opened */
    bool marked;
    uint64_t order; /* position in shuffle mode */
} track;

track *track_new(const char *path);
track *track_clone(const track *t); /* an independent copy */
track *track_ref(track *t);
void track_unref(track *t);
/* "Artist - Title", the name or address of a station, or the file name without
 * its extension. */
void track_label(const track *t, char *out, size_t n);

typedef struct {
    track **v;
    int n;
} snapshot;

#define UNDO_LEVELS 50

typedef struct {
    track **v;
    int n, cap;
    snapshot undo[UNDO_LEVELS], redo[UNDO_LEVELS];
    int nundo, nredo;
    unsigned version; /* bumped by every change */
} tracklist;

void tl_free(tracklist *l);
/* Call before a user-visible change to make it undoable. */
void tl_checkpoint(tracklist *l);
bool tl_undo(tracklist *l);
bool tl_redo(tracklist *l);
void tl_insert(tracklist *l, int at, track *t); /* takes its own reference */
void tl_append(tracklist *l, track *t);
void tl_clear(tracklist *l);
void tl_copy(tracklist *dst, const tracklist *src); /* shares the tracks */
int tl_index(const tracklist *l, const track *t);   /* -1 if absent */
int tl_marked(const tracklist *l);
void tl_unmark(tracklist *l);
void tl_remove_marked(tracklist *l);
/* Moves all marked tracks one step (dir -1 or 1). False if at the edge. */
bool tl_move_marked(tracklist *l, int dir);
/* Moves all marked tracks together so that they start at index `at`. */
void tl_gather_marked(tracklist *l, int at);
double tl_duration(const tracklist *l);

typedef enum {
    SORT_TITLE, SORT_ARTIST, SORT_ALBUM, SORT_PATH, SORT_DURATION, SORT_RANDOM, SORT_REVERSE,
} sort_mode;
void tl_sort(tracklist *l, sort_mode mode);
/* Keep the first of identical paths, or only files that exist. */
int tl_remove_duplicates(tracklist *l);
int tl_remove_missing(tracklist *l);

bool playlist_is_name(const char *name); /* .m3u or .m3u8 */
/* Appends the entries of an M3U file. Returns false if it cannot be read. */
bool playlist_load(tracklist *l, const char *path);
bool playlist_save(const tracklist *l, const char *path);
/* Counts the entries without loading them. *seconds is 0 if the file does not
 * tell the duration of every one. */
bool playlist_summary(const char *path, int *tracks, double *seconds);

#endif
