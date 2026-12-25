/* Windowed complex FFT of a stereo signal: one transform, both channels. */
#ifndef FFT_H
#define FFT_H

#define FFT_SIZE 4096
#define FFT_BINS (FFT_SIZE / 2)

/* Input: FFT_SIZE interleaved stereo frames. Output: power per bin, scaled so
 * that a full-scale sine reads 1.0. */
void fft_stereo_power(const float *stereo, float *left, float *right);
/* Strength of the twelve notes from C to B in such a spectrum, all octaves
 * together. */
void fft_notes(const float *power, unsigned rate, float notes[12]);

#endif
