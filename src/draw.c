#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "stats.h"

#define MIN_TWO_PANELS 76 /* narrower terminals show one panel at a time */
#define FOOTER_ROWS 3

static style normal(void) { return (style){TH.fg, TH.bg, 0}; }
static style dim(void) { return (style){TH.dim, TH.bg, 0}; }
static style accent(void) { return (style){TH.accent, TH.bg, ATTR_BOLD}; }

/* -------------------------------------------------------------- panels --- */

static rect inner(rect r) { return (rect){r.x + 1, r.y + 1, MAX(r.w - 2, 0), MAX(r.h - 2, 0)}; }

/* Frame with a title on the left and a summary on the right. Returns the columns
 * that are left for the title. */
static int panel(rect r, const char *title, const char *info, bool focused)
{
    style b = {focused ? TH.accent : TH.border, TH.bg, 0};
    style t = focused ? accent() : (style){TH.dim, TH.bg, ATTR_BOLD};
    int info_w = info ? str_width(info) : 0;
    bool fits = info_w && r.w > info_w + 16;
    char shown[512];
    snprintf(shown, sizeof shown, "%s", title);
    if (fits && str_width(title) > r.w - info_w - 11) {
        /* Keep the end of a long path, it says more than the beginning. */
        const char *s = title;
        while (*s && str_width(s) > r.w - info_w - 12) utf8_next(&s);
        snprintf(shown, sizeof shown, "\xe2\x80\xa6%s", s);
    }
    scr_box(r, b, shown, t);
    if (fits) {
        int x = r.x + r.w - info_w - 4;
        scr_put(x, r.y, ' ', dim());
        scr_text(x + 1, r.y, info_w, info, dim());
        scr_put(x + 1 + info_w, r.y, ' ', dim());
    }
    return MAX(r.w - (fits ? info_w : 0) - 11, 0);
}

static void scrollbar(rect r, int top, int rows, int total, bool focused)
{
    if (total <= rows || rows < 2) return;
    int size = MAX(rows * rows / total, 1);
    int pos = (int)((long)top * (rows - size) / MAX(total - rows, 1));
    for (int i = 0; i < size; i++)
        scr_put(r.x + r.w - 1, r.y + 1 + pos + i, 0x2503, (style){focused ? TH.accent : TH.dim, TH.bg, 0});
}

static void filter_badge(rect r, const view *v)
{
    if (!v->filter[0] || r.w < 14) return;
    char t[160];
    snprintf(t, sizeof t, " /%s (%d) ", v->filter, v->n);
    int w = MIN(str_width(t), r.w - 4);
    scr_field(r.x + 2, r.y + r.h - 1, w, t, (style){TH.warn, TH.bg, 0});
}

static void empty_text(rect in, const char *const *lines, int n)
{
    int y = in.y + MAX((in.h - n) / 2, 0);
    for (int i = 0; i < n && y < in.y + in.h; i++, y++) {
        int w = MIN(str_width(lines[i]), in.w);
        scr_field(in.x + (in.w - w) / 2, y, w, lines[i], dim());
    }
}

static style row_style(bool cursor, bool focused, color fg)
{
    if (cursor && focused) return (style){TH.sel_fg, TH.sel_bg, ATTR_BOLD};
    if (cursor) return (style){fg, color_mix(TH.bg, TH.sel_bg, 0.45f), 0};
    return (style){fg, TH.bg, 0};
}

static const char *plural(int n) { return n == 1 ? "" : "s"; }

/* Background work for the rows that are seen. */
static void look_into(entry *n, int i)
{
    if (n->t) worker_scan(n->t);
    if (n->type != ENTRY_DIR || n->asked) return;
    n->asked = true;
    worker_count(path_join(A.dir, n->name), A.files.version, i);
}

/* What the row is called, such as " 3  Signal Lost". */
static void entry_label(const entry *n, char *out, size_t size)
{
    const track *t = n->t;
    if (t && t->title && !A.file_names) {
        char number[16] = "", label[1024];
        if (t->number > 0) snprintf(number, sizeof number, "%2d  ", t->number);
        if (A.files_mixed) track_label(t, label, sizeof label);
        else snprintf(label, sizeof label, "%s", t->title);
        snprintf(out, size, "%s%s", number, label);
    } else if (n->type == ENTRY_LIST) {
        app_list_name(n->name, out, size);
    } else if (!*n->name) {
        snprintf(out, size, "%s", n->type == ENTRY_ARTIST ? "Unknown artist" : "No album");
    } else {
        snprintf(out, size, "%s%s", n->name, n->type == ENTRY_DIR ? "/" : "");
    }
}

/* Numbers at the right end of the row; drops what does not fit well. */
static void entry_facts(const entry *n, int w, char *out, size_t size)
{
    char time[32] = "", year[16] = "";
    *out = 0;
    if (n->type == ENTRY_AUDIO) {
        if (n->t->duration > 0) format_time(out, size, n->t->duration + 0.5);
        return;
    }
    if (n->count < 0 || (n->type == ENTRY_DIR && !n->count)) return;
    if (n->type == ENTRY_LIST && n->duration > 0) format_time(time, sizeof time, n->duration);
    if (n->type == ENTRY_ALBUM && n->year && w >= 30) snprintf(year, sizeof year, "%d  ", n->year);
    if (w < 40) snprintf(out, size, "%s%d%s", year, n->count, n->more ? "+" : "");
    else snprintf(out, size, "%s%d%s track%s%s%8s", year, n->count, n->more ? "+" : "", plural(n->count), n->type == ENTRY_LIST ? " " : "", time);
    if (n->type != ENTRY_LIST && w >= 40) out[strlen(out) - 8] = 0;
}

