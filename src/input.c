#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "app.h"

const help_line help_lines[] = {
    {NULL, "Playback"},
    {"Space", "play or pause"},
    {"n  p", "next / previous track"},
    {"[  ]", "back / forward 5 seconds (queue: also Left, Right)"},
    {"{  }", "back / forward 1 minute"},
    {"+  -  m", "volume up / down, mute"},
    {"M", "even out loudness: by album, by track, off"},
    {"e  E", "equalizer with presets, turn it on or off"},
    {"X", "crossfade between tracks; albums stay gapless"},
    {"D", "choose the speakers or headphones to play through"},
    {"z", "sleep timer: fade out and pause after a while"},
    {"s  r  0", "shuffle, repeat (off, all, one), stop"},
    {NULL, "View"},
    {"1 2 3 4  Tab", "files, playlists, queue, visualizer; switch panel"},
    {"5  F", "search the whole music library"},
    {"6  y", "lyrics of the current track"},
    {"7", "find radio stations on the internet"},
    {"8", "artists and albums of the library"},
    {"O", "show the queue or the open playlist at the right"},
    {"H", "album names above the tracks, on or off"},
    {"v  V", "next / previous visualizer style, or off"},
    {"f  b", "full screen visualizer, turn it off or on"},
    {"t", "choose a theme with live preview"},
    {"*", "add the track to the favourites or remove it"},
    {"/  Esc", "filter the list, clear the filter and marks"},
    {"Up Down j k", "move; PgUp, PgDn, Home/g and End/G jump"},
    {"?  q  Ctrl-L", "help, quit, redraw"},
    {NULL, "Files"},
    {"Enter", "open a folder, play a file or playlist now"},
    {"Left Right h l", "parent folder, open folder (also Backspace)"},
    {"a", "add to what the right panel shows: queue or playlist"},
    {"u  U", "undo or redo that"},
    {"i", "add to the queue as the next track"},
    {"A", "play this folder from the cursor on (new queue)"},
    {"P", "add to a playlist"},
    {"o  ~  .", "open a path or radio address, go home, hidden files"},
    {"N", "file names or titles"},
    {"L", "make this folder the library of 5 and 8"},
    {NULL, "Library"},
    {"Right  Left", "open an artist or album, go back"},
    {"a  i  A  P", "add, add as next, play now, add to a playlist"},
    {NULL, "Search"},
    {"type", "words from title, artist, album or path, in any order"},
    {"Up Down  Enter", "choose a result; return to the list"},
    {"Enter  a  i  P", "then: play, add, add as next, add to a playlist"},
    {"/  Left", "change the search, back to the files"},
    {NULL, "Radio"},
    {"type  Enter", "a country, a name or a style, such as: france jazz"},
    {"Enter alone", "what is popular"},
    {"Enter  a  *  P", "then: play, add, add to the favourites or a playlist"},
    {NULL, "Queue and open playlist"},
    {"Enter", "play the track"},
    {"x  Ctrl-A", "mark one, mark all; commands act on all marked tracks"},
    {"d  Del", "remove"},
    {"J K  Shift+arrows", "move down / up"},
    {"S", "sort, shuffle order, reverse, remove duplicates"},
    {"u  U", "undo, redo"},
    {"w  P", "save the queue as a playlist, add to a playlist"},
    {"i  c  C", "play next, find the current track, clear the list"},
    {NULL, "Playlists"},
    {"Enter  a", "play (replaces the queue), add all its tracks"},
    {"Right", "open at the right; changes are saved at once"},
    {"Left  Backspace", "in the open one: go to the left panel, close it"},
    {"N  R  d", "new, rename, delete"},
    {"\xe2\x98\x85 lists", "make themselves; d takes tracks off the favourites"},
    {NULL, "Lyrics"},
    {"Up Down  Enter", "look around, continue the music from that line"},
    {"Esc  Left", "follow the music again, back to the files"},
    {NULL, "Equalizer"},
    {"Left Right  Up Down", "choose a band, change its level"},
    {"p P  Space  0", "next / previous preset, on or off, reset the band"},
    {NULL, "Mouse"},
    {"click, wheel", "select, scroll, seek on the bar, set the volume"},
    {"double click", "same as Enter"},
};
const int help_count = LEN(help_lines);

/* ------------------------------------------------------------- dialogs --- */

static void open_menu(const char *title, void (*on_select)(int))
{
    strlist_free(&A.menu.items);
    A.menu = (menu){.on_select = on_select};
    snprintf(A.menu.title, sizeof A.menu.title, "%s", title);
    A.modal = MODAL_MENU;
}

static void menu_add(const char *text) { strlist_push(&A.menu.items, xstrdup(text)); }

static void open_prompt(const char *label, const char *text, void (*on_accept)(const char *))
{
    A.prompt = (prompt){.on_accept = on_accept};
    snprintf(A.prompt.label, sizeof A.prompt.label, "%s", label);
    snprintf(A.prompt.text, sizeof A.prompt.text, "%s", text);
    A.prompt.cur = (int)strlen(A.prompt.text);
    A.modal = MODAL_PROMPT;
}

static void menu_move(int to)
{
    menu *m = &A.menu;
    int n = (int)m->items.n;
    to = CLAMP(to, 0, n - 1);
    if (to == m->cur) return;
    m->cur = to;
    if (m->on_move) m->on_move(to);
}

static void menu_accept(void)
{
    int i = A.menu.cur;
    A.modal = MODAL_NONE;
    if (A.menu.on_select) A.menu.on_select(i); /* may open another dialog */
}

static void menu_for_all(void)
{
    A.modal = MODAL_NONE;
    A.menu.on_all(A.menu.cur);
}

static void menu_cancel(void)
{
    A.modal = MODAL_NONE;
    if (A.menu.on_cancel) A.menu.on_cancel();
}

static void menu_key(const event *ev)
{
    int page = MAX(A.hit.menu.h - 1, 1), n = (int)A.menu.items.n, cur = A.menu.cur;
    switch (ev->key) {
    case KEY_UP: case 'k': menu_move(cur ? cur - 1 : n - 1); break;
    case KEY_DOWN: case 'j': menu_move(cur + 1 < n ? cur + 1 : 0); break;
    case 't': case 'T': /* the theme menu: the key that opened it goes on */
        if (A.menu.on_move) menu_move(ev->key == 't' ? (cur + 1) % n : (cur + n - 1) % n);
        break;
    case 's':
        if (A.menu.on_all) menu_for_all();
        break;
    case KEY_PGUP: menu_move(cur - page); break;
    case KEY_PGDN: menu_move(cur + page); break;
    case KEY_HOME: case 'g': menu_move(0); break;
    case KEY_END: case 'G': menu_move(n - 1); break;
    case KEY_ENTER: case KEY_RIGHT: case 'l': menu_accept(); break;
    case KEY_ESC: case KEY_LEFT: case 'q': case 'h': case CTRL('c'): menu_cancel(); break;
    default: break;
    }
}

