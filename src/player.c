#include "player.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include "miniaudio_config.h"
#include "output.h"
#include "stream.h"

#define RING_FRAMES ((uint64_t)1 << 18) /* 5.4 s at 48 kHz */
#define RING_MASK (RING_FRAMES - 1)
#define HISTORY_FRAMES ((uint64_t)1 << 15) /* kept behind the reader for the visualizer */
#define CHUNK_FRAMES 4096
#define RAMP_SECONDS 0.010f /* fades that hide clicks on pause, seek and volume */
#define TAIL_FRAMES 256
#define PERIOD_MS 40
#define PERIODS 3
#define IDLE_NS 1500000000u /* pause length after which the device is closed */
#define MAX_SEGMENTS 16
#define MAX_ERRORS 8
#define EQ_NEW 4 /* flags a filter that the callback has not picked up */
#define PREBUFFER_MS 1500 /* of a station, before it becomes audible */
#define LOOK_NS 2000000000u  /* how often an output that is not there is looked for */
#define WATCH_MS 500         /* how often a chosen output is watched while playing */
#define QUIET_NS 1000000000u /* it may have gone if it asks for nothing this long */
#define STUCK_NS 3000000000u /* and is opened again after this, even if it is there */

/* What the tags say about a track, as far as it affects playback. */
typedef struct {
    loudness loud;
    char *album;
    int number;
} track_meta;

/* One contiguous run of a track inside the ring buffer. */
typedef struct {
    uint64_t start; /* ring position of its first frame */
    uint64_t base;  /* frame number inside the track */
    uint32_t id;
    uint32_t serial; /* survives seeking, differs when a track repeats */
    char *path;
    audio_info info;
    loudness loud;
    bool leveled;
    float gain_db;
    bool faded; /* begins underneath the end of the previous track */
    char *station, *title; /* only for stations; every song is a segment */
} segment;

typedef struct {
    uint32_t id;
    char msg[160];
} error_entry;

/*
 * Positions are 64-bit frame counters that only ever grow; the ring index is
 * the counter modulo its size. The decoder thread owns `wr` and `skip`, the
 * callback owns `rd`. Raising `skip` drops everything queued before it.
 */
static struct {
    float *ring;

    _Alignas(64) _Atomic uint64_t wr;
    _Atomic uint64_t skip;
    _Atomic float volume;
    _Atomic bool paused;
    _Atomic bool hold; /* silence until enough of a station has arrived */
    _Atomic int gain_mode;
    _Atomic int crossfade_ms;
    _Atomic int eq_mid; /* slot of `eq` that is handed over, maybe with EQ_NEW */

    _Alignas(64) _Atomic uint64_t rd;
    _Atomic uint64_t block_start; /* position and time of the last callback */
    _Atomic uint64_t block_time;
    _Atomic bool silent; /* the pause fade has completed */
    _Atomic bool device_lost;
    _Atomic bool moved; /* the sound server has changed the output */
    float gain; /* callback only */
    float ramp_step;
    int eq_front;
    eq_state eq_mem;
    eq_filter eq[3]; /* being used, handed over and being written */

    _Alignas(64) pthread_mutex_t mx;
    pthread_cond_t cv;
    pthread_t thread;
    int event_fd;
    int cancel_fd; /* readable while network calls should give up */
    bool null_output;

    /* --- guarded by mx --- */
    player_state state;
    segment seg[MAX_SEGMENTS];
    int nseg;
    uint32_t serial;
    uint32_t dev_rate;
    uint32_t latency; /* frames between the callback and the speaker */
    const char *backend;
    error_entry errors[MAX_ERRORS];
    int nerrors;
    struct {
        bool quit, play, stop, seek, regain, start_paused, output;
        char *path;
        uint32_t id;
        double pos;
        char out_name[256], out_id[256];
    } cmd;
    bool away;   /* the chosen output is not there, so no device is open */
    bool resume; /* paused only because of that */
    char out_seen[256]; /* its id */
    unsigned out_changes;
    bool starting; /* a play command is being carried out */
    char *next_path;
    uint32_t next_id;
    bool next_changed;
    bool next_opening;  /* the decoder thread is connecting to the next track */
    bool reconnecting;
    double seek_target; /* reported until a seek has taken effect, else < 0 */
    eq_settings eq_set;
    int eq_back;

    /* --- decoder thread only --- */
    ma_context ctx;
    bool ctx_ok;
    ma_device dev;
    bool dev_open, dev_running;
    uint64_t dev_since; /* when it was started */
    char out_name[256], out_id[256]; /* the chosen output, "" for the default */
    uint64_t look_at; /* time to look for it again */
    decoder *dec;   /* feeding the last segment */
    float dec_gain; /* linear, applied while decoding */
    uint64_t dec_pos;
    track_meta dec_meta;
    decoder *ready; /* opened next track that waits for its turn */
    char *ready_path;
    uint32_t ready_id;
    track_meta ready_meta;
    decoder *tail; /* the previous track while it fades out */
    float tail_gain;
    uint64_t tail_at, tail_len;
    _Atomic uint64_t paused_since;
    enum { LINK_OK, LINK_LOST, LINK_PARKED } link; /* of the last segment, a station */
    int retries;
    uint64_t retry_at;
    uint64_t retry_pos; /* dec_pos at the last reconnection */
} P;

static void notify(void)
{
    uint64_t one = 1;
    ssize_t r = write(P.event_fd, &one, sizeof one);
    (void)r;
}

/* ------------------------------------------------------ audio callback --- */

static void mix(float *restrict out, const float *restrict in, size_t n, float target)
{
    float g = P.gain;
    size_t i = 0;
    for (; i < n && g != target; i++) {
        g = g < target ? MIN(g + P.ramp_step, target) : MAX(g - P.ramp_step, target);
        out[i * 2] += in[i * 2] * g;
        out[i * 2 + 1] += in[i * 2 + 1] * g;
    }
    P.gain = g;
    if (g == 0) return;
    for (size_t k = i * 2; k < n * 2; k++) out[k] += in[k] * g;
}

/* Filters frames of the ring in place just before they are heard, so changes
 * act at once and the visualizer shows the result. */
