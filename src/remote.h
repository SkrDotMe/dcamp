/*
 * Control of running players from the command line, over a Unix socket that
 * only its owner can reach. Each player has one: dcamp.sock, or dcamp-NAME.sock. A request is a sequence of NUL-terminated
 * commands; the answer is '0' or '1' (failure) followed by text.
 */
#ifndef REMOTE_H
#define REMOTE_H

#include <poll.h>

#include "common.h"

#define REMOTE_FDS 9 /* the listening socket and its clients */

/* Server side, on the UI thread. Returns false if a player with this name is
 * running; this one then works, but cannot be controlled. */
bool remote_init(void);
void remote_shutdown(void);
int remote_fds(struct pollfd *p); /* fills up to REMOTE_FDS entries */
void remote_poll(void);

/* Client side: the names of all players that run, "" first. */
void remote_names(strlist *out);
bool remote_running(const char *name);
/* Whom commands without a name are for: the selected player, or else the first
 * one. Also "" if none is running. */
char *remote_pick(void);
/* The name of a player that exists, if this one only differs in case. */
char *remote_known_name(const char *name);
/* Sends the commands, prints the answer, returns an exit code. */
int remote_send(const char *name, const strlist *commands);
/* Prints a line about every player. */
int remote_list(void);

#endif
