#include "tags.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "decoder.h"
#include "dr_flac.h"
#include "dr_mp3.h"
#include "dr_wav.h"
#include <opusfile.h>
#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"

#define MAX_TEXT 1024 /* longest tag value kept, in bytes */
#define MAX_LYRICS ((size_t)128 << 10)

void tags_free(tags *t)
{
    free(t->title);
    free(t->artist);
    free(t->album);
    free(t->album_artist);
    free(t->lyrics);
    *t = (tags){0};
}

/* Stores a UTF-8 value, trimmed; the first non-empty value wins. */
static void set_text(char **dst, const char *s, size_t n)
{
    if (*dst) return;
    const char *end = memchr(s, 0, n);
    if (end) n = (size_t)(end - s);
    while (n && (unsigned char)s[0] <= ' ') s++, n--;
    while (n && (unsigned char)s[n - 1] <= ' ') n--;
    if (!n) return;
    if (n > MAX_TEXT) {
        n = MAX_TEXT;
        while (n && ((unsigned char)s[n] & 0xc0) == 0x80) n--;
    }
    *dst = xstrndup(s, n);
}

/* Stores the number that a value such as "3/12" or "2021-05-28" begins with. */
static void set_number(int *dst, const char *s, size_t n)
{
    char num[12] = {0};
    memcpy(num, s, MIN(n, sizeof num - 1));
    if (!*dst) *dst = (int)CLAMP(strtol(num, NULL, 10), 0L, 99999L);
}

/* -------------------------------------------------------------- lyrics --- */

/* True if any line starts with a time such as "[01:23". */
static bool has_stamps(const char *s, size_t n)
{
    for (const char *p = s, *end = s + n; (p = memchr(p, '[', (size_t)(end - p))); p++)
        for (const char *q = p + 1; q < end && q < p + 5; q++) {
            if (*q == ':' && q > p + 1) return true;
            if (*q < '0' || *q > '9') break;
        }
    return false;
}

/* Lyrics with times win over plain ones, otherwise the first ones are kept. */
static void set_lyrics(tags *t, const char *s, size_t n)
{
    n = MIN(n, MAX_LYRICS);
    bool synced = n && has_stamps(s, n);
    if (!t->want_lyrics || !n || (t->lyrics && (t->lyrics_synced || !synced))) return;
    free(t->lyrics);
    t->lyrics = xstrndup(s, n);
    t->lyrics_synced = synced;
}

static bool is_lyrics_key(const char *key, size_t n)
{
    static const char *const names[] = {"LYRICS", "SYNCEDLYRICS", "UNSYNCEDLYRICS", "UNSYNCED LYRICS"};
    for (size_t i = 0; i < LEN(names); i++)
        if (n == strlen(names[i]) && !strncasecmp(key, names[i], n)) return true;
    return false;
}

/* ------------------------------------------------------------ loudness --- */

float loudness_db(const loudness *l, gain_mode mode)
{
    if (mode == GAIN_OFF || (!l->has_track && !l->has_album)) return 0;
    bool album = mode == GAIN_ALBUM ? l->has_album : !l->has_track;
    float gain = album ? l->album_gain : l->track_gain, peak = album ? l->album_peak : l->track_peak;
    return MIN(gain, peak > 0 ? -20.0f * log10f(peak) : 0.0f);
}

/* Handles the textual ReplayGain tags shared by all formats and the R128 tags
 * of Opus. Returns false if the key is neither. */