/* Extends a path prompt by the longest common completion. */
static void complete_path(prompt *p)
{
    const char *slash = strrchr(p->text, '/');
    size_t head = slash ? (size_t)(slash - p->text) + 1 : 0;
    char *dir_text = xstrndup(p->text, head), *dir = path_normalize(*dir_text ? dir_text : ".", A.dir);
    const char *part = p->text + head;
    size_t plen = strlen(part);
    char best[512] = "";
    int hits = 0;
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));) {
        const char *n = e->d_name;
        if (strncmp(n, part, plen) || (n[0] == '.' && part[0] != '.')) continue;
        if (!hits++) {
            snprintf(best, sizeof best, "%s", n);
        } else {
            size_t k = 0;
            while (best[k] && best[k] == n[k]) k++;
            while (k && ((unsigned char)best[k] & 0xc0) == 0x80) k--; /* whole characters */
            best[k] = 0;
        }
    }
    if (d) closedir(d);
    if (hits && strlen(best) >= plen && head + strlen(best) + 2 < sizeof p->text) {
        char *full = path_join(dir, best);
        bool is_dir = hits == 1 && path_is_dir(full);
        free(full);
        memcpy(p->text + head, best, strlen(best) + 1);
        if (is_dir) strcat(p->text, "/");
        p->cur = (int)strlen(p->text);
    }
    free(dir);
    free(dir_text);
}

static void prompt_insert(const char *s)
{
    prompt *p = &A.prompt;
    char clean[sizeof p->text];
    size_t n = 0;
    for (; *s && n + 1 < sizeof clean; s++)
        if ((unsigned char)*s >= 0x20 && *s != 0x7f) clean[n++] = *s;
    size_t len = strlen(p->text);
    if (!n || len + n + 1 > sizeof p->text) return;
    memmove(p->text + p->cur + n, p->text + p->cur, len - (size_t)p->cur + 1);
    memcpy(p->text + p->cur, clean, n);
    p->cur += (int)n;
}

static int char_left(const char *s, int i)
{
    if (i > 0) i--;
    while (i > 0 && ((unsigned char)s[i] & 0xc0) == 0x80) i--;
    return i;
}

static int char_right(const char *s, int i)
{
    if (s[i]) i++;
    while (((unsigned char)s[i] & 0xc0) == 0x80) i++;
    return i;
}

static void prompt_cut(int from, int to)
{
    prompt *p = &A.prompt;
    memmove(p->text + from, p->text + to, strlen(p->text + to) + 1);
    p->cur = from;
}

static void prompt_key(const event *ev)
{
    prompt *p = &A.prompt;
    int cur = p->cur;
    switch (ev->key) {
    case KEY_ENTER: {
        char text[sizeof p->text];
        memcpy(text, p->text, sizeof text);
        A.modal = MODAL_NONE;
        if (p->on_accept) p->on_accept(text); /* may open another dialog */
        return;
    }
    case KEY_ESC:
    case CTRL('c'):
        A.modal = MODAL_NONE;
        if (p->on_cancel) p->on_cancel();
        return;
    case KEY_UP: case KEY_DOWN: case KEY_PGUP: case KEY_PGDN:
        if (p->browse) {
            view *v = app_view();
            int step = ev->key == KEY_UP || ev->key == KEY_DOWN ? 1 : MAX(A.hit.left.h - 1, 1);
            if (ev->key == KEY_UP || ev->key == KEY_PGUP) step = -step;
            v->cur = CLAMP(v->cur + step, 0, MAX(v->n - 1, 0));
        }
        return;
    case KEY_LEFT: p->cur = char_left(p->text, cur); break;
    case KEY_RIGHT: p->cur = char_right(p->text, cur); break;
    case KEY_HOME: case CTRL('a'): p->cur = 0; break;
    case KEY_END: case CTRL('e'): p->cur = (int)strlen(p->text); break;
    case KEY_BACKSPACE: prompt_cut(char_left(p->text, cur), cur); break;
    case KEY_DELETE: prompt_cut(cur, char_right(p->text, cur)); break;
    case CTRL('u'): prompt_cut(0, cur); break;
    case CTRL('w'): {
        int i = cur;
        while (i > 0 && (p->text[i - 1] == ' ' || p->text[i - 1] == '/')) i--;
        while (i > 0 && p->text[i - 1] != ' ' && p->text[i - 1] != '/') i--;
        prompt_cut(i, cur);
        break;
    }
    case KEY_TAB:
        if (p->paths) complete_path(p);
        break;
    default:
        if (ev->key >= 0x20 && ev->key < 0x110000 && !(ev->mods & (MOD_ALT | MOD_CTRL))) {
            char s[5] = {0};
            utf8_put(s, ev->key);
            prompt_insert(s);
        }
        break;
    }
    if (p->on_change) p->on_change(p->text);
}

/* ----------------------------------------------------- dialog contents --- */

/* The shared one is the first in the menu, and then the themes. */
static void theme_preview(int i) { theme_select(i - 1); }
static void theme_revert(void) { theme_select(A.menu.saved); }

static void theme_keep(int i, bool for_all)
{
    char msg[128], name[80];
    theme_select(i - 1);
    bool ok = theme_save(for_all, msg, sizeof msg);
    theme_choice_name(theme_current(), name, sizeof name);
    if (ok) toast("Theme %s, %s", name, msg);
    else toast_error("Theme %s, %s", name, msg);
}

static void theme_chosen(int i) { theme_keep(i, false); }
static void theme_for_all(int i) { theme_keep(i, true); }

bool input_choosing_theme(void) { return A.modal == MODAL_MENU && A.menu.on_move == theme_preview; }

static void open_theme_menu(void)
{
    char name[80];
    theme_select(theme_current()); /* the shared one may have changed */
    open_menu("Theme: Enter here, s for all", theme_chosen);
    for (int i = -1; i < theme_count(); i++) menu_add(theme_choice_name(i, name, sizeof name));
    A.menu.on_move = theme_preview;
    A.menu.on_cancel = theme_revert;
    A.menu.on_all = theme_for_all;
    A.menu.saved = theme_current();
    A.menu.cur = A.menu.saved + 1;
}

/* The first row is the default, then come the outputs. The last one may be the
 * chosen one that is not connected. */
