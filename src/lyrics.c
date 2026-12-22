#include "lyrics.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "tags.h"

#define MAX_BYTES ((size_t)128 << 10)
#define MAX_STAMPS 64 /* of a line that is sung repeatedly */

void lyrics_free(lyrics *l)
{
    for (int i = 0; i < l->n; i++) free(l->v[i].text);
    free(l->v);
    *l = (lyrics){0};
}

static void push(lyrics *l, double time, const char *s, size_t n)
{
    if (l->n == l->cap) l->v = xrealloc(l->v, (size_t)(l->cap = l->cap ? l->cap * 2 : 64) * sizeof *l->v);
    l->v[l->n++] = (lyric_line){time, xstrndup(s, n)};
}

static bool digit(char c) { return c >= '0' && c <= '9'; }

/* Parses "MM:SS", "MM:SS.xx" or "MM:SS:xx" up to a closing character.
 * Returns what follows, or NULL if it is something else. */
static const char *parse_stamp(const char *p, char close, double *time)
{
    int min = 0, sec = 0, n = 0;
    for (; digit(*p) && n < 4; p++, n++) min = min * 10 + *p - '0';
    if (!n || *p++ != ':') return NULL;
    for (n = 0; digit(*p) && n < 2; p++, n++) sec = sec * 10 + *p - '0';
    if (!n) return NULL;
    double t = min * 60 + sec, unit = 0.1;
    if (*p == '.' || *p == ':')
        for (p++; digit(*p); p++, unit /= 10) t += (*p - '0') * unit;
    if (*p != close) return NULL;
    *time = t;
    return p + 1;
}

static bool is_header(const char *s)
{
    static const char *const keys[] = {"ar", "ti", "al", "au", "by", "re", "ve", "la", "id", "tool", "length", "offset", "kana", "lr"};
    if (*s++ != '[') return false;
    for (size_t i = 0; i < LEN(keys); i++) {
        size_t n = strlen(keys[i]);
        if (!strncasecmp(s, keys[i], n) && s[n] == ':') return true;
    }
    return false;
}

/* Handles one line, which is modified: marks of single words are removed. */
static void parse_line(lyrics *l, char *s, double *offset)
{
    double at[MAX_STAMPS], t;
    int n = 0;
    char *p = s + strspn(s, " \t");
    for (const char *next; *p == '[' && (next = parse_stamp(p + 1, ']', &t)); p += strspn(p, " \t")) {
        if (n < MAX_STAMPS) at[n++] = t;
        p += next - p;
    }
    if (!n && is_header(p)) {
        if (!strncasecmp(p, "[offset:", 8)) *offset = strtod(p + 8, NULL) / 1000;
        return;
    }
    char *o = p;
    for (const char *in = p, *next; *in;) {
        if (n && *in == '<' && (next = parse_stamp(in + 1, '>', &t))) {
            in = next;
            continue;
        }
        *o++ = *in == '\t' ? ' ' : *in;
        in++;
    }
    while (o > p && o[-1] == ' ') o--;
    for (int i = 0; i < n; i++) push(l, at[i], p, (size_t)(o - p));
    if (!n) push(l, -1, p, (size_t)(o - p));
    l->synced |= n > 0;
}

/* qsort is not stable, so lines with equal times need their number. */
typedef struct {
    lyric_line line;
    int seq;
} ranked;

static int by_time(const void *pa, const void *pb)
{
    const ranked *a = pa, *b = pb;
    if (a->line.time != b->line.time) return a->line.time < b->line.time ? -1 : 1;
    return a->seq - b->seq;
}

/* Drops lines without a time, applies the offset and sorts. */
static void finish_synced(lyrics *l, double offset)
{
    ranked *r = xmalloc((size_t)l->n * sizeof *r);
    int n = 0;
    for (int i = 0; i < l->n; i++) {
        if (l->v[i].time < 0) {
            free(l->v[i].text);
            continue;
        }
        r[n] = (ranked){l->v[i], n};
        r[n].line.time = MAX(r[n].line.time - offset, 0);
        n++;
    }
    qsort(r, (size_t)n, sizeof *r, by_time);
    for (int i = 0; i < n; i++) l->v[i] = r[i].line;
    l->n = n;
    free(r);
}

static void trim_blank_lines(lyrics *l)
{
    int skip = 0;
    while (l->n && !*l->v[l->n - 1].text) free(l->v[--l->n].text);
    while (skip < l->n && !*l->v[skip].text) free(l->v[skip++].text);
    l->n -= skip;
    if (skip && l->n) memmove(l->v, l->v + skip, (size_t)l->n * sizeof *l->v);
}

void lyrics_parse(lyrics *l, const char *text)
{
    double offset = 0;
    *l = (lyrics){0};
    for (const char *s = text; *s;) {
        size_t n = strcspn(s, "\r\n");
        char *line = xstrndup(s, n);
        parse_line(l, line, &offset);
        free(line);
        s += n;
        if (*s == '\r') s++;
        if (*s == '\n') s++;
    }
    if (l->synced) finish_synced(l, offset);
    else trim_blank_lines(l);
}

static bool parse_owned(lyrics *l, char *text)
{
    if (!text) return false;
    lyrics_parse(l, text);
    free(text);
    if (l->n) return true;
    lyrics_free(l);
    return false;
}

/* NAME.ext next to the audio file, in UTF-8, or NULL. */
static char *read_companion(const char *path, const char *ext)
{
    const char *e = path_ext(path_base(path));
    char *name = xasprintf("%.*s.%s", (int)(*e ? (size_t)(e - path) - 1 : strlen(path)), path, ext);
    size_t n;
    char *raw = read_file(name, MAX_BYTES, &n), *text = raw ? text_to_utf8((uint8_t *)raw, n) : NULL;
    free(raw);
    free(name);
    return text;
}

bool lyrics_load(lyrics *l, const char *path)
{
    return parse_owned(l, read_companion(path, "lrc")) || parse_owned(l, read_companion(path, "LRC")) ||
           parse_owned(l, tags_lyrics(path)) || parse_owned(l, read_companion(path, "txt"));
}

int lyrics_at(const lyrics *l, double seconds)
{
    int lo = 0, hi = l->synced ? l->n : 0;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (l->v[mid].time <= seconds) lo = mid + 1;
        else hi = mid;
    }
    return lo - 1;
}
