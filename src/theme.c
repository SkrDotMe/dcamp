#include "theme.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

theme TH;

static const theme builtin[] = {
    {"Midnight", 0x0f1420, 0xd5dcec, 0x6d7a96, 0x2c3650, 0x5cc8ff, 0xb79cff,
     0xffffff, 0x243456, 0x7cf0b4, 0xff7a90, {0x3a7bff, 0x5ce1e6, 0xff7ad9}},
    {"Tokyo Night", 0x1a1b26, 0xc0caf5, 0x636b92, 0x2f3549, 0x7aa2f7, 0xbb9af7,
     0xffffff, 0x33406b, 0x9ece6a, 0xf7768e, {0x7aa2f7, 0xbb9af7, 0xf7768e}},
    {"Catppuccin Mocha", 0x1e1e2e, 0xcdd6f4, 0x7f849c, 0x3b3d54, 0xcba6f7, 0x89b4fa,
     0xffffff, 0x45475a, 0xa6e3a1, 0xf38ba8, {0x89b4fa, 0xcba6f7, 0xf5c2e7}},
    {"Nord", 0x2e3440, 0xe5e9f0, 0x8390a8, 0x434c5e, 0x88c0d0, 0x81a1c1,
     0xeceff4, 0x4c5f7e, 0xa3be8c, 0xd08770, {0x5e81ac, 0x88c0d0, 0xebcb8b}},
    {"Gruvbox", 0x282828, 0xebdbb2, 0x928374, 0x504945, 0xfabd2f, 0x83a598,
     0xfbf1c7, 0x5a4e3c, 0xb8bb26, 0xfb4934, {0x98971a, 0xfabd2f, 0xfb4934}},
    {"Dracula", 0x282a36, 0xf8f8f2, 0x7c88b5, 0x44475a, 0xff79c6, 0xbd93f9,
     0xffffff, 0x515577, 0x50fa7b, 0xff5555, {0x8be9fd, 0xbd93f9, 0xff79c6}},
    {"Rose Pine", 0x191724, 0xe0def4, 0x7b7796, 0x37334c, 0xebbcba, 0xc4a7e7,
     0xffffff, 0x403d58, 0x9ccfd8, 0xeb6f92, {0x31748f, 0xc4a7e7, 0xebbcba}},
    {"Solarized Dark", 0x002b36, 0xa3b1b3, 0x62787f, 0x12444f, 0x2aa198, 0x268bd2,
     0xfdf6e3, 0x0d4f5f, 0x98b300, 0xdc5a3c, {0x268bd2, 0x2aa198, 0xb58900}},
    {"Synthwave", 0x1a1030, 0xf4e9ff, 0x8a72b5, 0x43296e, 0xff4fd8, 0x36f9f6,
     0xffffff, 0x5a2480, 0xfede5d, 0xff5a5f, {0x36f9f6, 0xff4fd8, 0xfede5d}},
    {"Ember", 0x17110e, 0xf2e3d5, 0x8f7767, 0x44322a, 0xff9e4f, 0xe8c07d,
     0xffffff, 0x5c3420, 0xffd166, 0xff5d5d, {0xa83232, 0xff7b32, 0xffe08a}},
    {"Matrix", 0x020a04, 0x9df5ae, 0x3f8a52, 0x14401f, 0x39ff6a, 0x7dffb0,
     0xe6ffec, 0x0f4a20, 0xd4ff5a, 0xffb84d, {0x0c6b28, 0x22d158, 0xc9ffd6}},
    {"Paper", 0xf7f4ec, 0x2f2d2a, 0x8a8478, 0xd2ccbe, 0xb0442c, 0x2b6a99,
     0x1b1a18, 0xe3dac6, 0x3f7a35, 0xb3261e, {0x2b6a99, 0xc98a1b, 0xb0442c}},
    {"Snow", 0xfcfdff, 0x273142, 0x7d899c, 0xd5dce8, 0x2563eb, 0x7c3aed,
     0x0f172a, 0xd6e4ff, 0x0f8a5f, 0xdc2626, {0x38a3f5, 0x6d5df6, 0xe0459b}},
    /* Keeps the colours and the (possibly transparent) background of the terminal. */
    {"Terminal", COL_DEFAULT, COL_DEFAULT, COL_ANSI(8), COL_ANSI(8), COL_ANSI(6), COL_ANSI(4),
     COL_ANSI(15), COL_ANSI(4), COL_ANSI(2), COL_ANSI(1), {COL_ANSI(4), COL_ANSI(6), COL_ANSI(5)}},
};

static theme *themes;
static int count, current;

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
    theme t = builtin[0]; /* missing keys inherit from the default theme */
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

int theme_init(const char *dir)
{
    count = LEN(builtin);
    themes = xmalloc(sizeof builtin);
    memcpy(themes, builtin, sizeof builtin);
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));) {
        size_t n = strlen(e->d_name);
        if (n <= 6 || strcmp(e->d_name + n - 6, ".theme")) continue;
        char *path = path_join(dir, e->d_name);
        load_user_theme(path, e->d_name);
        free(path);
    }
    if (d) closedir(d);
    theme_select(0);
    return count;
}

int theme_count(void) { return count; }
const theme *theme_get(int i) { return &themes[i]; }
int theme_current(void) { return current; }

int theme_find(const char *name)
{
    for (int i = 0; i < count; i++)
        if (!strcasecmp(themes[i].name, name)) return i;
    return -1;
}

void theme_select(int i)
{
    current = CLAMP(i, 0, count - 1);
    TH = themes[current];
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