static void output_chosen(int i)
{
    if (i > A.outputs.n) return;
    const output_info *o = i ? &A.outputs.v[i - 1] : NULL;
    app_set_output(o ? o->name : NULL, o ? o->id : NULL, true);
    toast("Playing through %s", o ? o->name : "the default output of the system");
}

void input_choose_output(void)
{
    const output_list *l = &A.outputs;
    const char *usual = NULL;
    char text[600];
    if (!l->n) {
        toast_error("No outputs were found");
        return;
    }
    for (int i = 0; i < l->n; i++)
        if (l->v[i].is_default) usual = l->v[i].name;
    open_menu("Play through", output_chosen);
    snprintf(text, sizeof text, "Default of the system%s%s%s", usual ? " (" : "", usual ? usual : "", usual ? ")" : "");
    menu_add(text);
    for (int i = 0; i < l->n; i++) {
        bool twice = false;
        for (int k = 0; k < l->n; k++) twice |= k != i && !strcmp(l->v[k].name, l->v[i].name);
        snprintf(text, sizeof text, "%s%s%s", l->v[i].name, twice ? "  " : "", twice ? l->v[i].id : "");
        menu_add(text);
    }
    if (!A.output) return;
    int at = output_again(l, A.output, A.output_id ? A.output_id : "");
    if (at < 0) {
        snprintf(text, sizeof text, "%s (not connected)", A.output);
        menu_add(text);
        at = l->n;
    }
    A.menu.cur = at + 1;
}

static void sort_selected(int i)
{
    tracklist *l = app_tracks();
    if (!l || !l->n) return;
    int cur = tl_index(l, A.current);
    app_edit_begin(l);
    if (i <= SORT_REVERSE) {
        tl_sort(l, (sort_mode)i);
        toast("Sorted, press u to undo");
    } else {
        int n = i == SORT_REVERSE + 1 ? tl_remove_duplicates(l) : tl_remove_missing(l);
        if (l == &A.queue && cur >= 0 && tl_index(l, A.current) < 0) A.gone_at = MIN(cur, l->n);
        toast("Removed %d track%s", n, n == 1 ? "" : "s");
    }
    app_edit_end(l);
}

static const int crossfade_choices[] = {0, 2, 3, 4, 6, 8, 10, 12};

static void crossfade_chosen(int i) { app_set_crossfade(crossfade_choices[i]); }

static void open_crossfade_menu(void)
{
    open_menu("Crossfade", crossfade_chosen);
    for (size_t i = 0; i < LEN(crossfade_choices); i++) {
        char text[32];
        snprintf(text, sizeof text, "%d seconds", crossfade_choices[i]);
        menu_add(i ? text : "Off");
        if (crossfade_choices[i] <= A.crossfade) A.menu.cur = (int)i;
    }
}

static const int sleep_choices[] = {0, SLEEP_AFTER_TRACK, 10, 15, 20, 30, 45, 60, 90, 120};

static void sleep_chosen(int i) { app_set_sleep(sleep_choices[i]); }

static void open_sleep_menu(void)
{
    char text[64];
    int left = app_sleep_minutes();
    if (left) snprintf(text, sizeof text, "Sleep timer \xc2\xb7 %d min left", left);
    else snprintf(text, sizeof text, "Sleep timer");
    open_menu(text, sleep_chosen);
    menu_add("Off");
    menu_add("At the end of this track");
    for (size_t i = 2; i < LEN(sleep_choices); i++) {
        snprintf(text, sizeof text, "%d minutes", sleep_choices[i]);
        menu_add(text);
    }
    A.menu.cur = A.sleep_track ? 1 : left ? 0 : 5;
}

static void open_sort_menu(void)
{
    open_menu("Sort", sort_selected);
    static const char *const items[] = {"Title",        "Artist, album, track", "Album, track",      "File path",           "Duration",
                                        "Random order", "Reverse order",        "Remove duplicates", "Remove missing files"};
    for (size_t i = 0; i < LEN(items); i++) menu_add(items[i]);
}

static bool valid_name(const char *name)
{
    if (!*name || *name == '.' || strchr(name, '/') || strlen(name) > 200) {
        toast_error("Not a valid playlist name");
        return false;
    }
    return true;
}

static void pending_to(const char *path)
{
    if (A.pending.n) app_append_to_playlist(path, &A.pending);
    if (A.pending_dirs.n) {
        app_paths_to_playlist(path, A.pending_dirs);
        A.pending_dirs = (strlist){0};
    }
    tl_clear(&A.pending);
}

static void new_list_for_pending(const char *name)
{
    if (!valid_name(name)) return;
    char *path = app_list_path(name);
    pending_to(path);
    free(path);
}

static void target_chosen(int i)
{
    if (i == 0) {
        open_prompt("New playlist:", "", new_list_for_pending);
        return;
    }
    char *path = app_list_path(A.menu.items.v[i]);
    pending_to(path);
    free(path);
}

static void save_queue_as(const char *path)
{
    mkdir_p(A.list_dir);
    if (!playlist_save(&A.queue, path)) {
        toast_error("Cannot save %s", path);
        return;
    }
    toast("Saved %d tracks to %s", A.queue.n, path_base(path));
    if (A.edit_path && !strcmp(A.edit_path, path)) { /* it is another one now */
        bool shown = A.list_shown;
        focus_side focus = A.focus;
        app_edit_playlist(path);
        A.list_shown = shown;
        A.focus = focus;
    }
    app_reload_lists(path_base(path));
}

static char overwrite_path[4096];

static void overwrite_answer(int i)
{
    if (i == 1) save_queue_as(overwrite_path);
}

static void save_queue_named(const char *name)
{
    if (!valid_name(name)) return;
    char *path = app_list_path(name);
    if (access(path, F_OK) == 0) {
        snprintf(overwrite_path, sizeof overwrite_path, "%s", path);
        open_menu("This playlist exists", overwrite_answer);
        menu_add("Keep it");
        menu_add("Overwrite it with the queue");
    } else {
        save_queue_as(path);
    }
    free(path);
}

/* The playlist file under the cursor, NULL if it is an automatic list. */
static char *cursor_list(void)
{
    int i = view_index(&A.lists_view);
    return i >= 0 && A.lists.v[i].type == ENTRY_LIST ? path_join(A.list_dir, A.lists.v[i].name) : NULL;
}

static auto_list cursor_auto(void)
{
    int i = view_index(&A.lists_view);
    return i >= 0 ? app_auto_find(&A.lists.v[i]) : AUTO_NONE;
}

