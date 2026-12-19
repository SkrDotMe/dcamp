/* Title, artist, album, track number and duration without decoding audio. */
#ifndef TAGS_H
#define TAGS_H

#include "common.h"

typedef struct {
    char *title, *artist, *album; /* owned, NULL if absent */
    int track;                    /* 0 if absent */
    float duration;               /* seconds, 0 if unknown */
    bool playable;                /* false if the file is no supported audio */
} tags;

void tags_read(const char *path, tags *t);
void tags_free(tags *t);

#endif
