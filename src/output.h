/*
 * The outputs that can play sound, such as the speakers, or headphones by the
 * name that was given to them. They come from the same library and in the same
 * way as the sound itself: from PipeWire or PulseAudio, or else from ALSA.
 */
#ifndef OUTPUT_H
#define OUTPUT_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char name[256];
    char id[256]; /* what the sound server calls it; "" if it has no such name */
    bool is_default;
} output_info;

typedef struct {
    output_info *v;
    int n;
    const char *backend; /* "PulseAudio", "ALSA", ... */
    int kind;            /* the ma_backend behind it */
} output_list;

/* Opens the connection that everything here and the player use. null stands for
 * a device that discards the sound. */
struct ma_context;
bool output_connect(struct ma_context *ctx, bool null);

/* Waits for the answer of the sound server, usually for a few milliseconds.
 * False if there is no sound at all. Free the list in both cases. */
bool output_read(output_list *l, bool null);
void output_list_free(output_list *l);

/* The output that is meant by `text`: its whole name or its id, or else a part
 * of a name that only one has; upper and lower case are the same. -1 if there
 * is none and -2 if there are several. */
int output_find(const output_list *l, const char *text);

/* One that was chosen earlier. Headphones can come back with another id, and
 * two outputs can have the same name, so the id goes first and then the name.
 * -1 if it is not there. */
int output_again(const output_list *l, const char *name, const char *id);

#endif
