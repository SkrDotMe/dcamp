#include "eq.h"

#include <math.h>
#include <string.h>
#include <strings.h>

#define Q 1.41f /* one octave */

const int eq_hz[EQ_BANDS] = {31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000};

/* ------------------------------------------------------------- presets --- */

static const struct {
    const char *name;
    int8_t db[EQ_BANDS];
} presets[] = {
    {"Flat", {0}},
    {"Bass", {6, 6, 5, 3, 1, 0, 0, 0, 0, 0}},
    {"Treble", {0, 0, 0, 0, 0, 1, 2, 4, 5, 6}},
    {"Loudness", {6, 5, 2, 0, -1, -1, 0, 1, 4, 5}},
    {"Speech", {-10, -8, -4, 0, 2, 4, 4, 3, 0, -4}},
    {"Headphones", {4, 3, 1, 0, -1, 0, 1, -2, 1, 3}},
    {"Small speakers", {-8, -2, 5, 4, 1, 0, 1, 2, 3, 3}},
    {"Rock", {4, 3, 2, 0, -1, -1, 0, 2, 3, 4}},
    {"Electronic", {5, 5, 2, 0, -2, 1, 0, 1, 4, 5}},
    {"Acoustic", {3, 3, 2, 1, 1, 1, 2, 3, 2, 1}},
    {"Vocal", {-3, -3, -2, 0, 3, 4, 4, 2, 0, -2}},
    {"Night", {-8, -6, -3, 0, 1, 2, 2, 1, -1, -3}},
};

int eq_preset_count(void) { return LEN(presets); }
const char *eq_preset_name(int i) { return presets[i].name; }

int eq_preset_find(const char *name)
{
    for (size_t i = 0; i < LEN(presets); i++)
        if (!strcasecmp(name, presets[i].name)) return (int)i;
    return -1;
}

void eq_preset_apply(eq_settings *s, int i) { memcpy(s->db, presets[i].db, sizeof s->db); }

int eq_preset_of(const eq_settings *s)
{
    for (size_t i = 0; i < LEN(presets); i++)
        if (!memcmp(s->db, presets[i].db, sizeof s->db)) return (int)i;
    return -1;
}

/* -------------------------------------------------------------- design --- */

float eq_response(const eq_filter *f, float hz, uint32_t rate)
{
    double w = 2 * M_PI * hz / rate, c1 = cos(w), s1 = sin(w), c2 = cos(2 * w), s2 = sin(2 * w);
    double power = (double)f->preamp * f->preamp;
    for (int i = 0; i < EQ_BANDS; i++) {
        if (!(f->active >> i & 1)) continue;
        double b0 = f->band[i].b0, b1 = f->band[i].b1, b2 = f->band[i].b2, a1 = f->band[i].a1, a2 = f->band[i].a2;
        double nr = b0 + b1 * c1 + b2 * c2, ni = b1 * s1 + b2 * s2;
        double dr = 1 + a1 * c1 + a2 * c2, di = a1 * s1 + a2 * s2;
        power *= (nr * nr + ni * ni) / (dr * dr + di * di);
    }
    return (float)(10 * log10(power));
}

/* Peaking filters after the Audio EQ Cookbook by Robert Bristow-Johnson. */
void eq_design(eq_filter *f, const eq_settings *s, uint32_t rate)
{
    *f = (eq_filter){.preamp = 1};
    for (int i = 0; i < EQ_BANDS; i++) {
        if (!s->on || !s->db[i] || eq_hz[i] > 0.45 * rate) continue;
        double a = pow(10, s->db[i] / 40.0), w = 2 * M_PI * eq_hz[i] / rate;
        double alpha = sin(w) / (2 * Q), c = -2 * cos(w), a0 = 1 + alpha / a;
        f->active |= 1u << i;
        f->band[i].b0 = (float)((1 + alpha * a) / a0);
        f->band[i].b1 = f->band[i].a1 = (float)(c / a0);
        f->band[i].b2 = (float)((1 - alpha * a) / a0);
        f->band[i].a2 = (float)((1 - alpha / a) / a0);
    }
    /* Neighbouring bands add up, so look at the whole curve. */
    float top = 0;
    for (float hz = 20; f->active && hz < 0.5f * (float)rate; hz *= 1.015f) top = MAX(top, eq_response(f, hz, rate));
    f->preamp = powf(10, -top / 20);
}

/* ---------------------------------------------------------- processing --- */

void eq_run(const eq_filter *f, eq_state *s, float *x, size_t frames)
{
    if (f->preamp != 1)
        for (size_t i = 0; i < frames * 2; i++) x[i] *= f->preamp;
    for (int k = 0; k < EQ_BANDS; k++) {
        float *z = s->z[k];
        if (!(f->active >> k & 1)) {
            memset(z, 0, sizeof s->z[k]); /* what a band at 0 dB would hold */
            continue;
        }
        float b0 = f->band[k].b0, b1 = f->band[k].b1, b2 = f->band[k].b2, a1 = f->band[k].a1, a2 = f->band[k].a2;
        float l1 = z[0], l2 = z[1], r1 = z[2], r2 = z[3];
        for (size_t i = 0; i < frames; i++) {
            float l = x[i * 2], r = x[i * 2 + 1];
            float yl = b0 * l + l1, yr = b0 * r + r1;
            l1 = b1 * l - a1 * yl + l2;
            r1 = b1 * r - a1 * yr + r2;
            l2 = b2 * l - a2 * yl;
            r2 = b2 * r - a2 * yr;
            x[i * 2] = yl;
            x[i * 2 + 1] = yr;
        }
        z[0] = l1, z[1] = l2, z[2] = r1, z[3] = r2;
        /* Denormal numbers would make silence expensive. */
        for (int i = 0; i < 4; i++)
            if (fabsf(z[i]) < 1e-15f) z[i] = 0;
    }
}

void eq_run_change(const eq_filter *from, const eq_filter *to, eq_state *s, float *x, size_t frames)
{
    float old[EQ_FADE * 2];
    size_t n = MIN(frames, (size_t)EQ_FADE);
    eq_state before = *s;
    memcpy(old, x, sizeof(float) * 2 * n);
    eq_run(from, &before, old, n);
    eq_run(to, s, x, frames);
    for (size_t i = 0; i < n; i++) {
        float t = (float)(i + 1) / (float)n;
        x[i * 2] = old[i * 2] + (x[i * 2] - old[i * 2]) * t;
        x[i * 2 + 1] = old[i * 2 + 1] + (x[i * 2 + 1] - old[i * 2 + 1]) * t;
    }
}
