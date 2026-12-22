#include "decoder.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "dr_flac.h"
#include "dr_mp3.h"
#include "dr_wav.h"
#include <opusfile.h>
#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"
void stb_vorbis_set_endless(stb_vorbis *f); /* in third_party/config */

#include "stream.h"

#define MAX_CHANNELS 32
#define MIX_FRAMES 1024
#define MP3_SEEK_POINTS 512

/* Splits an Ogg stream where a station begins a new song, because the decoders
 * for Vorbis and FLAC only know single songs. */
typedef struct {
    uint8_t head[27 + 255];
    size_t at, n;  /* part of `head` that has not been delivered */
    size_t body;   /* bytes of the page that follow */
    bool audio;    /* pages after the first one have been seen */
    bool next;     /* `head` belongs to the next song */
} ogg_splitter;

struct decoder {
    audio_info info;
    stream *net; /* NULL for files */
    ogg_splitter ogg;
    int64_t net_at; /* bytes that Vorbis has read of this song */
    int link;       /* song within an Opus stream */
    char title[256];
    union {
        drmp3 mp3;
        drflac *flac;
        drwav wav;
        OggOpusFile *opus;
        stb_vorbis *vorbis;
    } u;
    drmp3_seek_point *seek_points;
    float *mix; /* only allocated for more than two channels */
};

static const struct {
    const char *ext;
    audio_format format;
} extensions[] = {
    {"mp3", FMT_MP3},  {"opus", FMT_OPUS}, {"flac", FMT_FLAC}, {"ogg", FMT_VORBIS},
    {"oga", FMT_VORBIS}, {"wav", FMT_WAV}, {"wave", FMT_WAV},  {"aiff", FMT_WAV},
    {"aif", FMT_WAV},  {"w64", FMT_WAV},   {"mp2", FMT_MP3},
};

const char *format_name(audio_format f)
{
    static const char *const names[] = {"?", "MP3", "FLAC", "WAV", "Opus", "Vorbis"};
    return names[f];
}

static audio_format format_by_name(const char *name)
{
    const char *ext = path_ext(name);
    for (size_t i = 0; i < LEN(extensions); i++)
        if (!strcasecmp(ext, extensions[i].ext)) return extensions[i].format;
    return FMT_NONE;
}

bool format_is_audio_name(const char *name) { return format_by_name(name) != FMT_NONE; }

audio_format format_sniff(const char *path)
{
    unsigned char h[300] = {0};
    audio_format f = FMT_NONE;
    /* O_NONBLOCK keeps a FIFO from blocking the caller forever. */
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return f;
    struct stat st;
    ssize_t n = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ? pread(fd, h, sizeof h, 0) : 0;
    if (n < 4) {
        close(fd);
        return f;
    }
    if (!memcmp(h, "OggS", 4)) {
        const unsigned char *p = h + 27 + h[26];
        if (p + 8 <= h + n) {
            if (!memcmp(p, "OpusHead", 8)) f = FMT_OPUS;
            else if (!memcmp(p, "\x01vorbis", 7)) f = FMT_VORBIS;
            else if (!memcmp(p, "\x7f" "FLAC", 5)) f = FMT_FLAC;
        }
    } else if (!memcmp(h, "fLaC", 4)) {
        f = FMT_FLAC;
    } else if (!memcmp(h, "RIFF", 4) || !memcmp(h, "RIFX", 4) || !memcmp(h, "RF64", 4) ||
               !memcmp(h, "FORM", 4) || !memcmp(h, "riff", 4)) {
        f = FMT_WAV;
    } else if (!memcmp(h, "ID3", 3)) {
        /* Some taggers put ID3 in front of FLAC too. */
        off_t at = 10 + ((off_t)(h[6] & 0x7f) << 21 | (h[7] & 0x7f) << 14 | (h[8] & 0x7f) << 7 |
                         (h[9] & 0x7f));
        char m[4] = {0};
        f = pread(fd, m, 4, at) == 4 && !memcmp(m, "fLaC", 4) ? FMT_FLAC : FMT_MP3;
    } else if ((h[0] == 0xff && (h[1] & 0xe0) == 0xe0) || format_by_name(path) == FMT_MP3) {
        f = FMT_MP3;
    }
    close(fd);
    return f;
}