static void draw_entries(rect r, entries *e, view *v, const char *title, bool focused)
{
    rect in = inner(r);
    char info[64];
    int audio = 0, marked = 0, groups = 0;
    for (int i = 0; i < e->n; i++) {
        audio += e->v[i].type == ENTRY_LIST || e->v[i].type == ENTRY_AUDIO;
        groups += e->v[i].type >= ENTRY_ARTIST;
        marked += e->v[i].marked;
    }
    if (marked) snprintf(info, sizeof info, "%d marked", marked);
    else if (e == &A.lists) snprintf(info, sizeof info, "%d lists", e->n);
    else if (e == &A.groups) snprintf(info, sizeof info, "%d %s%s", groups, A.lib_level == LIB_ARTISTS ? "artist" : "album", plural(groups));
    else snprintf(info, sizeof info, "%d file%s", audio, plural(audio));
    panel(r, title, info, focused);
    view_scroll(v, in.h);
    for (int row = 0; row < in.h && v->top + row < v->n; row++) {
        entry *n = &e->v[v->map[v->top + row]];
        look_into(n, v->map[v->top + row]);
        bool cursor = v->top + row == v->cur, bad = n->t && n->t->bad;
        bool open = n->type == ENTRY_LIST && e == &A.lists && A.edit_path && !strcmp(path_base(A.edit_path), n->name);
        static const bool group[] = {[ENTRY_UP] = true, [ENTRY_DIR] = true, [ENTRY_AUTO] = true, [ENTRY_ALL] = true, [ENTRY_ALBUM] = false};
        color fg = n->marked ? TH.warn : open ? TH.playing : group[n->type] ? TH.accent2 : n->type == ENTRY_LIST ? TH.accent : bad ? TH.dim : TH.fg;
        style st = row_style(cursor, focused, fg), sub = st;
        if (!cursor && !n->marked) sub.fg = TH.dim;
        int y = in.y + row, x = in.x;
        if (row < MAX_ROWS) A.hit.rows[0][row] = v->top + row;
        scr_fill((rect){x, y, in.w, 1}, ' ', st);
        if (n->marked) scr_put(x, y, 0x2713, st);
        static const uint32_t icons[] = {
            [ENTRY_UP] = 0x2190,    [ENTRY_DIR] = 0x25b8, [ENTRY_AUTO] = 0x2605,   [ENTRY_LIST] = 0x2261,
            [ENTRY_AUDIO] = 0x266a, [ENTRY_ALL] = 0x2261, [ENTRY_ARTIST] = 0x25b8, [ENTRY_ALBUM] = 0x25cf,
        };
        bool quiet = n->type == ENTRY_AUDIO || n->type >= ENTRY_ARTIST;
        scr_put(x + 1, y, icons[n->type], (style){cursor && focused ? st.fg : quiet ? TH.dim : fg, st.bg, 0});
        char name[1100], facts[64];
        entry_label(n, name, sizeof name);
        bool artists = n->artist && A.lib_all; /* need the room themselves */
        entry_facts(n, artists ? MIN(in.w, 39) : in.w, facts, sizeof facts);
        int facts_w = str_width(facts), end = in.x + in.w - 1 - facts_w, w = MAX(end - (x + 3) - (facts_w ? 3 : 0), 1);
        scr_text(end, y, facts_w, facts, sub);
        if (n->t && end - 2 > x + 3) {
            if (app_in_target(n->t->path)) scr_put(end - 2, y, 0x2713, (style){TH.playing, st.bg, 0});
            if (stats_liked(n->t->path)) scr_put(end - 3, y, 0x2605, (style){TH.accent2, st.bg, 0});
            w = MAX(w - 1, 1);
        }
        if (artists && w >= 24) {
            int artist_w = w * 2 / 5;
            scr_field(x + 3 + w - artist_w, y, artist_w, *n->artist ? n->artist : "Unknown artist", sub);
            w -= artist_w + 1;
        }
        scr_field(x + 3, y, w, name, st);
    }
    scrollbar(r, v->top, in.h, v->n, focused);
    filter_badge(r, v);
}

/* Where an album begins when its name is shown above the tracks. Neighbours
 * without an album count as one. */
static bool album_starts(const tracklist *l, const view *v, int pos)
{
    const char *album = l->v[v->map[pos]]->album, *before = pos ? l->v[v->map[pos - 1]]->album : NULL;
    return album ? !before || strcmp(album, before) : pos && before;
}

static void draw_heading(int x, int y, int w, const tracklist *l, const view *v, int pos)
{
    const track *k = l->v[v->map[pos]];
    bool one = k->artist; /* a name that holds for the whole album */
    for (int i = pos + 1; one && i < v->n && i < pos + 100 && !album_starts(l, v, i); i++) {
        const char *artist = l->v[v->map[i]]->artist;
        one = artist && !strcmp(artist, k->artist);
    }
    int n = scr_text(x, y, w, k->album ? k->album : "No album", (style){TH.accent2, TH.bg, ATTR_BOLD});
    if (k->album && one && w - n > 6) scr_field(x + n, y, w - n, "", dim()), n += scr_text(x + n + 2, y, w - n - 2, k->artist, dim());
}

/* note replaces the number of tracks and may be NULL. Returns the columns for the
 * title, like panel(). */