static bool loudness_tag(loudness *l, const char *key, size_t klen, const char *val, size_t vlen)
{
#define KEY(k) (klen == sizeof(k) - 1 && !strncasecmp(key, k, klen))
    bool r128 = KEY("R128_TRACK_GAIN") || KEY("R128_ALBUM_GAIN");
    bool album = KEY("REPLAYGAIN_ALBUM_GAIN") || KEY("REPLAYGAIN_ALBUM_PEAK") || KEY("R128_ALBUM_GAIN");
    bool peak = KEY("REPLAYGAIN_TRACK_PEAK") || KEY("REPLAYGAIN_ALBUM_PEAK");
    if (!r128 && !album && !peak && !KEY("REPLAYGAIN_TRACK_GAIN")) return false;
#undef KEY
    char num[32] = {0}, *end;
    memcpy(num, val, MIN(vlen, sizeof num - 1));
    float v = strtof(num, &end);
    if (end == num || !isfinite(v)) return true;
    if (peak) {
        if (v > 0 && v < 100) *(album ? &l->album_peak : &l->track_peak) = v;
        return true;
    }
    /* Q7.8 fixed point relative to -23 LUFS; ReplayGain aims at -18 LUFS. */
    if (r128) v = v / 256.0f + 5.0f;
    if (fabsf(v) > 60) return true;
    *(album ? &l->album_gain : &l->track_gain) = v;
    *(album ? &l->has_album : &l->has_track) = true;
    return true;
}

/* ----------------------------------------------------- Vorbis comments --- */

static void vorbis_comment(tags *t, const char *s, size_t n)
{
    const char *eq = memchr(s, '=', n);
    if (!eq) return;
    size_t klen = (size_t)(eq - s), vlen = n - klen - 1;
#define KEY(k) (klen == sizeof(k) - 1 && !strncasecmp(s, k, klen))
    if (KEY("TITLE")) set_text(&t->title, eq + 1, vlen);
    else if (KEY("ARTIST")) set_text(&t->artist, eq + 1, vlen);
    else if (KEY("ALBUM")) set_text(&t->album, eq + 1, vlen);
    else if (KEY("ALBUMARTIST") || KEY("ALBUM ARTIST")) set_text(&t->album_artist, eq + 1, vlen);
    else if (KEY("TRACKNUMBER")) set_number(&t->track, eq + 1, vlen);
    else if (KEY("DISCNUMBER")) set_number(&t->disc, eq + 1, vlen);
    else if (KEY("DATE") || KEY("YEAR")) set_number(&t->year, eq + 1, vlen);
    else if (is_lyrics_key(s, klen)) set_lyrics(t, eq + 1, vlen);
    else loudness_tag(&t->loud, s, klen, eq + 1, vlen);
#undef KEY
}

static void flac_meta(void *user, drflac_metadata *m)
{
    tags *t = user;
    if (m->type != DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT) return;
    drflac_vorbis_comment_iterator it;
    drflac_init_vorbis_comment_iterator(&it, m->data.vorbis_comment.commentCount,
                                            m->data.vorbis_comment.pComments);
    uint32_t len;
    const char *s;
    while ((s = drflac_next_vorbis_comment(&it, &len))) vorbis_comment(t, s, len);
}

/* ----------------------------------------------------------------- ID3 --- */

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t syncsafe(const uint8_t *p)
{
    return (uint32_t)(p[0] & 0x7f) << 21 | (uint32_t)(p[1] & 0x7f) << 14 |
           (uint32_t)(p[2] & 0x7f) << 7 | (p[3] & 0x7f);
}

/* Converts Latin-1 bytes to UTF-8. Text that already is valid UTF-8 with
 * multi-byte sequences is kept, as many files are mislabelled that way. */
static char *latin1_to_utf8(const uint8_t *s, size_t n)
{
    char *raw = xstrndup((const char *)s, n);
    bool valid = true;
    for (const char *p = raw; *p;)
        if (utf8_next(&p) == 0xfffd) valid = false;
    if (valid) return raw;
    char *out = xmalloc(strlen(raw) * 2 + 1), *o = out;
    for (const char *p = raw; *p; p++) o += utf8_put(o, (unsigned char)*p);
    *o = 0;
    free(raw);
    return out;
}