static uint64_t file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (uint64_t)st.st_size : 0;
}

/* ------------------------------------------------------------- streams --- */

static size_t net_full(stream *s, uint8_t *out, size_t n)
{
    size_t got = 0;
    for (size_t r; got < n && (r = stream_read(s, out + got, n - got)); got += r) {}
    return got;
}

static size_t ogg_read(decoder *d, uint8_t *out, size_t n)
{
    ogg_splitter *o = &d->ogg;
    if (o->next) return 0;
    if (o->at == o->n && !o->body) {
        size_t segments;
        if (net_full(d->net, o->head, 27) != 27 || memcmp(o->head, "OggS", 4)) return 0;
        segments = o->head[26];
        if (net_full(d->net, o->head + 27, segments) != segments) return 0;
        for (size_t i = 0; i < segments; i++) o->body += o->head[27 + i];
        o->at = 0;
        o->n = 27 + segments;
        if (!(o->head[5] & 2)) {
            o->audio = true;
        } else if (o->audio) {
            o->next = true;
            return 0;
        }
    }
    if (o->at < o->n) {
        n = MIN(n, o->n - o->at);
        memcpy(out, o->head + o->at, n);
        o->at += n;
        return n;
    }
    n = stream_read(d->net, out, MIN(n, o->body));
    o->body -= n;
    return n;
}

static size_t net_read(decoder *d, void *out, size_t n)
{
    size_t got = 0;
    bool ogg = d->ogg.n > 0;
    for (size_t r; got < n; got += r) {
        r = ogg ? ogg_read(d, (uint8_t *)out + got, n - got) : stream_read(d->net, (uint8_t *)out + got, n - got);
        if (!r) break;
    }
    return got;
}

static bool net_skip(decoder *d, int64_t n)
{
    char waste[4096];
    if (n < 0) return false;
    for (size_t r; n > 0; n -= (int64_t)r)
        if (!(r = net_read(d, waste, (size_t)MIN(n, (int64_t)sizeof waste)))) return false;
    return true;
}

static size_t mp3_read(void *d, void *out, size_t n) { return stream_read(((decoder *)d)->net, out, n); }
static size_t flac_read(void *d, void *out, size_t n) { return net_read(d, out, n); }

static drflac_bool32 flac_skip(void *d, int offset, drflac_seek_origin origin)
{
    return origin == DRFLAC_SEEK_CUR && net_skip(d, offset);
}

static int opus_read(void *d, unsigned char *out, int n)
{
    return (int)stream_read(((decoder *)d)->net, out, (size_t)n);
}

static ssize_t vorbis_read(void *cookie, char *out, size_t n)
{
    decoder *d = cookie;
    n = net_read(d, out, n);
    d->net_at += (int64_t)n;
    return (ssize_t)n;
}

/* stb_vorbis asks for the position and skips forward, but never goes back. */
static int vorbis_seek(void *cookie, off64_t *offset, int whence)
{
    decoder *d = cookie;
    int64_t to = whence == SEEK_CUR ? d->net_at + *offset : *offset;
    if (whence == SEEK_END || !net_skip(d, to - d->net_at)) return -1;
    d->net_at = *offset = to;
    return 0;
}

static void set_title(decoder *d, const char *artist, const char *title)
{
    bool both = artist && title && *artist && *title;
    snprintf(d->title, sizeof d->title, "%s%s%s", artist ? artist : "", both ? " - " : "", title ? title : "");
    for (char *c = d->title; *c; c++)
        if ((unsigned char)*c < ' ' || *c == 0x7f) *c = ' ';
}

/* Finds "KEY=value" in one comment. */
static void take_comment(const char *c, const char **artist, const char **title)
{
    if (!strncasecmp(c, "artist=", 7) && !*artist) *artist = c + 7;
    if (!strncasecmp(c, "title=", 6) && !*title) *title = c + 6;
}

