/* Lyrics from .lrc files, from tags or from plain text files. */
#ifndef LYRICS_H
#define LYRICS_H

#include "common.h"

typedef struct {
    double time; /* seconds; only meaningful if the lyrics are synced */
    char *text;
} lyric_line;

typedef struct {
    lyric_line *v;
    int n, cap;
    bool synced; /* lines have times and are sorted by them */
} lyrics;

/* Reads LRC or plain text. */
void lyrics_parse(lyrics *l, const char *text);
/* Looks for the lyrics of an audio file: NAME.lrc next to it, its tags and
 * NAME.txt, in this order. Returns false if there are none. */
bool lyrics_load(lyrics *l, const char *path);
/* The line that is being sung, or -1 before the first one. */
int lyrics_at(const lyrics *l, double seconds);
void lyrics_free(lyrics *l);

#endif