static void equalize(uint64_t pos, uint64_t n)
{
    if (!n) return;
    eq_filter old;
    bool change = atomic_load_explicit(&P.eq_mid, memory_order_relaxed) & EQ_NEW;
    if (change) {
        old = P.eq[P.eq_front];
        P.eq_front = atomic_exchange_explicit(&P.eq_mid, P.eq_front, memory_order_acq_rel) & 3;
    }
    const eq_filter *f = &P.eq[P.eq_front];
    while (n) {
        uint64_t at = pos & RING_MASK, k = MIN(n, RING_FRAMES - at);
        if (change) eq_run_change(&old, f, &P.eq_mem, P.ring + at * 2, k);
        else eq_run(f, &P.eq_mem, P.ring + at * 2, k);
        change = false;
        pos += k;
        n -= k;
    }
}

static void on_data(ma_device *dev, void *output, const void *input, ma_uint32 frames)
{
    (void)dev;
    (void)input;
    float *out = output;
    memset(out, 0, sizeof(float) * 2 * frames);

    uint64_t rd = atomic_load_explicit(&P.rd, memory_order_relaxed);
    uint64_t skip = atomic_load_explicit(&P.skip, memory_order_acquire);
    uint64_t wr = atomic_load_explicit(&P.wr, memory_order_acquire);
    /* The volume first: whoever pauses and then raises it is not heard. */
    float volume = atomic_load_explicit(&P.volume, memory_order_acquire);
    bool paused = atomic_load_explicit(&P.paused, memory_order_acquire);

    if (skip > rd) {
        /* Fade out what was playing underneath the fade-in of the new audio. */
        uint64_t n = P.gain > 0 ? MIN(MIN(skip - rd, (uint64_t)frames), (uint64_t)TAIL_FRAMES) : 0;
        equalize(rd, n);
        for (uint64_t i = 0; i < n; i++) {
            float g = P.gain * (1.0f - (float)i / (float)n);
            const float *s = P.ring + ((rd + i) & RING_MASK) * 2;
            out[i * 2] = s[0] * g;
            out[i * 2 + 1] = s[1] * g;
        }
        rd = skip;
        P.gain = 0;
        P.eq_mem = (eq_state){0};
    }

    float target = paused ? 0.0f : volume;
    uint64_t n = MIN(wr - rd, (uint64_t)frames);
    if (atomic_load_explicit(&P.hold, memory_order_acquire)) {
        n = 0;
        P.gain = 0; /* fades in when it goes on */
    }
    if (paused) {
        /* Consume only as much as the fade-out needs. */
        uint64_t fade = (uint64_t)(P.gain / P.ramp_step) + (P.gain > 0);
        n = MIN(n, fade);
    }
    atomic_store_explicit(&P.block_start, rd, memory_order_relaxed);
    atomic_store_explicit(&P.block_time, now_ns(), memory_order_relaxed);

    equalize(rd, n);
    uint64_t at = rd & RING_MASK, first = MIN(n, RING_FRAMES - at);
    mix(out, P.ring + at * 2, first, target);
    if (n > first) mix(out + first * 2, P.ring, n - first, target);
    if (paused && n < frames) P.gain = 0;
    atomic_store_explicit(&P.silent, paused && P.gain == 0, memory_order_relaxed);
    atomic_store_explicit(&P.rd, rd + n, memory_order_release);
}

static void on_notification(const ma_device_notification *n)
{
    if (n->type == ma_device_notification_type_stopped) atomic_store(&P.device_lost, true);
    if (n->type == ma_device_notification_type_rerouted) atomic_store(&P.moved, true);
}

/* ------------------------------------------------------ decoder thread --- */

static void push_error(uint32_t id, const char *fmt, const char *arg)
{
    pthread_mutex_lock(&P.mx);
    if (P.nerrors == MAX_ERRORS) {
        memmove(P.errors, P.errors + 1, sizeof P.errors[0] * (MAX_ERRORS - 1));
        P.nerrors--;
    }
    error_entry *e = &P.errors[P.nerrors++];
    e->id = id;
    snprintf(e->msg, sizeof e->msg, fmt, arg);
    pthread_mutex_unlock(&P.mx);
    notify();
}

static bool open_context(void)
{
    if (!P.ctx_ok) P.ctx_ok = output_connect(&P.ctx, P.null_output);
    return P.ctx_ok;
}

static void close_context(void)
{
    if (P.ctx_ok) ma_context_uninit(&P.ctx);
    P.ctx_ok = false;
}

static void close_device(void)
{
    if (!P.dev_open) return;
    /* ma_device_uninit waits for a thread of its own without waking it up, which
     * takes forever when the sound server has taken the output away. */
    if (P.dev_running) ma_device_stop(&P.dev);
    ma_device_uninit(&P.dev);
    P.dev_open = P.dev_running = false;
    atomic_store(&P.device_lost, false);
}

/* Three slots let the callback always find a complete filter without waiting:
 * the finished one is swapped with the slot in the middle. */
static void update_eq_locked(void)
{
    if (!P.dev_rate) return; /* follows when the device is opened */
    eq_design(&P.eq[P.eq_back], &P.eq_set, P.dev_rate);
    P.eq_back = atomic_exchange_explicit(&P.eq_mid, P.eq_back | EQ_NEW, memory_order_acq_rel) & 3;
}

static void publish_output_locked(void)
{
    memcpy(P.out_seen, P.out_id, sizeof P.out_seen);
    P.out_changes++;
}

/* Looks for the chosen output among those that are there now. */
static bool locate(ma_device_id *id, ma_backend *backend)
{
    output_list l;
    int i = output_read(&l, P.null_output) ? output_again(&l, P.out_name, P.out_id) : -1;
    if (i >= 0) {
        memset(id, 0, sizeof *id);
        *backend = (ma_backend)l.kind;
        if (*backend == ma_backend_pulseaudio) snprintf(id->pulse, sizeof id->pulse, "%s", l.v[i].id);
        if (*backend == ma_backend_alsa) snprintf(id->alsa, sizeof id->alsa, "%s", l.v[i].id);
        if (strcmp(P.out_id, l.v[i].id)) {
            snprintf(P.out_id, sizeof P.out_id, "%s", l.v[i].id);
            pthread_mutex_lock(&P.mx);
            publish_output_locked();
            pthread_mutex_unlock(&P.mx);
            notify();
        }
    }
    output_list_free(&l);
    return i >= 0;
}

/* Also succeeds if the chosen output is not there. Then P.away is set and the
 * music can be prepared, but nothing plays. */
