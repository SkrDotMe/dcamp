#include "term.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

/* A code point needs 21 bits; the rest holds one combining mark (U+0300 to
 * U+036F), which is enough for decomposed file names such as those from macOS. */
#define CP_MASK 0x1fffffu
#define MARK_SHIFT 21
#define CH_TAIL 0x1fffffu /* right half of a wide character */

typedef struct {
    uint32_t ch;
    color fg, bg;
    uint32_t attr;
} cell;

static struct {
    struct termios saved;
    bool open;
    color_mode mode;
    int w, h;
    cell *front, *back;
    bool repaint;
    buf out;
    size_t written;
    int cur_x, cur_y; /* requested cursor, hidden if x < 0 */
    color base_bg;

    char in[8192];
    size_t in_len;
    bool pasting;
    buf paste;
} T;

#define ENTER_SEQ                                                                  \
    "\033[?1049h\033[?25l\033[?7l\033[?1000h\033[?1002h\033[?1006h\033[?2004h\033[2J"
#define LEAVE_SEQ                                                                  \
    "\033[?2026l\033[?2004l\033[?1006l\033[?1002l\033[?1000l\033[?7h\033[0m\033[?25h\033[?1049l"

/* -------------------------------------------------------- mode switching --- */

static void write_all(const char *p, size_t n)
{
    while (n) {
        ssize_t w = write(STDOUT_FILENO, p, n);
        if (w > 0) {
            p += w;
            n -= (size_t)w;
        } else if (w < 0 && errno == EAGAIN) {
            struct pollfd pf = {STDOUT_FILENO, POLLOUT, 0};
            poll(&pf, 1, 1000);
        } else if (w < 0 && errno != EINTR) {
            return;
        }
    }
}

static void enter(void)
{
    struct termios t = T.saved;
    cfmakeraw(&t);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);
    write_all(ENTER_SEQ, sizeof ENTER_SEQ - 1);
    T.repaint = true;
}

static void leave(void)
{
    write_all(LEAVE_SEQ, sizeof LEAVE_SEQ - 1);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &T.saved);
}

/* Gives the user a usable terminal back even if the program crashes. */
static void on_fatal(int sig)
{
    if (T.open) {
        ssize_t r = write(STDOUT_FILENO, LEAVE_SEQ, sizeof LEAVE_SEQ - 1);
        (void)r;
        tcsetattr(STDIN_FILENO, TCSANOW, &T.saved);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

color_mode term_detect_colors(void)
{
    const char *ct = getenv("COLORTERM"), *term = getenv("TERM"), *no = getenv("NO_COLOR");
    if (no && *no) return COLORS_NONE;
    if (ct && (strstr(ct, "truecolor") || strstr(ct, "24bit"))) return COLORS_TRUE;
    if (!term || !strcmp(term, "dumb")) return COLORS_NONE;
    if (strstr(term, "direct") || strstr(term, "kitty") || strstr(term, "alacritty") || strstr(term, "foot") ||
        strstr(term, "ghostty") || getenv("WT_SESSION"))
        return COLORS_TRUE;
    if (strstr(term, "256")) return COLORS_256;
    return COLORS_16;
}

bool term_open(color_mode mode, const char *title)
{
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) || tcgetattr(STDIN_FILENO, &T.saved)) return false;
    T.mode = mode;
    T.cur_x = -1;
    T.open = true;
    static const int fatal[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT};
    for (size_t i = 0; i < LEN(fatal); i++) signal(fatal[i], on_fatal);
    enter();
    buf_printf(&T.out, "\033]0;%s\007", title);
    term_resize();
    return true;
}

void term_close(void)
{
    if (!T.open) return;
    leave();
    T.open = false;
    free(T.front);
    free(T.back);
    free(T.out.p);
    free(T.paste.p);
    T.front = T.back = NULL;
    T.out = T.paste = (buf){0};
}

void term_suspend(void)
{
    leave();
    raise(SIGTSTP);
    enter();
    term_resize();
}

bool term_resize(void)
{
    struct winsize ws = {0};
    int w = 80, h = 24;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col && ws.ws_row) {
        w = MIN((int)ws.ws_col, 1000);
        h = MIN((int)ws.ws_row, 500);
    }
    if (w == T.w && h == T.h && T.back) return false;
    T.w = w;
    T.h = h;
    size_t n = (size_t)w * (size_t)h;
    T.front = xrealloc(T.front, n * sizeof(cell));
    T.back = xrealloc(T.back, n * sizeof(cell));
    memset(T.back, 0, n * sizeof(cell));
    T.repaint = true;
    return true;
}

