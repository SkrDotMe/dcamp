#define DCKIT_IMPLEMENTATION
#include "dckit.h"
#include "theme.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

theme TH;

/* The program's own: the look it has had from the beginning, and the colours and
 * the (possibly transparent) background of the terminal. */
static const theme own[] = {
    {"default", 0x0f1420, 0xd5dcec, 0x6d7a96, 0x2c3650, 0x5cc8ff, 0xb79cff,
     0xffffff, 0x243456, 0x7cf0b4, 0xff7a90, {0x3a7bff, 0x5ce1e6, 0xff7ad9}},
    {"terminal", COL_DEFAULT, COL_DEFAULT, COL_ANSI(8), COL_ANSI(8), COL_ANSI(6), COL_ANSI(4),
     COL_ANSI(15), COL_ANSI(4), COL_ANSI(2), COL_ANSI(1), {COL_ANSI(4), COL_ANSI(6), COL_ANSI(5)}},
};

static theme *themes;
static int count, current = DK_SHARED; /* what is chosen: a theme or DK_SHARED */
static struct dk_config shared;

static const struct {
    const char *key;
    size_t offset;
} fields[] = {
    {"background", offsetof(theme, bg)},       {"foreground", offsetof(theme, fg)},
    {"dim", offsetof(theme, dim)},             {"border", offsetof(theme, border)},
    {"accent", offsetof(theme, accent)},       {"accent2", offsetof(theme, accent2)},
    {"selection_fg", offsetof(theme, sel_fg)}, {"selection_bg", offsetof(theme, sel_bg)},
    {"playing", offsetof(theme, playing)},     {"warning", offsetof(theme, warn)},
    {"gradient1", offsetof(theme, grad[0])},   {"gradient2", offsetof(theme, grad[1])},
    {"gradient3", offsetof(theme, grad[2])},
};

static bool parse_color(const char *s, color *out)
{
    char *end;
    if (!strcasecmp(s, "default")) {
        *out = COL_DEFAULT;
        return true;
    }
    if (!strncasecmp(s, "ansi", 4)) {
        unsigned long n = strtoul(s + 4, &end, 10);
        if (!s[4] || *end || n > 15) return false;
        *out = COL_ANSI(n);
        return true;
    }
    if (*s == '#') s++;
    if (strlen(s) != 6 || strspn(s, "0123456789abcdefABCDEF") != 6) return false;
    *out = (color)strtoul(s, NULL, 16);
    return true;
}

static void load_user_theme(const char *path, const char *file)
{
    char *text = read_file(path, 65536, NULL);
    if (!text) return;
    theme t = own[0]; /* missing keys inherit from the default theme */
    snprintf(t.name, sizeof t.name, "%.*s", (int)(strlen(file) - 6), file);
    char *save;
    for (char *line = strtok_r(text, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        char key[32], value[32];
        if (sscanf(line, " %31[a-z0-9_] = %31s", key, value) != 2) continue;
        for (size_t i = 0; i < LEN(fields); i++)
            if (!strcmp(key, fields[i].key)) parse_color(value, (color *)((char *)&t + fields[i].offset));
    }
    free(text);
    int i = theme_find(t.name);
    if (i >= 0) {
        themes[i] = t; /* user themes override built-in ones */
        return;
    }
    themes = xrealloc(themes, sizeof *themes * (size_t)(count + 1));
    themes[count++] = t;
}

/* The themes and their order are those of all dc programs (dckit.h). */
static theme from_dckit(const struct dk_theme *d)
{
    const uint32_t *c = d->c;
    if (d->kind == DK_DEFAULT || d->kind == DK_TERMINAL) return own[d->kind == DK_TERMINAL];
    theme t = {.bg = c[DK_BG], .fg = c[DK_TEXT], .dim = c[DK_DIM], .border = c[DK_LINE],
               .accent = c[DK_ACCENT], .accent2 = c[DK_ACCENT2], .sel_fg = c[DK_SEL_FG], .sel_bg = c[DK_SEL_BG],
               .playing = c[DK_GOOD], .warn = c[DK_BAD], .grad = {c[DK_COOL], c[DK_ACCENT], c[DK_ACCENT2]}};
    snprintf(t.name, sizeof t.name, "%s", d->name);
    return t;
}

int theme_init(const char *dir)
{
    dk_load(&shared);
    count = dk_theme_count();
    themes = xrealloc(themes, sizeof *themes * (size_t)count); /* may be called again */
    for (int i = 0; i < count; i++) themes[i] = from_dckit(dk_theme_get(i));
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));) {
        size_t n = strlen(e->d_name);
        if (n <= 6 || strcmp(e->d_name + n - 6, ".theme")) continue;
        char *path = path_join(dir, e->d_name);
        load_user_theme(path, e->d_name);
        free(path);
    }
    if (d) closedir(d);
    for (int i = 0; i < count && !shared.background; i++) themes[i].bg = COL_DEFAULT;
    theme_select(DK_SHARED);
    return count;
}

int theme_count(void) { return count; }
const theme *theme_get(int i) { return &themes[i]; }
int theme_current(void) { return current; }

int theme_find(const char *name)
{
    for (int i = 0; i < count; i++)
        if (!strcasecmp(themes[i].name, name)) return i;
    return dk_theme_find(name); /* an old name */
}

int theme_choice(const char *name)
{
    int i = theme_find(name);
    return !strcasecmp(name, "shared") ? DK_SHARED : i < 0 ? DK_NO_THEME : i;
}

const char *theme_choice_name(int i, char *out, size_t size)
{
    if (i < dk_theme_count()) return dk_choice_name(i, out, size);
    snprintf(out, size, "%s", themes[i].name);
    return out;
}

/* Until version 1.6 the last theme was written even if nobody had chosen it, and
 * the shared one went before it. */
void theme_restore(const char *name, bool old)
{
    int i = theme_choice(name);
    theme_select(i == DK_NO_THEME || (old && (!i || shared.theme >= 0)) ? DK_SHARED : i);
}

int theme_color_bits(void) { return shared.color; }

bool theme_save(bool for_all, char *msg, size_t size)
{
    if (current >= dk_theme_count()) { /* a theme of dcamp only */
        snprintf(msg, size, for_all ? "not saved for all: the others do not have it" : "saved for this program");
        return !for_all;
    }
    int now = dk_choice_save(NULL, current, for_all, msg, size);
    if (now != DK_NO_THEME) theme_select(now);
    return now != DK_NO_THEME;
}

void theme_select(int i)
{
    current = CLAMP(i, DK_SHARED, count - 1);
    TH = themes[current < 0 ? dk_choice_theme(current) : current];
}

bool theme_follow(void)
{
    if (current != DK_SHARED || !dk_changed()) return false;
    theme_select(current);
    return true;
}

color color_mix(color a, color b, float t)
{
    t = CLAMP(t, 0.0f, 1.0f);
    if ((a | b) & 0xff000000u) return t < 0.5f ? a : b; /* terminal colours do not blend */
    color out = 0;
    for (int sh = 16; sh >= 0; sh -= 8) {
        float x = (float)(a >> sh & 255), y = (float)(b >> sh & 255);
        out |= (color)(x + (y - x) * t + 0.5f) << sh;
    }
    return out;
}

color theme_level(float t)
{
    return t < 0.5f ? color_mix(TH.grad[0], TH.grad[1], t * 2) : color_mix(TH.grad[1], TH.grad[2], t * 2 - 1);
}

color theme_heat(float t)
{
    return t < 0.25f ? color_mix(TH.bg, TH.grad[0], t * 4) : theme_level((t - 0.25f) / 0.75f);
}