static void flac_meta(void *user, drflac_metadata *m)
{
    if (m->type != DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT) return;
    drflac_vorbis_comment_iterator it;
    drflac_init_vorbis_comment_iterator(&it, m->data.vorbis_comment.commentCount, m->data.vorbis_comment.pComments);
    char *artist = NULL, *title = NULL;
    drflac_uint32 n;
    for (const char *c; (c = drflac_next_vorbis_comment(&it, &n));) {
        if (n > 7 && !strncasecmp(c, "artist=", 7) && !artist) artist = xstrndup(c + 7, n - 7);
        if (n > 6 && !strncasecmp(c, "title=", 6) && !title) title = xstrndup(c + 6, n - 6);
    }
    set_title(user, artist, title);
    free(artist);
    free(title);
}

static void opus_title(decoder *d)
{
    const OpusTags *t = op_tags(d->u.opus, -1);
    if (t) set_title(d, opus_tags_query(t, "ARTIST", 0), opus_tags_query(t, "TITLE", 0));
}

/* Opens the song that begins at the current position. */
static bool open_song(decoder *d, audio_format format, audio_info *in)
{
    d->title[0] = 0;
    if (format == FMT_FLAC) {
        d->u.flac = drflac_open_with_metadata(flac_read, flac_skip, NULL, flac_meta, d, NULL);
        if (!d->u.flac) return false;
        in->rate = d->u.flac->sampleRate;
        in->channels = d->u.flac->channels;
        return true;
    }
    const cookie_io_functions_t io = {.read = vorbis_read, .seek = vorbis_seek};
    d->net_at = 0;
    FILE *f = fopencookie(d, "rb", io);
    if (!f) return false;
    setvbuf(f, NULL, _IONBF, 0); /* or stdio would read ahead and seek back */
    int e = 0;
    d->u.vorbis = stb_vorbis_open_file_section(f, 1, &e, NULL, 0xffffffffu);
    if (!d->u.vorbis) return false; /* it has closed the file */
    stb_vorbis_set_endless(d->u.vorbis);
    stb_vorbis_info vi = stb_vorbis_get_info(d->u.vorbis);
    in->rate = vi.sample_rate;
    in->channels = (uint32_t)vi.channels;
    stb_vorbis_comment c = stb_vorbis_get_comment(d->u.vorbis);
    const char *artist = NULL, *title = NULL;
    for (int i = 0; i < c.comment_list_length; i++) take_comment(c.comment_list[i], &artist, &title);
    set_title(d, artist, title);
    return true;
}

/* Goes on with the next song of an Ogg stream. */
static bool next_song(decoder *d)
{
    if (!d->ogg.next) return false;
    d->ogg.next = d->ogg.audio = false;
    audio_format format = d->info.format;
    if (format == FMT_FLAC) drflac_close(d->u.flac);
    else stb_vorbis_close(d->u.vorbis);
    audio_info in = d->info;
    if (open_song(d, format, &in) && in.rate == d->info.rate && in.channels == d->info.channels) return true;
    /* Another sample rate: end here, so that the caller connects again. */
    if (format == FMT_FLAC && d->u.flac) drflac_close(d->u.flac);
    if (format == FMT_VORBIS && d->u.vorbis) stb_vorbis_close(d->u.vorbis);
    d->info.format = FMT_NONE;
    return false;
}

static audio_format sniff_stream(stream *s, const char **err)
{
    uint8_t h[300] = {0};
    size_t n = stream_peek(s, h, sizeof h);
    const char *type = stream_type(s);
    *err = "this station sends an unsupported format";
    if (n < 4) {
        *err = "the station sends no data";
    } else if (!memcmp(h, "OggS", 4)) {
        const uint8_t *p = h + 27 + h[26];
        if (p + 8 > h + n) return FMT_NONE;
        if (!memcmp(p, "OpusHead", 8)) return FMT_OPUS;
        if (!memcmp(p, "\x01vorbis", 7)) return FMT_VORBIS;
        if (!memcmp(p, "\x7f" "FLAC", 5)) return FMT_FLAC;
    } else if (!memcmp(h, "fLaC", 4)) {
        return FMT_FLAC;
    } else if (strstr(type, "aac") || !strcmp(type, "audio/mp4") || (h[0] == 0xff && (h[1] & 0xf6) == 0xf0)) {
        *err = "AAC stations are not supported";
    } else if (!memcmp(h, "ID3", 3) || (h[0] == 0xff && (h[1] & 0xe0) == 0xe0) || !strcmp(type, "audio/mpeg") ||
               !strcmp(type, "audio/mp3") || !strcmp(type, "audio/x-mpeg")) {
        return FMT_MP3; /* stations may begin in the middle of a frame */
    }
    return FMT_NONE;
}

