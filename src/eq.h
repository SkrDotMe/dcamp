/* Ten-band graphic equalizer. Free of locks and allocation, so the audio
 * callback can run it. */
#ifndef EQ_H
#define EQ_H

#include "common.h"

#define EQ_BANDS 10
#define EQ_MAX_DB 12

typedef struct {
    bool on;
    int8_t db[EQ_BANDS]; /* -EQ_MAX_DB to EQ_MAX_DB */
} eq_settings;

extern const int eq_hz[EQ_BANDS]; /* centre frequencies */

/* Named settings; the first one is flat. */
int eq_preset_count(void);
const char *eq_preset_name(int i);
int eq_preset_find(const char *name); /* case-insensitive, -1 if unknown */
void eq_preset_apply(eq_settings *s, int i);
int eq_preset_of(const eq_settings *s); /* the preset with these bands, or -1 */

typedef struct {
    unsigned active; /* bit per band that does something */
    float preamp;    /* makes room, so that boosting never clips */
    struct {
        float b0, b1, b2, a1, a2;
    } band[EQ_BANDS];
} eq_filter;

typedef struct {
    float z[EQ_BANDS][4];
} eq_state;

void eq_design(eq_filter *f, const eq_settings *s, uint32_t rate);
/* Response in dB at a frequency, including the preamp. */
float eq_response(const eq_filter *f, float hz, uint32_t rate);
/* Filters interleaved stereo in place. */
void eq_run(const eq_filter *f, eq_state *s, float *stereo, size_t frames);
/* The same while changing over from an old filter without a click. */
#define EQ_FADE 512
void eq_run_change(const eq_filter *from, const eq_filter *to, eq_state *s, float *stereo, size_t frames);

#endif
