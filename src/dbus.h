/*
 * The small part of the D-Bus protocol that a service needs: connecting to
 * the session bus, and building and reading messages. There is no object
 * model; see mpris.c for the only user.
 */
#ifndef DBUS_H
#define DBUS_H

#include "common.h"

enum { DBUS_CALL = 1, DBUS_RETURN, DBUS_ERROR, DBUS_SIGNAL };
#define DBUS_NO_REPLY 1 /* flag */
#define DBUS_MAX_MESSAGE ((size_t)1 << 20)

/* ------------------------------------------------------------- writing --- */
/* Values are appended in signature order; alignment is taken care of. */

void dbus_put_u32(buf *b, uint32_t v);
void dbus_put_bool(buf *b, bool v);
void dbus_put_i64(buf *b, int64_t v);
void dbus_put_double(buf *b, double v);
void dbus_put_string(buf *b, const char *s); /* also object paths; invalid UTF-8 is replaced */
void dbus_put_signature(buf *b, const char *s); /* precedes the value of a variant */
void dbus_align(buf *b, size_t n); /* 8 in front of every struct and dict entry */

typedef struct {
    size_t at, start;
} dbus_array;
dbus_array dbus_array_begin(buf *b, size_t element_alignment);
void dbus_array_end(buf *b, dbus_array a);

typedef struct {
    uint8_t type, flags;
    uint32_t serial, reply_to;
    const char *destination, *path, *interface, *member, *error, *sender, *signature; /* or NULL */
} dbus_header;

/* Appends a complete message to out; body may be NULL. */
void dbus_put_message(buf *out, const dbus_header *h, const buf *body);

/* ------------------------------------------------------------- reading --- */

typedef struct {
    const uint8_t *p;
    size_t n, i;
    bool swap; /* sent by a machine of the other byte order */
    bool bad;  /* an earlier read went past the end */
} dbus_reader;

uint32_t dbus_get_u32(dbus_reader *r);
int64_t dbus_get_i64(dbus_reader *r);
double dbus_get_double(dbus_reader *r);
const char *dbus_get_string(dbus_reader *r); /* "" on error */
const char *dbus_get_signature(dbus_reader *r);

/* Size of the message that starts at p: 0 if more data is needed to tell,
 * SIZE_MAX if it is invalid or too large. */
size_t dbus_message_size(const uint8_t *p, size_t n);
/* Reads a complete message. Strings point into it. */
bool dbus_parse(const uint8_t *p, size_t n, dbus_header *h, dbus_reader *body);

/* ---------------------------------------------------------- connection --- */

/* Connects and authenticates. Returns a non-blocking socket or -1. */
int dbus_connect_session(void);

#endif
