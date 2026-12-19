/*
 * The MPRIS interface on D-Bus: media keys, the player controls of the
 * desktop and tools such as playerctl. Runs on the UI thread. Without a
 * session bus nothing happens.
 */
#ifndef MPRIS_H
#define MPRIS_H

#include <poll.h>

#include "common.h"

void mpris_init(void);
void mpris_shutdown(void);
int mpris_fds(struct pollfd *p); /* fills at most one entry */
/* Answers requests. */
void mpris_poll(void);
/* Announces what has changed since the last call. */
void mpris_update(void);

#endif