static char *utf16_to_utf8(const uint8_t *s, size_t n, bool big)
{
    if (n >= 2 && ((s[0] == 0xff && s[1] == 0xfe) || (s[0] == 0xfe && s[1] == 0xff))) {
        big = s[0] == 0xfe;
        s += 2;
        n -= 2;
    }
    char *out = xmalloc(n / 2 * 3 + 4), *o = out;
    for (size_t i = 0; i + 1 < n; i += 2) {
        uint32_t c = big ? (uint32_t)s[i] << 8 | s[i + 1] : (uint32_t)s[i + 1] << 8 | s[i];
        if (!c) break;
        if (c >= 0xd800 && c < 0xdc00 && i + 3 < n) {
            uint32_t lo = big ? (uint32_t)s[i + 2] << 8 | s[i + 3] : (uint32_t)s[i + 3] << 8 | s[i + 2];
            if (lo >= 0xdc00 && lo < 0xe000) {
                c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00);
                i += 2;
            }
        }
        if (c >= 0xd800 && c < 0xe000) c = 0xfffd;
        o += utf8_put(o, c);
    }
    *o = 0;
    return out;
}

static char *id3_text(int encoding, const uint8_t *p, size_t n)
{
    switch (encoding) {
    case 1: return utf16_to_utf8(p, n, false);
    case 2: return utf16_to_utf8(p, n, true);
    case 3: return xstrndup((const char *)p, n);
    default: return latin1_to_utf8(p, n);
    }
}

/* Length of a terminated string and its terminator; n + 1 if it has none. */
static size_t id3_string(int encoding, const uint8_t *p, size_t n)
{
    bool wide = encoding == 1 || encoding == 2;
    size_t step = wide ? 2 : 1, i = 0;
    while (i + step <= n && (p[i] || (wide && p[i + 1]))) i += step;
    return i + step <= n ? i + step : n + 1;
}

/* TXXX: a description, a terminator and a value. */
static void id3_user_text(tags *t, const uint8_t *p, size_t n)
{
    size_t k = id3_string(p[0], p + 1, n - 1);
    if (k > n - 1) return;
    char *key = id3_text(p[0], p + 1, k), *val = id3_text(p[0], p + 1 + k, MIN(n - 1 - k, t->want_lyrics ? MAX_LYRICS : MAX_TEXT));
    if (is_lyrics_key(key, strlen(key))) set_lyrics(t, val, strlen(val));
    else loudness_tag(&t->loud, key, strlen(key), val, strlen(val));
    free(key);
    free(val);
}

/* USLT: language, description and the text. */
static void id3_plain_lyrics(tags *t, const uint8_t *p, size_t n)
{
    if (n < 5) return;
    size_t k = 4 + id3_string(p[0], p + 4, n - 4);
    if (k >= n) return;
    char *s = id3_text(p[0], p + k, MIN(n - k, MAX_LYRICS * 2));
    set_lyrics(t, s, strlen(s));
    free(s);
}

/* SYLT: strings with times, either whole lines or syllables of which the
 * first one of a line begins with a line feed. Turned into LRC. */
static void id3_synced_lyrics(tags *t, const uint8_t *p, size_t n)
{
    if (n < 7 || p[4] != 2 || (p[5] != 1 && p[5] != 2)) return; /* milliseconds; lyrics or transcription */
    int enc = p[0];
    size_t head = 6 + id3_string(enc, p + 6, n - 6);
    bool syllables = false;
    buf out = {0};
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = head; i < n && out.n < MAX_LYRICS;) {
            size_t len = id3_string(enc, p + i, n - i);
            if (len + 4 > n - i) break;
            uint32_t ms = be32(p + i + len);
            char *s = id3_text(enc, p + i, len);
            const char *word = s + strspn(s, "\r\n");
            if (!pass) {
                syllables |= word > s;
            } else {
                if (!syllables || word > s || !out.n)
                    buf_printf(&out, "%s[%02u:%02u.%03u]", out.n ? "\n" : "", ms / 60000, ms / 1000 % 60, ms % 1000);
                buf_add(&out, word, strcspn(word, "\r\n"));
            }
            free(s);
            i += len + 4;
        }
    }
    if (out.n) set_lyrics(t, out.p, out.n);
    free(out.p);
}