static int draw_tracks(rect r, tracklist *l, view *v, const char *title, const char *note, bool focused)
{
    rect in = inner(r);
    char info[96], t[32];
    int marked = tl_marked(l);
    format_time(t, sizeof t, tl_duration(l));
    if (marked) snprintf(info, sizeof info, "%d marked", marked);
    else if (note) snprintf(info, sizeof info, "%s", note);
    else snprintf(info, sizeof info, "%d track%s \xc2\xb7 %s", l->n, l->n == 1 ? "" : "s", t);
    int room = panel(r, title, info, focused), side = l == &A.queue || l == &A.edit;
    view_scroll(v, in.h);
    bool all_albums = l == &A.songs && !A.lib_album; /* of an artist */
    bool headings = l == &A.radio || l == &A.found ? false : all_albums || (A.headings && l != &A.songs);
    for (int need = 1; headings && v->top < v->cur && need; v->top += need) { /* the cursor must fit in too */
        int rows = 0;
        for (int i = v->top; i <= v->cur; i++) rows += 1 + album_starts(l, v, i);
        need = rows > in.h;
    }

    int num_w = l->n > 9999 ? 6 : l->n > 999 ? 5 : l->n > 99 ? 4 : 3, time_w = 8;
    int text_w = in.w - num_w - 2 - time_w;
    bool columns = text_w >= 48;
    int artist_w = columns ? text_w * 2 / 5 : 0;
    for (int row = 0, pos = v->top; row < in.h && pos < v->n; row++, pos++) {
        if (headings && album_starts(l, v, pos)) {
            draw_heading(in.x + 1, in.y + row, in.w - 2, l, v, pos);
            if (++row >= in.h) break;
        }
        int i = v->map[pos], y = in.y + row, x = in.x;
        if (row < MAX_ROWS) A.hit.rows[side][row] = pos;
        const track *k = l->v[i];
        bool cursor = pos == v->cur, playing = k == A.current && l == &A.queue;
        color fg = k->bad ? TH.dim : k->marked ? TH.warn : playing ? TH.playing : TH.fg;
        style st = row_style(cursor, focused, fg);
        if (playing || k->marked) st.fg = fg;
        if (playing) st.attr |= ATTR_BOLD;
        style sub = st;
        if (!cursor && !playing && !k->marked) sub.fg = TH.dim;
        scr_fill((rect){x, y, in.w, 1}, ' ', st);
        char num[16];
        bool album = l == &A.songs && A.lib_album && k->number > 0;
        snprintf(num, sizeof num, "%d", album ? k->number : i + 1);
        if (playing) scr_put(x + num_w - 1, y, A.st.state == PLAYER_PAUSED ? 0x2016 : 0x25b8, st);
        else if (k->marked) scr_put(x + num_w - 1, y, 0x2713, st);
        else if (k->bad) scr_put(x + num_w - 1, y, 0x2717, (style){TH.warn, st.bg, 0});
        else scr_field_right(x, y, num_w, num, sub);
        x += num_w + 1;
        char label[1024];
        const radio_station *s = l == &A.radio && (size_t)i < A.stations.n ? &A.stations.v[i] : NULL;
        const char *second = s ? s->about : k->artist;
        if (columns && k->title && second) {
            scr_field(x, y, text_w - artist_w - 1, k->title, st);
            scr_field(x + text_w - artist_w, y, artist_w - 1, second, sub);
        } else {
            /* The title of the panel tells the artist already, but not a guest. */
            bool known = l == &A.songs && k->title && k->artist && A.lib_artist && !strcmp(k->artist, A.lib_artist);
            if (known) snprintf(label, sizeof label, "%s", k->title);
            else track_label(k, label, sizeof label);
            scr_field(x, y, text_w - 1, label, st);
        }
        int at = in.x + in.w - time_w - 1;
        if (k->duration > 0) {
            format_time(t, sizeof t, k->duration + 0.5);
            scr_field_right(at, y, time_w, t, sub);
        } else if (path_is_url(k->path)) {
            scr_field_right(at, y, time_w, s ? s->format : "radio", sub);
        }
        if (stats_liked(k->path)) scr_put(at - 1, y, 0x2605, (style){TH.accent2, st.bg, 0});
        if (!side && k->duration < 36000 && app_in_target(k->path)) scr_put(at, y, 0x2713, (style){TH.playing, st.bg, 0});
    }
    scrollbar(r, v->top, in.h, v->n, focused);
    filter_badge(r, v);
    return room;
}

/* Replaces the home directory by "~". */
static void short_path(char *out, size_t size, const char *path)
{
    const char *home = getenv("HOME");
    size_t n = home ? strlen(home) : 0;
    if (n > 1 && !strncmp(path, home, n) && (path[n] == '/' || !path[n])) snprintf(out, size, "~%s", path + n);
    else snprintf(out, size, "%s", path);
}

static void draw_search(rect r, bool focused)
{
    char title[300], note[64] = "", folder[300] = "";
    size_t done = 0, total = 0;
    bool scanning = library_progress(&done, &total) || (A.library && !total && worker_busy());
    snprintf(title, sizeof title, *A.query ? "Search: %s" : "Library", A.query);
    if (scanning && done < total) snprintf(note, sizeof note, "reading tags %zu/%zu", done, total);
    else if (A.found_total > A.found.n)
        snprintf(note, sizeof note, "first %d of %d tracks", A.found.n, A.found_total);
    draw_tracks(r, &A.found, &A.found_view, title, *note ? note : NULL, focused);
    if (A.found.n) return;
    if (A.library) short_path(folder, sizeof folder, A.library);
    const char *const none[] = {"No music folder chosen yet", "", "Open it in the files (1) and press L"};
    const char *const searched[] = {scanning ? "Scanning ..." : "Nothing found in", folder, "",
                                    "/  change the search", "L  in the files chooses another folder"};
    if (A.library) empty_text(inner(r), searched, 5);
    else empty_text(inner(r), none, 3);
}

static void draw_radio(rect r, bool focused)
{
    char title[300], note[64];
    bool busy = stations_busy();
    const char *home = stations_home();
    if (*A.radio_query) snprintf(title, sizeof title, "Radio: %s", A.radio_query);
    else if (A.radio_asked) snprintf(title, sizeof title, "Popular radio%s%s", home ? ": " : "", home ? stations_country_name(home) : "");
    else snprintf(title, sizeof title, "Radio");
    if (busy) snprintf(note, sizeof note, "searching ...");
    else snprintf(note, sizeof note, "%d station%s", A.radio.n, A.radio.n == 1 ? "" : "s");
    draw_tracks(r, &A.radio, &A.radio_view, title, A.radio_asked ? note : "", focused);
    if (A.radio.n) return;
    static const char *const start[] = {"Find radio stations", "", "/  type a country, a name or a style:", "finland \xc2\xb7 jazz \xc2\xb7 france rock",
                                        "", "Without words: what is popular", "", "The search asks radio-browser.info"};
    static const char *const wait[] = {"Asking radio-browser.info ..."};
    static const char *const none[] = {"No station found", "", "/  change the search"};
    static const char *const other[] = {"The stations found use AAC or HLS,", "which cannot be played", "", "/  change the search"};
    const char *const broken[] = {"The station directory cannot be reached:", A.stations.error, "", "/  try again"};
    if (busy) empty_text(inner(r), wait, 1);
    else if (!A.radio_asked) empty_text(inner(r), start, LEN(start));
    else if (A.stations.error[0]) empty_text(inner(r), broken, 4);
    else if (A.stations.unsupported) empty_text(inner(r), other, 4);
    else empty_text(inner(r), none, 3);
}

