/* Command line, startup and the event loop. */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include "app.h"
#include "decoder.h"
#include "mpris.h"
#include "output.h"
#include "remote.h"
#include "sound.h"
#include "tags.h"

static void usage(FILE *f)
{
    fputs("Usage: " APP_NAME " [options] [file, folder, playlist or radio address ...]\n"
          "\n"
          "A music player for the terminal. Plays MP3, Opus, Ogg Vorbis, FLAC, WAV and AIFF\n"
          "as well as internet radio.\n"
          "Arguments are added to the queue and played.\n"
          "\n"
          "  -t, --theme NAME        colour theme for this and later sessions\n"
          "  -v, --visualizer NAME   visualizer style, or off\n"
          "  -f, --fps N             visualizer frames per second, 5 to 60 (default 30)\n"
          "  -c, --color MODE        auto, true, 256, 16 or none\n"
          "  -g, --replaygain MODE   even out loudness by album (default), track or off\n"
          "  -e, --equalizer NAME    equalizer preset, or off\n"
          "      --crossfade SECS    overlap tracks by up to 12 seconds, 0 turns it off\n"
          "      --library DIR       music folder for the search, remembered\n"
          "      --dev NAME          play through these speakers or headphones this time,\n"
          "                          for example \"WH-1000XM4\"; a part of the name is enough\n"
          "      --list-devices      list what --dev can choose\n"
          "      --playlist NAME     open a playlist; a part of the name is enough\n"
          "      --play              start playing at once: that playlist, or the queue\n"
          "      --name NAME         a player of its own with this name, beside others;\n"
          "                          it keeps its own queue, output and settings\n"
          "  -n, --null-output       play silently, without a sound device\n"
          "  -l, --list              list themes, visualizers and equalizer presets\n"
          "  -p, --probe FILE ...    print information about files and test decoding\n"
          "  -h, --help              show this help\n"
          "  -V, --version           show the version\n"
          "\n"
          "Control of the player that is already running, where --playlist works too. Of\n"
          "several it is the selected one, or that of --name, or with --all every one:\n"
          "\n"
          "      --play, --pause, --toggle, --stop, --next, --prev, --quit\n"
          "      --seek [+|-]TIME    go to a time or jump, such as 1:30, +10 or -5\n"
          "      --volume [+|-]N     set or change the volume in percent\n"
          "      --sleep MINUTES     fade out and pause then; also \"track\" or \"off\"\n"
          "      --add FILE ...      add files, folders, playlists or stations to its queue\n"
          "      --status            print what is playing, one key=value per line\n"
          "      --select            make this player the selected one\n"
          "      --players           list the players, * marks the selected one\n"
          "\n"
          "Press ? inside the program for all keys.\n",
          f);
}

static void print_loudness(const char *of, float gain, float peak)
{
    printf("  gain      %+.2f dB for the %s", gain, of);
    if (peak > 0) printf(", peak %.3f", peak);
    puts("");
}

static char *argument_path(const char *arg)
{
    return path_is_url(arg) ? xstrdup(arg) : path_normalize(arg, NULL);
}

#define PROBE_SECONDS 5 /* of a station, which has no end */

static int probe(char **files, int n)
{
    int failed = 0;
    static float pcm[8192];
    for (int i = 0; i < n; i++) {
        const char *err;
        tags t;
        bool net = path_is_url(files[i]);
        if (net) t = (tags){0};
        else tags_read(files[i], &t);
        decoder *d = decoder_open(files[i], -1, &err);
        if (!d) {
            printf("%s: %s\n", files[i], err);
            failed = 1;
            tags_free(&t);
            continue;
        }
        const audio_info *in = decoder_info(d);
        uint64_t start = now_ns(), frames = 0;
        for (size_t got; (got = decoder_read(d, pcm, LEN(pcm) / 2));) {
            frames += got;
            if (net && frames >= (uint64_t)in->rate * PROBE_SECONDS) break;
        }
        double spent = (double)(now_ns() - start) * 1e-9, len = (double)frames / in->rate;
        char time[32];
        format_time(time, sizeof time, len);
        printf("%s\n  format    %s, %u Hz, %u channel%s, %u kb/s\n  length    %s (%llu frames)\n", files[i],
               format_name(in->format), in->rate, in->channels, in->channels == 1 ? "" : "s", in->kbps, time,
               (unsigned long long)frames);
        if (*decoder_station(d)) printf("  station   %s\n", decoder_station(d));
        if (*decoder_title(d)) printf("  song      %s\n", decoder_title(d));
        if (t.title) printf("  title     %s\n", t.title);
        if (t.artist) printf("  artist    %s\n", t.artist);
        if (t.album) printf("  album     %s\n", t.album);
        if (t.loud.has_track) print_loudness("track", t.loud.track_gain, t.loud.track_peak);
        if (t.loud.has_album) print_loudness("album", t.loud.album_gain, t.loud.album_peak);
        if (!net) printf("  decoding  %.0f x real time\n", spent > 0 ? len / spent : 0.0);
        decoder_close(d);
        tags_free(&t);
    }
    return failed;
}

