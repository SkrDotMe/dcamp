#include "fft.h"

#include <math.h>
#include <stdbool.h>
#include <string.h>

#define N FFT_SIZE

static float window[N], tw_re[N / 2], tw_im[N / 2];

static void init(void)
{
    static bool done;
    if (done) return;
    done = true;
    for (int i = 0; i < N; i++) window[i] = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * (float)i / N);
    for (int i = 0; i < N / 2; i++) {
        tw_re[i] = cosf(2.0f * (float)M_PI * (float)i / N);
        tw_im[i] = -sinf(2.0f * (float)M_PI * (float)i / N);
    }
}

/* One radix-2 Stockham pass. The inner loop vectorizes, and the algorithm
 * needs no bit reversal. */
static void pass(int m, int s, const float *restrict xr, const float *restrict xi, float *restrict yr,
                 float *restrict yi)
{
    for (int p = 0; p < m; p++) {
        float wr = tw_re[p * s], wi = tw_im[p * s];
        const float *ar = xr + s * p, *ai = xi + s * p;
        const float *br = xr + s * (p + m), *bi = xi + s * (p + m);
        float *cr = yr + s * 2 * p, *ci = yi + s * 2 * p;
        float *dr = cr + s, *di = ci + s;
        for (int q = 0; q < s; q++) {
            float tr = ar[q] - br[q], ti = ai[q] - bi[q];
            cr[q] = ar[q] + br[q];
            ci[q] = ai[q] + bi[q];
            dr[q] = tr * wr - ti * wi;
            di[q] = tr * wi + ti * wr;
        }
    }
}

void fft_stereo_power(const float *stereo, float *left, float *right)
{
    static float buf[4][N];
    init();
    float *xr = buf[0], *xi = buf[1], *yr = buf[2], *yi = buf[3];
    /* Left goes into the real part and right into the imaginary part. */
    for (int i = 0; i < N; i++) {
        xr[i] = stereo[i * 2] * window[i];
        xi[i] = stereo[i * 2 + 1] * window[i];
    }
    for (int m = N / 2, s = 1; m >= 1; m /= 2, s *= 2) {
        pass(m, s, xr, xi, yr, yi);
        float *t = xr;
        xr = yr;
        yr = t;
        t = xi;
        xi = yi;
        yi = t;
    }
    /* The spectra separate by symmetry: L = (Z[k] + Z*[N-k]) / 2 and
     * R = (Z[k] - Z*[N-k]) / 2i. */
    const float scale = (2.0f / N) * (2.0f / N);
    left[0] = right[0] = 0;
    for (int k = 1; k < FFT_BINS; k++) {
        float a = xr[k], b = xi[k], c = xr[N - k], d = xi[N - k];
        left[k] = ((a + c) * (a + c) + (b - d) * (b - d)) * scale;
        right[k] = ((b + d) * (b + d) + (c - a) * (c - a)) * scale;
    }
}

void fft_notes(const float *power, unsigned rate, float notes[12])
{
    memset(notes, 0, sizeof *notes * 12);
    float per_bin = (float)rate / N, loudest = 0;
    int from = (int)(125.0f / per_bin), to = (int)(4200.0f / per_bin);
    if (from < 4) from = 4;
    if (to > FFT_BINS - 2) to = FFT_BINS - 2;
    for (int i = from; i <= to; i++) loudest = power[i] > loudest ? power[i] : loudest;
    if (loudest < 1e-8f) return;
    for (int i = from; i <= to; i++) {
        if (power[i] < loudest * 1e-3f || power[i] <= power[i - 1] || power[i] < power[i + 1]) continue;
        /* Low notes are closer together than the bins. A parabola through the
         * logarithms around a peak gives its exact place. */
        float a = logf(power[i - 1] + 1e-20f), b = logf(power[i]), c = logf(power[i + 1] + 1e-20f);
        float bend = a - 2 * b + c, off = bend < 0 ? 0.5f * (a - c) / bend : 0;
        float pitch = 12.0f * log2f(((float)i + off) * per_bin / 440.0f) + 69.0f, note = roundf(pitch);
        notes[(int)note % 12] += sqrtf(power[i]) * (1.0f - fabsf(pitch - note));
    }
}
