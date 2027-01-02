/* Title, artist, album, numbers, duration, loudness and lyrics without decoding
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
    char *album_artist;           /* the same for all tracks of an album */
    int track, disc, year;        /* 0 if absent */
    float duration;               /* seconds, 0 if unknown */
    loudness loud;
    bool playable;                /* false if the file is no supported audio */

    /* Only used by tags_lyrics; keeping them for every file would be a waste. */
    bool want_lyrics, lyrics_synced;
    char *lyrics;
} tags;

void tags_read(const char *path, tags *t);
void tags_free(tags *t);

/* The lyrics stored in a file as LRC or plain text; owned, NULL if absent. */
char *tags_lyrics(const char *path);

/* Converts text of unknown encoding: UTF-8, UTF-16 with a byte order mark, or
 * else Latin-1. */
char *text_to_utf8(const uint8_t *s, size_t n);

#endif