static bool open_device(uint32_t rate)
{
    if (P.dev_open && P.dev_rate == rate) return true;
    close_device();
    ma_device_id id;
    ma_backend backend = ma_backend_null;
    bool chosen = *P.out_name, here = !chosen || locate(&id, &backend);
    if (chosen && here && P.ctx_ok && P.ctx.backend != backend) close_context();
    if (here && !open_context()) {
        if (!chosen) {
            push_error(0, "%s", "no audio output found (PulseAudio/PipeWire, ALSA or JACK)");
            return false;
        }
        here = false;
    }
    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_f32;
    cfg.playback.channels = 2;
    cfg.sampleRate = rate;
    cfg.periodSizeInMilliseconds = PERIOD_MS;
    cfg.periods = PERIODS;
    cfg.noPreSilencedOutputBuffer = MA_TRUE;
    cfg.dataCallback = on_data;
    cfg.notificationCallback = on_notification;
    cfg.pulse.pStreamNamePlayback = "Music";
    if (chosen) cfg.playback.pDeviceID = &id; /* the sound server never moves such a stream */
    ma_result r = here ? ma_device_init(&P.ctx, &cfg, &P.dev) : MA_NO_DEVICE;
    if (r != MA_SUCCESS) {
        if (!chosen) {
            push_error(0, "cannot open the audio device: %s", ma_result_description(r));
            return false;
        }
        here = false; /* it has gone just now, or is not ready yet */
    }
    P.dev_open = here;
    P.ramp_step = 1.0f / (RAMP_SECONDS * (float)rate);
    P.gain = 0;
    P.eq_mem = (eq_state){0};
    uint64_t lat = 0;
    if (here) {
        uint32_t inner = P.dev.playback.internalSampleRate ? P.dev.playback.internalSampleRate : rate;
        lat = (uint64_t)P.dev.playback.internalPeriodSizeInFrames * rate / inner *
              (P.dev.playback.internalPeriods > 1 ? P.dev.playback.internalPeriods - 1 : 1);
    }
    pthread_mutex_lock(&P.mx);
    P.away = !here;
    P.dev_rate = rate;
    P.latency = (uint32_t)MIN(lat, (uint64_t)rate / 2);
    if (here) P.backend = ma_get_backend_name(P.ctx.backend);
    update_eq_locked();
    pthread_mutex_unlock(&P.mx);
    return true;
}

static void stop_device(void)
{
    if (!P.dev_running) return;
    ma_device_stop(&P.dev);
    P.dev_running = false;
    atomic_store(&P.device_lost, false);
}

static void start_device(void)
{
    if (P.dev_running || !open_device(P.dev_rate) || P.away) return;
    atomic_store(&P.device_lost, false);
    atomic_store(&P.moved, false);
    P.dev_since = now_ns();
    ma_result r = ma_device_start(&P.dev);
    if (r == MA_SUCCESS) P.dev_running = true;
    else push_error(0, "cannot start the audio device: %s", ma_result_description(r));
}

static void free_segment(segment *s)
{
    free(s->path);
    free(s->station);
    free(s->title);
}

static void clear_segments_locked(void)
{
    for (int i = 0; i < P.nseg; i++) free_segment(&P.seg[i]);
    P.nseg = 0;
}

/* Discards all queued audio. Call with mx held so that readers never see
 * segments that do not match the buffer. */
static void flush_locked(void)
{
    uint64_t wr = atomic_load_explicit(&P.wr, memory_order_relaxed);
    if (!P.dev_running) atomic_store(&P.rd, wr);
    atomic_store_explicit(&P.skip, wr, memory_order_release);
    clear_segments_locked();
}

static void read_meta(track_meta *m, const char *path)
{
    tags t = {0};
    if (!path_is_url(path)) tags_read(path, &t);
    free(m->album);
    *m = (track_meta){t.loud, t.album, t.track};
    t.album = NULL;
    tags_free(&t);
}

/* Announces what the current decoder is about to write into the ring. */
static void push_segment_locked(const char *path, uint32_t id, uint64_t base, const audio_info *info,
                                const loudness *loud, uint32_t serial)
{
    bool net = path_is_url(path);
    gain_mode mode = (gain_mode)atomic_load(&P.gain_mode);
    float db = loudness_db(loud, mode);
    P.dec_gain = db != 0 ? powf(10.0f, db / 20.0f) : 1.0f;
    P.seg[P.nseg++] = (segment){
        .start = atomic_load_explicit(&P.wr, memory_order_relaxed),
        .base = base,
        .id = id,
        .serial = serial,
        .path = xstrdup(path),
        .info = *info,
        .loud = *loud,
        .leveled = mode != GAIN_OFF && (loud->has_track || loud->has_album),
        .gain_db = db,
        .station = net ? xstrdup(decoder_station(P.dec)) : NULL,
        .title = net ? xstrdup(decoder_title(P.dec)) : NULL,
    };
    if (!net) atomic_store(&P.hold, false);
}

/* For the current station; the path is that of the last segment. */
static void push_song_locked(uint32_t serial)
{
    segment *last = &P.seg[P.nseg - 1];
    char *path = xstrdup(last->path);
    push_segment_locked(path, last->id, P.dec_pos, decoder_info(P.dec), &last->loud, serial);
    free(path);
}

static void drop_ready(void)
{
    decoder_close(P.ready);
    free(P.ready_path);
    P.ready = NULL;
    P.ready_path = NULL;
}

static void drop_tail(void)
{
    decoder_close(P.tail);
    P.tail = NULL;
}

static void set_link(int link)
{
    P.link = link;
    pthread_mutex_lock(&P.mx);
    P.reconnecting = link == LINK_LOST;
    pthread_mutex_unlock(&P.mx);
}

/* Closes the current decoder, and forgets about reconnecting it. */
static void drop_dec(void)
{
    decoder_close(P.dec);
    P.dec = NULL;
    P.retries = 0;
    set_link(LINK_OK);
}

static void halt(void)
{
    drop_dec();
    drop_ready();
    drop_tail();
    pthread_mutex_lock(&P.mx);
    flush_locked();
    P.state = PLAYER_STOPPED;
    P.away = P.resume = false;
    P.starting = false;
    P.seek_target = -1;
    pthread_mutex_unlock(&P.mx);
    stop_device();
    notify();
}