static void print_outputs(FILE *f, const output_list *l)
{
    int w = 0;
    for (int i = 0; i < l->n; i++) w = MAX(w, str_width(l->v[i].name));
    for (int i = 0; i < l->n; i++) {
        const output_info *o = &l->v[i];
        fprintf(f, "%c %s%*s  %s\n", o->is_default ? '*' : ' ', o->name, w - str_width(o->name), "", o->id);
    }
}

static int list_outputs(void)
{
    output_list l;
    bool ok = output_read(&l, false) && l.n;
    if (ok) {
        printf("Outputs of %s, * is the default:\n", l.backend);
        print_outputs(stdout, &l);
    } else {
        fputs(APP_NAME ": no audio output found (PulseAudio/PipeWire, ALSA or JACK)\n", stderr);
    }
    output_list_free(&l);
    return ok ? 0 : 1;
}

/* Copies the output that --dev means. If that is not clear, tells what there is. */
static bool choose_output(const char *text, output_info *chosen)
{
    output_list l;
    bool ok = output_read(&l, false) && l.n;
    int i = ok ? output_find(&l, text) : -1;
    if (i >= 0) {
        *chosen = l.v[i];
    } else if (!ok) {
        fputs(APP_NAME ": no audio output found (PulseAudio/PipeWire, ALSA or JACK)\n", stderr);
    } else {
        fprintf(stderr, i == -2 ? APP_NAME ": '%s' can mean several outputs:\n"
                                : APP_NAME ": '%s' is not connected. These are:\n", text);
        print_outputs(stderr, &l);
    }
    output_list_free(&l);
    return i >= 0;
}

/* The playlist that --playlist means. If that is not clear, tells what there is. */
static char *choose_list(const char *text)
{
    strlist names = {0};
    bool several;
    char *list = app_find_list(text, &names, &several);
    if (!list) {
        fprintf(stderr, several ? APP_NAME ": '%s' can mean several playlists:\n"
                                : APP_NAME ": there is no playlist '%s'. These are:\n", text);
        for (size_t i = 0; i < names.n; i++) fprintf(stderr, "  %s\n", names.v[i]);
    }
    strlist_free(&names);
    return list;
}

static void drain(int fd)
{
    uint64_t v;
    while (read(fd, &v, sizeof v) > 0) {}
}

/* Milliseconds until something visible changes, -1 if nothing will. */
static int next_timeout(uint64_t next_frame, bool animate)
{
    uint64_t now = now_ns();
    int ms = -1;
    if (A.dirty) return 0;
    if (animate) {
        ms = next_frame > now ? (int)((next_frame - now + 999999) / 1000000) : 0;
    } else if (A.st.state == PLAYER_PLAYING) {
        /* Wake up when the displayed second changes. */
        double f = A.st.position - (double)(long)A.st.position;
        ms = (int)((1.0 - f) * 1000) + 5;
    }
    int t = app_timeout();
    return ms < 0 || (t >= 0 && t < ms) ? t : ms;
}