static decoder *open_stream(const char *url, int cancel_fd, const char **err)
{
    stream *s = stream_open(url, cancel_fd, err);
    if (!s) return NULL;
    audio_info in = {.format = sniff_stream(s, err)};
    if (in.format == FMT_NONE) {
        stream_close(s);
        return NULL;
    }
    decoder *d = xcalloc(1, sizeof *d);
    bool ok = false;
    d->net = s;
    *err = "damaged data";
    if (in.format == FMT_MP3) {
        ok = drmp3_init(&d->u.mp3, mp3_read, NULL, NULL, NULL, d, NULL);
        in.rate = d->u.mp3.sampleRate;
        in.channels = d->u.mp3.channels;
    } else if (in.format == FMT_OPUS) {
        static const OpusFileCallbacks io = {opus_read, NULL, NULL, NULL};
        int e = 0;
        d->u.opus = op_open_callbacks(d, &io, NULL, 0, &e);
        ok = d->u.opus != NULL;
        in.rate = 48000;
        in.channels = ok ? (uint32_t)op_channel_count(d->u.opus, -1) : 0;
        if (ok) opus_title(d);
    } else {
        uint8_t h[4];
        /* Any number above zero makes net_read look for pages. */
        if (stream_peek(s, h, 4) == 4 && !memcmp(h, "OggS", 4)) d->ogg.at = d->ogg.n = 1;
        ok = open_song(d, in.format, &in);
    }
    in.kbps = stream_kbps(s);
    d->info = in;
    if (ok && in.rate >= 4000 && in.rate <= 768000 && in.channels && in.channels <= MAX_CHANNELS) {
        if (in.channels > 2 && in.format != FMT_OPUS) d->mix = xmalloc(sizeof(float) * MIX_FRAMES * in.channels);
        return d;
    }
    if (!ok) d->info.format = FMT_NONE; /* nothing to close */
    decoder_close(d);
    return NULL;
}

bool decoder_live(const decoder *d) { return d->net && stream_live(d->net); }
const char *decoder_station(const decoder *d) { return d->net ? stream_name(d->net) : ""; }

const char *decoder_title(const decoder *d)
{
    return d->net && d->info.format == FMT_MP3 ? stream_title(d->net) : d->title[0] || !d->net ? d->title : stream_title(d->net);
}

/* --------------------------------------------------------------- files --- */

decoder *decoder_open(const char *path, int cancel_fd, const char **err)
{
    if (path_is_url(path)) return open_stream(path, cancel_fd, err);
    audio_info in = {.format = format_sniff(path)};
    *err = "unsupported or damaged file";
    if (in.format == FMT_NONE) {
        if (access(path, R_OK)) *err = "cannot read file";
        return NULL;
    }
    decoder *d = xcalloc(1, sizeof *d);
    bool ok = false;

    switch (in.format) {
    case FMT_MP3:
        ok = drmp3_init_file(&d->u.mp3, path, NULL);
        if (ok) {
            in.rate = d->u.mp3.sampleRate;
            in.channels = d->u.mp3.channels;
            /* Instant with a Xing/Info header, otherwise scans frame headers. */
            in.frames = drmp3_get_pcm_frame_count(&d->u.mp3);
        }
        break;
    case FMT_FLAC:
        d->u.flac = drflac_open_file(path, NULL);
        ok = d->u.flac != NULL;
        if (ok) {
            in.rate = d->u.flac->sampleRate;
            in.channels = d->u.flac->channels;
            in.frames = d->u.flac->totalPCMFrameCount;
        }
        break;
    case FMT_WAV:
        ok = drwav_init_file(&d->u.wav, path, NULL);
        if (ok) {
            in.rate = d->u.wav.sampleRate;
            in.channels = d->u.wav.channels;
            in.frames = d->u.wav.totalPCMFrameCount;
        }
        break;
    case FMT_OPUS: {
        int e = 0;
        d->u.opus = op_open_file(path, &e);
        ok = d->u.opus != NULL;
        if (ok) {
            ogg_int64_t total = op_pcm_total(d->u.opus, -1);
            in.rate = 48000; /* Opus always decodes at 48 kHz */
            in.channels = (uint32_t)op_channel_count(d->u.opus, -1);
            in.frames = total > 0 ? (uint64_t)total : 0;
        }
        break;
    }
    case FMT_VORBIS: {
        int e = 0;
        d->u.vorbis = stb_vorbis_open_filename(path, &e, NULL);
        ok = d->u.vorbis != NULL;
        if (ok) {
            stb_vorbis_info vi = stb_vorbis_get_info(d->u.vorbis);
            in.rate = vi.sample_rate;
            in.channels = (uint32_t)vi.channels;
            in.frames = stb_vorbis_stream_length_in_samples(d->u.vorbis);
            if (in.frames == 0xffffffffu) in.frames = 0;
        }
        break;
    }
    case FMT_NONE: break;
    }

    d->info = in;
    if (!ok) {
        free(d);
        return NULL;
    }
    if (in.rate < 4000 || in.rate > 768000 || !in.channels || in.channels > MAX_CHANNELS) {
        decoder_close(d);
        *err = "unsupported sample rate or channel layout";
        return NULL;
    }
    if (in.frames)
        d->info.kbps = (uint32_t)((double)file_size(path) * 8.0 * in.rate / (double)in.frames / 1000.0 + 0.5);
    if (in.channels > 2 && in.format != FMT_OPUS) /* opusfile downmixes itself */
        d->mix = xmalloc(sizeof(float) * MIX_FRAMES * in.channels);
    return d;
}

