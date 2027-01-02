/*
 * Playback engine.
 *
 * A decoder thread fills a lock-free ring buffer that the audio callback
 * drains. The callback never locks, allocates or makes system calls. Tracks
 * with equal sample rates follow each other without a gap, and the device is
 * opened at the rate of the file so that dcamp itself never resamples. If
 * asked to, the end of a track is mixed into the beginning of the next one.
 *
 * The path of a track may also be the address of a radio station. Such a track
 * cannot be sought, a pause disconnects it after a moment, and a connection
 * that breaks down is opened again.
 */
#ifndef PLAYER_H
#define PLAYER_H

#include "common.h"
#include "decoder.h"
#include "eq.h"
#include "tags.h"

typedef enum { PLAYER_STOPPED, PLAYER_PLAYING, PLAYER_PAUSED } player_state;

typedef struct {
    player_state state;
    bool busy;       /* a requested track has not started yet */
    uint32_t id;     /* audible track, 0 if none */
    uint32_t serial; /* changes with every track start, even on repeat */
    double position; /* seconds, compensated for output latency */
    double duration; /* seconds, 0 if unknown */
    audio_info info;
    bool leveled;    /* ReplayGain is on and the file has loudness tags */
    float gain_db;   /* change that it makes */
    const char *backend; /* "PulseAudio", "ALSA", ... */
    bool waiting;      /* connecting to a station, or it sends too slowly */
    char station[128]; /* as it calls itself, "" if unknown */
    char title[256];   /* the song that is audible now, "" if unknown */
    bool absent;       /* paused, and goes on once the chosen output is there */
    unsigned outputs;  /* counts changes of player_get_output */
} player_status;

/* null_output discards the audio in real time (no sound card needed). */
bool player_init(bool null_output);
void player_shutdown(void);
/* Becomes readable whenever the state, the track or the error queue changes. */
int player_event_fd(void);

/* Replaces whatever is playing. id is any non-zero number of the caller. */
void player_play(const char *path, uint32_t id, double start, bool paused);
/* Track to continue with after the current one; path NULL for none. */
void player_set_next(const char *path, uint32_t id);
void player_set_paused(bool paused);
void player_stop(void);
void player_seek(double seconds);
void player_set_volume(float linear);

/* ReplayGain. Takes effect at once, also on audio that is already queued. */
void player_set_gain_mode(gain_mode mode);

/* Takes effect at once and shows in player_tap. */
void player_set_eq(const eq_settings *s);

/* Overlap of successive tracks in seconds, 0 for none. Consecutive tracks of
 * an album and tracks with different sample rates never overlap. */
#define MAX_CROSSFADE 12
void player_set_crossfade(int seconds);

void player_get_status(player_status *st);

/* Where the sound goes: one of output.h, or NULL for the default output of the
 * system. The sound never moves from a chosen output to another one. Playback
 * pauses while it is not there, and goes on when it comes back. */
void player_set_output(const char *name, const char *id);
/* The id of the chosen output, which can change when it comes back. */
void player_get_output(char *id, size_t n);

/* Takes one error from the queue. *id is 0 if it concerns the device. */
bool player_take_error(uint32_t *id, char *msg, size_t n);
/* Copies the most recently heard frames (interleaved stereo); silence when
 * nothing is playing. Returns the sample rate. */
uint32_t player_tap(float *stereo, size_t frames);

#endif
