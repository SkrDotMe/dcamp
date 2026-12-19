/*
 * Control of a running player from the command line, over a Unix socket that
 * only its owner can reach. A request is a sequence of NUL-terminated
 * commands; the answer is '0' or '1' (failure) followed by text.
 */
#ifndef REMOTE_H
#define REMOTE_H

#include <poll.h>

#include "common.h"

#define REMOTE_FDS 9 /* the listening socket and its clients */

/* Server side, on the UI thread. Without it dcamp still works, for instance
 * because another instance is being controlled already. */
void remote_init(void);
void remote_shutdown(void);
int remote_fds(struct pollfd *p); /* fills up to REMOTE_FDS entries */
void remote_poll(void);

/* Client side: sends the commands, prints the answer, returns an exit code. */
int remote_send(const strlist *commands);

#endif
