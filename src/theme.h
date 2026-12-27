/* Colour themes: those of all dc programs, plus user themes from ~/.config/dcamp/themes. */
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
/* What can be chosen: the number of a theme, or -1 for the one that the dc
 * programs share (~/.config/dc/config), which is what is used without a choice. */
int theme_choice(const char *name); /* also "shared"; -2 if unknown */
const char *theme_choice_name(int i, char *out, size_t size);
int theme_current(void);
void theme_select(int i);
/* The choice in the state file; old: as versions before 1.6 wrote it. */
void theme_restore(const char *name, bool old);
/* Takes a new shared theme that another program has saved, if the choice is the
 * shared one. True if there may be new colours. */
bool theme_follow(void);
/* The bits of colour in the shared settings (0, 4, 8, 24), or -1. */
int theme_color_bits(void);
/* Makes the choice the shared theme, or tells that it is for dcamp only: then it
 * goes to the state file with the rest. False and the reason if that fails. */
bool theme_save(bool for_all, char *msg, size_t size);

color color_mix(color a, color b, float t);
/* Visualizer colour for a level between 0 and 1. */
color theme_level(float t);
/* Like theme_level, but fades in from the background. */
color theme_heat(float t);

#endif