/* -------------------------------------------------------------- lyrics --- */

/* Bytes of s that fit into w columns, broken at a space if possible. *next
 * gets the start of the following row, NULL after the last one. */
static size_t wrap(const char *s, int w, const char **next)
{
    const char *p = s, *space = NULL;
    int used = 0;
    while (*p) {
        const char *q = p;
        int n = cp_width(utf8_next(&q));
        if (used + n > w) {
            const char *end = space ? space : p > s ? p : q;
            *next = end + strspn(end, " ");
            if (!**next) *next = NULL;
            return (size_t)(end - s);
        }
        if (*p == ' ' && p > s) space = p;
        used += n;
        p = q;
    }
    *next = NULL;
    return (size_t)(p - s);
}

static int wrapped_rows(const char *s, int w)
{
    int n = 0;
    for (const char *next; s; s = next, n++) wrap(s, w, &next);
    return n;
}

static void draw_lyrics(rect r, bool focused)
{
    rect in = inner(r);
    view *v = &A.lyrics_view;
    const lyrics *l = &A.lyrics;
    panel(r, "Lyrics", l->synced ? "in time with the music" : NULL, focused);
    if (!l->n) {
        static const char *const none[] = {"No lyrics for this track", "", "They come from the tags of the file or",
                                           "from a .lrc file of the same name beside it"};
        static const char *const wait[] = {"Looking for lyrics ..."};
        static const char *const idle[] = {"Nothing playing"};
        static const char *const radio[] = {"No lyrics for radio stations"};
        if (!A.current) empty_text(in, idle, 1);
        else if (app_on_air()) empty_text(in, radio, 1);
        else if (A.lyrics_ready) empty_text(in, none, 4);
        else empty_text(in, wait, 1);
        return;
    }
    /* Long lines take several rows; keep the line of the cursor in the middle. */
    int w = MAX(in.w - 2, 1), total = 0, middle = 0;
    v->cur = CLAMP(v->cur, 0, MAX(v->n - 1, 0));
    for (int i = 0; i < v->n; i++) {
        int rows = wrapped_rows(l->v[v->map[i]].text, w);
        if (i == v->cur) middle = total + rows / 2;
        total += rows;
    }
    int top = CLAMP(middle - in.h / 2, 0, MAX(total - in.h, 0)), row = -top;
    bool browsing = focused && (!l->synced || A.lyrics_moved);
    for (int i = 0; i < v->n && row < in.h; i++) {
        int index = v->map[i], away = abs(index - A.lyrics_line);
        bool sung = l->synced && index == A.lyrics_line;
        color fg = !l->synced ? TH.fg : sung ? TH.accent : color_mix(TH.fg, TH.dim, CLAMP((float)away / 4.0f, 0.25f, 1.0f));
        style st = row_style(browsing && i == v->cur, true, fg);
        if (sung) st.attr |= ATTR_BOLD;
        const char *s = l->v[index].text;
        if (sung && !*s) s = "\xe2\x99\xaa";
        for (const char *next; s; s = next, row++) {
            size_t n = wrap(s, w, &next);
            if (row < 0 || row >= in.h) continue;
            char text[1024];
            snprintf(text, sizeof text, "%.*s", (int)n, s);
            int width = MIN(str_width(text), w);
            scr_fill((rect){in.x, in.y + row, in.w, 1}, ' ', st);
            scr_text(in.x + 1 + (w - width) / 2, in.y + row, width, text, st);
            if (row < MAX_ROWS) A.hit.rows[0][row] = i;
        }
    }
    scrollbar(r, top, in.h, total, focused);
    filter_badge(r, v);
}

static void draw_library(rect r, bool focused)
{
    char title[600], folder[300] = "";
    const char *artist = A.lib_artist && *A.lib_artist ? A.lib_artist : "Unknown artist", *album = A.lib_album;
    size_t done = 0, total = 0;
    bool scanning = library_progress(&done, &total) || (A.library && !total && worker_busy());
    if (A.lib_level == LIB_ARTISTS) snprintf(title, sizeof title, "Library");
    else if (A.lib_level == LIB_ALBUMS) snprintf(title, sizeof title, "Library \xe2\x80\xba %s", A.lib_all ? "All albums" : artist);
    else snprintf(title, sizeof title, "%s \xe2\x80\xba %s", artist, !album ? "All tracks" : *album ? album : "No album");
    if (A.lib_level == LIB_TRACKS) {
        draw_tracks(r, &A.songs, &A.songs_view, title, NULL, focused);
        return;
    }
    draw_entries(r, &A.groups, &A.groups_view, title, focused);
    if (A.groups.n) return;
    if (A.library) short_path(folder, sizeof folder, A.library);
    char progress[64] = "Scanning ...";
    if (total) snprintf(progress, sizeof progress, "Reading tags %zu/%zu", done, total);
    const char *const none[] = {"No music folder chosen yet", "", "Open it in the files (1) and press L"};
    const char *const empty[] = {scanning ? progress : "No music found in", folder, "", "L  in the files chooses another folder"};
    if (A.library) empty_text(inner(r), empty, 4);
    else empty_text(inner(r), none, 3);
}

static void draw_left(rect r)
{
    bool focused = A.focus == FOCUS_LEFT;
    A.hit.left = inner(r);
    if (A.left == LEFT_FILES) {
        char title[512];
        short_path(title, sizeof title, A.dir);
        draw_entries(r, &A.files, &A.files_view, title, focused);
        if (A.files.n <= 1) {
            static const char *const lines[] = {"No music here", "Backspace goes up, o opens a path"};
            empty_text(inner(r), lines, 2);
        }
    } else if (A.left == LEFT_SEARCH) {
        draw_search(r, focused);
    } else if (A.left == LEFT_RADIO) {
        draw_radio(r, focused);
    } else if (A.left == LEFT_LYRICS) {
        draw_lyrics(r, focused);
    } else if (A.left == LEFT_LIBRARY) {
        draw_library(r, focused);
    } else {
        draw_entries(r, &A.lists, &A.lists_view, "Playlists", focused);
        if (A.lists.n == AUTO_COUNT - 1 && r.h >= 14) {
            static const char *const lines[] = {"No playlists of your own yet", "", "N  create an empty one", "w  save the queue as one"};
            empty_text(inner(r), lines, 4);
        }
    }
}