int term_width(void) { return T.w; }
int term_height(void) { return T.h; }

/* ---------------------------------------------------------------- input --- */

bool term_read(void)
{
    while (T.in_len < sizeof T.in) {
        ssize_t n = read(STDIN_FILENO, T.in + T.in_len, sizeof T.in - T.in_len);
        if (n > 0) {
            T.in_len += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        /* VMIN=0 reports "nothing yet" as 0; poll tells a hangup apart. */
        if (n < 0 && errno != EAGAIN) return false;
        struct pollfd pf = {STDIN_FILENO, POLLIN, 0};
        if (poll(&pf, 1, 0) > 0 && (pf.revents & (POLLHUP | POLLERR | POLLNVAL))) return false;
        break;
    }
    return true;
}

bool term_input_pending(void) { return T.in_len > 0; }

static void consume(size_t n)
{
    T.in_len -= n;
    memmove(T.in, T.in + n, T.in_len);
}

static int decode_mods(int param)
{
    int m = param > 0 ? param - 1 : 0;
    return (m & 1 ? MOD_SHIFT : 0) | (m & 2 ? MOD_ALT : 0) | (m & 4 ? MOD_CTRL : 0);
}

static void mouse_event(event *ev, int b, int x, int y, bool release)
{
    ev->x = x - 1;
    ev->y = y - 1;
    ev->mods = (b & 4 ? MOD_SHIFT : 0) | (b & 8 ? MOD_ALT : 0) | (b & 16 ? MOD_CTRL : 0);
    if (b & 64) {
        ev->type = (b & 3) < 2 ? EV_WHEEL : EV_NONE;
        ev->delta = b & 1 ? 1 : -1;
    } else if (!release && (b & 3) == 0) {
        ev->type = b & 32 ? EV_DRAG : EV_PRESS;
    }
}

/* Parses a CSI sequence at T.in. Returns its length, 0 if incomplete. */
static size_t parse_csi(event *ev)
{
    size_t i = 2;
    char prefix = 0;
    int p[6] = {0}, np = 0;
    if (i < T.in_len && T.in[i] == '<') prefix = T.in[i++];
    for (; i < T.in_len; i++) {
        char c = T.in[i];
        if (c >= '0' && c <= '9') {
            if (np < 6) p[np] = MIN(p[np] * 10 + (c - '0'), 99999);
        } else if (c == ';') {
            np++;
        } else if ((unsigned char)c >= 0x40 && (unsigned char)c <= 0x7e) {
            break;
        } else if ((unsigned char)c < 0x20) {
            return i; /* malformed: drop what we have */
        }
    }
    if (i >= T.in_len) return i > 64 ? i : 0;
    char f = T.in[i++];
    if (prefix == '<') {
        if (f == 'M' || f == 'm') mouse_event(ev, p[0], p[1], p[2], f == 'm');
        return i;
    }
    uint32_t key = 0;
    switch (f) {
    case 'A': key = KEY_UP; break;
    case 'B': key = KEY_DOWN; break;
    case 'C': key = KEY_RIGHT; break;
    case 'D': key = KEY_LEFT; break;
    case 'H': key = KEY_HOME; break;
    case 'F': key = KEY_END; break;
    case 'P': key = KEY_F1; break;
    case 'Z': ev->type = EV_KEY; ev->key = KEY_TAB; ev->mods = MOD_SHIFT; return i;
    case '~':
        switch (p[0]) {
        case 1: case 7: key = KEY_HOME; break;
        case 2: key = KEY_INSERT; break;
        case 3: key = KEY_DELETE; break;
        case 4: case 8: key = KEY_END; break;
        case 5: key = KEY_PGUP; break;
        case 6: key = KEY_PGDN; break;
        case 11: key = KEY_F1; break;
        case 200: T.pasting = true; T.paste.n = 0; break;
        default: break;
        }
        break;
    default: break;
    }
    if (key) {
        ev->type = EV_KEY;
        ev->key = key;
        ev->mods = decode_mods(p[1]);
    }
    return i;
}

bool term_next_event(event *ev, bool flush)
{
    while (T.in_len) {
        *ev = (event){0};
        if (T.pasting) {
            static const char end[] = "\033[201~";
            char *e = memmem(T.in, T.in_len, end, 6);
            size_t n = e ? (size_t)(e - T.in) : T.in_len > 5 ? T.in_len - 5 : 0;
            if (T.paste.n < 65536) buf_add(&T.paste, T.in, n);
            consume(e ? n + 6 : n);
            if (!e) return false;
            T.pasting = false;
            buf_add(&T.paste, "", 0);
            ev->type = EV_PASTE;
            ev->text = T.paste.p;
            return true;
        }
        unsigned char c = (unsigned char)T.in[0];
        if (c == KEY_ESC) {
            if (T.in_len == 1) {
                if (!flush) return false;
                consume(1);
                ev->type = EV_KEY;
                ev->key = KEY_ESC;
                return true;
            }
            size_t n = 0;
            if (T.in[1] == '[') {
                n = parse_csi(ev);
                if (!n) {
                    if (!flush) return false;
                    n = T.in_len;
                }
            } else if (T.in[1] == 'O') {
                if (T.in_len < 3 && !flush) return false;
                static const char codes[] = "ABCDHFP";
                static const uint32_t keys[] = {KEY_UP, KEY_DOWN, KEY_RIGHT, KEY_LEFT, KEY_HOME, KEY_END, KEY_F1};
                const char *m = T.in_len >= 3 ? memchr(codes, T.in[2], 7) : NULL;
                if (m) ev->type = EV_KEY, ev->key = keys[m - codes];
                n = MIN((size_t)3, T.in_len);
            } else if (T.in[1] == KEY_ESC) {
                ev->type = EV_KEY;
                ev->key = KEY_ESC;
                n = 1;
            } else {
                ev->type = EV_KEY;
                ev->key = (unsigned char)T.in[1];
                ev->mods = MOD_ALT;
                n = 2;
            }
            consume(n);
            if (ev->type != EV_NONE) return true;
            continue;
        }
        ev->type = EV_KEY;
        if (c < 0x80) {
            ev->key = c == 8 ? KEY_BACKSPACE : c == '\n' ? KEY_ENTER : c;
            consume(1);
            return true;
        }
        size_t need = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
        if (T.in_len < need && !flush) return false;
        char tmp[5] = {0};
        memcpy(tmp, T.in, MIN(need, T.in_len));
        const char *s = tmp;
        ev->key = utf8_next(&s);
        consume(MIN(need, T.in_len));
        return true;
    }
    return false;
}

/* -------------------------------------------------------------- drawing --- */

void scr_clear(style st)
{
    T.base_bg = st.bg;
    T.cur_x = -1;
    cell c = {' ', st.fg, st.bg, st.attr};
    for (size_t i = 0, n = (size_t)T.w * (size_t)T.h; i < n; i++) T.back[i] = c;
}

static cell *at(int x, int y) { return &T.back[(size_t)y * (size_t)T.w + (size_t)x]; }

/* Overwriting one half of a wide character must not leave the other behind. */
static void set_cell(int x, int y, uint32_t ch, style st)
{
    cell *c = at(x, y);
    if (c->ch == CH_TAIL && ch != CH_TAIL && x > 0 && cp_width(c[-1].ch & CP_MASK) == 2) c[-1].ch = ' ';
    if (x + 1 < T.w && c[1].ch == CH_TAIL && ch != CH_TAIL) c[1].ch = ' ';
    *c = (cell){ch, st.fg, st.bg, st.attr};
}

void scr_put(int x, int y, uint32_t cp, style st)
{
    if (x < 0 || y < 0 || x >= T.w || y >= T.h) return;
    set_cell(x, y, cp, st);
}

void scr_fill(rect r, uint32_t cp, style st)
{
    for (int y = MAX(r.y, 0); y < MIN(r.y + r.h, T.h); y++)
        for (int x = MAX(r.x, 0); x < MIN(r.x + r.w, T.w); x++) set_cell(x, y, cp, st);
}

int scr_text(int x, int y, int w, const char *s, style st)
{
    if (y < 0 || y >= T.h) return 0;
    w = MIN(w, T.w - x);
    int used = 0;
    while (*s) {
        uint32_t cp = utf8_next(&s);
        /* File names and tags are untrusted: never let controls through. */
        if (cp < 0x20 || (cp >= 0x7f && cp < 0xa0)) cp = 0xfffd;
        int cw = cp_width(cp);
        if (!cw) {
            if (cp >= 0x300 && cp < 0x36f && used > 0 && x + used - 1 >= 0) {
                cell *c = at(x + used - 1, y);
                if (c->ch != CH_TAIL && !(c->ch >> MARK_SHIFT)) c->ch |= (cp - 0x300 + 1) << MARK_SHIFT;
            }
            continue;
        }
        if (used + cw > w) break;
        if (x + used >= 0) {
            set_cell(x + used, y, cp, st);
            if (cw == 2) {
                cell *c = at(x + used + 1, y);
                if (x + used + 2 < T.w && c[1].ch == CH_TAIL) c[1].ch = ' ';
                *c = (cell){CH_TAIL, st.fg, st.bg, st.attr};
            }
        }
        used += cw;
    }
    return used;
}

void scr_field(int x, int y, int w, const char *s, style st)
{
    if (w <= 0) return;
    int used;
    if (str_width(s) > w) {
        used = scr_text(x, y, w - 1, s, st);
        scr_put(x + used, y, 0x2026, st);
        used++;
    } else {
        used = scr_text(x, y, w, s, st);
    }
    for (; used < w; used++) scr_put(x + used, y, ' ', st);
}

void scr_field_right(int x, int y, int w, const char *s, style st)
{
    int n = MIN(str_width(s), w);
    for (int i = 0; i < w - n; i++) scr_put(x + i, y, ' ', st);
    scr_text(x + w - n, y, n, s, st);
}

void scr_box(rect r, style b, const char *title, style ts)
{
    if (r.w < 2 || r.h < 2) return;
    int x1 = r.x + r.w - 1, y1 = r.y + r.h - 1;
    for (int x = r.x + 1; x < x1; x++) scr_put(x, r.y, 0x2500, b), scr_put(x, y1, 0x2500, b);
    for (int y = r.y + 1; y < y1; y++) scr_put(r.x, y, 0x2502, b), scr_put(x1, y, 0x2502, b);
    scr_put(r.x, r.y, 0x256d, b);
    scr_put(x1, r.y, 0x256e, b);
    scr_put(r.x, y1, 0x2570, b);
    scr_put(x1, y1, 0x256f, b);
    if (title && *title && r.w > 8) {
        int n = MIN(str_width(title), r.w - 6);
        scr_put(r.x + 2, r.y, ' ', ts);
        scr_field(r.x + 3, r.y, n, title, ts);
        scr_put(r.x + 3 + n, r.y, ' ', ts);
    }
}

void scr_cursor(int x, int y)
{
    T.cur_x = x;
    T.cur_y = y;
}

void scr_invalidate(void) { T.repaint = true; }
size_t scr_bytes_written(void) { return T.written; }

/* --------------------------------------------------------------- output --- */

static const uint8_t ansi_rgb[16][3] = {
    {0, 0, 0},       {205, 49, 49},  {13, 188, 121}, {229, 229, 16}, {36, 114, 200},  {188, 63, 188},
    {17, 168, 205},  {204, 204, 204}, {102, 102, 102}, {241, 76, 76}, {35, 209, 139}, {245, 245, 67},
    {59, 142, 234},  {214, 112, 214}, {41, 184, 219}, {255, 255, 255},
};

static int dist(int r, int g, int b, int r2, int g2, int b2)
{
    return (r - r2) * (r - r2) * 2 + (g - g2) * (g - g2) * 4 + (b - b2) * (b - b2) * 3;
}

static int to_256(color c)
{
    int r = c >> 16 & 255, g = c >> 8 & 255, b = c & 255;
#define Q(v) ((v) < 48 ? 0 : (v) < 115 ? 1 : ((v) - 35) / 40)
#define L(i) ((i) ? 55 + (i) * 40 : 0)
    int qr = Q(r), qg = Q(g), qb = Q(b);
    int gray = CLAMP(((r + g + b) / 3 - 3) / 10, 0, 23), gv = 8 + gray * 10;
    int dc = dist(r, g, b, L(qr), L(qg), L(qb)), dg = dist(r, g, b, gv, gv, gv);
#undef Q
#undef L
    return dg < dc ? 232 + gray : 16 + 36 * qr + 6 * qg + qb;
}

static int to_16(color c)
{
    int best = 0, bd = 1 << 30;
    for (int i = 0; i < 16; i++) {
        int d = dist(c >> 16 & 255, c >> 8 & 255, c & 255, ansi_rgb[i][0], ansi_rgb[i][1], ansi_rgb[i][2]);
        if (d < bd) bd = d, best = i;
    }
    return best;
}

static char *put_num(char *o, unsigned v)
{
    if (v >= 100) *o++ = (char)('0' + v / 100 % 10);
    if (v >= 10) *o++ = (char)('0' + v / 10 % 10);
    *o++ = (char)('0' + v % 10);
    return o;
}

static char *put_color(char *o, color c, bool bg)
{
    *o++ = ';';
    if (c == COL_DEFAULT) return put_num(o, bg ? 49 : 39);
    int idx = -1;
    if (c & 0x02000000u) idx = (int)(c & 15);
    else if (T.mode == COLORS_16) idx = to_16(c);
    if (idx >= 0) return put_num(o, (unsigned)((idx < 8 ? 30 + idx : 82 + idx) + (bg ? 10 : 0)));
    *o++ = bg ? '4' : '3';
    *o++ = '8';
    *o++ = ';';
    if (T.mode == COLORS_256) {
        *o++ = '5';
        *o++ = ';';
        return put_num(o, (unsigned)to_256(c));
    }
    *o++ = '2';
    for (int sh = 16; sh >= 0; sh -= 8) {
        *o++ = ';';
        o = put_num(o, c >> sh & 255);
    }
    return o;
}

static void emit_style(const cell *c, const cell *prev)
{
    char tmp[96], *o = tmp;
    *o++ = '\033';
    *o++ = '[';
    uint32_t attr = c->attr;
    if (T.mode == COLORS_NONE && c->bg != T.base_bg) attr ^= ATTR_REVERSE;
    uint32_t pattr = prev ? prev->attr : 0;
    if (prev && T.mode == COLORS_NONE && prev->bg != T.base_bg) pattr ^= ATTR_REVERSE;
    bool reset = !prev || attr != pattr;
    if (reset) {
        *o++ = '0';
        static const char codes[] = "12347";
        for (int i = 0; i < 5; i++)
            if (attr & (1u << i)) *o++ = ';', *o++ = codes[i];
    }
    if (T.mode != COLORS_NONE) {
        if (reset || c->fg != prev->fg) o = put_color(o, c->fg, false);
        if (reset || c->bg != prev->bg) o = put_color(o, c->bg, true);
    }
    if (o == tmp + 2) return; /* nothing visible changed */
    if (tmp[2] == ';') memmove(tmp + 2, tmp + 3, (size_t)(--o - tmp - 2));
    *o++ = 'm';
    buf_add(&T.out, tmp, (size_t)(o - tmp));
}

static void emit_char(uint32_t ch)
{
    char tmp[8];
    int n = utf8_put(tmp, ch & CP_MASK);
    uint32_t mark = ch >> MARK_SHIFT;
    if (mark) n += utf8_put(tmp + n, 0x300 + mark - 1);
    buf_add(&T.out, tmp, (size_t)n);
}

static bool same(const cell *a, const cell *b) { return memcmp(a, b, sizeof *a) == 0; }

void scr_flush(void)
{
    size_t head = T.out.n; /* may hold a pending title sequence */
    buf_str(&T.out, "\033[?2026h\033[?25l");
    size_t empty = T.out.n;
    const cell *prev = NULL;
    for (int y = 0; y < T.h; y++) {
        cell *b = at(0, y), *f = &T.front[(size_t)y * (size_t)T.w];
        if (!T.repaint && !memcmp(b, f, (size_t)T.w * sizeof *b)) continue;
        int cx = -1; /* cursor column on this row, -1 if elsewhere */
        for (int x = 0; x < T.w; x++) {
            if (!T.repaint && same(&b[x], &f[x])) continue;
            /* Redraw a wide character as a whole, starting from its left half. */
            int s = x;
            if (b[s].ch == CH_TAIL && s > 0) s--;
            if (cx >= 0 && s > cx && s - cx <= 4) {
                s = cx; /* rewriting a few cells beats a cursor movement */
            } else if (s != cx) {
                buf_printf(&T.out, "\033[%d;%dH", y + 1, s + 1);
            }
            for (; s <= x; s++) {
                if (b[s].ch == CH_TAIL) continue;
                if (!prev || prev->fg != b[s].fg || prev->bg != b[s].bg || prev->attr != b[s].attr)
                    emit_style(&b[s], prev);
                prev = &b[s];
                emit_char(b[s].ch);
            }
            cx = x + 1;
            if (cx < T.w && b[cx].ch == CH_TAIL && b[x].ch != CH_TAIL) cx++, x++;
            if (cx >= T.w) cx = -1;
        }
        memcpy(f, b, (size_t)T.w * sizeof *b);
    }
    T.repaint = false;
    if (T.out.n == empty && T.cur_x < 0) {
        T.out.n = head; /* nothing to draw */
        if (!head) return;
    } else {
        if (prev) buf_str(&T.out, "\033[0m");
        if (T.cur_x >= 0) buf_printf(&T.out, "\033[%d;%dH\033[?25h", T.cur_y + 1, T.cur_x + 1);
        buf_str(&T.out, "\033[?2026l");
    }
    write_all(T.out.p, T.out.n);
    T.written += T.out.n;
    T.out.n = 0;
}