void decoder_close(decoder *d)
{
    if (!d) return;
    switch (d->info.format) {
    case FMT_MP3: drmp3_uninit(&d->u.mp3); break;
    case FMT_FLAC: drflac_close(d->u.flac); break;
    case FMT_WAV: drwav_uninit(&d->u.wav); break;
    case FMT_OPUS: op_free(d->u.opus); break;
    case FMT_VORBIS: stb_vorbis_close(d->u.vorbis); break;
    case FMT_NONE: break;
    }
    stream_close(d->net);
    free(d->seek_points);
    free(d->mix);
    free(d);
}

const audio_info *decoder_info(const decoder *d) { return &d->info; }

static size_t read_native(decoder *d, float *out, size_t frames)
{
    switch (d->info.format) {
    case FMT_MP3: return drmp3_read_pcm_frames_f32(&d->u.mp3, frames, out);
    case FMT_FLAC: return drflac_read_pcm_frames_f32(d->u.flac, frames, out);
    case FMT_VORBIS: {
        int ch = (int)d->info.channels;
        int n = stb_vorbis_get_samples_float_interleaved(d->u.vorbis, ch, out,
                                                         (int)MIN(frames, (size_t)1 << 16) * ch);
        return n > 0 ? (size_t)n : 0;
    }
    default: return drwav_read_pcm_frames_f32(&d->u.wav, frames, out);
    }
}

/*
 * Downmix weights for WAVE channel order, indexed by channel count - 3.
 * Centre and surrounds are attenuated by 3 dB, the LFE channel is dropped.
 */
#define C 0.7071f
static const float downmix[6][8][2] = {
    {{1, 0}, {0, 1}, {C, C}},                                           /* L R C */
    {{1, 0}, {0, 1}, {C, 0}, {0, C}},                                   /* quad */
    {{1, 0}, {0, 1}, {C, C}, {C, 0}, {0, C}},                           /* 5.0 */
    {{1, 0}, {0, 1}, {C, C}, {0, 0}, {C, 0}, {0, C}},                   /* 5.1 */
    {{1, 0}, {0, 1}, {C, C}, {0, 0}, {.5f, .5f}, {C, 0}, {0, C}},       /* 6.1 */
    {{1, 0}, {0, 1}, {C, C}, {0, 0}, {C, 0}, {0, C}, {C, 0}, {0, C}},   /* 7.1 */
};
#undef C

/* Vorbis orders channels differently: position in the file per WAVE channel. */
static const uint8_t vorbis_order[6][8] = {
    {0, 2, 1},          {0, 1, 2, 3},          {0, 2, 1, 3, 4},
    {0, 2, 1, 5, 3, 4}, {0, 2, 1, 6, 5, 3, 4}, {0, 2, 1, 7, 5, 6, 3, 4},
};

