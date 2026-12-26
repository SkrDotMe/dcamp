#include "vis.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "fft.h"
#include "player.h"
#include "theme.h"

#define MAX_BANDS 512
#define LOW_HZ 35.0f
#define HIGH_HZ 16000.0f
#define FLOOR_DB (-66.0f)
#define RANGE_DB 58.0f
#define TILT_DB 3.5f     /* per octave; music loses energy towards the top */
#define FALL_PER_S 1.9f  /* how fast bars drop */
#define PEAK_HOLD_S 0.45f

static const char *const names[VIS_COUNT] = {
    [VIS_BARS] = "Spectrum",       [VIS_MIRROR] = "Mirror",       [VIS_CIRCLE] = "Circle",
    [VIS_WAVE] = "Wave",           [VIS_LOUDNESS] = "Loudness",   [VIS_SPECTROGRAM] = "Spectrogram",
    [VIS_LANDSCAPE] = "Landscape", [VIS_NOTES] = "Notes",         [VIS_VECTOR] = "Stereo field",
    [VIS_VU] = "VU meter",         [VIS_FIRE] = "Fire",           [VIS_FIREWORKS] = "Fireworks",
    [VIS_STARS] = "Stars",         [VIS_RAIN] = "Rain",
};

const char *vis_name(vis_mode m) { return names[m]; }

int vis_find(const char *name)
{
    for (int i = 0; i < VIS_COUNT; i++)
        if (!strcasecmp(name, names[i])) return i;
    return -1;
}

static float samples[FFT_SIZE * 2];
static uint32_t rate;

typedef struct {
    float level, peak, hold, speed;
} band;

static style on_bg(color fg) { return (style){fg, TH.bg, 0}; }

/* Fades c into the background. Colours of the terminal do not blend: there,
 * faint things get the colour of the panel frames. */
static color faded(color c, float t)
{
    if ((c | TH.bg) & 0xff000000u) return t < 0.4f ? TH.border : c;
    return color_mix(TH.bg, c, t);
}

static float random_unit(void) { return (float)(rng_next() >> 8) / 16777216.0f; }

/* Reusable scratch memory for the pixel based modes. */
static void *scratch(void **p, size_t *cap, size_t n)
{
    if (n > *cap) {
        *p = xrealloc(*p, n);
        *cap = n;
    }
    return *p;
}

/* ------------------------------------------------------------- analysis --- */

static float power[2][FFT_BINS];

static void analyse(void)
{
    rate = player_tap(samples, FFT_SIZE);
    fft_stereo_power(samples, power[0], power[1]);
}

/* Level of band b out of n on a logarithmic frequency axis, 0 to 1. */
static float band_level(const float *p, int b, int n)
{
    float top = MIN(HIGH_HZ, (float)rate * 0.48f), per_bin = (float)rate / FFT_SIZE;
    float span = log2f(top / LOW_HZ);
    float f0 = LOW_HZ * exp2f(span * (float)b / (float)n), f1 = LOW_HZ * exp2f(span * (float)(b + 1) / (float)n);
    float lo = f0 / per_bin, hi = f1 / per_bin, v = 0;
    int i0 = (int)ceilf(lo), i1 = MIN((int)hi, FFT_BINS - 1);
    if (i1 > i0) {
        for (int i = i0; i <= i1; i++) v = MAX(v, p[i]);
    } else {
        /* Narrower than a bin: interpolate so that bass bars differ. */
        float c = (lo + hi) * 0.5f;
        int i = MIN((int)c, FFT_BINS - 2);
        float t = c - (float)i;
        v = p[i] * (1 - t) + p[i + 1] * t;
    }
    float db = 10.0f * log10f(v + 1e-12f) + TILT_DB * log2f(sqrtf(f0 * f1) / 1000.0f);
    return CLAMP((db - FLOOR_DB) / RANGE_DB, 0.0f, 1.0f);
}

static float band_loudest(int b, int n) { return MAX(band_level(power[0], b, n), band_level(power[1], b, n)); }

void vis_levels(float *out, int n)
{
    analyse();
    for (int i = 0; i < n; i++) out[i] = band_loudest(i, n);
}

/* Follows the sound for the modes that move with the beat. */
typedef struct {
    float slow[24], usual, wait;
    float level, bass; /* 0 to 1 */
} pulse;

/* Returns the strength of a beat that starts now, 0 to 1, or 0. A beat is a
 * sudden rise in many bands at once, compared to what is usual in the track. */
static float pulse_step(pulse *p, float dt)
{
    const int n = (int)LEN(p->slow);
    float rise = 0, sum = 0, bass = 0;
    for (int b = 0; b < n; b++) {
        float v = band_loudest(b, n);
        rise += MAX(v - p->slow[b], 0.0f) / (float)n;
        sum += v / (float)n;
        if (b < 4) bass += v / 4;
        p->slow[b] += (v - p->slow[b]) * (1.0f - expf(-dt * 9.0f));
    }
    p->level += (sum - p->level) * (1.0f - expf(-dt * 6.0f));
    p->bass += (bass - p->bass) * (1.0f - expf(-dt * (bass > p->bass ? 30.0f : 7.0f)));
    float strength = rise - p->usual * 1.6f - 0.02f;
    p->usual += (rise - p->usual) * (1.0f - expf(-dt * 1.5f));
    p->wait -= dt;
    if (strength <= 0 || p->wait > 0) return 0;
    p->wait = 0.17f;
    return MIN(strength * 8.0f, 1.0f);
}

