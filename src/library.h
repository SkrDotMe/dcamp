/*
 * Search over the whole music folder.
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
/* Appends the songs that joined the library last, newest first; those of one
 * folder that arrived together stay in order. */
void library_recent(tracklist *out, int max);

#endif
