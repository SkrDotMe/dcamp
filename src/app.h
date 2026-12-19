/*
 * Application state and the operations on it. Everything here runs on the UI
 * thread: app.c holds the logic, draw.c renders it and input.c maps keys and
 * mouse events to operations.
 */
#ifndef APP_H
#define APP_H

#include "player.h"
#include "playlist.h"
#include "term.h"
#include "theme.h"
#include "vis.h"
#include "worker.h"

typedef enum { LEFT_FILES, LEFT_PLAYLISTS, LEFT_EDIT } left_mode;
typedef enum { FOCUS_LEFT, FOCUS_QUEUE } focus_side;
typedef enum { REPEAT_OFF, REPEAT_ALL, REPEAT_ONE } repeat_mode;
typedef enum { MODAL_NONE, MODAL_HELP, MODAL_MENU, MODAL_PROMPT } modal_kind;

/* Cursor, scroll position and filter of one list. `map` translates visible
 * rows to list indices. */
typedef struct {
    int cur, top;
    char filter[128];
    int *map, n, cap;
    unsigned version; /* of the list the map was built from */
    bool stale;
} view;

typedef enum { ENTRY_UP, ENTRY_DIR, ENTRY_LIST, ENTRY_AUDIO } entry_type;

typedef struct {
    char *name;
    entry_type type;
    bool marked;
} entry;

typedef struct {
    entry *v;
    int n, cap;
    unsigned version;
} entries;

typedef struct {
    char title[64];
    strlist items;
    int cur, top, saved;
    void (*on_select)(int i);
    void (*on_move)(int i);  /* optional live preview */
    void (*on_cancel)(void); /* optional */
} menu;

typedef struct {
    char label[64];
    char text[2048];
    int cur;    /* byte offset */
    bool paths; /* Tab completes file names */
    void (*on_accept)(const char *text);
    void (*on_change)(const char *text); /* optional */
    void (*on_cancel)(void);             /* optional */
} prompt;

typedef struct {
    /* layout and visibility */
    left_mode left;
    focus_side focus;
    bool vis_full, vis_strip, show_hidden;
    vis_mode vis;
    int fps;

    /* files */
    char *dir;
    entries files;
    view files_view;

    /* playlists */
    char *list_dir;
    entries lists;
    view lists_view;
    tracklist edit;
    char *edit_path;
    view edit_view;

    /* queue and playback */
    tracklist queue;
    view queue_view;
    track *current; /* owns a reference; may have left the queue */
    int gone_at;    /* queue index that follows a removed current track */
    uint32_t sent_next; /* id announced to the player, 0 for none */
    bool sent_valid;
    bool want_play;
    double resume_at;
    uint32_t serial;
    uint64_t play_seq;
    repeat_mode repeat;
    bool shuffle;
    int volume; /* percent */
    bool muted;
    player_status st;

    /* dialogs */
    modal_kind modal;
    menu menu;
    prompt prompt;
    int help_top;
    tracklist pending; /* waiting for the choice of a playlist */
    strlist pending_dirs;

    char toast[320];
    bool toast_error;
    uint64_t toast_until;

    bool dirty; /* needs a redraw */
    bool vis_alive;
    bool quit;

    /* rectangles of the last frame, for the mouse */
    struct {
        rect left, queue, progress, volume, vis, menu;
        rect tabs[4];
    } hit;
} app;

extern app A;

/* ----------------------------------------------------------- lifecycle --- */
void app_init(void);
void app_load_state(void);
void app_save_state(void);
void app_free(void);
/* Applies finished background work and player events. */
void app_poll(void);

void toast(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void toast_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* --------------------------------------------------------------- lists --- */
void view_sync(view *v, int total, unsigned version, bool (*match)(int i, const char *filter));
void view_scroll(view *v, int rows);
int view_index(const view *v);      /* list index under the cursor, or -1 */
void view_show(view *v, int index); /* moves the cursor to a list index */
void app_sync_views(void);
view *app_view(void);        /* of the focused panel */
tracklist *app_tracks(void); /* list in the focused panel, or NULL */

/* ------------------------------------------------------------ playback --- */
/* rekey: the user picked the track, so it restarts the shuffle history. */
void app_play(track *t, double start, bool rekey);
void app_toggle_pause(void);
void app_stop(void);
void app_next(void);
void app_prev(void);
void app_seek_by(double seconds);
void app_seek_to(double seconds);
void app_set_volume(int percent);
void app_toggle_mute(void);
void app_set_shuffle(bool on);
void app_cycle_repeat(void);

/* ------------------------------------------------- files and playlists --- */
void app_open_dir(const char *path, const char *select);
void app_reload_lists(const char *select);
void app_open_path(const char *path); /* directory, playlist or audio file */
/* Where collected files go. Values from ADD_TO_LIST on name a playlist. */
enum { ADD_APPEND, ADD_PLAY, ADD_NEXT, ADD_TO_LIST };
void app_add_paths(strlist paths, int how); /* takes ownership */
void app_add_tracks(const tracklist *src, int how);
void app_play_folder(int from); /* replaces the queue by the open directory */
void app_load_playlist(const char *path, int from);
void app_edit_playlist(const char *path);
void app_close_edit(void);
void app_append_to_playlist(const char *path, const tracklist *src);
void app_dirs_to_playlist(const char *path, strlist dirs); /* takes ownership */
char *app_list_path(const char *name);
/* Wrap every change of a list: undo, saving playlists, the next track. */
void app_edit_begin(tracklist *l);
void app_edit_end(tracklist *l);
void app_remove_selected(void);

/* ---------------------------------------------------- rendering, input --- */
void draw_all(float dt);
void input_event(const event *ev);

typedef struct {
    const char *keys, *text; /* keys NULL: text is a heading */
} help_line;
extern const help_line help_lines[];
extern const int help_count;

#endif