static bool band_step(band *b, float target, float dt)
{
    if (target > b->level) b->level += (target - b->level) * (1.0f - expf(-dt * 38.0f));
    else b->level = MAX(target, b->level - FALL_PER_S * dt * (0.35f + b->level));
    if (b->level >= b->peak) {
        b->peak = b->level;
        b->hold = PEAK_HOLD_S;
        b->speed = 0;
    } else if ((b->hold -= dt) < 0) {
        b->speed += 1.8f * dt;
        b->peak = MAX(b->peak - b->speed * dt, b->level);
    }
    return b->peak > 0.004f;
}

/* ----------------------------------------------------------------- bars --- */

typedef struct {
    int n, width, gap, x0;
} bar_layout;

static bar_layout layout_bars(int w)
{
    bar_layout l = {.width = w >= 160 ? 3 : w >= 36 ? 2 : 1, .gap = 1};
    l.n = CLAMP((w + l.gap) / (l.width + l.gap), 1, MAX_BANDS);
    l.x0 = (w - (l.n * (l.width + l.gap) - l.gap)) / 2;
    return l;
}

/* Draws a column of `h` cells filled to `level`; `up` selects the direction. */
static void draw_bar(int x, int y0, int w, int h, const band *b, bool up)
{
    int eighths = (int)(b->level * (float)h * 8.0f + 0.5f);
    int peak = (int)(b->peak * (float)h * 8.0f + 0.5f) - 1;
    for (int i = 0; i < h; i++) {
        int y = up ? y0 + h - 1 - i : y0 + i;
        int fill = CLAMP(eighths - i * 8, 0, 8);
        color c = theme_level(((float)i + 0.5f) / (float)h);
        uint32_t ch = 0;
        style st = on_bg(c);
        if (fill) {
            ch = 0x2580u + (uint32_t)fill; /* lower blocks, U+2581 to U+2588 */
            if (!up && fill < 8) {
                /* Upper blocks do not exist in eighths: reverse a lower one. */
                ch = 0x2580u + (uint32_t)(8 - fill);
                st.attr = ATTR_REVERSE;
            }
        } else if (b->peak > 0.02f && peak / 8 == i) {
            ch = up ? (peak % 8 < 4 ? 0x2581 : 0x2594) : (peak % 8 < 4 ? 0x2594 : 0x2581);
            st = on_bg(color_mix(c, TH.fg, 0.45f));
        }
        if (ch)
            for (int k = 0; k < w; k++) scr_put(x + k, y, ch, st);
    }
}

static bool draw_bars(rect r, float dt)
{
    static band bands[MAX_BANDS];
    bar_layout l = layout_bars(r.w);
    bool alive = false;
    for (int i = 0; i < l.n; i++) {
        float v = MAX(band_level(power[0], i, l.n), band_level(power[1], i, l.n));
        alive |= band_step(&bands[i], v, dt);
        draw_bar(r.x + l.x0 + i * (l.width + l.gap), r.y, l.width, r.h, &bands[i], true);
    }
    return alive;
}

/* Left channel grows upwards, right channel downwards. */
static bool draw_mirror(rect r, float dt)
{
    static band bands[2][MAX_BANDS];
    bar_layout l = layout_bars(r.w);
    int up = r.h / 2, down = r.h - up;
    bool alive = false;
    for (int i = 0; i < l.n; i++) {
        int x = r.x + l.x0 + i * (l.width + l.gap);
        alive |= band_step(&bands[0][i], band_level(power[0], i, l.n), dt);
        alive |= band_step(&bands[1][i], band_level(power[1], i, l.n), dt);
        draw_bar(x, r.y, l.width, up, &bands[0][i], true);
        draw_bar(x, r.y + up, l.width, down, &bands[1][i], false);
    }
    return alive;
}

