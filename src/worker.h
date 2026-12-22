/* A background thread for slow file work: walking directories, reading tags
 * and finding lyrics. Requests and results are exchanged with the UI thread
 * only. */
#ifndef WORKER_H
#define WORKER_H

#include "lyrics.h"
#include "playlist.h"
#include "tags.h"

typedef enum { RESULT_TAGS, RESULT_FILES, RESULT_LYRICS } result_type;

typedef struct result {
    struct result *next;
    result_type type;
    track *t; /* RESULT_TAGS and RESULT_LYRICS */
    tags tags;
    lyrics lyrics; /* empty if there are none */
    strlist files; /* RESULT_FILES: in natural order */
    int tag;       /* passed through from worker_walk */
} result;

void worker_init(void);
void worker_shutdown(void);
int worker_event_fd(void);
/* Queues reading of the tags unless it has been done already. */
void worker_scan(track *t);
void worker_find_lyrics(track *t);
/* Collects all audio files below the given paths (takes ownership). */
void worker_walk(strlist paths, int tag);
/* Returns a finished result or NULL. Free it with result_free. */
result *worker_take(void);
void result_free(result *r);
bool worker_busy(void);

/* Collects the audio files below a folder in natural order, on the calling
 * thread. Gives up early when *stop becomes true. */
void walk_audio(const char *path, strlist *out, const _Atomic bool *stop);

#endif