/* Starts `path` at once, replacing whatever was queued. */
static bool begin(const char *path, uint32_t id, double pos, bool paused)
{
    const char *err;
    bool net = path_is_url(path);
    if (net) {
        /* Connecting takes a while; the old track should not go on meanwhile. */
        drop_dec();
        drop_ready();
        drop_tail();
        pos = 0;
        pthread_mutex_lock(&P.mx);
        flush_locked();
        P.state = paused ? PLAYER_PAUSED : PLAYER_PLAYING;
        P.starting = false;
        P.seek_target = -1;
        pthread_mutex_unlock(&P.mx);
        notify();
    }
    decoder *d = decoder_open(path, P.cancel_fd, &err);
    if (!d) {
        /* before halt(), so that nobody sees an unexplained stop */
        if (err != stream_cancelled) push_error(id, "%s", err);
        halt();
        return false;
    }
    const audio_info *info = decoder_info(d);
    uint64_t frame = pos > 0 ? (uint64_t)(pos * info->rate) : 0;
    if (frame && !decoder_seek(d, frame)) {
        /* Not seekable: fall back to the beginning with a fresh decoder. */
        decoder_close(d);
        frame = 0;
        if (!(d = decoder_open(path, P.cancel_fd, &err))) {
            push_error(id, "%s", err);
            halt();
            return false;
        }
        info = decoder_info(d);
    }
    drop_dec();
    drop_ready();
    drop_tail();
    if (!open_device(info->rate)) {
        decoder_close(d);
        halt();
        return false;
    }
    read_meta(&P.dec_meta, path);
    P.dec = d;
    P.dec_pos = frame;
    pthread_mutex_lock(&P.mx);
    if (net) paused = P.state == PLAYER_PAUSED; /* the user may have changed it meanwhile */
    flush_locked();
    atomic_store(&P.paused, paused); /* after the flush, or old audio leaks out */
    push_segment_locked(path, id, frame, info, &P.dec_meta.loud, ++P.serial);
    P.state = paused ? PLAYER_PAUSED : PLAYER_PLAYING;
    P.starting = false;
    P.seek_target = -1;
    pthread_mutex_unlock(&P.mx);
    P.paused_since = now_ns();
    notify();
    return true;
}

/* The position that is audible right now, as a ring counter. */
static uint64_t playhead_locked(void)
{
    uint64_t rd = atomic_load_explicit(&P.rd, memory_order_acquire);
    uint64_t start = atomic_load_explicit(&P.block_start, memory_order_relaxed);
    uint64_t time = atomic_load_explicit(&P.block_time, memory_order_relaxed);
    uint64_t skip = atomic_load_explicit(&P.skip, memory_order_relaxed);
    uint64_t now = now_ns(), pos = rd;
    if (start <= rd && now > time) {
        /* Callbacks come in bursts; interpolate for smooth motion. */
        uint64_t run = (uint64_t)((double)MIN(now - time, (uint64_t)1000000000) * 1e-9 * P.dev_rate);
        pos = MIN(start + run, rd);
    }
    pos = pos > P.latency ? pos - P.latency : 0;
    return MAX(pos, skip);
}

static int segment_at_locked(uint64_t pos)
{
    int i = P.nseg - 1;
    while (i > 0 && P.seg[i].start > pos) i--;
    return i;
}

static void do_seek(double pos)
{
    pthread_mutex_lock(&P.mx);
    int i = segment_at_locked(playhead_locked());
    if (i < 0 || path_is_url(P.seg[i].path)) {
        P.seek_target = -1;
        pthread_mutex_unlock(&P.mx);
        return;
    }
    segment s = P.seg[i];
    s.path = xstrdup(s.path);
    bool last = i == P.nseg - 1;
    /* Tracks that were queued ahead go back to the "next" slot. */
    if (!P.next_path && (!last || P.ready)) {
        const char *path = !last ? P.seg[i + 1].path : P.ready_path;
        P.next_id = !last ? P.seg[i + 1].id : P.ready_id;
        P.next_path = xstrdup(path);
    }
    pthread_mutex_unlock(&P.mx);

    drop_ready();
    drop_tail();
    uint64_t frame = pos > 0 ? (uint64_t)(pos * s.info.rate) : 0;
    if (s.info.frames && frame >= s.info.frames) frame = s.info.frames - 1;
    if (last && P.dec && decoder_seek(P.dec, frame)) {
        P.dec_pos = frame;
        pthread_mutex_lock(&P.mx);
        flush_locked();
        push_segment_locked(s.path, s.id, frame, &s.info, &s.loud, s.serial);
        P.seek_target = -1;
        pthread_mutex_unlock(&P.mx);
        notify();
    } else {
        begin(s.path, s.id, pos, atomic_load(&P.paused));
    }
    free(s.path);
}

/* Decodes again from the current position, with the new gain. */
static void do_regain(void)
{
    double pos = -1;
    pthread_mutex_lock(&P.mx);
    if (P.state != PLAYER_STOPPED && P.nseg) {
        uint64_t at = playhead_locked();
        const segment *s = &P.seg[segment_at_locked(at)];
        pos = (double)(s->base + (at > s->start ? at - s->start : 0)) / s->info.rate;
    }
    pthread_mutex_unlock(&P.mx);
    if (pos >= 0) do_seek(pos);
}

/* Forgets segments that have been played completely. */
static void trim_segments(void)
{
    pthread_mutex_lock(&P.mx);
    int i = P.nseg ? segment_at_locked(playhead_locked()) : 0;
    if (i > 0) {
        for (int k = 0; k < i; k++) free_segment(&P.seg[k]);
        memmove(P.seg, P.seg + i, sizeof P.seg[0] * (size_t)(P.nseg - i));
        P.nseg -= i;
    }
    pthread_mutex_unlock(&P.mx);
}

/* Opens the announced next track. */
static void prepare_next(void)
{
    if (P.ready || P.nseg >= MAX_SEGMENTS) return;
    pthread_mutex_lock(&P.mx);
    P.ready_path = P.next_path;
    P.ready_id = P.next_id;
    P.next_path = NULL;
    P.next_opening = P.ready_path != NULL;
    pthread_mutex_unlock(&P.mx);
    if (!P.ready_path) return;
    const char *err;
    P.ready = decoder_open(P.ready_path, P.cancel_fd, &err);
    pthread_mutex_lock(&P.mx);
    P.next_opening = false;
    if (!P.ready && err == stream_cancelled && !P.next_changed) {
        /* A seek interrupted it, so it stays the next track. */
        P.next_path = P.ready_path;
        P.ready_path = NULL;
    }
    pthread_mutex_unlock(&P.mx);
    if (P.ready) {
        read_meta(&P.ready_meta, P.ready_path);
    } else if (P.ready_path) {
        if (err != stream_cancelled) push_error(P.ready_id, "%s", err);
        free(P.ready_path);
        P.ready_path = NULL;
    }
}