/* The twelve notes of the scale, whatever the octave. */
static bool draw_notes(rect r, float dt)
{
    static const char *const note[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    static band bands[12];
    static float loudest;
    static float sum[FFT_BINS];
    if (r.w < 12) return false;
    for (int i = 0; i < FFT_BINS; i++) sum[i] = power[0][i] + power[1][i];
    float v[12], top = 0;
    fft_notes(sum, rate, v);
    for (int i = 0; i < 12; i++) top = MAX(top, v[i]);
    /* The strongest note fills the height; the scale follows the music slowly. */
    loudest += (top - loudest) * (1.0f - expf(-dt * (top > loudest ? 15.0f : 0.7f)));
    float full = MAX(loudest, 0.004f);
    int gap = r.w >= 47 ? 2 : r.w >= 23, width = MIN((r.w - 11 * gap) / 12, 8);
    int x0 = r.x + (r.w - 12 * width - 11 * gap) / 2, h = r.h >= 3 ? r.h - 1 : r.h;
    bool alive = false;
    for (int i = 0; i < 12; i++) {
        int x = x0 + i * (width + gap);
        alive |= band_step(&bands[i], MIN(v[i] / full, 1.0f), dt);
        draw_bar(x, r.y, width, h, &bands[i], true);
        if (h == r.h) continue;
        bool on = bands[i].level > 0.5f;
        int len = MIN((int)strlen(note[i]), width);
        scr_text(x + (width - len) / 2, r.y + h, len, note[i],
                 (style){on ? TH.accent : TH.dim, TH.bg, on ? ATTR_BOLD : 0});
    }
    return alive;
}

/* A column of the loudness history: `inner` filled inside `outer`, 0 to 1. */
static void draw_loud(int x, int y0, int h, float inner, float outer, bool up)
{
    int e1 = (int)(inner * (float)h * 8.0f + 0.5f), e2 = (int)(outer * (float)h * 8.0f + 0.5f);
    for (int i = 0; i < h && e2 > i * 8; i++) {
        int f1 = CLAMP(e1 - i * 8, 0, 8), f2 = CLAMP(e2 - i * 8, 0, 8), y = up ? y0 + h - 1 - i : y0 + i;
        color c = theme_level(((float)i + 0.5f) / (float)h), back = faded(c, 0.39f);
        int f = f1 ? f1 : f2;
        style st = {f1 ? c : back, f1 && f2 == 8 ? back : TH.bg, up || f == 8 ? 0 : ATTR_REVERSE};
        /* Growing downwards needs upper blocks: a reversed lower one. */
        scr_put(x, y, 0x2580u + (uint32_t)(up || f == 8 ? f : 8 - f), st);
    }
}

/* The last seconds as an audio editor shows them: peaks with the average level
 * inside, the left channel above the right one. */
static bool draw_loudness(rect r, float dt)
{
    typedef struct {
        float peak[2], mean[2];
    } column;
    static column hist[1024];
    static int head;
    static float due;
    const int size = (int)LEN(hist);
    const float per_s = 20.0f;
    for (due = MIN(due + dt * per_s, 4.0f); due >= 1.0f; due -= 1.0f) {
        /* A late frame catches up with the older samples first. */
        int len = MIN((int)((float)rate / per_s), FFT_SIZE), end = FFT_SIZE - (int)(due - 1.0f) * len;
        column c = {0};
        int from = MAX(end - len, 0);
        for (int i = from; i < end; i++)
            for (int k = 0; k < 2; k++) {
                float v = fabsf(samples[i * 2 + k]);
                c.peak[k] = MAX(c.peak[k], v);
                c.mean[k] += v * v;
            }
        for (int k = 0; k < 2; k++) {
            c.peak[k] = MIN(c.peak[k], 1.0f);
            c.mean[k] = MIN(sqrtf(c.mean[k] / (float)MAX(end - from, 1)), c.peak[k]);
        }
        if (end > from) {
            hist[head] = c;
            head = (head + 1) % size;
        }
    }
    int up = r.h / 2, down = r.h - up;
    bool alive = false;
    for (int x = 0; x < MIN(r.w, size); x++) {
        const column *c = &hist[(head - 1 - x + size) % size];
        alive |= c->peak[0] > 0.002f || c->peak[1] > 0.002f;
        draw_loud(r.x + r.w - 1 - x, r.y, up, c->mean[0], c->peak[0], true);
        draw_loud(r.x + r.w - 1 - x, r.y + up, down, c->mean[1], c->peak[1], false);
    }
    return alive;
}

/* -------------------------------------------------------------- braille --- */

/* Every cell holds 2 x 4 dots and one colour. */
static struct {
    uint8_t *dots;
    color *tint;
    size_t cap, tint_cap;
    int w, h;
} canvas;

static void canvas_clear(int w, int h)
{
    scratch((void **)&canvas.dots, &canvas.cap, (size_t)w * (size_t)h);
    memset(canvas.dots, 0, (size_t)w * (size_t)h);
    canvas.w = w;
    canvas.h = h;
}

static void canvas_dot(int x, int y)
{
    static const uint8_t bit[4][2] = {{1, 8}, {2, 16}, {4, 32}, {64, 128}};
    if (x < 0 || y < 0 || x >= canvas.w * 2 || y >= canvas.h * 4) return;
    canvas.dots[(size_t)(y / 4) * (size_t)canvas.w + (size_t)(x / 2)] |= bit[y & 3][x & 1];
}

/* The first dot in a cell decides its colour. */
static void canvas_plot(int x, int y, color c)
{
    if (x < 0 || y < 0 || x >= canvas.w * 2 || y >= canvas.h * 4) return;
    size_t i = (size_t)(y / 4) * (size_t)canvas.w + (size_t)(x / 2);
    if (!canvas.dots[i]) canvas.tint[i] = c;
    canvas_dot(x, y);
}

/* A line between two points, which may lie outside. */
static void canvas_line(float x0, float y0, float x1, float y1, color c)
{
    int n = CLAMP((int)MAX(fabsf(x1 - x0), fabsf(y1 - y0)), 0, 64) + 1;
    for (int i = 0; i <= n; i++) {
        float t = (float)i / (float)n;
        canvas_plot((int)floorf(x0 + (x1 - x0) * t), (int)floorf(y0 + (y1 - y0) * t), c);
    }
}

static void canvas_begin(rect r)
{
    canvas_clear(r.w, r.h);
    scratch((void **)&canvas.tint, &canvas.tint_cap, (size_t)r.w * (size_t)r.h * sizeof *canvas.tint);
}

static void canvas_show(rect r)
{
    for (int y = 0; y < r.h; y++)
        for (int x = 0; x < r.w; x++) {
            size_t i = (size_t)y * (size_t)r.w + (size_t)x;
            if (canvas.dots[i]) scr_put(r.x + x, r.y + y, 0x2800u + canvas.dots[i], on_bg(canvas.tint[i]));
        }
}

/* The spectrum around a circle that swells with the bass. The channels take
 * one side each, with the low notes at the bottom. */
static bool draw_circle(rect r, float dt)
{
    static band bands[2][MAX_BANDS];
    static pulse beat;
    pulse_step(&beat, dt);
    canvas_begin(r);
    float cx = (float)r.w - 0.5f, cy = (float)r.h * 2.0f - 0.5f;
    /* A low panel gets an ellipse, as a circle would leave most of it empty. */
    float ry = cy, rx = MIN(cx, ry * (r.h < 16 ? 4.0f : 1.0f)), inner = 0.32f + 0.12f * beat.bass;
    int n = CLAMP((int)(0.45f * (float)M_PI * (rx + ry) * 0.5f / 2.5f), 6, MAX_BANDS);
    int steps = (int)(MAX(rx, ry) * 1.5f) + 1;
    bool alive = false;
    for (int side = 0; side < 2; side++)
        for (int i = 0; i < n; i++) {
            band *b = &bands[side][i];
            alive |= band_step(b, band_level(power[side], i, n), dt);
            float angle = ((float)i + 0.5f) / (float)n * (float)M_PI;
            float dx = sinf(angle) * rx * (side ? 1.0f : -1.0f), dy = cosf(angle) * ry;
            int fill = (int)(MIN(b->level * 1.25f, 1.0f) * (1.0f - inner) * (float)steps);
            for (int k = 0; k <= fill; k++) {
                float at = inner + (float)k / (float)steps;
                color c = theme_level(roundf((at - inner) / (1.0f - inner) * 16.0f) / 16.0f);
                canvas_plot((int)(cx + dx * at + 0.5f), (int)(cy + dy * at + 0.5f), c);
            }
        }
    canvas_show(r);
    return alive;
}

/* Spectra as a mountain range that drifts away from the viewer. The nearest
 * ridge follows the music and keeps its shape once the next one appears. */
static bool draw_landscape(rect r, float dt)
{
    enum { DEPTH = 32 };
    static float hist[DEPTH][96];
    static int *top; /* per dot column: nothing below it is visible any more */
    static size_t cap;
    static int n, head;
    static float due;
    int cols = r.w * 2, rows = r.h * 4, lines = CLAMP(rows / 6, 5, DEPTH), want = CLAMP(r.w / 3, 2, 96);
    if (n != want) {
        n = want;
        memset(hist, 0, sizeof hist);
    }
    const float ridges_per_s = 2.0f;
    for (due += dt * ridges_per_s; due >= 1.0f; due -= 1.0f) {
        int next = (head + 1) % DEPTH;
        memcpy(hist[next], hist[head], sizeof hist[next]);
        head = next;
    }
    for (int b = 0; b < n; b++) {
        float v = band_loudest(b, n), *near = &hist[head][b];
        *near += (v * v - *near) * (1.0f - expf(-dt * (v * v > *near ? 20.0f : 5.0f)));
    }
    scratch((void **)&top, &cap, (size_t)cols * sizeof *top);
    for (int x = 0; x < cols; x++) top[x] = rows;
    canvas_begin(r);
    bool alive = false;
    const float tilt = 1.3f, least = 1.0f / (1.0f + tilt), horizon = (float)rows * 0.3f;
    for (int j = 0; j < lines; j++) {
        const float *v = hist[(head - j + DEPTH) % DEPTH];
        float z = ((float)j + due) / (float)lines, scale = 1.0f / (1.0f + tilt * z);
        float base = horizon + ((float)rows - 1.0f - horizon) * (scale - least) / (1.0f - least);
        float half = (float)cols * 0.5f * scale, height = (float)rows * 0.62f * scale;
        int x0 = MAX((int)((float)cols * 0.5f - half), 0), x1 = MIN((int)((float)cols * 0.5f + half), cols - 1);
        int before = -1;
        for (int x = x0; x <= x1; x++) {
            float at = CLAMP(((float)(x - x0) / (float)MAX(x1 - x0, 1)) * (float)(n - 1), 0.0f, (float)(n - 1));
            int b = MIN((int)at, n - 2);
            float t = at - (float)b;
            t = t * t * (3 - 2 * t); /* round summits */
            float level = v[b] * (1 - t) + v[b + 1] * t;
            alive |= level > 0.004f;
            int y = MAX((int)(base - level * height), 0);
            if (before < 0) before = y;
            color c = faded(theme_level(roundf(level * 16.0f) / 16.0f), 1.0f - 0.7f * roundf(z * 12.0f) / 12.0f);
            for (int k = MIN(before, y); k <= MAX(before, y); k++)
                if (k < top[x]) canvas_plot(x, k, c);
            top[x] = MIN(top[x], y);
            before = y;
        }
    }
    canvas_show(r);
    return alive;
}

/* Every beat sets off a rocket; stronger ones burst wider. */
static bool draw_fireworks(rect r, float dt)
{
    typedef struct {
        float x, y, vx, vy, age, life, hue;
    } spark;
    static spark sparks[2400];
    static int count, w, h;
    static pulse beat;
    static float quiet;
    if (w != r.w || h != r.h) {
        w = r.w;
        h = r.h;
        count = 0;
    }
    const float drag = 2.4f, cols = (float)r.w * 2, rows = (float)r.h * 4;
    float strength = pulse_step(&beat, dt);
    /* Music without beats is not left in the dark. */
    quiet += dt;
    if (strength <= 0 && quiet > 1.2f && beat.level > 0.08f) strength = 0.1f;
    if (strength > 0) {
        quiet = 0;
        float x = cols * (0.12f + 0.76f * random_unit()), y = rows * (0.2f + 0.4f * random_unit());
        float hue = random_unit(), size = MIN(rows, cols) * (0.35f + 0.35f * strength);
        int n = MIN(30 + (int)(size * (2.5f + 2.0f * strength)), (int)LEN(sparks) - count);
        for (int i = 0; i < n; i++) {
            /* Most sparks form the shell, the others fill it. */
            float angle = 2.0f * (float)M_PI * random_unit(), v = size * drag * sqrtf(0.35f + 0.65f * random_unit());
            sparks[count++] = (spark){.x = x, .y = y, .vx = cosf(angle) * v, .vy = sinf(angle) * v,
                                      .life = 1.0f + 1.0f * random_unit(), .hue = hue + 0.25f * random_unit()};
        }
    }
    canvas_begin(r);
    float keep = expf(-dt * drag);
    for (int i = 0; i < count;) {
        spark *s = &sparks[i];
        s->age += dt;
        if (s->age >= s->life || s->y > rows) {
            *s = sparks[--count];
            continue;
        }
        s->vx *= keep;
        s->vy = s->vy * keep + rows * 0.5f * dt;
        s->x += s->vx * dt;
        s->y += s->vy * dt;
        float left = 1.0f - s->age / s->life;
        color c = left > 0.85f ? TH.fg : faded(theme_level(MIN(s->hue, 1.0f)), roundf(MIN(left * 1.5f, 1.0f) * 10.0f) / 10.0f);
        canvas_line(s->x, s->y, s->x - s->vx * 0.09f, s->y - s->vy * 0.09f, c);
        i++;
    }
    canvas_show(r);
    return count > 0 || beat.level > 0.01f;
}

/* A flight through the stars; loud music and bass speed it up. */
static bool draw_stars(rect r, float dt)
{
    typedef struct {
        float x, y, z;
    } star;
    static star stars[600];
    static pulse beat;
    static bool ready;
    if (!ready)
        for (size_t i = 0; i < LEN(stars); i++)
            stars[i] = (star){random_unit() * 2 - 1, random_unit() * 2 - 1, 0.05f + 0.95f * random_unit()};
    ready = true;
    float kick = pulse_step(&beat, dt);
    static float boost;
    boost = MAX(boost * expf(-dt * 5.0f), kick);
    float speed = beat.level < 0.01f ? 0 : beat.level * (0.25f + 0.9f * beat.bass * beat.bass + 0.8f * boost);
    int n = CLAMP(r.w * r.h / 9, 24, (int)LEN(stars));
    float cx = (float)r.w, cy = (float)r.h * 2.0f;
    canvas_begin(r);
    for (int i = 0; i < n; i++) {
        star *s = &stars[i];
        s->z -= speed * dt;
        if (s->z < 0.03f || fabsf(s->x) > s->z * 1.05f || fabsf(s->y) > s->z * 1.05f) {
            /* Out of sight: a new one appears in the distance. */
            float z = 0.6f + 0.4f * random_unit();
            *s = (star){(random_unit() * 2 - 1) * z, (random_unit() * 2 - 1) * z, z};
        }
        float tail = s->z + speed * 0.07f, near = 1.0f - s->z;
        color c = faded(theme_level(roundf(near * 12.0f) / 12.0f), 0.3f + 0.7f * roundf(near * 12.0f) / 12.0f);
        canvas_line(cx + s->x / s->z * cx, cy + s->y / s->z * cy, cx + s->x / tail * cx, cy + s->y / tail * cy, c);
    }
    canvas_show(r);
    return speed > 0.002f;
}

static bool draw_wave(rect r)
{
    int cols = r.w * 2, rows = r.h * 4, span = MIN(FFT_SIZE / 2, cols * 6);
    /* Start at a rising zero crossing so that the picture stands still. */
    const float *s = samples + (FFT_SIZE - span) * 2;
    for (int i = FFT_SIZE - span; i > FFT_SIZE - span - span / 2 && i > 1; i--) {
        float a = samples[i * 2 - 2] + samples[i * 2 - 1], b = samples[i * 2] + samples[i * 2 + 1];
        if (a < 0 && b >= 0) {
            s = samples + i * 2;
            break;
        }
    }
    canvas_clear(r.w, r.h);
    float loud = 0;
    int prev = -1;
    for (int x = 0; x < cols; x++) {
        int i0 = x * span / cols, i1 = MAX((x + 1) * span / cols, i0 + 1);
        float v = 0;
        for (int i = i0; i < i1; i++) v += (s[i * 2] + s[i * 2 + 1]) * 0.5f;
        v /= (float)(i1 - i0);
        loud = MAX(loud, fabsf(v));
        int y = CLAMP((int)(((float)rows - 1) * (0.5f - v * 0.5f) + 0.5f), 0, rows - 1);
        if (prev < 0) prev = y;
        for (int k = MIN(prev, y); k <= MAX(prev, y); k++) canvas_dot(x, k);
        prev = y;
    }
    for (int y = 0; y < r.h; y++) {
        float d = fabsf(((float)y + 0.5f) / (float)r.h - 0.5f) * 2.0f;
        style st = on_bg(theme_level(d));
        for (int x = 0; x < r.w; x++) {
            uint8_t v = canvas.dots[y * r.w + x];
            if (v) scr_put(r.x + x, r.y + y, 0x2800u + v, st);
        }
    }
    return loud > 0.0005f;
}

/* Mid on the vertical axis and side on the horizontal one: mono is a vertical
 * line, wide stereo fills the field. */
static bool draw_vector(rect r, float dt)
{
    static float *glow;
    static size_t cap;
    static int gw, gh;
    size_t n = (size_t)r.w * (size_t)r.h;
    scratch((void **)&glow, &cap, n * sizeof *glow);
    if (gw != r.w || gh != r.h) {
        memset(glow, 0, n * sizeof *glow);
        gw = r.w;
        gh = r.h;
    }
    canvas_clear(r.w, r.h);
    float cx = (float)r.w, cy = (float)r.h * 2.0f; /* centre, in dots */
    /* Quiet recordings are magnified; the gain follows the level slowly. */
    static float level = 0.5f;
    float top = 0.12f;
    for (int i = (FFT_SIZE - 1600) * 2; i < FFT_SIZE * 2; i++) top = MAX(top, fabsf(samples[i]));
    level += (top - level) * (1.0f - expf(-dt * (top > level ? 12.0f : 0.8f)));
    float size = MIN(cx, cy) * 0.95f / level, loud = 0;
    for (int i = FFT_SIZE - 1600; i < FFT_SIZE; i++) {
        float a = samples[i * 2], b = samples[i * 2 + 1];
        float mid = (a + b) * 0.5f, side = (b - a) * 0.5f;
        loud = MAX(loud, fabsf(a) + fabsf(b));
        if (fabsf(a) + fabsf(b) < 0.002f) continue;
        canvas_dot((int)(cx + side * size * 1.4f), (int)(cy - mid * size));
    }
    float keep = expf(-dt * 7.0f);
    bool alive = loud > 0.002f;
    for (int y = 0; y < r.h; y++)
        for (int x = 0; x < r.w; x++) {
            size_t i = (size_t)y * (size_t)r.w + (size_t)x;
            uint8_t v = canvas.dots[i];
            glow[i] = v ? 1.0f : glow[i] * keep;
            if (v) {
                float dx = ((float)x * 2 - cx) / cx, dy = ((float)y * 4 - cy) / cy;
                scr_put(r.x + x, r.y + y, 0x2800u + v, on_bg(theme_level(sqrtf(dx * dx + dy * dy))));
            } else if (glow[i] > 0.12f) {
                scr_put(r.x + x, r.y + y, 0x00b7, on_bg(faded(TH.grad[0], glow[i] * 0.8f)));
                alive = true;
            }
        }
    return alive;
}

/* --------------------------------------------------------- half blocks --- */

/* Two square pixels per cell. `level` values are 0 to 1. */
static void put_pixels(int x, int y, float top, float bottom)
{
    /* Coarse steps keep runs of equal colour, and so the output, short. */
    color a = theme_heat(roundf(top * 28.0f) / 28.0f), b = theme_heat(roundf(bottom * 28.0f) / 28.0f);
    if (a == b) scr_put(x, y, ' ', (style){TH.fg, a, 0});
    else if (a == COL_DEFAULT) scr_put(x, y, 0x2584, (style){b, a, 0}); /* only a background can have it */
    else scr_put(x, y, 0x2580, (style){a, b, 0});
}

static bool draw_spectrogram(rect r, float dt)
{
    static float *hist; /* ring of columns, rows entries each */
    static size_t cap;
    static int cols, rows, head;
    static float due;
    int h = r.h * 2;
    if (cols != r.w || rows != h) {
        scratch((void **)&hist, &cap, (size_t)r.w * (size_t)h * sizeof *hist);
        memset(hist, 0, (size_t)r.w * (size_t)h * sizeof *hist);
        cols = r.w;
        rows = h;
        head = 0;
    }
    for (due = MIN(due + dt * 24.0f, 4.0f); due >= 1.0f; due -= 1.0f) {
        float *c = hist + (size_t)head * (size_t)rows;
        for (int y = 0; y < rows; y++) {
            int b = rows - 1 - y;
            float v = MAX(band_level(power[0], b, rows), band_level(power[1], b, rows));
            c[y] = v * v;
        }
        head = (head + 1) % cols;
    }
    bool alive = false;
    for (int x = 0; x < cols; x++) {
        const float *c = hist + (size_t)((head + x) % cols) * (size_t)rows;
        for (int y = 0; y < r.h; y++) {
            alive |= c[y * 2] > 0.02f || c[y * 2 + 1] > 0.02f;
            put_pixels(r.x + x, r.y + y, c[y * 2], c[y * 2 + 1]);
        }
    }
    return alive;
}

static bool draw_fire(rect r, float dt)
{
    static float *heat;
    static size_t cap;
    static int w, h;
    static float due;
    if (w != r.w || h != r.h * 2 + 1) {
        w = r.w;
        h = r.h * 2 + 1; /* one hidden row of embers */
        scratch((void **)&heat, &cap, (size_t)w * (size_t)h * sizeof *heat);
        memset(heat, 0, (size_t)w * (size_t)h * sizeof *heat);
    }
    static float flicker[MAX_BANDS];
    int n = MIN(w, MAX_BANDS);
    for (due = MIN(due + dt * 30.0f, 3.0f); due >= 1.0f; due -= 1.0f) {
        float *base = heat + (size_t)(h - 1) * (size_t)w;
        for (int x = 0; x < w; x++) {
            int b = x * n / w;
            float v = MAX(band_level(power[0], b, n), band_level(power[1], b, n));
            flicker[b] = flicker[b] * 0.6f + (float)(rng_next() & 255) / 255.0f * 0.4f;
            float fuel = v < 0.02f ? 0.0f : MIN(powf(v, 0.7f) * (0.7f + 0.7f * flicker[b]), 1.0f);
            base[x] = base[x] * 0.65f + fuel * 0.35f; /* embers glow on, which avoids flat waves */
        }
        float cool = 1.35f / (float)h;
        for (int y = 0; y < h - 1; y++)
            for (int x = 0; x < w; x++) {
                uint32_t q = rng_next();
                int sx = CLAMP(x + (int)(q & 3) - 1 - (int)(q >> 2 & 1), 0, w - 1);
                const float *below = heat + (size_t)(y + 1) * (size_t)w;
                float v = below[sx] * 0.7f + below[x] * 0.3f - cool * (float)(q >> 8 & 255) / 255.0f;
                heat[(size_t)y * (size_t)w + (size_t)x] = MAX(v, 0.0f);
            }
    }
    bool alive = false;
    for (int y = 0; y < r.h; y++)
        for (int x = 0; x < w; x++) {
            float a = heat[(size_t)(y * 2) * (size_t)w + (size_t)x];
            float b = heat[(size_t)(y * 2 + 1) * (size_t)w + (size_t)x];
            alive |= a > 0.02f || b > 0.02f;
            put_pixels(r.x + x, r.y + y, a, b);
        }
    return alive;
}

/* ----------------------------------------------------------------- rain --- */

/* Falling characters. Every column belongs to a band, which decides how often
 * and how fast they fall. */
static bool draw_rain(rect r, float dt)
{
    static const char glyphs[] = "0123456789ABCDEFGHJKLMNPRSTUVXYZ#$%&*+-/<=>?";
    typedef struct {
        float glow;
        char ch;
    } cell;
    static cell *cells;
    static float *drops; /* row of the falling end per column, below 0 for none */
    static size_t cap, drops_cap;
    static int w, h;
    size_t n = (size_t)r.w * (size_t)r.h;
    if (w != r.w || h != r.h) {
        w = r.w;
        h = r.h;
        scratch((void **)&cells, &cap, n * sizeof *cells);
        scratch((void **)&drops, &drops_cap, (size_t)w * sizeof *drops);
        memset(cells, 0, n * sizeof *cells);
        for (int x = 0; x < w; x++) drops[x] = -1;
    }
    float keep = expf(-dt * 70.0f / (float)(h + 10));
    bool alive = false;
    for (size_t i = 0; i < n; i++) cells[i].glow *= keep;
    int bands = MIN(w, MAX_BANDS);
    for (int x = 0; x < w; x++) {
        float v = band_loudest(x * bands / w, bands);
        if (drops[x] < 0) {
            if (v < 0.05f || random_unit() > dt * (0.1f + 2.5f * v * v)) continue;
            drops[x] = 0;
            cells[x] = (cell){1, glyphs[rng_next() % (sizeof glyphs - 1)]};
        }
        float to = drops[x] + dt * (4.0f + (float)h * (0.35f + v));
        for (int y = (int)drops[x] + 1; y <= (int)to && y < h; y++)
            cells[(size_t)y * (size_t)w + (size_t)x] = (cell){1, glyphs[rng_next() % (sizeof glyphs - 1)]};
        drops[x] = to < (float)h ? to : -1;
        alive = true;
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const cell *c = &cells[(size_t)y * (size_t)w + (size_t)x];
            if (c->glow < 0.08f) continue;
            alive = true;
            bool end = drops[x] >= 0 && (int)drops[x] == y;
            float g = ceilf(c->glow * 10.0f) / 10.0f;
            scr_put(r.x + x, r.y + y, (uint32_t)c->ch,
                    end ? (style){TH.fg, TH.bg, ATTR_BOLD} : on_bg(faded(theme_level(g), g)));
        }
    return alive;
}

/* ------------------------------------------------------------------- VU --- */

static bool draw_vu(rect r, float dt)
{
    static band ch[2];
    const float lowest = -48.0f;
    int thick = CLAMP((r.h - 1) / 3, 1, 4);
    bool gap = r.h >= thick * 2 + 2, scale = r.h >= thick * 2 + 1;
    int total = thick * 2 + gap + scale, y = r.y + MAX((r.h - total) / 2, 0);
    int x0 = r.x + 3, w = r.w - 11;
    if (w < 8) return false;
    bool alive = false;
    for (int c = 0; c < 2; c++) {
        float sum = 0, top = 0;
        for (int i = FFT_SIZE - 2048; i < FFT_SIZE; i++) {
            float v = samples[i * 2 + c];
            sum += v * v;
            top = MAX(top, fabsf(v));
        }
        /* +3 dB makes a full-scale sine read 0 dB, as on hardware meters. */
        float db = 10.0f * log10f(sum / 2048.0f + 1e-10f) + 3.0f;
        alive |= band_step(&ch[c], CLAMP(1.0f - db / lowest, 0.0f, 1.0f), dt);
        int fill = (int)(ch[c].level * (float)w * 8.0f + 0.5f), peak = (int)(ch[c].peak * (float)(w - 1) + 0.5f);
        char text[16];
        snprintf(text, sizeof text, "%6.1f", top > 0.0001f ? (double)(20.0f * log10f(top)) : -99.9);
        for (int row = 0; row < thick && y < r.y + r.h; row++, y++) {
            for (int x = 0; x < w; x++) {
                float t = (float)x / (float)w;
                int f = CLAMP(fill - x * 8, 0, 8);
                color col = theme_level(t);
                if (f == 8) scr_put(x0 + x, y, 0x2588, on_bg(col));
                else if (f) scr_put(x0 + x, y, 0x2590u - (uint32_t)f, (style){col, color_mix(TH.bg, TH.border, 0.5f), 0});
                else scr_put(x0 + x, y, ' ', (style){col, color_mix(TH.bg, TH.border, 0.5f), 0});
                if (x == peak && f < 8 && ch[c].peak > 0.01f)
                    scr_put(x0 + x, y, 0x258c, (style){TH.fg, color_mix(TH.bg, TH.border, 0.5f), 0});
            }
            if (row == (thick - 1) / 2) {
                scr_put(r.x + 1, y, c ? 'R' : 'L', (style){TH.accent, TH.bg, ATTR_BOLD});
                scr_text(x0 + w + 1, y, 6, text, on_bg(TH.dim));
            }
        }
        if (c == 0 && gap) y++;
    }
    if (scale && y < r.y + r.h) {
        static const int marks[] = {-40, -30, -20, -12, -6, -3, 0};
        int last = -10;
        for (size_t i = 0; i < LEN(marks); i++) {
            char t[8];
            int x = (int)((1.0f - (float)marks[i] / lowest) * (float)(w - 1)), n = snprintf(t, sizeof t, "%d", marks[i]);
            x = MIN(x, w - n);
            if (x <= last) continue;
            scr_text(x0 + x, y, n, t, on_bg(TH.dim));
            last = x + n;
        }
    }
    return alive;
}

bool vis_draw(vis_mode m, rect r, float dt)
{
    if (r.w < 4 || r.h < 1) return false;
    dt = CLAMP(dt, 0.0f, 0.2f);
    if (m == VIS_WAVE || m == VIS_LOUDNESS || m == VIS_VECTOR || m == VIS_VU) rate = player_tap(samples, FFT_SIZE);
    else analyse();
    switch (m) {
    case VIS_BARS: return draw_bars(r, dt);
    case VIS_MIRROR: return draw_mirror(r, dt);
    case VIS_CIRCLE: return draw_circle(r, dt);
    case VIS_WAVE: return draw_wave(r);
    case VIS_LOUDNESS: return draw_loudness(r, dt);
    case VIS_SPECTROGRAM: return draw_spectrogram(r, dt);
    case VIS_LANDSCAPE: return draw_landscape(r, dt);
    case VIS_NOTES: return draw_notes(r, dt);
    case VIS_VECTOR: return draw_vector(r, dt);
    case VIS_VU: return draw_vu(r, dt);
    case VIS_FIRE: return draw_fire(r, dt);
    case VIS_FIREWORKS: return draw_fireworks(r, dt);
    case VIS_STARS: return draw_stars(r, dt);
    case VIS_RAIN: return draw_rain(r, dt);
    case VIS_COUNT: break;
    }
    return false;
}
