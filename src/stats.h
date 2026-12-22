/*
 * Listening history: how often each file has been played and which ones are
 * favourites. Used by the UI thread only.
 *
 * Every change appends one line to a text file, so nothing is lost in a crash
 * and nothing large is ever written while music plays.
 */
#ifndef STATS_H
#define STATS_H

#include "playlist.h"

void stats_init(const char *file);
void stats_free(void);

void stats_add_play(const char *path);
void stats_like(const char *path, bool on);
/* Remembers what a radio station is called. Files have tags for that. */
void stats_name(const char *url, const char *name);
bool stats_liked(const char *path);
int stats_plays(const char *path);

/* Append tracks whose files exist: the most played ones first, or the newest
 * favourites first. */
void stats_most_played(tracklist *out, int max);
void stats_favourites(tracklist *out);

#endif