/* The title of the open playlist, with its icon. */
static void list_title(char *out, size_t size)
{
    char name[256];
    if (A.edit_auto) {
        snprintf(out, size, "\xe2\x98\x85 %s", app_auto_name(A.edit_auto));
    } else {
        app_list_name(A.edit_path, name, sizeof name);
        snprintf(out, size, "\xe2\x89\xa1 %s", name);
    }
}

static int draw_open_list(rect r, const char *title, bool focused)
{
    int room;
    if (A.edit_auto) {
        static const char *const empty[][2] = {
            [AUTO_FAVOURITES] = {"No favourites yet", "Press * on a track to add it"},
            [AUTO_MOST_PLAYED] = {"Nothing here yet", "A track counts when half of it has been heard"},
            [AUTO_RECENT] = {"No music in the library", "Open its folder in the files (1) and press L"},
        };
        size_t done, total;
        bool scanning = A.edit_auto == AUTO_RECENT && library_progress(&done, &total);
        room = draw_tracks(r, &A.edit, &A.edit_view, title, scanning ? "scanning" : NULL, focused);
        if (!A.edit.n && !scanning) empty_text(inner(r), empty[A.edit_auto], 2);
    } else {
        room = draw_tracks(r, &A.edit, &A.edit_view, title, NULL, focused);
        if (!A.edit.n) {
            static const char *const lines[] = {"This playlist is empty", "", "1  files, 8  artists and albums", "a  there adds to this list"};
            empty_text(inner(r), lines, 4);
        }
    }
    return room;
}

/* The queue or the open playlist; the title has both if there are both. */
static void draw_right(rect r)
{
    bool focused = A.focus == FOCUS_RIGHT, two = app_list_open();
    char list[300] = "";
    int room;
    A.hit.right = inner(r);
    if (two) list_title(list, sizeof list);
    if (A.list_shown) {
        room = draw_open_list(r, "", focused);
    } else {
        room = draw_tracks(r, &A.queue, &A.queue_view, two ? "" : "Queue", NULL, focused);
    }
    if (two) {
        const char *const names[] = {"Queue", list};
        int x = r.x + 2, end = x + room + 1;
        for (int i = 0; i < 2 && x + 4 < end; i++) {
            bool on = A.list_shown == (i == 1);
            int w = MIN(str_width(names[i]), end - x - 2);
            style st = !on ? dim() : focused ? accent() : (style){TH.fg, TH.bg, ATTR_BOLD};
            scr_put(x, r.y, ' ', st);
            scr_field(x + 1, r.y, w, names[i], st);
            scr_put(x + 1 + w, r.y, ' ', st);
            A.hit.right_tabs[i] = (rect){x, r.y, w + 2, 1};
            x += w + 2;
            if (!i) scr_put(x++, r.y, 0x2502, (style){TH.border, TH.bg, 0});
        }
    }
    if (!A.queue.n && !A.list_shown) {
        static const char *const lines[] = {
            "The queue is empty", "", "Enter  play the selected file", "a  add a file or a whole folder", "?  all keys",
        };
        empty_text(inner(r), lines, 5);
    }
}

/* ------------------------------------------------------ header, footer --- */

static void draw_header(int w)
{
    style bar = normal();
    int x = 1;
    x += scr_text(x, 0, w, "\xe2\x99\xaa ", accent());
    x += scr_text(x, 0, MIN(w - x, MAX(8, w / 6)), player_title(), accent()) + 2;
    static const char *const tabs[TABS] = {"Files", "Playlists", "Queue", "Visualizer", "Search", "Lyrics", "Radio", "Library"};
    static const int tab_of[] = {[LEFT_FILES] = 0, [LEFT_PLAYLISTS] = 1, [LEFT_SEARCH] = 4, [LEFT_LYRICS] = 5, [LEFT_RADIO] = 6, [LEFT_LIBRARY] = 7};
    int active = A.vis_full ? 3 : A.focus == FOCUS_RIGHT ? A.list_shown ? 1 : 2 : tab_of[A.left];
    for (int i = 0; i < TABS; i++) {
        bool on = i == active;
        if (i == 5 && !on) continue; /* the lyrics have keys but no permanent place */
        char t[32];
        snprintf(t, sizeof t, w < 84 && i == 3 ? " %d Visual " : " %d %s ", i + 1, tabs[i]);
        int n = str_width(t);
        A.hit.tabs[i] = (rect){x, 0, n, 1};
        if (x + n < w) scr_text(x, 0, n, t, on ? (style){TH.sel_fg, TH.sel_bg, ATTR_BOLD} : dim());
        x += n;
    }
    /* From the least to the most important; drops what does not fit. */
    char sleep[32] = "", eq[40] = "";
    size_t done, total;
    bool busy = worker_busy() || library_progress(&done, &total);
    int preset = eq_preset_of(&A.eq), minutes = app_sleep_minutes(), end = w - 1;
    if (A.sleep_track) snprintf(sleep, sizeof sleep, "sleep after track");
    else if (minutes) snprintf(sleep, sizeof sleep, "sleep %d min", minutes);
    if (A.eq.on && preset) snprintf(eq, sizeof eq, "EQ %s", preset > 0 ? eq_preset_name(preset) : "custom");
    const char *const parts[] = {sleep, busy ? "scanning" : "", eq, TH.name};
    for (size_t i = 0; i < LEN(parts); i++) {
        int n = str_width(parts[i]), gap = end < w - 1 ? 3 : 0;
        if (!n || end - n - gap < x + 2) continue;
        if (gap) scr_text(end - 2, 0, 1, "\xc2\xb7", dim());
        end -= n + gap;
        scr_text(end, 0, n, parts[i], i ? dim() : (style){TH.accent2, TH.bg, 0});
    }
    (void)bar;
}

