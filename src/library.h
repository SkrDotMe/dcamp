/*
 * Search over the whole music folder, and its artists and albums.
 *
 * A background thread walks the folder and reads the tags of new and changed
 * files. The result is kept in the cache directory, so later scans only
 * compare sizes and modification times. The UI thread gets finished indexes
 * that never change afterwards, and searches them without locking.
 */
#ifndef LIBRARY_H
#define LIBRARY_H

#include "playlist.h"

void library_init(void);
void library_shutdown(void);
int library_event_fd(void);

/* Starts bringing the index up to date. A scan of another folder that is
 * still running is abandoned. */
void library_scan(const char *root);
/* Switches to the newest index. Returns false if there is none. */
bool library_poll(void);
/* True while scanning; tells how many of the files have been read. */
bool library_progress(size_t *done, size_t *total);

/* Appends up to max tracks that contain every word of the query in their
 * tags or path. Returns the number of all matches. */
int library_search(const char *query, tracklist *out, int max);
/* An artist, or an album if `album` is not NULL. The names are "" if the tags
 * do not tell them. */
typedef struct {
    const char *artist, *album;
    int albums, tracks;
    int year; /* of an album, 0 if unknown */
    double duration;
    size_t first; /* for library.c */
} library_group;

#define LIBRARY_VARIOUS "Various artists" /* of an album without one main artist */

/* Both return the number of groups, which stay valid until library_poll finds a
 * newer index. Artists are sorted by name, unknown ones last; albums by artist,
 * year and name. An artist's `first` is the index of their first album. */
size_t library_artists(const library_group **out);
size_t library_albums(const library_group **out);
/* Appends the songs of an album in their order. NULL means all artists or all
 * albums. */
void library_tracks(const char *artist, const char *album, tracklist *out);
/* Appends the songs that joined the library last, newest first; those of one
 * folder that arrived together stay in order. */
void library_recent(tracklist *out, int max);

#endif