static void create_list(const char *name)
{
    if (!valid_name(name)) return;
    char *path = app_list_path(name);
    tracklist none = {0};
    mkdir_p(A.list_dir);
    bool ok = false;
    if (access(path, F_OK) == 0) toast_error("%s already exists", path_base(path));
    else if (!(ok = playlist_save(&none, path))) toast_error("Cannot save %s", path);
    app_reload_lists(path_base(path));
    if (ok) {
        app_edit_playlist(path);
        toast("Now a adds to it: choose music from the files (1) or the library (8)");
    }
    free(path);
}

static void rename_list(const char *name)
{
    char *from = cursor_list();
    if (!from || !valid_name(name)) {
        free(from);
        return;
    }
    char *to = app_list_path(name);
    if (strcmp(from, to)) {
        if (access(to, F_OK) == 0) toast_error("%s already exists", path_base(to));
        else if (rename(from, to)) toast_error("Cannot rename %s", path_base(from));
        else app_list_renamed(from, to);
        app_reload_lists(path_base(to));
    }
    free(to);
    free(from);
}

static void delete_answer(int i)
{
    char *path = cursor_list();
    if (i == 1 && path) {
        if (unlink(path)) {
            toast_error("Cannot delete %s", path_base(path));
        } else {
            toast("Deleted %s", path_base(path));
            app_list_renamed(path, NULL);
        }
        app_reload_lists(NULL);
    }
    free(path);
}

static void filter_changed(const char *text)
{
    view *v = app_view();
    snprintf(v->filter, sizeof v->filter, "%s", text);
    v->stale = true;
    app_sync_views();
}

static void filter_cancelled(void) { filter_changed(""); }

static char last_query[sizeof A.query];
static void search_cancelled(void) { app_search(last_query); }

static void open_search_prompt(void)
{
    memcpy(last_query, A.query, sizeof last_query);
    open_prompt("Search:", A.query, NULL);
    A.prompt.browse = true;
    A.prompt.on_change = app_search;
    A.prompt.on_cancel = search_cancelled;
}

static void open_radio_prompt(void)
{
    open_prompt("Find stations:", A.radio_query, app_find_stations);
    A.prompt.browse = true;
}

static void open_path_accepted(const char *text)
{
    if (*text) app_open_path(text);
}

/* ------------------------------------------------------------- actions --- */

static bool vis_off(void) { return !A.vis_full && !A.vis_strip; }

static void turn_vis(bool on)
{
    A.vis_strip = on;
    if (!on) A.vis_full = false;
    toast("Visualizer: %s", on ? vis_name(A.vis) : "off");
}

/* Off comes after the last style. Full screen has only the styles. */
static void set_vis(int step)
{
    int first = step > 0 ? 0 : VIS_COUNT - 1, last = VIS_COUNT - 1 - first;
    bool at_last = (int)A.vis == last;
    if (!A.vis_full && A.vis_strip && at_last) {
        turn_vis(false);
        return;
    }
    A.vis = (vis_mode)(vis_off() || at_last ? first : (int)A.vis + step);
    if (vis_off()) A.vis_strip = true;
    toast("Visualizer: %s", vis_name(A.vis));
}

/* Exchanges the queue and the open playlist. */
static void swap_right(void)
{
    if (app_list_open()) A.list_shown = !A.list_shown;
    else toast("No playlist is open: press 2, choose one and press Right");
}

static void show_tab(int i)
{
    bool at_queue = !A.vis_full && A.focus == FOCUS_RIGHT && !A.list_shown;
    bool at_library = !A.vis_full && A.focus == FOCUS_LEFT && A.left == LEFT_LIBRARY;
    A.vis_full = i == 3 && !A.vis_full;
    if (i == 0) A.left = LEFT_FILES, A.focus = FOCUS_LEFT;
    if (i == 1) A.left = LEFT_PLAYLISTS, A.focus = FOCUS_LEFT;
    if (i == 2) {
        /* A second press shows the open playlist. */
        A.list_shown = at_queue && app_list_open();
        A.focus = FOCUS_RIGHT;
    }
    if (i == 4) {
        app_open_search();
        if (A.library) open_search_prompt();
    }
    if (i == 5) app_open_lyrics();
    if (i == 6) {
        app_open_radio();
        open_radio_prompt();
    }
    if (i == 7) {
        if (at_library) app_library_up();
        else app_open_library();
    }
}

static void go_up(void)
{
    char *from = xstrdup(path_base(A.dir)), *up = path_dir(A.dir);
    app_open_dir(up, from);
    free(up);
    free(from);
}

/* Marked files, or the one under the cursor. */
static strlist selected_files(void)
{
    strlist l = {0};
    for (int i = 0; i < A.files.n; i++)
        if (A.files.v[i].marked) strlist_push(&l, path_join(A.dir, A.files.v[i].name));
    int i = view_index(&A.files_view);
    if (!l.n && i >= 0 && A.files.v[i].type != ENTRY_UP) strlist_push(&l, path_join(A.dir, A.files.v[i].name));
    return l;
}

static void clear_marks(void)
{
    tracklist *l = app_tracks();
    entries *e = A.left == LEFT_FILES ? &A.files : A.left == LEFT_LIBRARY ? &A.groups : NULL;
    if (l) tl_unmark(l);
    else if (e)
        for (int i = 0; i < e->n; i++) e->v[i].marked = false;
}

/* Of a list, or all tracks of the chosen artists or albums. */
static void selected_tracks(tracklist *out)
{
    tracklist *l = app_tracks();
    if (!l && A.left == LEFT_LIBRARY) {
        bool any = false;
        int i = view_index(&A.groups_view);
        for (int k = 0; k < A.groups.n; k++) {
            if (!A.groups.v[k].marked) continue;
            any = true;
            app_library_collect(&A.groups.v[k], out);
        }
        if (!any && i >= 0) app_library_collect(&A.groups.v[i], out);
    }
    if (!l) return;
    bool group = tl_marked(l) > 0;
    int cur = view_index(app_view());
    for (int i = 0; i < l->n; i++)
        if (group ? l->v[i]->marked : i == cur) tl_append(out, l->v[i]);
}

/* What is appended goes to the other panel: from the left to what is shown at the
 * right, and from there to the queue or from the queue to the open playlist. */
static const char *append_target(void)
{
    if (A.focus == FOCUS_RIGHT) return A.list_shown ? NULL : A.edit_path;
    return app_target();
}

static void add_tracks(const tracklist *t, int how)
{
    const char *list = how == ADD_APPEND ? append_target() : NULL;
    if (!t->n) return;
    if (list) app_append_to_playlist(list, t);
    else app_add_tracks(t, how);
}