static void format_audio(char *out, size_t n)
{
    const audio_info *i = &A.st.info;
    char khz[16], rate[24] = "", gain[24] = "";
    if (i->rate % 1000) snprintf(khz, sizeof khz, "%.1f", i->rate / 1000.0);
    else snprintf(khz, sizeof khz, "%u", i->rate / 1000);
    if (i->kbps) snprintf(rate, sizeof rate, " \xc2\xb7 %u kb/s", i->kbps);
    if (A.st.leveled) snprintf(gain, sizeof gain, " \xc2\xb7 %+.1f dB", A.st.gain_db);
    snprintf(out, n, "%s \xc2\xb7 %s kHz%s%s", format_name(i->format), khz, rate, gain);
}

static void draw_now_playing(int y, int w)
{
    bool active = A.st.state != PLAYER_STOPPED;
    uint32_t icon = A.st.state == PLAYER_PLAYING ? 0x25b6 : active ? 0x2016 : 0x25a0;
    scr_put(1, y, icon, (style){active ? TH.playing : TH.dim, TH.bg, ATTR_BOLD});
    char info[96] = "";
    bool song = active && app_on_air() && A.st.title[0]; /* the station tells what it plays */
    if (A.st.absent && A.output) snprintf(info, sizeof info, "waiting for %s", A.output);
    else if (active && app_on_air() && A.st.waiting) snprintf(info, sizeof info, A.st.id ? "waiting for the station ..." : "connecting ...");
    else if (active && A.st.info.rate) format_audio(info, sizeof info);
    int right = str_width(info);
    if (right + 30 > w) right = 0;
    int x = 3, end = w - right - 2;
    const track *t = A.current;
    if (!t) {
        scr_text(x, y, end - x, "Nothing playing", dim());
    } else {
        char label[1024];
        if (song) snprintf(label, sizeof label, "%s", A.st.title);
        else if (t->title) snprintf(label, sizeof label, "%s", t->title);
        else track_label(t, label, sizeof label);
        int n = MIN(str_width(label), end - x);
        scr_field(x, y, n, label, (style){TH.fg, TH.bg, ATTR_BOLD});
        x += n;
        if (stats_liked(t->path) && x + 2 < end) {
            scr_put(x + 1, y, 0x2605, (style){TH.accent2, TH.bg, 0});
            x += 2;
        }
        snprintf(label, sizeof label, "%s%s%s%s", t->artist ? "  " : "", t->artist ? t->artist : "",
                 t->album ? " \xc2\xb7 " : "", t->album ? t->album : "");
        if (song) {
            char station[500];
            track_label(t, station, sizeof station);
            snprintf(label, sizeof label, "  %s", station);
        }
        if (*label && x + 4 < end) scr_field(x, y, MIN(str_width(label), end - x), label, dim());
    }
    if (right) scr_text(w - right - 1, y, right, info, dim());
}

static void draw_progress(int y, int w)
{
    double pos = A.st.state == PLAYER_STOPPED ? A.resume_at : A.st.position;
    double len = A.st.state == PLAYER_STOPPED ? (A.current ? (double)A.current->duration : 0) : A.st.duration;
    char a[32], b[32], vol[24];
    format_time(a, sizeof a, pos);
    format_time(b, sizeof b, len);
    if (app_on_air()) snprintf(b, sizeof b, "live");
    if (A.muted) snprintf(vol, sizeof vol, "muted");
    else snprintf(vol, sizeof vol, "%3d%%", A.volume);

    int x = 1;
    x += scr_text(x, y, 10, a, normal()) + 1;
    bool wide = w >= 60;
    int slider = wide ? 10 : 0;
    /* right side: total time, modes, volume */
    int vol_w = str_width(vol), tail = (int)strlen(b) + 2 + 4 + 2 + (slider ? slider + 1 : 0) + vol_w + 1;
    int bar = MAX(w - x - tail - 1, 4);
    double f = len > 0 ? CLAMP(pos / len, 0.0, 1.0) : 0;
    int knob = (int)(f * (bar - 1) + 0.5);
    A.hit.progress = (rect){x, y, bar, 1};
    for (int i = 0; i < bar; i++) {
        if (i == knob && len > 0) scr_put(x + i, y, 0x25cf, accent());
        else if (i < knob) scr_put(x + i, y, 0x2501, (style){color_mix(TH.accent2, TH.accent, (float)i / (float)bar), TH.bg, 0});
        else scr_put(x + i, y, 0x2500, (style){TH.border, TH.bg, 0});
    }
    x += bar + 1;
    x += scr_text(x, y, 10, b, dim()) + 2;
    scr_put(x, y, 0x21c4, (style){A.shuffle ? TH.accent : TH.border, TH.bg, ATTR_BOLD});
    scr_put(x + 2, y, 0x21bb, (style){A.repeat ? TH.accent : TH.border, TH.bg, ATTR_BOLD});
    if (A.repeat == REPEAT_ONE) scr_put(x + 3, y, '1', accent());
    x += 6;
    A.hit.volume = (rect){x, y, slider, 1};
    if (slider) {
        int fill = A.muted ? 0 : (A.volume * slider + 50) / 100;
        for (int i = 0; i < slider; i++)
            scr_put(x + i, y, 0x25ac, (style){i < fill ? TH.accent2 : TH.border, TH.bg, 0});
        x += slider + 1;
    }
    scr_text(x, y, vol_w, vol, A.muted ? (style){TH.warn, TH.bg, 0} : dim());
}

/* "key text" pairs, separated by '|'. */
static void draw_hints(int y, int w, const char *s)
{
    int x = 1;
    while (*s) {
        const char *end = strchr(s, '|');
        size_t n = end ? (size_t)(end - s) : strlen(s);
        const char *sp = memchr(s, ' ', n);
        char key[32], text[64];
        snprintf(key, sizeof key, "%.*s", (int)(sp ? sp - s : (long)n), s);
        snprintf(text, sizeof text, "%.*s", (int)(sp ? s + n - sp : 0), sp ? sp : "");
        int need = str_width(key) + str_width(text);
        if (x + need >= w) return;
        x += scr_text(x, y, w, key, (style){TH.accent, TH.bg, 0});
        x += scr_text(x, y, w, text, dim()) + 2;
        s = end ? end + 1 : s + n;
    }
}

