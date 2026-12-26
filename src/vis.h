/* Audio visualizers, drawn into any rectangle of the screen. */
#ifndef VIS_H
#define VIS_H

#include "term.h"

typedef enum {
    VIS_BARS, VIS_MIRROR, VIS_CIRCLE, VIS_WAVE, VIS_LOUDNESS, VIS_SPECTROGRAM, VIS_LANDSCAPE, VIS_NOTES, VIS_VECTOR,
    VIS_VU, VIS_FIRE, VIS_FIREWORKS, VIS_STARS, VIS_RAIN, VIS_COUNT,
} vis_mode;

const char *vis_name(vis_mode m);
int vis_find(const char *name); /* -1 if unknown */
/* Advances the animation by dt seconds and draws it. Returns false once the
 * picture has come to rest, so that the caller can stop refreshing. */
bool vis_draw(vis_mode m, rect r, float dt);
/* The spectrum at this moment in n bars, each 0 to 1, for another program. */
void vis_levels(float *out, int n);

#endif
