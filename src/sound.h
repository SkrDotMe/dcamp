/*
 * The volume of the output in use, such as the speakers or the headphones: the
 * one that the keys of the keyboard change. PipeWire or PulseAudio is asked in
 * the background about the default output, or about a chosen one, with their
 * programs wpctl and pactl.
 */
#pragma once
#include <stdbool.h>

/* Starts to ask. Without this, or without the programs, nothing is known. */
void sound_init(void);
void sound_quit(void);

/* False until there is an answer. The volume is in percent and can be over 100. */
bool sound_get(int *volume, bool *muted);
/* The known state is the new one at once. */
void sound_set(int volume, bool muted);

/* Turns to another output: an id from output.h, or NULL for the default one. */
void sound_target(const char *id);
/* There was an answer about it, but without a volume. */
bool sound_lost(void);
/* Asks again at once, because the output has just come back. */
void sound_again(void);

int sound_fd(void); /* for poll(), or -1 */
void sound_poll(int every_ms); /* reads an answer, and asks again after this time */
int sound_timeout(int every_ms); /* until it has something to do, or -1 */