static void id3_frame(tags *t, const char *id, const uint8_t *p, size_t n)
{
    if (n < 2) return;
#define ID(v2, v3) (!strcmp(id, v2) || !strcmp(id, v3))
    if (ID("TXX", "TXXX")) {
        id3_user_text(t, p, n);
        return;
    }
    if (ID("ULT", "USLT") || ID("SLT", "SYLT")) {
        if (t->want_lyrics) (id[0] == 'U' ? id3_plain_lyrics : id3_synced_lyrics)(t, p, n);
        return;
    }
    char **text = ID("TT2", "TIT2")   ? &t->title
                  : ID("TP1", "TPE1") ? &t->artist
                  : ID("TAL", "TALB") ? &t->album
                  : ID("TP2", "TPE2") ? &t->album_artist
                                      : NULL;
    int *number = ID("TRK", "TRCK")                        ? &t->track
                  : ID("TPA", "TPOS")                      ? &t->disc
                  : ID("TYE", "TYER") || ID("TYE", "TDRC") ? &t->year
                                                           : NULL;
#undef ID
    if (!text && !number) return;
    n = MIN(n, (size_t)MAX_TEXT * 4);
    char *s = id3_text(p[0], p + 1, n - 1);
    if (text) set_text(text, s, strlen(s));
    else set_number(number, s, strlen(s));
    free(s);
}

static size_t unsync(uint8_t *p, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        p[o++] = p[i];
        if (p[i] == 0xff && i + 1 < n && p[i + 1] == 0) i++;
    }
    return o;
}

static void id3v2(tags *t, uint8_t *p, size_t n, int ver, int flags)
{
    if ((flags & 0x80) && ver < 4) n = unsync(p, n);
    size_t i = 0;
    if ((flags & 0x40) && ver >= 3 && n >= 4) { /* extended header */
        size_t skip = ver == 4 ? syncsafe(p) : (size_t)be32(p) + 4;
        if (skip > n) return;
        i = skip;
    }
    size_t head = ver == 2 ? 6 : 10;
    while (i + head <= n && p[i]) {
        char id[5] = {0};
        memcpy(id, p + i, ver == 2 ? 3 : 4);
        size_t len = ver == 2   ? (size_t)p[i + 3] << 16 | (size_t)p[i + 4] << 8 | p[i + 5]
                     : ver == 4 ? syncsafe(p + i + 4)
                                : be32(p + i + 4);
        int fl = ver == 2 ? 0 : p[i + 9];
        i += head;
        if (len > n - i) return;
        uint8_t *body = p + i;
        size_t blen = len;
        i += len;
        if (ver == 3 && (fl & 0xc0)) continue; /* compressed or encrypted */
        if (ver == 4) {
            if (fl & 0x0c) continue;
            if ((fl & 0x01) && blen >= 4) body += 4, blen -= 4; /* length indicator */
            if (fl & 0x02) blen = unsync(body, blen);
        }
        id3_frame(t, id, body, blen);
    }
}

static void id3v1(tags *t, FILE *f)
{
    uint8_t b[128];
    if (fseek(f, -128, SEEK_END) || fread(b, 1, 128, f) != 128 || memcmp(b, "TAG", 3)) return;
    char *s = latin1_to_utf8(b + 3, strnlen((char *)b + 3, 30));
    set_text(&t->title, s, strlen(s));
    free(s);
    s = latin1_to_utf8(b + 33, strnlen((char *)b + 33, 30));
    set_text(&t->artist, s, strlen(s));
    free(s);
    s = latin1_to_utf8(b + 63, strnlen((char *)b + 63, 30));
    set_text(&t->album, s, strlen(s));
    free(s);
    set_number(&t->year, (char *)b + 93, 4);
    if (!t->track && !b[125]) t->track = b[126];
}