static void run(int sig_fd)
{
    uint64_t last = now_ns(), next_frame = last;
    bool esc_wait = false;
    long shown = -1;
    while (!A.quit) {
        bool visible = A.vis_full || (A.vis_strip && term_height() >= 18);
        bool animate = visible && (A.st.state == PLAYER_PLAYING || A.vis_alive);
        int timeout = next_timeout(next_frame, animate);
        if (esc_wait) timeout = timeout < 0 ? 25 : MIN(timeout, 25);

        struct pollfd p[7 + 1 + REMOTE_FDS] = {
            {STDIN_FILENO, POLLIN, 0},
            {sig_fd, POLLIN, 0},
            {player_event_fd(), POLLIN, 0},
            {worker_event_fd(), POLLIN, 0},
            {library_event_fd(), POLLIN, 0},
            {stations_event_fd(), POLLIN, 0},
            {sound_fd(), POLLIN, 0},
        };
        int n = 7, bus = n;
        n += mpris_fds(p + n);
        int remote = n;
        n += remote_fds(p + n);
        if (poll(p, (nfds_t)n, timeout) < 0 && errno != EINTR) break;

        if (p[1].revents) {
            struct signalfd_siginfo si;
            while (read(sig_fd, &si, sizeof si) == (ssize_t)sizeof si) {
                if (si.ssi_signo == SIGWINCH) {
                    if (term_resize()) A.dirty = true;
                } else {
                    A.quit = true;
                }
            }
        }
        if (p[2].revents) drain(p[2].fd);
        if (p[3].revents) drain(p[3].fd);
        if (p[4].revents) drain(p[4].fd);
        if (p[5].revents) drain(p[5].fd);
        if (p[0].revents && !term_read()) break;

        bool flush_esc = esc_wait && !p[0].revents;
        event ev;
        while (term_next_event(&ev, flush_esc)) {
            app_sync_views();
            input_event(&ev);
        }
        esc_wait = term_input_pending();

        bool asked = false;
        for (int i = remote; i < n; i++) asked |= p[i].revents != 0;
        app_sync_views();
        if (asked) remote_poll();
        if (bus < remote && p[bus].revents) mpris_poll();
        app_poll();
        mpris_update();
        uint64_t now = now_ns();
        if ((long)A.st.position != shown) A.dirty = true;
        if (!A.dirty && !(animate && now >= next_frame)) continue;
        shown = (long)A.st.position;
        A.dirty = false;
        draw_all((float)((double)(now - last) * 1e-9));
        last = now;
        /* Keep a steady beat, but do not try to catch up after a stall. */
        next_frame = MAX(next_frame + 1000000000u / (unsigned)A.fps, now + 1000000);
    }
}

/* Options without a short form. Those from OPT_PLAY to OPT_SELECT address a player
 * that is already running; OPT_PLAY starts one if there is none. */
enum {
    OPT_LIBRARY = 256, OPT_CROSSFADE, OPT_PLAY, OPT_PAUSE, OPT_TOGGLE, OPT_STOP, OPT_NEXT, OPT_PREV, OPT_QUIT, OPT_SEEK,
    OPT_VOLUME, OPT_STATUS, OPT_SLEEP, OPT_ADD, OPT_SELECT,
    OPT_DEV = 300, OPT_LIST_DEVICES, OPT_PLAYLIST, OPT_NAME, OPT_ALL, OPT_PLAYERS,
};
static const char *const command_names[] = {"play", "pause", "toggle", "stop",   "next",  "previous",
                                           "quit", "seek",  "volume", "status", "sleep", "add", "select"};