/* Makes the opened next track the one being decoded. */
static void attach_ready(void)
{
    P.retries = 0;
    P.dec = P.ready;
    P.dec_pos = 0;
    P.ready = NULL;
    free(P.dec_meta.album);
    P.dec_meta = P.ready_meta;
    P.ready_meta = (track_meta){0};
    pthread_mutex_lock(&P.mx);
    push_segment_locked(P.ready_path, P.ready_id, 0, decoder_info(P.dec), &P.dec_meta.loud, ++P.serial);
    P.seg[P.nseg - 1].faded = P.tail != NULL;
    pthread_mutex_unlock(&P.mx);
    free(P.ready_path);
    P.ready_path = NULL;
    notify();
}

/* ----------------------------------------------------------- crossfade --- */

/* Consecutive tracks of an album may flow into each other, so they are joined
 * without a gap instead. */
static bool album_continues(void)
{
    const track_meta *a = &P.dec_meta, *b = &P.ready_meta;
    if (!a->album || !b->album || strcasecmp(a->album, b->album)) return false;
    if (a->number && b->number) return b->number == a->number + 1;
    char *da = path_dir(P.seg[P.nseg - 1].path), *db = path_dir(P.ready_path);
    bool same = !strcmp(da, db);
    free(da);
    free(db);
    return same;
}

/* Close to the end of a track, turns it into the tail that is mixed into the
 * beginning of the next one. */
static void try_crossfade(void)
{
    uint64_t total = decoder_info(P.dec)->frames;
    uint64_t want = (uint64_t)atomic_load(&P.crossfade_ms) * P.dev_rate / 1000;
    if (!want || P.tail || total <= P.dec_pos) return;
    uint64_t left = total - P.dec_pos;
    if (left > MIN(want, total / 2) + CHUNK_FRAMES || left < P.dev_rate / 4) return;
    pthread_mutex_lock(&P.mx);
    bool net = P.next_path && path_is_url(P.next_path);
    pthread_mutex_unlock(&P.mx);
    if (net) return; /* connecting takes too long for this */
    trim_segments();
    prepare_next();
    if (!P.ready || P.nseg >= MAX_SEGMENTS) return;
    const audio_info *next = decoder_info(P.ready);
    if (next->rate != P.dev_rate || (next->frames && left > next->frames / 2) || album_continues()) return;
    P.tail = P.dec;
    P.tail_gain = P.dec_gain;
    P.tail_at = 0;
    P.tail_len = left;
    attach_ready();
}

/* Fades the new track in and adds the old one. The sum of both powers stays
 * constant, which keeps the loudness even. */
static void mix_tail(float *restrict out, size_t frames)
{
    static float in[CHUNK_FRAMES * 2];
    size_t n = (size_t)MIN((uint64_t)frames, P.tail_len - P.tail_at), got = 0;
    for (size_t r; got < n && (r = decoder_read(P.tail, in + got * 2, n - got)); got += r) {}
    memset(in + got * 2, 0, sizeof(float) * 2 * (n - got));
    float step = 1.5707963f / (float)P.tail_len;
    for (size_t i = 0; i < n; i++) {
        float t = (float)(P.tail_at + i) * step, up = sinf(t), down = cosf(t) * P.tail_gain;
        out[i * 2] = out[i * 2] * up + in[i * 2] * down;
        out[i * 2 + 1] = out[i * 2 + 1] * up + in[i * 2 + 1] * down;
    }
    P.tail_at += n;
    if (P.tail_at >= P.tail_len) drop_tail();
}

/* After a queued crossfade has been taken back: continues to decode the old
 * track, which is the last segment again, from the end of the buffer. */
static void resume_old(void)
{
    const segment *s = &P.seg[P.nseg - 1];
    uint64_t frame = s->base + (atomic_load_explicit(&P.wr, memory_order_relaxed) - s->start);
    const char *err;
    P.dec = P.tail ? P.tail : decoder_open(s->path, P.cancel_fd, &err);
    P.tail = NULL;
    if (P.dec && !decoder_seek(P.dec, frame)) {
        decoder_close(P.dec);
        P.dec = NULL;
    }
    P.dec_pos = frame;
    P.dec_gain = s->gain_db != 0 ? powf(10.0f, s->gain_db / 20.0f) : 1.0f;
    read_meta(&P.dec_meta, s->path);
}

/* The user picked another successor: take back what was queued of the old one,
 * unless it is about to be heard. */
static void cancel_queued_next(void)
{
    drop_ready();
    bool taken = false, resume = false;
    pthread_mutex_lock(&P.mx);
    int k = segment_at_locked(playhead_locked()), n = P.nseg;
    uint32_t serial = k < 0 ? 0 : P.seg[k].serial;
    while (k >= 0 && k < n && P.seg[k].serial == serial) k++; /* a station has many segments */
    uint64_t rd = atomic_load_explicit(&P.rd, memory_order_acquire);
    /* Rewinding the writer is only safe well ahead of the reader. */
    if (k >= 0 && k < n && P.seg[k].start > rd + P.dev_rate / 2) {
        atomic_store_explicit(&P.wr, P.seg[k].start, memory_order_release);
        resume = P.seg[k].faded;
        while (P.nseg > k) free_segment(&P.seg[--P.nseg]);
        taken = true;
    }
    pthread_mutex_unlock(&P.mx);
    if (taken) drop_dec();
    if (resume) resume_old();
}

/* ------------------------------------------------------------ stations --- */

/* Frees the connection of a station that is paused. It starts afresh later,
 * because nobody wants to hear old news. */
static void park(void)
{
    if (P.link == LINK_OK && (!P.dec || !decoder_live(P.dec))) return;
    drop_dec();
    set_link(LINK_PARKED);
}

static void lose_link(void)
{
    static const uint8_t pause_s[] = {0, 1, 2, 4, 8, 15};
    if (P.retries == LEN(pause_s)) {
        push_error(P.seg[P.nseg - 1].id, "%s", "the connection was lost");
        halt();
        return;
    }
    P.retry_at = now_ns() + pause_s[P.retries++] * (uint64_t)1000000000;
    atomic_store(&P.hold, false); /* play what is left */
    set_link(LINK_LOST);
}