static void add_paths(strlist l, int how)
{
    const char *list = how == ADD_APPEND ? append_target() : NULL;
    if (list) app_paths_to_playlist(list, l);
    else app_add_paths(l, how);
}

static void add_selection(int how)
{
    if (A.focus == FOCUS_LEFT && A.left == LEFT_FILES) {
        strlist l = selected_files();
        clear_marks();
        if (l.n) add_paths(l, how);
    } else if (A.focus == FOCUS_LEFT && A.left == LEFT_PLAYLISTS) {
        char *path = cursor_list();
        if (cursor_auto()) {
            tracklist t = {0};
            app_auto_collect(cursor_auto(), &t);
            if (!t.n) toast("The list is empty");
            add_tracks(&t, how);
            tl_free(&t);
        }
        if (path && how == ADD_APPEND && app_target() && !strcmp(path, app_target())) {
            toast("This playlist is the one at the right; O shows the queue");
            free(path);
        } else if (path) {
            strlist l = {0};
            strlist_push(&l, path);
            add_paths(l, how);
        }
    } else {
        tracklist t = {0};
        selected_tracks(&t);
        clear_marks();
        add_tracks(&t, how);
        tl_free(&t);
    }
}

static void add_to_playlist(void)
{
    tl_clear(&A.pending);
    strlist_free(&A.pending_dirs);
    if (app_tracks() || A.left == LEFT_LIBRARY) {
        selected_tracks(&A.pending);
    } else if (A.left == LEFT_FILES) {
        strlist l = selected_files();
        for (size_t i = 0; i < l.n; i++) {
            if (path_is_dir(l.v[i])) {
                strlist_push(&A.pending_dirs, xstrdup(l.v[i]));
            } else if (playlist_is_name(l.v[i])) {
                playlist_load(&A.pending, l.v[i]);
            } else {
                track *t = track_new(l.v[i]);
                tl_append(&A.pending, t);
                track_unref(t);
            }
        }
        strlist_free(&l);
    }
    if (!A.pending.n && !A.pending_dirs.n) return;
    clear_marks();
    open_menu("Add to playlist", target_chosen);
    menu_add("+ New playlist");
    for (int i = 0; i < A.lists.n; i++) {
        if (A.lists.v[i].type != ENTRY_LIST) continue;
        char name[256];
        app_list_name(A.lists.v[i].name, name, sizeof name);
        menu_add(name);
        if (A.edit_path && !strcmp(A.lists.v[i].name, path_base(A.edit_path))) A.menu.cur = (int)A.menu.items.n - 1;
    }
    if (A.menu.items.n > 1 && !A.menu.cur) A.menu.cur = 1;
}

/* Acts on the selection, or on the current track where no list is shown. */
static void toggle_favourite(void)
{
    tracklist t = {0};
    if (A.vis_full || (!app_tracks() && A.left != LEFT_FILES)) {
        if (A.current) tl_append(&t, A.current);
    } else if (app_tracks()) {
        selected_tracks(&t);
        clear_marks();
    } else {
        strlist l = selected_files();
        clear_marks();
        for (size_t i = 0; i < l.n; i++) {
            if (path_is_dir(l.v[i]) || playlist_is_name(l.v[i])) continue;
            track *k = track_new(l.v[i]);
            tl_append(&t, k);
            track_unref(k);
        }
        strlist_free(&l);
    }
    app_like(&t);
    tl_free(&t);
}

/* Plays a file. One that is in the queue already is not added again. */
static void play_now(const char *path, track *t)
{
    for (int k = 0; k < A.queue.n; k++) {
        track *known = A.queue.v[k];
        if (strcmp(known->path, path)) continue;
        app_play(known, 0, true);
        view_show(&A.queue_view, k);
        return;
    }
    if (t) {
        tracklist one = {0};
        tl_append(&one, t);
        app_add_tracks(&one, ADD_PLAY);
        tl_free(&one);
    } else {
        strlist l = {0};
        strlist_push(&l, xstrdup(path));
        app_add_paths(l, ADD_PLAY);
    }
}

static void activate(void)
{
    int i = view_index(app_view());
    if (i < 0) return;
    if (A.focus == FOCUS_RIGHT) {
        if (!A.list_shown) app_play(A.queue.v[i], 0, true);
        else if (A.edit_auto) app_play_auto(A.edit_auto, i);
        else app_load_playlist(A.edit_path, i);
    } else if (A.left == LEFT_PLAYLISTS) {
        char *path = cursor_list();
        if (path) app_load_playlist(path, 0);
        else app_play_auto(cursor_auto(), 0);
        free(path);
    } else if (A.left == LEFT_LYRICS) {
        A.lyrics_moved = 0;
        if (A.lyrics.synced) app_seek_to(A.lyrics.v[i].time);
    } else if (app_tracks()) {
        track *t = app_tracks()->v[i];
        play_now(t->path, t);
    } else if (A.left == LEFT_LIBRARY) {
        app_library_enter(&A.groups.v[i]);
    } else {
        const entry *e = &A.files.v[i];
        if (e->type == ENTRY_UP) {
            go_up();
            return;
        }
        char *path = path_join(A.dir, e->name);
        if (e->type == ENTRY_DIR) {
            app_open_dir(path, NULL);
        } else if (e->type == ENTRY_LIST) {
            app_load_playlist(path, 0);
        } else {
            play_now(path, NULL);
        }
        free(path);
    }
}

/* The artists, albums, files and folders that can be marked. */
static entry *markable(int i)
{
    entries *l = A.left == LEFT_FILES ? &A.files : A.left == LEFT_LIBRARY ? &A.groups : NULL;
    return l && l->v[i].type != ENTRY_UP && l->v[i].type != ENTRY_ALL ? &l->v[i] : NULL;
}

static void toggle_mark(void)
{
    view *v = app_view();
    int i = view_index(v);
    tracklist *l = app_tracks();
    if (i < 0) return;
    if (l) l->v[i]->marked = !l->v[i]->marked;
    else if (markable(i)) markable(i)->marked = !markable(i)->marked;
    if (v->cur < v->n - 1) v->cur++;
}

static void mark_all(void)
{
    view *v = app_view();
    tracklist *l = app_tracks();
    for (int k = 0; k < v->n; k++) { /* only what the filter shows */
        int i = v->map[k];
        if (l) l->v[i]->marked = true;
        else if (markable(i)) markable(i)->marked = true;
    }
}

