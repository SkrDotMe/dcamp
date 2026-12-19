/* Title, artist, album, track number, duration and loudness without decoding
 * audio. */
#ifndef TAGS_H
#define TAGS_H

#include "common.h"

/* ReplayGain values as stored in the file. */
typedef struct {
    bool has_track, has_album;
    float track_gain, album_gain; /* dB relative to the reference loudness */
    float track_peak, album_peak; /* linear, 0 if unknown */
} loudness;

typedef enum { GAIN_OFF, GAIN_TRACK, GAIN_ALBUM } gain_mode;

/* The change in dB to apply. A missing album value falls back to the track
 * value and vice versa. The result never drives the peak above full scale;
 * files without a known peak are assumed to reach it already. */
float loudness_db(const loudness *l, gain_mode mode);

typedef struct {
    char *title, *artist, *album; /* owned, NULL if absent */
    int track;                    /* 0 if absent */
    float duration;               /* seconds, 0 if unknown */
    loudness loud;
    bool playable;                /* false if the file is no supported audio */
} tags;

void tags_read(const char *path, tags *t);
void tags_free(tags *t);

#endif