static void reconnect(void)
{
    const char *err;
    char *path = xstrdup(P.seg[P.nseg - 1].path); /* only this thread changes segments */
    decoder *d = decoder_open(path, P.cancel_fd, &err);
    free(path);
    if (!d) {
        if (err != stream_cancelled) lose_link();
        return;
    }
    uint32_t rate = decoder_info(d)->rate, old = P.dev_rate;
    segment last = P.seg[P.nseg - 1];
    if (rate != old) {
        last.path = xstrdup(last.path);
        P.dec_pos = P.dec_pos * rate / old;
        pthread_mutex_lock(&P.mx);
        flush_locked();
        pthread_mutex_unlock(&P.mx);
        if (!open_device(rate)) {
            free(last.path);
            decoder_close(d);
            halt();
            return;
        }
    }
    P.dec = d;
    P.retry_pos = P.dec_pos;
    trim_segments();
    pthread_mutex_lock(&P.mx);
    if (rate != old) push_segment_locked(last.path, last.id, P.dec_pos, decoder_info(d), &last.loud, last.serial);
    else if (P.nseg < MAX_SEGMENTS) push_song_locked(last.serial);
    pthread_mutex_unlock(&P.mx);
    if (rate != old) free(last.path);
    set_link(LINK_OK);
    notify();
}

/* Call between decoding `got` frames and publishing them. */
static void follow_station(uint64_t wr, size_t got)
{
    if (P.retries && P.dec_pos - P.retry_pos > (uint64_t)P.dev_rate * 10) P.retries = 0;
    const char *title = P.seg[P.nseg - 1].title;
    if (!title || strcmp(title, decoder_title(P.dec))) {
        trim_segments();
        pthread_mutex_lock(&P.mx);
        if (P.nseg < MAX_SEGMENTS) push_song_locked(P.seg[P.nseg - 1].serial);
        pthread_mutex_unlock(&P.mx);
        notify();
    }
    uint64_t heard = MAX(atomic_load_explicit(&P.rd, memory_order_acquire), atomic_load(&P.skip));
    bool hold = atomic_load(&P.hold);
    if (heard >= wr) hold = true; /* ran dry */
    if (wr + got - MIN(heard, wr) >= (uint64_t)P.dev_rate * PREBUFFER_MS / 1000) hold = false;
    atomic_store(&P.hold, hold);
}

/* ------------------------------------------------------ chosen output --- */

static void do_output(const char *name, const char *id)
{
    close_device(); /* opened again when there is something to play */
    snprintf(P.out_name, sizeof P.out_name, "%s", name);
    snprintf(P.out_id, sizeof P.out_id, "%s", id);
    pthread_mutex_lock(&P.mx);
    publish_output_locked();
    if (P.state == PLAYER_PAUSED && P.resume) {
        P.state = PLAYER_PLAYING;
        atomic_store(&P.paused, false);
    }
    P.away = P.resume = false;
    pthread_mutex_unlock(&P.mx);
    notify();
}

/* While the chosen output is not there: looks for it if that makes sense now.
 * What should be playing waits for it in a pause. */
static player_state await_output(player_state state)
{
    pthread_mutex_lock(&P.mx);
    bool look = state == PLAYER_PLAYING || (P.resume && now_ns() >= P.look_at);
    pthread_mutex_unlock(&P.mx);
    if (!look) return state;
    open_device(P.dev_rate);
    P.look_at = now_ns() + LOOK_NS;
    pthread_mutex_lock(&P.mx);
    bool was = P.resume;
    if (P.away && P.state == PLAYER_PLAYING) {
        P.state = PLAYER_PAUSED;
        P.paused_since = now_ns();
        atomic_store(&P.paused, true);
        P.resume = true;
    } else if (!P.away) {
        if (P.state == PLAYER_PAUSED && P.resume) {
            P.state = PLAYER_PLAYING;
            atomic_store(&P.paused, false);
        }
        P.resume = false;
    }
    state = P.state;
    bool changed = P.resume != was;
    pthread_mutex_unlock(&P.mx);
    if (state == PLAYER_PAUSED) close_device(); /* not wanted after all */
    if (changed) notify();
    return state;
}

/* A sound server ends the stream of an output that is taken away, but tells
 * nothing about it here: the output just asks for no more sound. Returns true
 * if the device was closed. */
static bool watch_output(void)
{
    uint64_t now = now_ns(), heard = MAX(atomic_load(&P.block_time), P.dev_since);
    uint64_t quiet = now > heard ? now - heard : 0;
    if (!atomic_exchange(&P.moved, false) && quiet < QUIET_NS) return false;
    char before[sizeof P.out_id];
    memcpy(before, P.out_id, sizeof before);
    ma_device_id id;
    ma_backend backend;
    if (locate(&id, &backend) && !strcmp(before, P.out_id) && quiet < STUCK_NS) return false;
    close_device();
    return true;
}

/* How long nothing has to be done while there is no device. */
static int64_t idle(void)
{
    pthread_mutex_lock(&P.mx);
    bool looking = P.away && P.resume;
    pthread_mutex_unlock(&P.mx);
    uint64_t now = now_ns();
    return !looking ? -1 : P.look_at > now ? (int64_t)((P.look_at - now) / 1000000) + 1 : 1;
}

/* Performs one unit of work. Returns how long the thread may sleep in ms,
 * 0 to be called again at once or -1 to wait for a command. */
