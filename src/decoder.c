#include "decoder.h"

#include <fcntl.h>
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

#define MAX_CHANNELS 32
#define MIX_FRAMES 1024
#define MP3_SEEK_POINTS 512

struct decoder {
    audio_info info;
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

decoder *decoder_open(const char *path, const char **err)
{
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
    if (d->info.format == FMT_OPUS) {
        for (int holes = 0; holes < 64; holes++) {
            int n = op_read_float_stereo(d->u.opus, out, (int)MIN(frames * 2, (size_t)1 << 20));
            if (n >= 0) return (size_t)n;
            if (n != OP_HOLE) return 0; /* a hole only means lost data; go on */
        }
        return 0;
    }
    if (d->mix) return read_downmixed(d, out, frames);
    size_t n = read_native(d, out, frames);
    if (d->info.channels == 1) /* expand in place, back to front */
        for (size_t i = n; i-- > 0;) out[i * 2] = out[i * 2 + 1] = out[i];
    return n;
}

bool decoder_seek(decoder *d, uint64_t frame)
{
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