static void draw_prompt(int y, int w)
{
    const prompt *p = &A.prompt;
    int x = 1 + scr_text(1, y, w / 2, p->label, accent()) + 1;
    int room = w - x - 2;
    /* Scroll horizontally so that the cursor stays visible. */
    char before[sizeof p->text];
    snprintf(before, sizeof before, "%.*s", p->cur, p->text);
    const char *s = p->text;
    int at = str_width(before);
    while (at > room - 1 && *s) at -= cp_width(utf8_next(&s));
    scr_text(x, y, room, s, normal());
    scr_cursor(x + at, y);
}

static void draw_last_row(int y, int w)
{
    if (A.modal == MODAL_PROMPT) {
        draw_prompt(y, w);
    } else if (A.modal == MODAL_EQ) {
        draw_hints(y, w, "\xe2\x86\x90/\xe2\x86\x92 band|\xe2\x86\x91/\xe2\x86\x93 level|p/P preset|Space on/off|0 reset the band|Esc close");
    } else if (A.toast_until) {
        scr_field(1, y, w - 2, A.toast, (style){A.toast_error ? TH.warn : TH.fg, TH.bg, A.toast_error ? ATTR_BOLD : 0});
    } else if (A.vis_full) {
        draw_hints(y, w, "v next style|t theme|f back|b off|Space pause|n/p track|\xe2\x86\x90/\xe2\x86\x92 seek|+/- volume|? help");
    } else if (A.focus == FOCUS_RIGHT && !A.list_shown) {
        draw_hints(y, w, A.edit_path ? "Enter play|d remove|a to the open list|J/K move|x mark|S sort|O playlist|u undo|/ find|C clear|? help|q quit"
                                     : "Enter play|d remove|J/K move|x mark|S sort|w save|P to playlist|u undo|/ find|C clear|? help|q quit");
    } else if (A.focus == FOCUS_RIGHT && !A.edit_auto) {
        draw_hints(y, w, "Enter play|d remove|J/K move|x mark|S sort|u undo|a to queue|O queue|\xe2\x86\x90 files|Bksp close|? help");
    } else if (A.focus == FOCUS_RIGHT) {
        draw_hints(y, w, A.edit_auto == AUTO_FAVOURITES ? "Enter play|d remove|x mark|a to queue|P to playlist|O queue|\xe2\x86\x90 files|Bksp close|/ find|? help"
                                                        : "Enter play|* favourite|x mark|a to queue|P to playlist|O queue|\xe2\x86\x90 files|Bksp close|/ find|? help");
    } else if (A.left == LEFT_FILES) {
        draw_hints(y, w, app_target() ? "a add to the list|u undo|x mark|O queue|Enter play|i next up|/ find|N names|8 library|? help|q quit"
                                      : "Enter play|a add|A play folder|i next up|P to playlist|x mark|/ find|5 search|8 library|o path|N names|? help|q quit");
    } else if (A.left == LEFT_LIBRARY) {
        draw_hints(y, w, app_target() ? "\xe2\x86\x92 open|\xe2\x86\x90 back|a add to the list|u undo|x mark|O queue|A play|i next up|/ find|? help|q quit"
                                      : "\xe2\x86\x92 open|\xe2\x86\x90 back|a add|A play|i next up|P to playlist|x mark|/ find|5 search|? help|q quit");
    } else if (A.left == LEFT_SEARCH || A.left == LEFT_RADIO) {
        draw_hints(y, w, "/ search|Enter play|a add|i next up|P to playlist|x mark|\xe2\x86\x90 files|? help|q quit");
    } else if (A.left == LEFT_PLAYLISTS) {
        draw_hints(y, w, "Enter play|\xe2\x86\x92 open|a add all|N new|R rename|d delete|/ find|? help|q quit");
    } else {
        draw_hints(y, w, A.lyrics.synced ? "\xe2\x86\x91/\xe2\x86\x93 look around|Enter play from here|Esc follow|/ find|\xe2\x86\x90 files|? help|q quit"
                                         : "\xe2\x86\x91/\xe2\x86\x93 scroll|/ find|\xe2\x86\x90 files|? help|q quit");
    }
}

/* ------------------------------------------------------------- dialogs --- */

static rect dialog(int w, int h, const char *title)
{
    int sw = term_width(), sh = term_height();
    w = MIN(w, sw);
    h = MIN(h, sh - 2);
    rect r = {(sw - w) / 2, MAX((sh - h) / 2 - 1, 0), w, h};
    scr_fill(r, ' ', normal());
    scr_box(r, (style){TH.accent, TH.bg, 0}, title, accent());
    return r;
}

static void draw_menu(void)
{
    menu *m = &A.menu;
    int n = (int)m->items.n, w = str_width(m->title) + 10;
    for (int i = 0; i < n; i++) w = MAX(w, str_width(m->items.v[i]) + 8);
    rect r = dialog(MIN(w, term_width() - 4), MIN(n + 2, term_height() - 5), m->title), in = inner(r);
    A.hit.menu = in;
    m->top = CLAMP(m->top, MAX(m->cur - in.h + 1, 0), m->cur);
    m->top = CLAMP(m->top, 0, MAX(n - in.h, 0));
    for (int i = 0; i < in.h && m->top + i < n; i++) {
        bool on = m->top + i == m->cur;
        style st = on ? (style){TH.sel_fg, TH.sel_bg, ATTR_BOLD} : normal();
        scr_fill((rect){in.x, in.y + i, in.w, 1}, ' ', st);
        scr_field(in.x + 2, in.y + i, in.w - 3, m->items.v[m->top + i], st);
    }
    scrollbar(r, m->top, in.h, n, true);
}

/* Sliders that grow from the 0 dB line in the middle. At the top of the
 * screen, so that the visualizer below shows what they do. */