static void move_selection(int dir)
{
    tracklist *l = app_tracks();
    view *v = app_view();
    int i = view_index(v);
    if (!l || i < 0 || l != app_right() || (l == &A.edit && A.edit_auto)) return;
    if (v->filter[0]) {
        toast("Clear the filter (Esc) before moving tracks");
        return;
    }
    bool group = tl_marked(l) > 0;
    track *cur = track_ref(l->v[i]);
    if (!group) cur->marked = true;
    app_edit_begin(l);
    tl_move_marked(l, dir);
    if (!group) cur->marked = false;
    app_edit_end(l);
    app_sync_views();
    view_show(v, tl_index(l, cur));
    track_unref(cur);
}

static void clear_list(void)
{
    tracklist *l = app_tracks();
    if (!l || !l->n) return;
    app_edit_begin(l);
    tl_clear(l);
    if (l == &A.queue) A.gone_at = 0;
    app_edit_end(l);
    toast("Cleared, press u to undo");
}

/* Works from the left panel too, because what is added there appears at the right. */
static void undo(bool redo)
{
    tracklist *l = app_right();
    if (l == &A.edit && A.edit_auto) {
        toast("This list makes itself");
        return;
    }
    if (!(redo ? tl_redo(l) : tl_undo(l))) {
        toast("Nothing to %s", redo ? "redo" : "undo");
        return;
    }
    if (l == &A.queue) A.gone_at = MIN(A.gone_at, l->n);
    app_edit_end(l);
    toast(redo ? "Redone" : "Undone");
}

static void show_current(void)
{
    int i = tl_index(&A.queue, A.current);
    if (i < 0) return;
    A.focus = FOCUS_RIGHT;
    A.list_shown = false;
    if (A.queue_view.filter[0]) {
        A.queue_view.filter[0] = 0;
        A.queue_view.stale = true;
        app_sync_views();
    }
    view_show(&A.queue_view, i);
}

static void escape(void)
{
    view *v = app_view();
    if (A.vis_full) {
        A.vis_full = false;
    } else if (v->filter[0]) {
        filter_changed("");
    } else {
        A.lyrics_moved = 0;
        clear_marks();
    }
}

static void toggle_eq(void)
{
    A.eq.on = !A.eq.on;
    app_apply_eq();
}

/* Keys that mean the same everywhere. Returns false if not handled. */
static bool global_key(const event *ev)
{
    switch (ev->key) {
    case ' ': app_toggle_pause(); break;
    case 'n': app_next(); break;
    case 'p': app_prev(); break;
    case '[': app_seek_by(-5); break;
    case ']': app_seek_by(5); break;
    case '{': app_seek_by(-60); break;
    case '}': app_seek_by(60); break;
    case '+': case '=': app_set_volume(A.volume + 5); break;
    case '-': case '_': app_set_volume(A.volume - 5); break;
    case 'm': app_toggle_mute(); break;
    case 's': app_set_shuffle(!A.shuffle); break;
    case 'r': app_set_repeat((A.repeat + 1) % 3); break;
    case 'M': app_set_gain((gain_mode)((A.gain + 2) % 3)); break;
    case '0': app_stop(); break;
    case 'e': A.modal = MODAL_EQ; break;
    case 'E':
        toggle_eq();
        toast("Equalizer: %s", A.eq.on ? "on" : "off");
        break;
    case 'X': open_crossfade_menu(); break;
    case 'D':
        if (A.null_output) {
            toast("There is no output to choose, because dcamp was started without sound");
            break;
        }
        toast("Looking for outputs ...");
        worker_list_outputs();
        break;
    case 'z': open_sleep_menu(); break;
    case '*': toggle_favourite(); break;
    case 'v': set_vis(1); break;
    case 'V': set_vis(-1); break;
    case 'f': A.vis_full = !A.vis_full; break;
    case 'b': turn_vis(vis_off()); break;
    case 't': case 'T': open_theme_menu(); break;
    case '?': case KEY_F1: A.modal = MODAL_HELP; A.help_top = 0; break;
    case 'q': case CTRL('c'): A.quit = true; break;
    case CTRL('l'): scr_invalidate(); break;
    case CTRL('z'): term_suspend(); break;
    case '1': case '2': case '3': case '4': case '5': case '6': case '7': case '8': show_tab((int)ev->key - '1'); break;
    case 'F': show_tab(4); break;
    case 'y': show_tab(5); break;
    case KEY_ESC: escape(); break;
    case 'o':
        open_prompt("Open:", "", open_path_accepted);
        A.prompt.paths = true;
        break;
    default: return false;
    }
    return true;
}

static void files_key(uint32_t key)
{
    int i = view_index(&A.files_view);
    switch (key) {
    case KEY_LEFT: case KEY_BACKSPACE: case 'h': go_up(); break;
    case KEY_RIGHT: case 'l':
        if (i >= 0 && A.files.v[i].type <= ENTRY_DIR) activate();
        break;
    case 'A': app_play_folder(i); break;
    case 'L': app_set_library(A.dir); break;
    case '~': app_open_dir("~", NULL); break;
    case 'N':
        A.file_names = !A.file_names;
        toast("Files: %s", A.file_names ? "names" : "titles");
        break;
    case '.': {
        char *keep = i >= 0 ? xstrdup(A.files.v[i].name) : NULL;
        A.show_hidden = !A.show_hidden;
        app_open_dir(A.dir, keep);
        free(keep);
        break;
    }
    default: break;
    }
}

static void playlists_key(uint32_t key)
{
    char *path = cursor_list();
    switch (key) {
    case KEY_RIGHT: case 'l':
        if (path) app_edit_playlist(path);
        else if (cursor_auto()) app_open_auto(cursor_auto());
        if (A.list_shown) A.focus = FOCUS_RIGHT;
        break;
    case 'N': open_prompt("New playlist:", "", create_list); break;
    case 'R':
        if (path) {
            char name[256];
            app_list_name(path, name, sizeof name);
            open_prompt("Rename to:", name, rename_list);
        }
        break;
    case 'd': case KEY_DELETE:
        if (path) {
            char title[64], name[256];
            app_list_name(path, name, sizeof name);
            snprintf(title, sizeof title, "Delete %.50s?", name);
            open_menu(title, delete_answer);
            menu_add("Keep it");
            menu_add("Delete the playlist (music files stay)");
        }
        break;
    default: break;
    }
    free(path);
}

static void library_key(uint32_t key)
{
    int i = view_index(&A.groups_view);
    switch (key) {
    case KEY_LEFT: case KEY_BACKSPACE: case 'h': app_library_up(); break;
    case KEY_RIGHT: case 'l': if (i >= 0 && A.groups.v[i].type != ENTRY_UP) activate(); break;
    case 'A': {
        tracklist t = {0};
        selected_tracks(&t);
        clear_marks();
        app_play_tracks(&t, 0);
        tl_free(&t);
        break;
    }
    default: break;
    }
}

