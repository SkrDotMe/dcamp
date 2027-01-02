/*
 * Application state and the operations on it. Everything here runs on the UI
 * thread: app.c holds the logic, draw.c renders it and input.c maps keys and
 * mouse events to operations.
 */
#ifndef APP_H
#define APP_H

#include "library.h"
#include "lyrics.h"
#include "player.h"
#include "playlist.h"
#include "stations.h"
#include "term.h"
#include "theme.h"
#include "vis.h"
#include "worker.h"

typedef enum { LEFT_FILES, LEFT_PLAYLISTS, LEFT_SEARCH, LEFT_LYRICS, LEFT_RADIO, LEFT_LIBRARY } left_mode;
/* The right panel shows the queue or the open playlist. */
typedef enum { FOCUS_LEFT, FOCUS_RIGHT } focus_side;
typedef enum { REPEAT_OFF, REPEAT_ALL, REPEAT_ONE } repeat_mode;
typedef enum { MODAL_NONE, MODAL_HELP, MODAL_MENU, MODAL_PROMPT, MODAL_EQ } modal_kind;
/* Playlists that make themselves. */
typedef enum { AUTO_NONE, AUTO_FAVOURITES, AUTO_MOST_PLAYED, AUTO_RECENT, AUTO_COUNT } auto_list;
#define TABS 8
#define MAX_ROWS 200 /* of a panel, for the mouse */

/* Cursor, scroll position and filter of one list. `map` translates visible
 * rows to list indices. */
typedef struct {
    int cur, top;
    char filter[128];
    int *map, n, cap;
    unsigned version; /* of the list the map was built from */
    bool stale;
} view;

/* ENTRY_ALL stands for all the artists' albums, or all albums of one artist. */
typedef enum { ENTRY_UP, ENTRY_DIR, ENTRY_AUTO, ENTRY_LIST, ENTRY_AUDIO, ENTRY_ALL, ENTRY_ARTIST, ENTRY_ALBUM } entry_type;

typedef struct {
    char *name;
    entry_type type;
    bool marked;
    bool asked;      /* ENTRY_DIR: the tracks are being counted */
    bool more;       /* there are more than `count` */
    int count;       /* of tracks, -1 if unknown */
    double duration; /* of them all, 0 if unknown */
    track *t;        /* ENTRY_AUDIO, has the tags once the row has been seen */
    char *artist;    /* ENTRY_ALBUM */
    int year;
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
    void (*on_all)(int i);   /* optional: s, for all dc programs */
} menu;

typedef struct {
    char label[64];
    char text[2048];
    int cur;    /* byte offset */
    bool paths; /* Tab completes file names */
    bool browse; /* Up and Down move in the list */
    void (*on_accept)(const char *text);
    void (*on_change)(const char *text); /* optional */
    void (*on_cancel)(void);             /* optional */
} prompt;

typedef struct {
    /* layout and visibility */
    left_mode left;
    focus_side focus;
    bool vis_full, vis_strip, show_hidden;
    bool list_shown; /* the open playlist is at the right, not the queue */
    bool file_names; /* instead of titles in the files */
    bool headings;   /* album names above the tracks */
    vis_mode vis;
    int fps;

    /* files */
    char *dir;
    entries files;
    view files_view;
    bool files_mixed; /* the tracks of the folder have several artists */

    /* playlists */
    char *list_dir;
    entries lists;
    view lists_view;
    tracklist edit;
    char *edit_path;     /* the open playlist, or */
    auto_list edit_auto; /* the open automatic one */
    bool auto_stale;     /* its content has changed */
    bool auto_play;      /* as soon as the library has been read */
    bool edit_unsaved;   /* durations that the file does not have yet */
    view edit_view;

    /* artists and albums of the library */
    enum { LIB_ARTISTS, LIB_ALBUMS, LIB_TRACKS } lib_level;
    char *lib_artist; /* chosen one, NULL for all */
    char *lib_album;  /* chosen one, NULL for all of the artist */
    bool lib_all;     /* came through the list of all albums */
    bool lib_stale;   /* a newer index is available */
    entries groups;
    view groups_view;
    tracklist songs;
    view songs_view;

    /* search in the library */
    char *library; /* its folder, NULL if unknown */
    char *shared_library; /* that of the player without a name, for the others */
    char query[256];
    tracklist found;
    view found_view;
    int found_total; /* may exceed the number of tracks shown */
    bool found_stale; /* a newer index is available */
    uint64_t scan_time;

    /* search in the station directory */
    char radio_query[256];
    bool radio_asked;
    station_list stations;
    tracklist radio; /* the same stations in the same order */
    view radio_view;

    /* lyrics of the current track */
    lyrics lyrics;
    uint32_t lyrics_id;  /* track they were asked for */
    bool lyrics_ready;
    unsigned lyrics_version;
    int lyrics_line;     /* being sung */
    uint64_t lyrics_moved; /* when the user last scrolled */
    view lyrics_view;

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
    int volume; /* percent, of the output in use if the system tells it */
    bool muted;
    bool system_volume; /* it does, so the player itself does not turn it down */
    int own_volume;     /* of the player, for when it does not */
    gain_mode gain;
    eq_settings eq;
    int eq_band; /* selected in the dialog */
    int crossfade; /* seconds */
    char *output, *output_id;             /* chosen one of output.h, NULL for the default */
    char *kept_output, *kept_output_id;   /* the one that is remembered */
    output_list outputs;                  /* in the menu */
    bool guest;            /* another player has this name: leave its state alone */
    bool null_output;                     /* there is no sound, so nothing to choose */
    unsigned outputs_seen;                /* player_status.outputs */
    unsigned jumps;        /* counts seeks, for mpris.c */
    unsigned tags_version; /* counts arrivals of tags */
    player_status st;

    /* sleep timer */
    uint64_t sleep_at; /* 0 if off */
    bool sleep_track;  /* stop after the current track */
    float sleep_gain;  /* below 1 while fading out */
    int sleep_shown;   /* minutes on the screen */

    /* how long the current track has really been heard */
    double heard;
    uint64_t heard_at;
    uint32_t heard_serial;
    bool counted;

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
        rect left, right, progress, volume, vis, menu;
        rect tabs[TABS];
        rect right_tabs[2];    /* the queue and the open playlist */
        int rows[2][MAX_ROWS]; /* view row per row of the left and right panel, or -1 */
    } hit;
} app;