static int64_t work(void)
{
    pthread_mutex_lock(&P.mx);
    player_state state = P.state;
    bool changed = P.next_changed;
    P.next_changed = false;
    pthread_mutex_unlock(&P.mx);
    if (state == PLAYER_STOPPED) return -1;
    if (changed) cancel_queued_next();
    if (P.away) state = await_output(state);

    if (atomic_load(&P.device_lost) && P.dev_running) {
        /* Unplugged or the sound server restarted: reopen at the same spot. */
        uint32_t rate = P.dev_rate;
        close_device();
        close_context();
        atomic_store(&P.device_lost, false);
        struct timespec ts = {0, 300000000};
        nanosleep(&ts, NULL);
        if (!open_device(rate)) {
            halt();
            return -1;
        }
    }

    uint64_t wr = atomic_load_explicit(&P.wr, memory_order_relaxed);
    uint64_t rd = atomic_load_explicit(&P.rd, memory_order_acquire);
    uint64_t skip = atomic_load_explicit(&P.skip, memory_order_relaxed);
    uint64_t limit = RING_FRAMES - HISTORY_FRAMES;
    uint64_t occupied = wr - rd;           /* not yet reusable */
    uint64_t queued = wr - MAX(rd, skip);  /* will still be heard */

    if (P.link == LINK_LOST && state == PLAYER_PAUSED) set_link(LINK_PARKED);
    if (P.link == LINK_PARKED) {
        if (state == PLAYER_PLAYING) {
            char *path = xstrdup(P.seg[P.nseg - 1].path);
            begin(path, P.seg[P.nseg - 1].id, 0, false);
            free(path);
            return 0;
        }
    } else if (P.link == LINK_LOST) {
        uint64_t now = now_ns();
        if (now < P.retry_at) return (int64_t)((P.retry_at - now) / 1000000) + 1;
        reconnect();
        return 0;
    } else if (!P.dec) {
        trim_segments();
        prepare_next();
        if (P.ready && decoder_info(P.ready)->rate == P.dev_rate) {
            attach_ready();
            return 0;
        }
        if (!queued) {
            if (P.ready) {
                /* Let the tail leave the device before changing its rate. */
                struct timespec ts = {0, (long)((double)P.latency / P.dev_rate * 1e9)};
                nanosleep(&ts, NULL);
                if (!open_device(decoder_info(P.ready)->rate)) {
                    halt();
                    return -1;
                }
                attach_ready();
                return 0;
            }
            halt();
            return -1;
        }
    } else if (occupied + CHUNK_FRAMES <= limit) {
        try_crossfade();
        uint64_t at = wr & RING_MASK;
        size_t n = (size_t)MIN((uint64_t)CHUNK_FRAMES, RING_FRAMES - at);
        size_t got = decoder_read(P.dec, P.ring + at * 2, n);
        if (got) {
            if (P.dec_gain != 1.0f) {
                float *restrict out = P.ring + at * 2, g = P.dec_gain;
                for (size_t i = 0; i < got * 2; i++) out[i] *= g;
            }
            if (path_is_url(P.seg[P.nseg - 1].path)) follow_station(wr, got);
            P.dec_pos += got;
            if (P.tail) mix_tail(P.ring + at * 2, got);
            atomic_store_explicit(&P.wr, wr + got, memory_order_release);
        } else {
            bool live = decoder_live(P.dec);
            decoder_close(P.dec);
            P.dec = NULL;
            drop_tail();
            atomic_store(&P.hold, false);
            if (live) lose_link();
        }
        if (state == PLAYER_PLAYING) start_device();
        return 0;
    }

    if (state == PLAYER_PLAYING) {
        start_device();
        if (P.away) return 0;
        if (!P.dev_running) {
            halt();
            return -1;
        }
        if (*P.out_name && watch_output()) return 0;
        if (P.dec && skip > rd) return 10; /* the reader is about to jump */
        uint64_t keep = P.dec ? limit / 2 : 0;
        int64_t ms = (int64_t)((queued > keep ? queued - keep : 0) * 1000 / P.dev_rate) + 10;
        return *P.out_name ? MIN(ms, (int64_t)WATCH_MS) : ms;
    }
    if (!P.dev_running) {
        park();
        return idle();
    }
    if (atomic_load(&P.silent) && now_ns() - P.paused_since > IDLE_NS) {
        park();
        /* Closing it lets the sound card sleep. Merely stopping the stream is
         * not enough: some PulseAudio servers stall when a stream that was
         * corked for long is resumed. */
        close_device();
        return -1;
    }
    return 200;
}

static void *decoder_main(void *arg)
{
    (void)arg;
    int64_t wait_ms = -1;
    pthread_mutex_lock(&P.mx);
    for (;;) {
        bool pending = P.cmd.quit || P.cmd.play || P.cmd.stop || P.cmd.seek || P.cmd.regain || P.cmd.output;
        if (!pending && wait_ms) {
            if (wait_ms < 0) {
                pthread_cond_wait(&P.cv, &P.mx);
            } else {
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                ts.tv_sec += wait_ms / 1000;
                ts.tv_nsec += wait_ms % 1000 * 1000000;
                if (ts.tv_nsec >= 1000000000) ts.tv_sec++, ts.tv_nsec -= 1000000000;
                pthread_cond_timedwait(&P.cv, &P.mx, &ts);
            }
        }
        if (P.cmd.quit) break;
        __typeof__(P.cmd) c = P.cmd;
        P.cmd.play = P.cmd.stop = P.cmd.seek = P.cmd.regain = P.cmd.output = false;
        P.cmd.path = NULL;
        P.starting = c.play;
        uint64_t cancelled;
        ssize_t r = read(P.cancel_fd, &cancelled, sizeof cancelled); /* the commands are known now */
        (void)r;
        pthread_mutex_unlock(&P.mx);

        if (c.output) do_output(c.out_name, c.out_id);
        if (c.stop) halt();
        if (c.play) begin(c.path, c.id, c.pos, c.start_paused);
        else if (c.seek) do_seek(c.pos);
        else if (c.regain) do_regain();
        free(c.path);
        wait_ms = work();

        pthread_mutex_lock(&P.mx);
    }
    pthread_mutex_unlock(&P.mx);
    halt();
    close_device();
    close_context();
    free(P.dec_meta.album);
    free(P.ready_meta.album);
    return NULL;
}

/* ----------------------------------------------------------- interface --- */

bool player_init(bool null_output)
{
    P.null_output = null_output;
    P.seek_target = -1;
    atomic_store(&P.volume, 1.0f);
    for (size_t i = 0; i < LEN(P.eq); i++) P.eq[i].preamp = 1;
    P.eq_front = 0;
    atomic_store(&P.eq_mid, 1);
    P.eq_back = 2;
    P.ring = xcalloc(RING_FRAMES, sizeof(float) * 2);
    P.event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    P.cancel_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    pthread_mutex_init(&P.mx, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&P.cv, &attr);
    pthread_condattr_destroy(&attr);
    return P.event_fd >= 0 && P.cancel_fd >= 0 && pthread_create(&P.thread, NULL, decoder_main, NULL) == 0;
}

/* Wakes the decoder thread, also out of a network call if that has become
 * pointless. */
static void signal_locked(bool cancel)
{
    uint64_t one = 1;
    ssize_t r = cancel ? write(P.cancel_fd, &one, sizeof one) : 0;
    (void)r;
    pthread_cond_signal(&P.cv);
}

void player_shutdown(void)
{
    pthread_mutex_lock(&P.mx);
    P.cmd.quit = true;
    signal_locked(true);
    pthread_mutex_unlock(&P.mx);
    pthread_join(P.thread, NULL);
    free(P.cmd.path);
    free(P.next_path);
    free(P.ring);
    close(P.event_fd);
    close(P.cancel_fd);
    memset(&P, 0, sizeof P);
}

int player_event_fd(void) { return P.event_fd; }