char *text_to_utf8(const uint8_t *s, size_t n)
{
    if (n >= 2 && ((s[0] == 0xff && s[1] == 0xfe) || (s[0] == 0xfe && s[1] == 0xff))) return utf16_to_utf8(s, n, false);
    if (n >= 3 && !memcmp(s, "\xef\xbb\xbf", 3)) s += 3, n -= 3;
    return latin1_to_utf8(s, n);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

/* MP3Gain and others store loudness in an APEv2 tag at the end of the file,
 * possibly followed by an ID3v1 tag. It may also hold lyrics. */
static void ape(tags *t, FILE *f)
{
    uint8_t h[32];
    for (int tail = 0; tail <= 128; tail += 128) {
        if (fseek(f, -32 - tail, SEEK_END) || fread(h, 1, 32, f) != 32) return;
        if (memcmp(h, "APETAGEX", 8)) continue;
        uint32_t size = le32(h + 12); /* items and footer, without the header */
        if (size < 32 || size > 1u << 20 || fseek(f, -(long)size - tail, SEEK_END)) return;
        size_t n = size - 32;
        char *p = xmalloc(n + 1);
        n = fread(p, 1, n, f);
        p[n] = 0;
        for (size_t i = 0; i + 8 < n;) {
            uint32_t len = le32((uint8_t *)p + i);
            const char *key = p + i + 8;
            size_t klen = strlen(key), at = i + 8 + klen + 1;
            if (at > n || len > n - at) break;
            if (is_lyrics_key(key, klen)) set_lyrics(t, p + at, len);
            else loudness_tag(&t->loud, key, klen, p + at, len);
            i = at + len;
        }
        free(p);
        return;
    }
}

typedef struct {
    int kbps, rate, samples, size, side; /* side: offset of a Xing header */
} mp3_header;

static bool mp3_parse(const uint8_t *h, mp3_header *o)
{
    static const uint16_t rates[2][3][16] = {
        /* MPEG-1, layers I, II, III */
        {{0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
         {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},
         {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320}},
        /* MPEG-2 and 2.5 */
        {{0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},
         {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160},
         {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160}},
    };
    static const int hz[3] = {44100, 48000, 32000};
    if (h[0] != 0xff || (h[1] & 0xe0) != 0xe0) return false;
    int ver = h[1] >> 3 & 3, layer = 4 - (h[1] >> 1 & 3), br = h[2] >> 4, sr = h[2] >> 2 & 3;
    if (ver == 1 || layer == 4 || !br || br == 15 || sr == 3) return false;
    bool lsf = ver != 3, mono = h[3] >> 6 == 3;
    o->kbps = rates[lsf][layer - 1][br];
    o->rate = hz[sr] >> (ver == 3 ? 0 : ver == 2 ? 1 : 2);
    o->samples = layer == 1 ? 384 : layer == 3 && lsf ? 576 : 1152;
    int pad = h[2] >> 1 & 1;
    o->size = layer == 1 ? (12000 * o->kbps / o->rate + pad) * 4 : o->samples / 8 * 1000 * o->kbps / o->rate + pad;
    o->side = 4 + (lsf ? (mono ? 9 : 17) : (mono ? 17 : 32));
    return o->size > 4;
}

static void read_mp3(const char *path, tags *t)
{
    FILE *f = fopen(path, "rbe");
    if (!f) return;
    uint8_t h[10];
    long start = 0;
    if (fread(h, 1, 10, f) == 10 && !memcmp(h, "ID3", 3) && h[3] >= 2 && h[3] <= 4) {
        uint32_t n = syncsafe(h + 6);
        start = 10 + (long)n + (h[3] == 4 && (h[5] & 0x10) ? 10 : 0);
        /* Text frames precede cover art in practice, but lyrics may follow. */
        size_t want = MIN(n, t->want_lyrics ? 32u << 20 : 1u << 20);
        uint8_t *p = xmalloc(want);
        size_t got = fread(p, 1, want, f);
        id3v2(t, p, got, h[3], h[5]);
        free(p);
    }
    if (!t->title || !t->artist) id3v1(t, f);
    if ((!t->loud.has_track && !t->loud.has_album) || (t->want_lyrics && !t->lyrics)) ape(t, f);

    uint8_t b[8192];
    struct stat st;
    size_t n = fseek(f, start, SEEK_SET) ? 0 : fread(b, 1, sizeof b, f);
    double bytes = fstat(fileno(f), &st) == 0 && st.st_size > start ? (double)(st.st_size - start) : 0;
    for (size_t i = 0; i + 200 < n; i++) {
        mp3_header m, next;
        if (!mp3_parse(b + i, &m)) continue;
        size_t after = i + (size_t)m.size;
        if (after + 4 <= n && !mp3_parse(b + after, &next)) continue;
        t->playable = true;
        const uint8_t *x = b + i + m.side;
        if ((!memcmp(x, "Xing", 4) || !memcmp(x, "Info", 4)) && (x[7] & 1))
            t->duration = (float)((double)be32(x + 8) * m.samples / m.rate);
        else if (!memcmp(b + i + 36, "VBRI", 4))
            t->duration = (float)((double)be32(b + i + 36 + 14) * m.samples / m.rate);
        else t->duration = (float)(bytes * 8.0 / (m.kbps * 1000.0));
        break;
    }
    fclose(f);
}

/* ------------------------------------------------------- other formats --- */

static void read_opus(const char *path, tags *t)
{
    int err;
    OggOpusFile *of = op_open_file(path, &err);
    if (!of) return;
    t->playable = true;
    ogg_int64_t total = op_pcm_total(of, -1);
    if (total > 0) t->duration = (float)((double)total / 48000.0);
    const OpusTags *ot = op_tags(of, -1);
    for (int i = 0; ot && i < ot->comments; i++)
        vorbis_comment(t, ot->user_comments[i], (size_t)ot->comment_lengths[i]);
    op_free(of);
}

static void read_vorbis(const char *path, tags *t)
{
    int err;
    stb_vorbis *v = stb_vorbis_open_filename(path, &err, NULL);
    if (!v) return;
    t->playable = true;
    t->duration = stb_vorbis_stream_length_in_seconds(v);
    stb_vorbis_comment c = stb_vorbis_get_comment(v);
    for (int i = 0; i < c.comment_list_length; i++)
        vorbis_comment(t, c.comment_list[i], strlen(c.comment_list[i]));
    stb_vorbis_close(v);
}

static void read_flac(const char *path, tags *t)
{
    drflac *fl = drflac_open_file_with_metadata(path, flac_meta, t, NULL);
    if (!fl) return;
    t->playable = true;
    if (fl->sampleRate) t->duration = (float)((double)fl->totalPCMFrameCount / fl->sampleRate);
    drflac_close(fl);
}

static void read_wav(const char *path, tags *t)
{
    drwav w;
    if (!drwav_init_file_with_metadata(&w, path, 0, NULL)) return;
    t->playable = true;
    if (w.sampleRate) t->duration = (float)((double)w.totalPCMFrameCount / w.sampleRate);
    for (uint32_t i = 0; i < w.metadataCount; i++) {
        const drwav_metadata *m = &w.pMetadata[i];
        char **dst = m->type == drwav_metadata_type_list_info_title    ? &t->title
                     : m->type == drwav_metadata_type_list_info_artist ? &t->artist
                     : m->type == drwav_metadata_type_list_info_album  ? &t->album
                                                                           : NULL;
        if (!dst || !m->data.infoText.pString) continue;
        char *s = latin1_to_utf8((const uint8_t *)m->data.infoText.pString, m->data.infoText.stringLength);
        set_text(dst, s, strlen(s));
        free(s);
    }
    drwav_uninit(&w);
}

static void read_any(const char *path, tags *t)
{
    switch (format_sniff(path)) {
    case FMT_MP3: read_mp3(path, t); break;
    case FMT_OPUS: read_opus(path, t); break;
    case FMT_VORBIS: read_vorbis(path, t); break;
    case FMT_FLAC: read_flac(path, t); break;
    case FMT_WAV: read_wav(path, t); break;
    case FMT_NONE: break;
    }
    if (!(t->duration > 0 && t->duration < 1e7f)) t->duration = 0;
}

void tags_read(const char *path, tags *t)
{
    *t = (tags){0};
    read_any(path, t);
}

char *tags_lyrics(const char *path)
{
    tags t = {.want_lyrics = true};
    read_any(path, &t);
    char *s = t.lyrics;
    t.lyrics = NULL;
    tags_free(&t);
    return s;
}