int main(int argc, char **argv)
{
    static const struct option options[] = {
        {"theme", required_argument, 0, 't'}, {"visualizer", required_argument, 0, 'v'},
        {"fps", required_argument, 0, 'f'},   {"color", required_argument, 0, 'c'},
        {"null-output", no_argument, 0, 'n'}, {"list", no_argument, 0, 'l'},
        {"probe", no_argument, 0, 'p'},       {"help", no_argument, 0, 'h'},
        {"version", no_argument, 0, 'V'},     {"replaygain", required_argument, 0, 'g'},
        {"library", required_argument, 0, OPT_LIBRARY},
        {"play", no_argument, 0, OPT_PLAY},   {"pause", no_argument, 0, OPT_PAUSE},
        {"toggle", no_argument, 0, OPT_TOGGLE}, {"stop", no_argument, 0, OPT_STOP},
        {"next", no_argument, 0, OPT_NEXT},   {"prev", no_argument, 0, OPT_PREV},
        {"quit", no_argument, 0, OPT_QUIT},   {"seek", required_argument, 0, OPT_SEEK},
        {"volume", required_argument, 0, OPT_VOLUME}, {"status", no_argument, 0, OPT_STATUS},
        {"add", no_argument, 0, OPT_ADD},     {"sleep", required_argument, 0, OPT_SLEEP},
        {"equalizer", required_argument, 0, 'e'}, {"crossfade", required_argument, 0, OPT_CROSSFADE},
        {"dev", required_argument, 0, OPT_DEV}, {"list-devices", no_argument, 0, OPT_LIST_DEVICES},
        {"playlist", required_argument, 0, OPT_PLAYLIST}, {"name", required_argument, 0, OPT_NAME},
        {"all", no_argument, 0, OPT_ALL},     {"players", no_argument, 0, OPT_PLAYERS},
        {"select", no_argument, 0, OPT_SELECT},
        {0, 0, 0, 0},
    };
    setlocale(LC_CTYPE, "");
    signal(SIGPIPE, SIG_IGN);
    const char *theme_name = NULL, *vis = NULL, *library = NULL, *dev = NULL, *playlist = NULL, *name = NULL;
    int fps = 0, gain = -1, eq = -1, crossfade = -1; /* eq: the number of presets means off */
    bool null_output = false, add = false, play = false, control = false, all = false;
    static strlist commands;
    color_mode colors = term_detect_colors();

    char *config = dir_config(), *themes = path_join(config, "themes");
    theme_init(themes);
    free(themes);
    free(config);
    if (colors != COLORS_NONE && theme_color_bits() >= 0)
        colors = theme_color_bits() == 24 ? COLORS_TRUE : theme_color_bits() == 8 ? COLORS_256
                 : theme_color_bits() ? COLORS_16 : COLORS_NONE;

    for (int c; (c = getopt_long(argc, argv, "t:v:f:c:g:e:nlphV", options, NULL)) != -1;) {
        switch (c) {
        case 't': theme_name = optarg; break;
        case 'v': vis = optarg; break;
        case 'f': fps = atoi(optarg); break;
        case 'c':
            if (!strcmp(optarg, "true")) colors = COLORS_TRUE;
            else if (!strcmp(optarg, "256")) colors = COLORS_256;
            else if (!strcmp(optarg, "16")) colors = COLORS_16;
            else if (!strcmp(optarg, "none")) colors = COLORS_NONE;
            else if (strcmp(optarg, "auto")) {
                fprintf(stderr, APP_NAME ": unknown colour mode '%s'\n", optarg);
                return 2;
            }
            break;
        case 'n': null_output = true; break;
        case 'l':
            puts("Themes:");
            puts("  shared");
            for (int i = 0; i < theme_count(); i++) printf("  %s\n", theme_get(i)->name);
            puts("Visualizers:");
            for (int i = 0; i < VIS_COUNT; i++) printf("  %s\n", vis_name((vis_mode)i));
            puts("  Off");
            puts("Equalizer presets:");
            for (int i = 0; i < eq_preset_count(); i++) printf("  %s\n", eq_preset_name(i));
            return 0;
        case 'p': return probe(argv + optind, argc - optind);
        case 'h': usage(stdout); return 0;
        case 'V': puts(APP_NAME " " APP_VERSION); return 0;
        case 'g':
            gain = !strcmp(optarg, "off") ? GAIN_OFF : !strcmp(optarg, "track") ? GAIN_TRACK
                   : !strcmp(optarg, "album") ? GAIN_ALBUM : -1;
            if (gain < 0) {
                fprintf(stderr, APP_NAME ": unknown ReplayGain mode '%s'\n", optarg);
                return 2;
            }
            break;
        case 'e':
            eq = !strcmp(optarg, "off") ? eq_preset_count() : eq_preset_find(optarg);
            if (eq < 0) {
                fprintf(stderr, APP_NAME ": unknown equalizer preset '%s' (see --list)\n", optarg);
                return 2;
            }
            break;
        case OPT_CROSSFADE: {
            char *end;
            long v = strtol(optarg, &end, 10);
            if (end == optarg || *end || v < 0 || v > MAX_CROSSFADE) {
                fprintf(stderr, APP_NAME ": not a crossfade from 0 to %d seconds: %s\n", MAX_CROSSFADE, optarg);
                return 2;
            }
            crossfade = (int)v;
            break;
        }
        case OPT_LIBRARY: library = optarg; break;
        case OPT_DEV: dev = optarg; break;
        case OPT_LIST_DEVICES: return list_outputs();
        case OPT_PLAYLIST: playlist = optarg; break;
        case OPT_NAME: name = optarg; break;
        case OPT_ALL: all = true; break;
        case OPT_PLAYERS: return remote_list();
        case OPT_PLAY: play = true; strlist_push(&commands, xstrdup("play")); break;
        case OPT_ADD: add = true; break;
        case OPT_SEEK:
        case OPT_SLEEP:
        case OPT_VOLUME:
            control = true;
            strlist_push(&commands, xasprintf("%s %s", command_names[c - OPT_PLAY], optarg));
            break;
        default:
            if (c < OPT_PLAY) {
                usage(stderr);
                return 2;
            }
            control = true;
            strlist_push(&commands, xstrdup(command_names[c - OPT_PLAY]));
            break;
        }
    }
    if (name && all) {
        fputs(APP_NAME ": --name and --all do not go together\n", stderr);
        return 2;
    }
    if (name && strcasecmp(name, APP_NAME)) { /* that is the one without a name */
        if (!player_name_ok(name)) {
            fprintf(stderr, APP_NAME ": not a name of up to %d characters without slashes: %s\n", MAX_PLAYER_NAME, name);
            return 2;
        }
        char *known = remote_known_name(name);
        player_rename(known);
        free(known);
    }
    static char *list;
    if (playlist) {
        if (optind < argc) {
            fputs(APP_NAME ": --playlist takes one name and no files; quote a name with spaces\n", stderr);
            return 2;
        }
        if (!(list = choose_list(playlist))) return 1;
        /* Opened first, and "play" means this list. */
        strlist whole = {0};
        strlist_push(&whole, xasprintf("%s %s", play ? "play-list" : "open-list", list));
        for (size_t i = 0; i < commands.n; i++)
            if (strcmp(commands.v[i], "play")) strlist_push(&whole, xstrdup(commands.v[i]));
        strlist_free(&commands);
        commands = whole;
    }
    /* These two alone start the player unless there is one. */
    bool maybe_start = (play || playlist) && !add && !control, running = false;
    strlist targets = {0};
    if (all) {
        remote_names(&targets);
    } else if (add || commands.n || name) {
        /* An output is for a player that is to be started. */
        strlist_push(&targets, name || (maybe_start && (dev || null_output)) ? xstrdup(player_name()) : remote_pick());
        running = remote_running(targets.v[0]);
    }
    if (maybe_start && !all && !running && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO)) strlist_free(&commands);
    if (add || commands.n) {
        if (add != (optind < argc)) {
            fputs(add ? APP_NAME ": --add needs files\n" : APP_NAME ": files need --add here\n", stderr);
            return 2;
        }
        for (int i = optind; i < argc; i++) {
            char *path = argument_path(argv[i]);
            strlist_push(&commands, xasprintf("add %s", path));
            free(path);
        }
        int code = !targets.n;
        if (!targets.n) {
            fputs(APP_NAME " is not running\n", stderr);
        } else if (maybe_start && running && (dev || null_output)) {
            fprintf(stderr, name ? "%s is already running. Press D there to choose another output.\n"
                                 : "%s is already running. Give this one a name of its own: " APP_NAME " --name NAME ...\n",
                    player_title());
            code = 1;
        } else {
            for (size_t i = 0; i < targets.n; i++) {
                for (size_t k = 0; i && k < commands.n; k++)
                    if (!strcmp(commands.v[k], "status")) puts("");
                code |= remote_send(targets.v[i], &commands);
            }
        }
        strlist_free(&commands);
        strlist_free(&targets);
        free(list);
        return code;
    }
    strlist_free(&targets);
    if (all) {
        fputs(APP_NAME ": --all needs a command such as --pause\n", stderr);
        return 2;
    }
    if (name && running) {
        fprintf(stderr, "%s is already running\n", player_title());
        return 1;
    }
    if (library && !path_is_dir(library)) {
        fprintf(stderr, APP_NAME ": not a folder: %s\n", library);
        return 2;
    }
    if (theme_name && theme_choice(theme_name) < -1) {
        fprintf(stderr, APP_NAME ": unknown theme '%s' (see --list)\n", theme_name);
        return 2;
    }
    bool vis_off = vis && !strcasecmp(vis, "off");
    if (vis && !vis_off && vis_find(vis) < 0) {
        fprintf(stderr, APP_NAME ": unknown visualizer '%s' (see --list)\n", vis);
        return 2;
    }
    if (dev && null_output) {
        fputs(APP_NAME ": --dev and --null-output do not go together\n", stderr);
        return 2;
    }
    static output_info chosen;
    if (dev && !choose_output(dev, &chosen)) return 1;
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fputs(APP_NAME ": standard input and output must be a terminal\n", stderr);
        return 1;
    }

    /* Block signals before any thread exists, so that all of them inherit it. */
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGWINCH);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    int sig_fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);

    A.guest = !remote_init(); /* changes the umask for a moment, so before any thread */
    if (A.guest && name) {
        fprintf(stderr, "%s is already running\n", player_title());
        return 1;
    }
    app_init();
    worker_init();
    library_init();
    stations_init();
    if (sig_fd < 0 || !player_init(null_output)) {
        fputs(APP_NAME ": cannot start the player\n", stderr);
        return 1;
    }
    app_load_state();
    A.null_output = null_output;
    if (A.guest) toast("dcamp is running already, so this one remembers nothing. With --name it would");
    if (dev) app_set_output(chosen.name, chosen.id, *player_name() != 0);
    else if (A.kept_output && !null_output) app_set_output(A.kept_output, A.kept_output_id, false);
    if (!null_output) sound_init();
    if (theme_name) theme_select(theme_choice(theme_name));
    if (vis_off) A.vis_full = false;
    else if (vis) A.vis = (vis_mode)vis_find(vis);
    if (vis) A.vis_strip = !vis_off;
    if (fps) A.fps = CLAMP(fps, 5, 60);
    if (gain >= 0) player_set_gain_mode(A.gain = (gain_mode)gain);
    if (eq >= 0) {
        A.eq.on = eq < eq_preset_count();
        if (A.eq.on) eq_preset_apply(&A.eq, eq);
        app_apply_eq();
    }
    if (crossfade >= 0) player_set_crossfade(A.crossfade = crossfade);
    if (library) {
        char *full = path_normalize(library, NULL); /* relative to the shell, not to the last folder */
        app_set_library(full);
        free(full);
    }
    mpris_init();
    if (optind < argc) {
        strlist l = {0};
        for (int i = optind; i < argc; i++) strlist_push(&l, argument_path(argv[i]));
        A.focus = FOCUS_RIGHT;
        app_add_paths(l, ADD_PLAY);
    } else if (list) {
        app_show_list(list, play);
    } else if (play) {
        app_sync_views();
        app_set_playing(true);
    }
    free(list);

    char title[MAX_PLAYER_NAME + 20];
    snprintf(title, sizeof title, *player_name() ? APP_NAME ": %s" : APP_NAME "%s", player_name());
    if (!term_open(colors, title)) {
        fputs(APP_NAME ": cannot set up the terminal\n", stderr);
        return 1;
    }
    /* Sound libraries like to print to stderr, which would damage the screen. */
    int saved_err = dup(STDERR_FILENO), null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (null_fd >= 0) dup2(null_fd, STDERR_FILENO);

    run(sig_fd);

    term_close();
    if (saved_err >= 0) dup2(saved_err, STDERR_FILENO);
    app_save_state();
    sound_quit();
    remote_shutdown();
    mpris_shutdown();
    worker_shutdown();
    library_shutdown();
    stations_shutdown();
    player_shutdown();
    app_free();
    return 0;
}