/* Keys that would change the list. */
static bool is_edit_key(uint32_t key)
{
    switch (key) {
    case 'd': case KEY_DELETE: case 'J': case 'K': case 'S': case 'C': return true;
    default: return false;
    }
}

static void tracks_key(uint32_t key)
{
    bool queue = !A.list_shown;
    if (A.focus == FOCUS_LEFT) { /* results cannot be edited */
        bool back = key == KEY_LEFT || key == 'h' || key == KEY_BACKSPACE;
        if (A.left == LEFT_LIBRARY) {
            if (back) app_library_up();
            else if (key == 'A') app_play_tracks(&A.songs, view_index(&A.songs_view));
        } else if (back) {
            A.left = LEFT_FILES;
        }
        return;
    }
    if (!queue && A.edit_auto && is_edit_key(key)) {
        if (A.edit_auto == AUTO_FAVOURITES && (key == 'd' || key == KEY_DELETE)) {
            tracklist t = {0};
            selected_tracks(&t);
            clear_marks();
            app_unlike(&t);
            tl_free(&t);
        } else {
            toast("This list makes itself; P adds its tracks to one of your own");
        }
        return;
    }
    switch (key) {
    case KEY_LEFT: case 'h':
        if (queue) app_seek_by(-5);
        else A.focus = FOCUS_LEFT;
        break;
    case KEY_BACKSPACE:
        if (!queue) app_close_edit();
        break;
    case KEY_RIGHT: case 'l':
        if (queue) app_seek_by(5);
        break;
    case 'd': case KEY_DELETE: app_remove_selected(); break;
    case 'J': move_selection(1); break;
    case 'K': move_selection(-1); break;
    case 'S': open_sort_menu(); break;
    case 'C': clear_list(); break;
    default: break;
    }
}

static void main_key(const event *ev)
{
    view *v = app_view();
    int page = MAX((A.focus == FOCUS_RIGHT ? A.hit.right.h : A.hit.left.h) - 1, 1);
    if (ev->mods & (MOD_SHIFT | MOD_ALT) && (ev->key == KEY_UP || ev->key == KEY_DOWN)) {
        move_selection(ev->key == KEY_UP ? -1 : 1);
        return;
    }
    if (ev->mods & MOD_ALT) return;
    if (A.vis_full) {
        if (ev->key == KEY_LEFT) app_seek_by(-5);
        else if (ev->key == KEY_RIGHT) app_seek_by(5);
        else if (ev->key == KEY_UP) app_set_volume(A.volume + 5);
        else if (ev->key == KEY_DOWN) app_set_volume(A.volume - 5);
        else global_key(ev);
        return; /* lists are not visible, so their keys must not act */
    }
    if (global_key(ev)) return;
    switch (ev->key) {
    case KEY_TAB: A.focus = A.focus == FOCUS_LEFT ? FOCUS_RIGHT : FOCUS_LEFT; return;
    case KEY_UP: case 'k': v->cur = MAX(v->cur - 1, 0); return;
    case KEY_DOWN: case 'j': v->cur = MIN(v->cur + 1, MAX(v->n - 1, 0)); return;
    case KEY_PGUP: case CTRL('b'): v->cur = MAX(v->cur - page, 0); return;
    case KEY_PGDN: case CTRL('f'): v->cur = MIN(v->cur + page, MAX(v->n - 1, 0)); return;
    case KEY_HOME: case 'g': v->cur = 0; return;
    case KEY_END: case 'G': v->cur = MAX(v->n - 1, 0); return;
    case KEY_ENTER: activate(); return;
    case 'a': add_selection(ADD_APPEND); return;
    case 'i': add_selection(ADD_NEXT); return;
    case 'P': add_to_playlist(); return;
    case 'x': case KEY_INSERT: toggle_mark(); return;
    case CTRL('a'): mark_all(); return;
    case 'c': show_current(); return;
    case 'u': undo(false); return;
    case 'U': case CTRL('r'): undo(true); return;
    case 'O': swap_right(); return;
    case 'H':
        A.headings = !A.headings;
        toast("Album names above the tracks: %s", A.headings ? "on" : "off");
        return;
    case 'w':
        if (A.queue.n) open_prompt("Save the queue as:", "", save_queue_named);
        else toast("The queue is empty");
        return;
    case '/':
        if (A.focus == FOCUS_LEFT && A.left == LEFT_SEARCH) {
            if (A.library) open_search_prompt();
            return;
        }
        if (A.focus == FOCUS_LEFT && A.left == LEFT_RADIO) {
            open_radio_prompt();
            return;
        }
        open_prompt("Filter:", v->filter, NULL);
        A.prompt.browse = true;
        A.prompt.on_change = filter_changed;
        A.prompt.on_cancel = filter_cancelled;
        return;
    default: break;
    }
    if (app_tracks()) tracks_key(ev->key);
    else if (A.left == LEFT_FILES) files_key(ev->key);
    else if (A.left == LEFT_PLAYLISTS) playlists_key(ev->key);
    else if (A.left == LEFT_LIBRARY) library_key(ev->key);
    else if (ev->key == KEY_LEFT || ev->key == 'h' || ev->key == KEY_BACKSPACE) A.left = LEFT_FILES;
}

/* ----------------------------------------------------------- equalizer --- */

static void set_band(int band, int db)
{
    A.eq_band = CLAMP(band, 0, EQ_BANDS - 1);
    A.eq.db[A.eq_band] = (int8_t)CLAMP(db, -EQ_MAX_DB, EQ_MAX_DB);
    A.eq.on = true;
    app_apply_eq();
}

static void step_preset(int step)
{
    int n = eq_preset_count(), i = eq_preset_of(&A.eq);
    eq_preset_apply(&A.eq, i < 0 ? 0 : (i + step + n) % n);
    A.eq.on = true;
    app_apply_eq();
}

