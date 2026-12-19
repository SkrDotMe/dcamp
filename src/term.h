/*
 * Terminal access without curses: raw mode, key and mouse decoding, and a
 * double-buffered cell grid. Only cells that changed since the last frame are
 * written, as one write() wrapped in a synchronized update.
 */
#ifndef TERM_H
#define TERM_H

#include "common.h"

/* Colours are 0xRRGGBB, or one of the terminal's own. */
typedef uint32_t color;
#define COL_DEFAULT 0x01000000u
#define COL_ANSI(n) (0x02000000u | (uint32_t)(n))

typedef enum { COLORS_NONE, COLORS_16, COLORS_256, COLORS_TRUE } color_mode;

enum { ATTR_BOLD = 1, ATTR_DIM = 2, ATTR_ITALIC = 4, ATTR_UNDERLINE = 8, ATTR_REVERSE = 16 };

typedef struct {
    color fg, bg;
    uint8_t attr;
} style;

typedef struct {
    int x, y, w, h;
} rect;

/* Keys above the Unicode range. */
enum {
    KEY_UP = 0x110000, KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_HOME, KEY_END, KEY_PGUP, KEY_PGDN,
    KEY_INSERT, KEY_DELETE, KEY_F1,
};
#define KEY_ESC 27
#define KEY_ENTER 13
#define KEY_TAB 9
#define KEY_BACKSPACE 127
#define CTRL(c) ((c) & 31)

enum { MOD_SHIFT = 1, MOD_ALT = 2, MOD_CTRL = 4 };

typedef enum { EV_NONE, EV_KEY, EV_PRESS, EV_DRAG, EV_WHEEL, EV_PASTE } event_type;

typedef struct {
    event_type type;
    uint32_t key;     /* EV_KEY */
    int mods;
    int x, y;         /* mouse events */
    int delta;        /* EV_WHEEL: -1 up, 1 down */
    const char *text; /* EV_PASTE, valid until the next call */
} event;

color_mode term_detect_colors(void);
bool term_open(color_mode mode, const char *title);
void term_close(void);
/* Leaves the screen for a job-control stop and comes back afterwards. */
void term_suspend(void);
/* Re-reads the window size; true if it changed. */
bool term_resize(void);
int term_width(void);
int term_height(void);

/* Reads pending input. Returns false once the terminal is gone. */
bool term_read(void);
/* Decodes the next event. With `flush`, a lone ESC is reported as a key. */
bool term_next_event(event *ev, bool flush);
bool term_input_pending(void);

void scr_clear(style st);
void scr_put(int x, int y, uint32_t cp, style st);
void scr_fill(rect r, uint32_t cp, style st);
/* Draws text clipped to w columns and returns the columns used. */
int scr_text(int x, int y, int w, const char *s, style st);
/* Like scr_text, but ends overlong text with an ellipsis and pads to w. */
void scr_field(int x, int y, int w, const char *s, style st);
void scr_field_right(int x, int y, int w, const char *s, style st);
void scr_box(rect r, style border, const char *title, style title_st);
void scr_cursor(int x, int y); /* x < 0 hides the cursor */
void scr_invalidate(void);     /* repaint everything on the next flush */
void scr_flush(void);
size_t scr_bytes_written(void);

#endif
