/* Small helpers shared by every module: memory, strings, UTF-8 and paths. */
#ifndef COMMON_H
#define COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LEN(a) (sizeof(a) / sizeof((a)[0]))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))

/* Allocation wrappers that abort on failure, so callers never check. */
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t size);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);
char *xasprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Growable array of owned strings. */
typedef struct {
    char **v;
    size_t n, cap;
} strlist;

void strlist_push(strlist *l, char *owned);
void strlist_free(strlist *l);

/* Growable byte buffer; always followed by a NUL that is not counted. */
typedef struct {
    char *p;
    size_t n, cap;
} buf;

void buf_add(buf *b, const void *data, size_t n);
void buf_str(buf *b, const char *s);
void buf_printf(buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

uint64_t now_ns(void); /* monotonic clock */
uint32_t rng_next(void); /* UI thread only */

/* ------------------------------------------------------------- UTF-8 --- */

/* Decodes one code point and advances *s. Malformed input yields U+FFFD. */
uint32_t utf8_next(const char **s);
/* Encodes cp into out (at least 4 bytes) and returns the byte count. */
int utf8_put(char *out, uint32_t cp);
/* Terminal columns used by a code point: 0, 1 or 2. */
int cp_width(uint32_t cp);
int str_width(const char *s);
/* Simple case folding for Latin, Greek and Cyrillic. */
uint32_t cp_fold(uint32_t cp);
bool str_same_fold(const char *a, const char *b);
bool str_contains_fold(const char *hay, const char *needle);
/* The index of the name that a user means: the exact one, else the same in any
 * case, else one that contains the text. -1: there is none, -2: several fit. */
int find_name(const strlist *names, const char *text);
/* Appends the case-folded form of s. */
void str_fold(buf *b, const char *s);
size_t str_hash(const char *s);
/* Case-insensitive comparison in which "2" sorts before "10". */
int natural_cmp(const char *a, const char *b);

/* ------------------------------------------------------------- paths --- */

char *path_join(const char *dir, const char *name);
const char *path_base(const char *path);
char *path_dir(const char *path);
const char *path_ext(const char *path); /* without the dot, "" if none */
/* Makes an absolute path, expands "~" and collapses "." and "..". */
char *path_normalize(const char *path, const char *base);
bool path_is_dir(const char *path);
bool path_is_file(const char *path);
bool path_is_url(const char *path); /* http or https */
bool mkdir_p(const char *path);
char *read_file(const char *path, size_t max, size_t *len);
/* Replaces a file atomically. Returns false and leaves the old one on error. */
bool write_file(const char *path, const char *data, size_t len);

/* XDG base directories with the application name appended. */
char *dir_config(void);
char *dir_data(void);
char *dir_state(void); /* of this player */
char *dir_cache(void);
/* Several players can run at once if they have names. Each keeps its own state,
 * in a folder of its own. "" is the ordinary one without a name. */
#define MAX_PLAYER_NAME 40 /* bytes; it is a part of the path of a socket */
void player_rename(const char *name);
const char *player_name(void);
const char *player_title(void); /* the name, or that of the program */
bool player_name_ok(const char *name);
char *dir_state_of(const char *name);

/* The music folder of the desktop or ~/Music; NULL if neither exists. */
char *dir_music(void);
/* Decodes %XX sequences in place. */
void percent_decode(char *s);

void format_time(char *out, size_t n, double seconds);
/* Reads "S", "M:SS" or "H:MM:SS". */
bool parse_time(const char *s, double *seconds);

#endif