static void draw_eq(void)
{
    int sw = term_width(), sh = term_height(), room = sh - FOOTER_ROWS - 1 - A.hit.vis.h * !A.vis_full;
    int half = CLAMP((room - 6) / 2, 1, 6), col = CLAMP((sw - 8) / EQ_BANDS, 2, 6);
    int preset = eq_preset_of(&A.eq);
    char title[64];
    snprintf(title, sizeof title, "Equalizer \xc2\xb7 %s", !A.eq.on ? "off" : preset < 0 ? "custom" : eq_preset_name(preset));
    rect r = {MAX((sw - col * EQ_BANDS - 7) / 2, 0), 1, MIN(col * EQ_BANDS + 7, sw), half * 2 + 5};
    scr_fill(r, ' ', normal());
    scr_box(r, (style){TH.accent, TH.bg, 0}, title, accent());
    rect s = {r.x + 5, r.y + 1, col * EQ_BANDS, half * 2 + 1};
    A.hit.menu = s;
    char text[16];
    snprintf(text, sizeof text, "+%d", EQ_MAX_DB);
    scr_field_right(r.x + 1, s.y, 3, text, dim());
    scr_field_right(r.x + 1, s.y + half, 3, "0", dim());
    snprintf(text, sizeof text, "-%d", EQ_MAX_DB);
    scr_field_right(r.x + 1, s.y + s.h - 1, 3, text, dim());
    for (int i = 0; i < s.w; i++) scr_put(s.x + i, s.y + half, 0x2500, (style){TH.border, TH.bg, 0});
    for (int b = 0; b < EQ_BANDS; b++) {
        int db = A.eq.db[b], x = s.x + b * col, bar = MAX(col - 2, 1), left = x + (col - bar) / 2;
        bool on = b == A.eq_band;
        color c = !A.eq.on ? TH.dim : on ? TH.accent : TH.accent2;
        int eighths = abs(db) * half * 8 / EQ_MAX_DB;
        for (int i = 0; i < half; i++) {
            int fill = CLAMP(eighths - i * 8, 0, 8);
            if (!fill) break;
            /* Partial blocks only grow upwards: reversed ones hang down. */
            bool flip = db < 0 && fill < 8;
            style st = {c, TH.bg, flip ? ATTR_REVERSE : 0};
            for (int k = 0; k < bar; k++)
                scr_put(left + k, s.y + half + (db > 0 ? -1 - i : 1 + i), 0x2580u + (uint32_t)(flip ? 8 - fill : fill), st);
        }
        for (int k = 0; k < bar; k++) scr_put(left + k, s.y + half, 0x2501, (style){c, TH.bg, 0});
        style label = on ? (style){TH.sel_fg, TH.sel_bg, ATTR_BOLD} : dim();
        if (eq_hz[b] < 1000) snprintf(text, sizeof text, "%d", eq_hz[b]);
        else snprintf(text, sizeof text, "%dk", eq_hz[b] / 1000);
        if (col < 4) { /* no room for all numbers */
            if (on) scr_text(s.x + scr_text(s.x, s.y + s.h, s.w, text, label) + 1, s.y + s.h, s.w, "Hz", dim());
            snprintf(text, sizeof text, "%+d dB", db);
            if (on) scr_text(s.x, s.y + s.h + 1, s.w, text, accent());
            continue;
        }
        int n = MIN((int)strlen(text), col);
        scr_text(x + (col - n) / 2, s.y + s.h, n, text, label);
        snprintf(text, sizeof text, db ? "%+d" : "0", db);
        n = MIN((int)strlen(text), col);
        scr_text(x + (col - n) / 2, s.y + s.h + 1, n, text, on ? accent() : dim());
    }
}

static void draw_help(void)
{
    rect r = dialog(80, help_count + 2, "Keys \xc2\xb7 Esc closes"), in = inner(r);
    A.hit.menu = in;
    A.help_top = CLAMP(A.help_top, 0, MAX(help_count - in.h, 0));
    for (int i = 0; i < in.h && A.help_top + i < help_count; i++) {
        const help_line *h = &help_lines[A.help_top + i];
        int y = in.y + i;
        if (!h->keys) {
            scr_text(in.x + 1, y, in.w - 2, h->text, (style){TH.accent2, TH.bg, ATTR_BOLD});
        } else {
            scr_text(in.x + 2, y, 20, h->keys, (style){TH.accent, TH.bg, 0});
            scr_text(in.x + 23, y, in.w - 24, h->text, normal());
        }
    }
    scrollbar(r, A.help_top, in.h, help_count, true);
}

/* ---------------------------------------------------------------- frame --- */

void draw_all(float dt)
{
    int w = term_width(), h = term_height();
    scr_clear(normal());
    memset(&A.hit, 0, sizeof A.hit);
    memset(A.hit.rows, -1, sizeof A.hit.rows);
    A.vis_alive = false;
    if (w < 24 || h < 8) {
        scr_text(0, 0, w, "Terminal too small", normal());
        scr_flush();
        return;
    }
    app_sync_views();
    draw_header(w);
    rect body = {0, 1, w, h - 1 - FOOTER_ROWS};

    if (A.vis_full) {
        A.hit.vis = (rect){1, 2, w - 2, body.h - 2};
        A.vis_alive = vis_draw(A.vis, A.hit.vis, dt);
    } else {
        int strip = A.vis_strip && h >= 18 ? CLAMP(h / 4, 5, 14) : 0;
        rect lists = {0, body.y, w, body.h - strip};
        if (w >= MIN_TWO_PANELS) {
            int lw = w * 2 / 5;
            draw_left((rect){0, lists.y, lw, lists.h});
            draw_right((rect){lw, lists.y, w - lw, lists.h});
        } else if (A.focus == FOCUS_LEFT) {
            draw_left(lists);
        } else {
            draw_right(lists);
        }
        if (strip) {
            rect r = {0, lists.y + lists.h, w, strip};
            panel(r, vis_name(A.vis), NULL, false);
            A.hit.vis = (rect){2, r.y + 1, w - 4, strip - 2};
            A.vis_alive = vis_draw(A.vis, A.hit.vis, dt);
        }
    }
    draw_now_playing(h - 3, w);
    draw_progress(h - 2, w);
    draw_last_row(h - 1, w);
    if (A.modal == MODAL_MENU) draw_menu();
    if (A.modal == MODAL_HELP) draw_help();
    if (A.modal == MODAL_EQ) draw_eq();
    scr_flush();
}
