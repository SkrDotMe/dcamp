/* Colour themes: built in, plus user themes from ~/.config/dcamp/themes. */
#ifndef THEME_H
#define THEME_H

#include "term.h"

typedef struct {
    char name[32];
    color bg;       /* window background */
    color fg;       /* normal text */
    color dim;      /* secondary text */
    color border;   /* frame of an unfocused panel */
    color accent;   /* focus, keys, progress */
    color accent2;  /* directories, highlights */
    color sel_fg, sel_bg; /* cursor line */
    color playing;  /* the current track */
    color warn;     /* errors and marked items */
    color grad[3];  /* visualizer, quiet to loud */
} theme;

extern theme TH; /* the active theme */

/* Loads user themes. Returns the number of themes available. */
int theme_init(const char *dir);
int theme_count(void);
const theme *theme_get(int i);
int theme_find(const char *name); /* case-insensitive, -1 if unknown */
int theme_current(void);
void theme_select(int i);

color color_mix(color a, color b, float t);
/* Visualizer colour for a level between 0 and 1. */
color theme_level(float t);
/* Like theme_level, but fades in from the background. */
color theme_heat(float t);

#endif