void player_play(const char *path, uint32_t id, double start, bool paused)
{
    pthread_mutex_lock(&P.mx);
    free(P.cmd.path);
    P.cmd.path = xstrdup(path);
    P.cmd.id = id;
    P.cmd.pos = start;
    P.cmd.start_paused = paused;
    P.cmd.play = true;
    P.cmd.stop = P.cmd.seek = false;
    P.resume = false;
    P.seek_target = -1;
    free(P.next_path); /* the caller announces the new successor */
    P.next_path = NULL;
    signal_locked(true);
    pthread_mutex_unlock(&P.mx);
}

void player_set_next(const char *path, uint32_t id)
{
    pthread_mutex_lock(&P.mx);
    free(P.next_path);
    P.next_path = path ? xstrdup(path) : NULL;
    P.next_id = id;
    P.next_changed = true;
    signal_locked(P.next_opening);
    pthread_mutex_unlock(&P.mx);
}

void player_set_paused(bool paused)
{
    pthread_mutex_lock(&P.mx);
    if (P.cmd.play) {
        P.cmd.start_paused = paused;
    } else if (P.state != PLAYER_STOPPED) {
        atomic_store(&P.paused, paused);
        P.state = paused ? PLAYER_PAUSED : PLAYER_PLAYING;
        P.resume = false;
        P.paused_since = now_ns();
        pthread_cond_signal(&P.cv);
    }
    pthread_mutex_unlock(&P.mx);
}

void player_stop(void)
{
    pthread_mutex_lock(&P.mx);
    P.cmd.stop = true;
    P.cmd.play = P.cmd.seek = false;
    free(P.cmd.path);
    P.cmd.path = NULL;
    free(P.next_path);
    P.next_path = NULL;
    signal_locked(true);
    pthread_mutex_unlock(&P.mx);
}

void player_seek(double seconds)
{
    pthread_mutex_lock(&P.mx);
    if (P.cmd.play) {
        P.cmd.pos = MAX(seconds, 0);
    } else if (P.state != PLAYER_STOPPED) {
        P.cmd.seek = true;
        P.cmd.pos = P.seek_target = MAX(seconds, 0);
        signal_locked(P.next_opening);
    }
    pthread_mutex_unlock(&P.mx);
}

void player_set_output(const char *name, const char *id)
{
    pthread_mutex_lock(&P.mx);
    snprintf(P.cmd.out_name, sizeof P.cmd.out_name, "%s", name ? name : "");
    snprintf(P.cmd.out_id, sizeof P.cmd.out_id, "%s", name && id ? id : "");
    P.cmd.output = true;
    pthread_cond_signal(&P.cv);
    pthread_mutex_unlock(&P.mx);
}

void player_get_output(char *id, size_t n)
{
    pthread_mutex_lock(&P.mx);
    snprintf(id, n, "%s", P.out_seen);
    pthread_mutex_unlock(&P.mx);
}

void player_set_volume(float linear) { atomic_store(&P.volume, CLAMP(linear, 0.0f, 1.0f)); }

void player_set_gain_mode(gain_mode mode)
{
    if (atomic_exchange(&P.gain_mode, (int)mode) == (int)mode) return;
    pthread_mutex_lock(&P.mx);
    P.cmd.regain = true;
    pthread_cond_signal(&P.cv);
    pthread_mutex_unlock(&P.mx);
}

void player_set_crossfade(int seconds) { atomic_store(&P.crossfade_ms, CLAMP(seconds, 0, MAX_CROSSFADE) * 1000); }

void player_set_eq(const eq_settings *s)
{
    pthread_mutex_lock(&P.mx);
    P.eq_set = *s;
    update_eq_locked();
    pthread_mutex_unlock(&P.mx);
}

void player_get_status(player_status *st)
{
    *st = (player_status){0};
    pthread_mutex_lock(&P.mx);
    st->state = P.state;
    st->backend = P.backend;
    st->busy = P.cmd.play || P.starting;
    st->absent = P.state == PLAYER_PAUSED && P.away && P.resume;
    st->outputs = P.out_changes;
    st->waiting = P.state != PLAYER_STOPPED && (!P.nseg || P.reconnecting || atomic_load(&P.hold));
    if (P.state != PLAYER_STOPPED && P.nseg) {
        uint64_t pos = playhead_locked();
        const segment *s = &P.seg[segment_at_locked(pos)];
        st->id = s->id;
        st->serial = s->serial;
        st->info = s->info;
        st->leveled = s->leveled;
        st->gain_db = s->gain_db;
        if (s->station) snprintf(st->station, sizeof st->station, "%s", s->station);
        if (s->title) snprintf(st->title, sizeof st->title, "%s", s->title);
        st->position = (double)(s->base + (pos > s->start ? pos - s->start : 0)) / s->info.rate;
        if (s->info.frames) {
            st->duration = (double)s->info.frames / s->info.rate;
            st->position = MIN(st->position, st->duration);
        }
        if (P.seek_target >= 0) st->position = P.seek_target;
    }
    pthread_mutex_unlock(&P.mx);
}

bool player_take_error(uint32_t *id, char *msg, size_t n)
{
    pthread_mutex_lock(&P.mx);
    bool any = P.nerrors > 0;
    if (any) {
        *id = P.errors[0].id;
        snprintf(msg, n, "%s", P.errors[0].msg);
        memmove(P.errors, P.errors + 1, sizeof P.errors[0] * (size_t)--P.nerrors);
    }
    pthread_mutex_unlock(&P.mx);
    return any;
}

uint32_t player_tap(float *out, size_t frames)
{
    pthread_mutex_lock(&P.mx);
    uint32_t rate = P.dev_rate ? P.dev_rate : 48000;
    uint64_t end = 0, floor = 0;
    if (P.state == PLAYER_PLAYING && P.nseg && !atomic_load(&P.hold)) {
        end = playhead_locked();
        floor = P.seg[0].start; /* nothing before it belongs to this audio */
    }
    pthread_mutex_unlock(&P.mx);

    uint64_t have = MIN(end - MIN(floor, end), (uint64_t)frames);
    memset(out, 0, sizeof(float) * 2 * (frames - have));
    if (!have) return rate;
    out += (frames - have) * 2;
    uint64_t at = (end - have) & RING_MASK, first = MIN(have, RING_FRAMES - at);
    memcpy(out, P.ring + at * 2, sizeof(float) * 2 * first);
    memcpy(out + first * 2, P.ring, sizeof(float) * 2 * (have - first));
    return rate;
}