static void eq_key(const event *ev)
{
    int b = A.eq_band, db = A.eq.db[b];
    switch (ev->key) {
    case KEY_LEFT: case 'h': A.eq_band = MAX(b - 1, 0); break;
    case KEY_RIGHT: case 'l': A.eq_band = MIN(b + 1, EQ_BANDS - 1); break;
    case KEY_HOME: A.eq_band = 0; break;
    case KEY_END: A.eq_band = EQ_BANDS - 1; break;
    case KEY_UP: case 'k': set_band(b, db + 1); break;
    case KEY_DOWN: case 'j': set_band(b, db - 1); break;
    case KEY_PGUP: set_band(b, db + 3); break;
    case KEY_PGDN: set_band(b, db - 3); break;
    case '0': set_band(b, 0); break;
    case 'p': case KEY_TAB: step_preset(1); break;
    case 'P': step_preset(-1); break;
    case ' ': case 'E': toggle_eq(); break;
    case '+': case '=': app_set_volume(A.volume + 5); break;
    case '-': case '_': app_set_volume(A.volume - 5); break;
    case KEY_ESC: case KEY_ENTER: case 'e': case 'q': case CTRL('c'): A.modal = MODAL_NONE; break;
    default: break;
    }
}

/* --------------------------------------------------------------- mouse --- */

static bool within(rect r, int x, int y) { return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }

static bool double_click(int x, int y)
{
    static uint64_t last;
    static int lx, ly;
    uint64_t now = now_ns();
    bool twice = now - last < 400000000 && x == lx && y == ly;
    last = twice ? 0 : now;
    lx = x;
    ly = y;
    return twice;
}

static void main_press(const event *ev, bool drag)
{
    static enum { GRAB_NONE, GRAB_SEEK, GRAB_VOLUME } grab;
    int x = ev->x, y = ev->y;
    if (!drag) grab = within(A.hit.progress, x, y) ? GRAB_SEEK : within(A.hit.volume, x, y) ? GRAB_VOLUME : GRAB_NONE;
    if (grab == GRAB_SEEK) {
        if (A.st.duration > 0)
            app_seek_to(A.st.duration * CLAMP((x - A.hit.progress.x) / (double)MAX(A.hit.progress.w - 1, 1), 0.0, 1.0));
        return;
    }
    if (grab == GRAB_VOLUME) {
        app_set_volume((x - A.hit.volume.x + 1) * 100 / MAX(A.hit.volume.w, 1));
        return;
    }
    if (drag) return;
    bool twice = double_click(x, y);
    for (int i = 0; i < TABS; i++)
        if (within(A.hit.tabs[i], x, y)) {
            show_tab(i);
            return;
        }
    if (within(A.hit.vis, x, y)) {
        if (twice) A.vis_full = !A.vis_full;
        return;
    }
    for (int i = 0; i < 2; i++)
        if (within(A.hit.right_tabs[i], x, y)) {
            A.focus = FOCUS_RIGHT;
            A.list_shown = i == 1;
            return;
        }
    bool left = within(A.hit.left, x, y), right = within(A.hit.right, x, y);
    if (!left && !right) return;
    A.focus = left ? FOCUS_LEFT : FOCUS_RIGHT;
    view *v = app_view();
    int line = y - (left ? A.hit.left.y : A.hit.right.y), row = line < MAX_ROWS ? A.hit.rows[right][line] : -1;
    if (row < 0 || row >= v->n) return;
    v->cur = row;
    if (ev->mods & MOD_CTRL) toggle_mark();
    else if (twice) activate();
}

/* The sliders fill A.hit.menu, with 0 dB in the middle row. */
static void eq_mouse(const event *ev)
{
    rect r = A.hit.menu;
    bool inside = within(r, ev->x, ev->y);
    if (!inside || !r.w || r.h < 3) {
        if (ev->type == EV_PRESS && ev->y >= r.y + r.h + 3) A.modal = MODAL_NONE;
        return;
    }
    int band = MIN((ev->x - r.x) * EQ_BANDS / r.w, EQ_BANDS - 1), half = r.h / 2;
    if (ev->type == EV_WHEEL) set_band(band, A.eq.db[band] - ev->delta);
    else set_band(band, (r.y + half - ev->y) * EQ_MAX_DB / half);
}

static void mouse(const event *ev)
{
    int x = ev->x, y = ev->y;
    if (A.modal == MODAL_EQ) {
        eq_mouse(ev);
    } else if (A.modal == MODAL_HELP) {
        if (ev->type == EV_WHEEL) A.help_top += ev->delta * 3;
        else if (ev->type == EV_PRESS) A.modal = MODAL_NONE;
    } else if (A.modal == MODAL_MENU) {
        if (ev->type == EV_WHEEL) {
            menu_move(A.menu.cur + ev->delta);
        } else if (ev->type == EV_PRESS) {
            int row = A.menu.top + y - A.hit.menu.y;
            if (!within(A.hit.menu, x, y)) menu_cancel();
            else if (row < (int)A.menu.items.n) menu_move(row), menu_accept();
        }
    } else if (A.modal == MODAL_NONE) {
        if (ev->type != EV_WHEEL) {
            main_press(ev, ev->type == EV_DRAG);
        } else if (within(A.hit.left, x, y) || within(A.hit.right, x, y)) {
            focus_side keep = A.focus;
            A.focus = within(A.hit.left, x, y) ? FOCUS_LEFT : FOCUS_RIGHT;
            view *v = app_view();
            A.focus = keep;
            v->cur = CLAMP(v->cur + ev->delta * 3, 0, MAX(v->n - 1, 0));
        } else {
            app_set_volume(A.volume - ev->delta * 5);
        }
    }
}

static void dispatch(const event *ev)
{
    if (ev->type == EV_PASTE) {
        if (A.modal == MODAL_PROMPT) {
            prompt_insert(ev->text);
            if (A.prompt.on_change) A.prompt.on_change(A.prompt.text);
        }
        return;
    }
    if (ev->type != EV_KEY) {
        mouse(ev);
        return;
    }
    switch (A.modal) {
    case MODAL_MENU: menu_key(ev); break;
    case MODAL_PROMPT: prompt_key(ev); break;
    case MODAL_EQ: eq_key(ev); break;
    case MODAL_HELP: {
        int page = MAX(A.hit.menu.h - 1, 1);
        if (ev->key == KEY_DOWN || ev->key == 'j') A.help_top++;
        else if (ev->key == KEY_UP || ev->key == 'k') A.help_top--;
        else if (ev->key == KEY_PGDN || ev->key == ' ') A.help_top += page;
        else if (ev->key == KEY_PGUP) A.help_top -= page;
        else A.modal = MODAL_NONE;
        break;
    }
    case MODAL_NONE: main_key(ev); break;
    }
}

void input_event(const event *ev)
{
    int line = A.lyrics_view.cur;
    A.dirty = true;
    dispatch(ev);
    /* Whoever scrolls the lyrics wants to read, so let go of the music. */
    if (A.left == LEFT_LYRICS && A.lyrics_view.cur != line) A.lyrics_moved = now_ns();
}