static size_t read_downmixed(decoder *d, float *out, size_t frames)
{
    uint32_t ch = d->info.channels;
    size_t done = 0;
    float w[8][2] = {{0}}; /* weights in file order */
    for (uint32_t c = 0; ch <= 8 && c < ch; c++) {
        uint32_t at = d->info.format == FMT_VORBIS ? vorbis_order[ch - 3][c] : c;
        w[at][0] = downmix[ch - 3][c][0];
        w[at][1] = downmix[ch - 3][c][1];
    }
    while (done < frames) {
        size_t n = read_native(d, d->mix, MIN(frames - done, (size_t)MIX_FRAMES));
        if (!n) break;
        const float *in = d->mix;
        if (ch <= 8) {
            float sum = 0;
            for (uint32_t c = 0; c < ch; c++) sum += w[c][0];
            float norm = 1.0f / sum;
            for (size_t i = 0; i < n; i++, in += ch) {
                float l = 0, r = 0;
                for (uint32_t c = 0; c < ch; c++) {
                    l += in[c] * w[c][0];
                    r += in[c] * w[c][1];
                }
                out[(done + i) * 2] = l * norm;
                out[(done + i) * 2 + 1] = r * norm;
            }
        } else {
            for (size_t i = 0; i < n; i++, in += ch) {
                out[(done + i) * 2] = in[0];
                out[(done + i) * 2 + 1] = in[1];
            }
        }
        done += n;
    }
    return done;
}

size_t decoder_read(decoder *d, float *out, size_t frames)
{
    if (d->info.format == FMT_NONE) return 0;
    if (d->info.format == FMT_OPUS) {
        for (int holes = 0; holes < 64; holes++) {
            int n = op_read_float_stereo(d->u.opus, out, (int)MIN(frames * 2, (size_t)1 << 20));
            if (d->net && n > 0 && op_current_link(d->u.opus) != d->link) {
                d->link = op_current_link(d->u.opus);
                opus_title(d);
            }
            if (n >= 0) return (size_t)n;
            if (n != OP_HOLE) return 0; /* a hole only means lost data; go on */
        }
        return 0;
    }
    size_t n = d->mix ? read_downmixed(d, out, frames) : read_native(d, out, frames);
    if (!n && d->net && next_song(d)) return decoder_read(d, out, frames);
    if (d->mix) return n;
    if (d->info.channels == 1) /* expand in place, back to front */
        for (size_t i = n; i-- > 0;) out[i * 2] = out[i * 2 + 1] = out[i];
    return n;
}

bool decoder_seek(decoder *d, uint64_t frame)
{
    if (d->net) return false;
    if (d->info.frames && frame >= d->info.frames) frame = d->info.frames - 1;
    switch (d->info.format) {
    case FMT_MP3:
        /* MP3 has no index. Building one on the first seek makes every later
         * seek cheap, even in recordings that are hours long. */
        if (!d->seek_points && d->info.frames / d->info.rate > 60) {
            uint32_t n = MP3_SEEK_POINTS;
            d->seek_points = xcalloc(n, sizeof *d->seek_points);
            /* The scan returns to the current frame by decoding up to it, so
             * rewind first: we are about to move away anyway. */
            drmp3_seek_to_pcm_frame(&d->u.mp3, 0);
            if (drmp3_calculate_seek_points(&d->u.mp3, &n, d->seek_points) && n)
                drmp3_bind_seek_table(&d->u.mp3, n, d->seek_points);
        }
        return drmp3_seek_to_pcm_frame(&d->u.mp3, frame);
    case FMT_FLAC: return drflac_seek_to_pcm_frame(d->u.flac, frame);
    case FMT_WAV: return drwav_seek_to_pcm_frame(&d->u.wav, frame);
    case FMT_OPUS: return op_pcm_seek(d->u.opus, (ogg_int64_t)frame) == 0;
    case FMT_VORBIS:
        if (!frame) return stb_vorbis_seek_start(d->u.vorbis);
        return stb_vorbis_seek(d->u.vorbis, (unsigned)frame);
    case FMT_NONE: break;
    }
    return false;
}