extern app A;

/* ----------------------------------------------------------- lifecycle --- */
void app_init(void);
void app_load_state(void);
void app_save_state(void);
void app_free(void);
/* Applies finished background work and player events. */
bool input_choosing_theme(void);
void input_choose_output(void); /* opens the menu with A.outputs */
void app_poll(void);
/* Milliseconds until app_poll has to run although nothing happens, or -1. */
int app_timeout(void);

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
/* The list in the right panel. */
tracklist *app_right(void);
bool app_list_open(void);         /* there is an open playlist, shown or not */
const char *app_target(void);     /* the playlist at the right that can be added to, or NULL */
bool app_in_target(const char *path); /* it contains this file */
/* The name of a playlist without the usual ending. */
void app_list_name(const char *path, char *out, size_t n);

/* ------------------------------------------------------------ playback --- */
/* rekey: the user picked the track, so it restarts the shuffle history. */
void app_play(track *t, double start, bool rekey);
bool app_on_air(void); /* the current track is a radio station */
void app_toggle_pause(void);
void app_set_playing(bool on); /* starts, resumes or pauses */
void app_stop(void);
void app_next(void);
void app_prev(void);
void app_seek_by(double seconds);
void app_seek_to(double seconds);
void app_set_volume(int percent);
void app_toggle_mute(void);
void app_set_shuffle(bool on);
void app_set_repeat(repeat_mode mode);
void app_set_gain(gain_mode mode);
void app_apply_eq(void); /* after a change of A.eq */
void app_set_crossfade(int seconds);
/* One of output.h, or NULL for the default. keep: for later sessions too. */
void app_set_output(const char *name, const char *id, bool keep);
#define SLEEP_AFTER_TRACK (-1)
void app_set_sleep(int minutes); /* 0 turns the timer off */
int app_sleep_minutes(void);     /* left, rounded up; 0 if there is no timer */

/* ------------------------------------------------- files and playlists --- */
void app_open_dir(const char *path, const char *select);
void app_reload_lists(const char *select);
void app_open_path(const char *path); /* directory, playlist, audio file or station */
/* Where collected files go. Values from ADD_TO_LIST on name a playlist. */
enum { ADD_APPEND, ADD_PLAY, ADD_NEXT, ADD_TO_LIST };
void app_add_paths(strlist paths, int how); /* takes ownership */
void app_add_tracks(const tracklist *src, int how);
void app_play_folder(int from); /* replaces the queue by the open directory */
void app_load_playlist(const char *path, int from);
void app_play_tracks(const tracklist *src, int from); /* replaces the queue by copies */
/* Opens a playlist in the right panel. */
void app_edit_playlist(const char *path);
void app_close_edit(void);
/* The playlist that a user means by its name or file: the path of the file, or
 * the name of an automatic one. NULL if there is none or *several; names gets
 * all there are. Works before app_init. */
char *app_find_list(const char *text, strlist *names, bool *several);
/* Opens what app_find_list returned, and plays it if wanted. */
void app_show_list(const char *list, bool play);
const char *app_auto_name(auto_list a);
auto_list app_auto_find(const entry *e); /* AUTO_NONE for ordinary playlists */
void app_auto_collect(auto_list a, tracklist *out);
void app_open_auto(auto_list a);
void app_play_auto(auto_list a, int from);
void app_like(const tracklist *l); /* or the opposite, if all are favourites */
void app_unlike(const tracklist *l);
void app_append_to_playlist(const char *path, const tracklist *src);
void app_paths_to_playlist(const char *path, strlist paths); /* takes ownership */
/* Keep the open playlist right when its file is renamed or deleted. */
void app_list_renamed(const char *from, const char *to);
char *app_list_path(const char *name);
/* Shows the search panel and brings the index up to date. */
void app_open_search(void);
void app_search(const char *query);
void app_set_library(const char *path);
/* Artists, their albums and the tracks of those. */
void app_open_library(void);
void app_library_enter(const entry *e);
void app_library_up(void);
void app_library_collect(const entry *e, tracklist *out);
void app_open_radio(void);
void app_find_stations(const char *query); /* asks the directory on the internet */
void app_open_lyrics(void);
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
