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

static const char *const names[VIS_COUNT] = {"Spectrum", "Mirror", "Wave", "Spectrogram", "Stereo field", "VU meter", "Fire"};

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

/* -------------------------------------------------------------- braille --- */

/* Every cell holds 2 x 4 dots. */
static struct {
    uint8_t *dots;
    size_t cap;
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
                scr_put(r.x + x, r.y + y, 0x00b7, on_bg(color_mix(TH.bg, TH.grad[0], glow[i] * 0.8f)));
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
    if (m == VIS_WAVE || m == VIS_VECTOR || m == VIS_VU) rate = player_tap(samples, FFT_SIZE);
    else analyse();
    switch (m) {
    case VIS_BARS: return draw_bars(r, dt);
    case VIS_MIRROR: return draw_mirror(r, dt);
    case VIS_WAVE: return draw_wave(r);
    case VIS_SPECTROGRAM: return draw_spectrogram(r, dt);
    case VIS_VECTOR: return draw_vector(r, dt);
    case VIS_VU: return draw_vu(r, dt);
    case VIS_FIRE: return draw_fire(r, dt);
    case VIS_COUNT: break;
    }
    return false;
}
