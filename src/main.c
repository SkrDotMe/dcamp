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
#include <sys/signalfd.h>
#include <unistd.h>

#include "app.h"
#include "decoder.h"
#include "tags.h"

static void usage(FILE *f)
{
    fputs("Usage: " APP_NAME " [options] [file, folder or playlist ...]\n"
          "\n"
          "A music player for the terminal. Plays MP3, Opus, Ogg Vorbis, FLAC, WAV and AIFF.\n"
          "Arguments are added to the queue and played.\n"
          "\n"
          "  -t, --theme NAME        colour theme for this and later sessions\n"
          "  -v, --visualizer NAME   visualizer style\n"
          "  -f, --fps N             visualizer frames per second, 5 to 60 (default 30)\n"
          "  -c, --color MODE        auto, true, 256, 16 or none\n"
          "  -n, --null-output       play silently, without a sound device\n"
          "  -l, --list              list themes and visualizers\n"
          "  -p, --probe FILE ...    print information about files and test decoding\n"
          "  -h, --help              show this help\n"
          "  -V, --version           show the version\n"
          "\n"
          "Press ? inside the program for all keys.\n",
          f);
}

static int probe(char **files, int n)
{
    int failed = 0;
    static float pcm[8192];
    for (int i = 0; i < n; i++) {
        const char *err;
        tags t;
        tags_read(files[i], &t);
        decoder *d = decoder_open(files[i], &err);
        if (!d) {
            printf("%s: %s\n", files[i], err);
            failed = 1;
            tags_free(&t);
            continue;
        }
        const audio_info *in = decoder_info(d);
        uint64_t start = now_ns(), frames = 0;
        for (size_t got; (got = decoder_read(d, pcm, LEN(pcm) / 2));) frames += got;
        double spent = (double)(now_ns() - start) * 1e-9, len = (double)frames / in->rate;
        char time[32];
        format_time(time, sizeof time, len);
        printf("%s\n  format    %s, %u Hz, %u channel%s, %u kb/s\n  length    %s (%llu frames)\n", files[i],
               format_name(in->format), in->rate, in->channels, in->channels == 1 ? "" : "s", in->kbps, time,
               (unsigned long long)frames);
        if (t.title) printf("  title     %s\n", t.title);
        if (t.artist) printf("  artist    %s\n", t.artist);
        if (t.album) printf("  album     %s\n", t.album);
        printf("  decoding  %.0f x real time\n", spent > 0 ? len / spent : 0.0);
        decoder_close(d);
        tags_free(&t);
    }
    return failed;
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
    if (A.toast_until) {
        int t = A.toast_until > now ? (int)((A.toast_until - now) / 1000000) + 1 : 0;
        ms = ms < 0 ? t : MIN(ms, t);
    }
    return ms;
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

        struct pollfd p[] = {
            {STDIN_FILENO, POLLIN, 0},
            {sig_fd, POLLIN, 0},
            {player_event_fd(), POLLIN, 0},
            {worker_event_fd(), POLLIN, 0},
        };
        if (poll(p, LEN(p), timeout) < 0 && errno != EINTR) break;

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
        if (p[0].revents && !term_read()) break;

        bool flush_esc = esc_wait && !p[0].revents;
        event ev;
        while (term_next_event(&ev, flush_esc)) {
            app_sync_views();
            input_event(&ev);
        }
        esc_wait = term_input_pending();

        app_poll();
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

int main(int argc, char **argv)
{
    static const struct option options[] = {
        {"theme", required_argument, 0, 't'}, {"visualizer", required_argument, 0, 'v'},
        {"fps", required_argument, 0, 'f'},   {"color", required_argument, 0, 'c'},
        {"null-output", no_argument, 0, 'n'}, {"list", no_argument, 0, 'l'},
        {"probe", no_argument, 0, 'p'},       {"help", no_argument, 0, 'h'},
        {"version", no_argument, 0, 'V'},     {0, 0, 0, 0},
    };
    setlocale(LC_CTYPE, "");
    const char *theme_name = NULL, *vis = NULL;
    int fps = 0;
    bool null_output = false;
    color_mode colors = term_detect_colors();

    char *config = dir_config(), *themes = path_join(config, "themes");
    theme_init(themes);
    free(themes);
    free(config);

    for (int c; (c = getopt_long(argc, argv, "t:v:f:c:nlphV", options, NULL)) != -1;) {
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
            for (int i = 0; i < theme_count(); i++) printf("  %s\n", theme_get(i)->name);
            puts("Visualizers:");
            for (int i = 0; i < VIS_COUNT; i++) printf("  %s\n", vis_name((vis_mode)i));
            return 0;
        case 'p': return probe(argv + optind, argc - optind);
        case 'h': usage(stdout); return 0;
        case 'V': puts(APP_NAME " " APP_VERSION); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (theme_name && theme_find(theme_name) < 0) {
        fprintf(stderr, APP_NAME ": unknown theme '%s' (see --list)\n", theme_name);
        return 2;
    }
    if (vis && vis_find(vis) < 0) {
        fprintf(stderr, APP_NAME ": unknown visualizer '%s' (see --list)\n", vis);
        return 2;
    }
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
    signal(SIGPIPE, SIG_IGN);
    int sig_fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);

    app_init();
    worker_init();
    if (sig_fd < 0 || !player_init(null_output)) {
        fputs(APP_NAME ": cannot start the player\n", stderr);
        return 1;
    }
    app_load_state();
    if (theme_name) theme_select(theme_find(theme_name));
    if (vis) A.vis = (vis_mode)vis_find(vis);
    if (fps) A.fps = CLAMP(fps, 5, 60);
    if (optind < argc) {
        strlist l = {0};
        for (int i = optind; i < argc; i++) strlist_push(&l, path_normalize(argv[i], NULL));
        A.focus = FOCUS_QUEUE;
        app_add_paths(l, ADD_PLAY);
    }

    if (!term_open(colors, APP_NAME)) {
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
    worker_shutdown();
    player_shutdown();
    app_free();
    return 0;
}
