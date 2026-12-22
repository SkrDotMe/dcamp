/*
 * Internet radio: a small HTTP client that delivers the audio bytes of a
 * station. It follows redirects and station playlists, takes the song titles
 * out of the data (ICY metadata) and speaks TLS through the OpenSSL library of
 * the system, which is loaded when the first https address is opened.
 *
 * All calls block. They return early when `cancel_fd` becomes readable.
 */
#ifndef STREAM_H
#define STREAM_H

#include "common.h"

typedef struct stream stream;

/* The error that a cancelled call reports, comparable by address. */
extern const char stream_cancelled[];

/* On failure returns NULL and points *err at a message that stays valid until
 * the next call on the same thread. cancel_fd may be -1. */
stream *stream_open(const char *url, int cancel_fd, const char **err);
void stream_close(stream *s);

/* Returns what has arrived, at least one byte, or 0 at the end, after an error
 * or when nothing has come for a while. */
size_t stream_read(stream *s, void *out, size_t n);
/* Looks at up to n of the first bytes, before anything has been read. */
size_t stream_peek(stream *s, void *out, size_t n);

/* A station, in contrast to a file of limited length. */
bool stream_live(const stream *s);
const char *stream_name(const stream *s);  /* "" if unknown */
const char *stream_title(const stream *s); /* the current song, "" if unknown */
const char *stream_type(const stream *s);  /* MIME type in lower case */
uint32_t stream_kbps(const stream *s);     /* 0 if unknown */

#endif
