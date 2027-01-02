#include "remote.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "app.h"
#include "stats.h"
#include "vis.h"

#define MAX_CLIENTS (REMOTE_FDS - 1)
#define MAX_REQUEST (1u << 20)

typedef struct {
    int fd;
    buf in;
} client;

static struct {
    int fd, lock_fd;
    char *path;
    client c[MAX_CLIENTS];
    int n;
} R = {.fd = -1, .lock_fd = -1};

/* Where the sockets are, or NULL: then they are beside the state of the players. */
static char *run_dir(void)
{
    const char *run = getenv("XDG_RUNTIME_DIR");
    return run && run[0] == '/' && path_is_dir(run) ? xstrdup(run) : NULL;
}

static char *socket_path(const char *name)
{
    char *run = run_dir(), *p;
    if (run) {
        p = *name ? xasprintf("%s/" APP_NAME "-%s.sock", run, name) : path_join(run, APP_NAME ".sock");
    } else {
        char *dir = dir_state_of(name);
        p = path_join(dir, "socket");
        free(dir);
    }
    free(run);
    return p;
}

/* A file with the name of the player that commands without a name are for. */
static char *selected_path(void)
{
    char *run = run_dir(), *dir = run ? run : dir_state_of(""), *p = path_join(dir, run ? APP_NAME ".selected" : "selected");
    free(dir);
    return p;
}

static char *selected(void)
{
    char *path = selected_path(), *name = read_file(path, 1024, NULL);
    free(path);
    return name;
}

static void select_this(void)
{
    char *path = selected_path();
    write_file(path, player_name(), strlen(player_name()));
    free(path);
}

static bool is_selected(void)
{
    char *name = selected();
    bool yes = name && !strcmp(name, player_name());
    free(name);
    return yes;
}

static bool address(struct sockaddr_un *a, const char *path)
{
    *a = (struct sockaddr_un){.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof a->sun_path) return false;
    strcpy(a->sun_path, path);
    return true;
}

/* ------------------------------------------------------------ commands --- */

static void put_field(buf *out, const char *key, const char *value)
{
    buf_printf(out, "%s=", key);
    for (; value && *value; value++) buf_add(out, (unsigned char)*value < ' ' ? " " : value, 1);
    buf_str(out, "\n");
}

static void status(buf *out)
{
    static const char *const states[] = {"stopped", "playing", "paused"};
    static const char *const repeats[] = {"off", "all", "one"};
    const track *t = A.current;
    put_field(out, "name", player_name());
    put_field(out, "selected", is_selected() ? "yes" : "no");
    put_field(out, "state", states[A.st.busy ? PLAYER_PLAYING : A.st.state]);
    bool song = app_on_air() && A.st.title[0];
    put_field(out, "title", song ? A.st.title : t ? t->title : NULL);
    if (app_on_air()) put_field(out, "station", t->title ? t->title : A.st.station);
    put_field(out, "artist", t ? t->artist : NULL);
    put_field(out, "album", t ? t->album : NULL);
    put_field(out, "file", t ? t->path : NULL);
    buf_printf(out, "position=%d\nduration=%d\n",
               (int)(A.st.busy ? 0 : A.st.state == PLAYER_STOPPED ? A.resume_at : A.st.position),
               (int)(t ? t->duration + 0.5f : 0));
    buf_printf(out, "volume=%d\nmuted=%s\nshuffle=%s\nrepeat=%s\n", A.volume, A.muted ? "yes" : "no",
               A.shuffle ? "on" : "off", repeats[A.repeat]);
    buf_printf(out, "queue=%d\nindex=%d\n", A.queue.n, tl_index(&A.queue, A.current) + 1);
    if (t) buf_printf(out, "plays=%d\nfavourite=%s\n", stats_plays(t->path), stats_liked(t->path) ? "yes" : "no");
    put_field(out, "output", A.output ? A.output : "default");
    put_field(out, "waiting", A.st.absent ? "yes" : "no"); /* for the output */
    if (A.sleep_track) buf_str(out, "sleep=track\n");
    else if (A.sleep_at) buf_printf(out, "sleep=%d\n", app_sleep_minutes());
    else buf_str(out, "sleep=off\n");
}

/* Asked many times a second by a program that draws a visualizer of its own. */
static void levels(int n, buf *out)
{
    float v[128];
    n = CLAMP(n, 1, (int)LEN(v));
    vis_levels(v, n);
    buf_str(out, "levels=");
    for (int i = 0; i < n; i++) buf_printf(out, "%d%c", (int)(v[i] * 100 + 0.5f), i + 1 < n ? ' ' : '\n');
}

static bool execute(const char *cmd, strlist *add, buf *out)
{
    const char *arg = strchr(cmd, ' ');
    size_t len = arg ? (size_t)(arg - cmd) : strlen(cmd);
    arg = arg ? arg + 1 : "";
#define IS(s) (len == sizeof(s) - 1 && !memcmp(cmd, s, len))
    if (IS("add")) {
        if (!path_is_url(arg) && (arg[0] != '/' || access(arg, R_OK))) {
            buf_printf(out, "cannot read %s\n", arg);
            return false;
        }
        strlist_push(add, xstrdup(arg));
        return true;
    }
    if (IS("levels")) { /* nothing changes on the screen */
        levels(atoi(arg), out);
        return true;
    }
    if (add->n) { /* keep the order of "add" and what follows */
        app_add_paths(*add, ADD_APPEND);
        *add = (strlist){0};
    }
    player_get_status(&A.st);
    if (IS("status")) {
        status(out);
    } else if (IS("play") || IS("pause")) {
        app_set_playing(IS("play"));
    } else if (IS("open-list") || IS("play-list")) {
        if (arg[0] == '/' && access(arg, R_OK)) {
            buf_printf(out, "cannot read %s\n", arg);
            return false;
        }
        app_show_list(arg, IS("play-list"));
    } else if (IS("toggle")) {
        app_set_playing(A.st.state != PLAYER_PLAYING && !A.st.busy && !A.st.absent);
    } else if (IS("next")) {
        app_next();
    } else if (IS("previous")) {
        app_prev();
    } else if (IS("stop")) {
        app_stop();
    } else if (IS("select")) {
        select_this();
    } else if (IS("quit")) {
        A.quit = true;
    } else if (IS("seek")) {
        int sign = arg[0] == '+' ? 1 : arg[0] == '-' ? -1 : 0;
        double s;
        if (!parse_time(arg + (sign != 0), &s)) {
            buf_printf(out, "not a time: %s\n", arg);
            return false;
        }
        if (A.st.state == PLAYER_STOPPED) {
            buf_str(out, "nothing is playing\n");
            return false;
        }
        if (sign) app_seek_by(sign * s);
        else app_seek_to(s);
    } else if (IS("volume")) {
        char *end;
        long v = strtol(arg, &end, 10);
        if (end == arg || (*end && strcmp(end, "%")) || v < -100 || v > 100) {
            buf_printf(out, "not a volume from 0 to 100: %s\n", arg);
            return false;
        }
        app_set_volume(arg[0] == '+' || arg[0] == '-' ? A.volume + (int)v : (int)v);
    } else if (IS("sleep")) {
        char *end;
        long v = strtol(arg, &end, 10);
        if (!strcmp(arg, "off")) v = 0;
        else if (!strcmp(arg, "track")) v = SLEEP_AFTER_TRACK;
        else if (end == arg || *end || v < 1 || v > 1440) {
            buf_printf(out, "not a number of minutes, \"track\" or \"off\": %s\n", arg);
            return false;
        }
        app_set_sleep((int)v);
    } else {
        buf_printf(out, "unknown command: %s\n", cmd);
        return false;
    }
#undef IS
    A.dirty = true;
    return true;
}

static void answer(client *c)
{
    buf out = {0};
    strlist add = {0};
    buf_str(&out, "0");
    if (!c->in.n || c->in.p[c->in.n - 1]) buf_add(&c->in, "", 1);
    for (size_t i = 0; i < c->in.n; i += strlen(c->in.p + i) + 1) {
        if (!c->in.p[i]) continue;
        if (!execute(c->in.p + i, &add, &out)) {
            out.p[0] = '1';
            break;
        }
    }
    if (add.n) app_add_paths(add, ADD_APPEND);
    else strlist_free(&add);
    /* The text is far smaller than the buffer of the socket. */
    ssize_t r = send(c->fd, out.p, out.n, MSG_NOSIGNAL | MSG_DONTWAIT);
    (void)r;
    free(out.p);
}

/* ------------------------------------------------------------- server --- */

bool remote_init(void)
{
    struct sockaddr_un a;
    R.path = socket_path(player_name());
    char *dir = path_dir(R.path);
    mkdir_p(dir);
    free(dir);
    char *lock = xasprintf("%s.lock", R.path);
    /* Whoever holds the lock owns the socket; a leftover one is replaced. */
    R.lock_fd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    free(lock);
    if (R.lock_fd >= 0 && flock(R.lock_fd, LOCK_EX | LOCK_NB)) return errno != EWOULDBLOCK;
    if (R.lock_fd < 0 || !address(&a, R.path)) return true;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return true;
    unlink(R.path);
    mode_t old = umask(0177);
    bool ok = bind(fd, (struct sockaddr *)&a, sizeof a) == 0;
    umask(old);
    if (!ok || listen(fd, MAX_CLIENTS)) close(fd);
    else R.fd = fd;
    if (R.fd < 0) return true;
    /* The first player is the selected one until another is chosen. */
    char *name = selected();
    if (!name || !remote_running(name)) select_this();
    free(name);
    return true;
}

static void drop(int i)
{
    close(R.c[i].fd);
    free(R.c[i].in.p);
    R.c[i] = R.c[--R.n];
}

void remote_shutdown(void)
{
    while (R.n) drop(0);
    if (R.fd >= 0) {
        close(R.fd);
        unlink(R.path);
        if (is_selected()) {
            char *path = selected_path();
            unlink(path);
            free(path);
        }
    }
    if (R.lock_fd >= 0) close(R.lock_fd);
    free(R.path);
}

int remote_fds(struct pollfd *p)
{
    if (R.fd < 0) return 0;
    int n = 0;
    p[n++] = (struct pollfd){R.fd, POLLIN, 0};
    for (int i = 0; i < R.n; i++) p[n++] = (struct pollfd){R.c[i].fd, POLLIN, 0};
    return n;
}

void remote_poll(void)
{
    if (R.fd < 0) return;
    for (int fd; (fd = accept4(R.fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) >= 0;) {
        struct ucred who;
        socklen_t n = sizeof who;
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &who, &n) || who.uid != geteuid()) {
            close(fd);
            continue;
        }
        if (R.n == MAX_CLIENTS) drop(0); /* it is stuck, or this would not be full */
        R.c[R.n++] = (client){.fd = fd};
    }
    for (int i = 0; i < R.n; i++) {
        client *c = &R.c[i];
        char chunk[4096];
        ssize_t r;
        while ((r = read(c->fd, chunk, sizeof chunk)) > 0 && c->in.n < MAX_REQUEST) buf_add(&c->in, chunk, (size_t)r);
        if (r < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (r == 0) answer(c); /* the client has finished writing */
        drop(i--);
    }
}

/* ------------------------------------------------------------- client --- */

/* -1 if there is nobody to talk to. */
static int reach(const char *name)
{
    struct sockaddr_un a;
    char *path = socket_path(name);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0 && (!address(&a, path) || connect(fd, (struct sockaddr *)&a, sizeof a))) {
        close(fd);
        fd = -1;
    }
    free(path);
    return fd;
}

bool remote_running(const char *name)
{
    int fd = reach(name);
    if (fd >= 0) close(fd);
    return fd >= 0;
}

static int by_name(const void *a, const void *b)
{
    const char *x = *(char *const *)a, *y = *(char *const *)b;
    int c = natural_cmp(x, y);
    return c ? c : strcmp(x, y);
}

void remote_names(strlist *out)
{
    static const char before[] = APP_NAME "-", after[] = ".sock";
    char *run = run_dir(), *state = dir_state_of(""), *dir = run ? run : path_join(state, "players");
    strlist found = {0};
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));) {
        const char *n = e->d_name;
        size_t len = strlen(n), cut = run ? sizeof before - 1 + sizeof after - 1 : 0;
        if (run && (len <= cut || strncmp(n, before, sizeof before - 1) || strcmp(n + len - (sizeof after - 1), after))) continue;
        char *name = xstrndup(run ? n + sizeof before - 1 : n, len - cut);
        if (player_name_ok(name)) strlist_push(&found, name);
        else free(name);
    }
    if (d) closedir(d);
    if (found.n) qsort(found.v, found.n, sizeof *found.v, by_name);
    if (remote_running("")) strlist_push(out, xstrdup(""));
    for (size_t i = 0; i < found.n; i++) /* a socket can remain of a player that crashed */
        if (remote_running(found.v[i])) strlist_push(out, xstrdup(found.v[i]));
    strlist_free(&found);
    free(dir), free(state);
}

char *remote_pick(void)
{
    strlist names = {0};
    char *want = selected(), *got = NULL;
    remote_names(&names);
    for (size_t i = 0; want && i < names.n; i++)
        if (!strcmp(names.v[i], want)) got = xstrdup(want);
    if (!got) got = xstrdup(names.n ? names.v[0] : "");
    free(want);
    strlist_free(&names);
    return got;
}

char *remote_known_name(const char *name)
{
    char *state = dir_state_of(""), *dir = path_join(state, "players"), *got = NULL;
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));) {
        if (!str_same_fold(e->d_name, name) || (got && strcmp(e->d_name, name))) continue;
        free(got); /* the exact one wins */
        got = xstrdup(e->d_name);
    }
    if (d) closedir(d);
    free(dir), free(state);
    return got ? got : xstrdup(name);
}

/* The answer without the '0' or '1' in front, which is returned. -1: nobody is
 * there, -2: no answer. */
static int ask(const char *name, const strlist *commands, buf *out)
{
    int fd = reach(name);
    struct timeval limit = {5, 0};
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    buf b = {0};
    for (size_t i = 0; i < commands->n; i++) buf_add(&b, commands->v[i], strlen(commands->v[i]) + 1);
    for (size_t at = 0; at < b.n;) {
        ssize_t w = send(fd, b.p + at, b.n - at, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        at += (size_t)w;
    }
    shutdown(fd, SHUT_WR);
    b.n = 0;
    char chunk[4096];
    for (ssize_t r; (r = read(fd, chunk, sizeof chunk)) > 0;) buf_add(&b, chunk, (size_t)r);
    close(fd);
    int code = b.n ? b.p[0] != '0' : -2;
    if (b.n > 1) buf_add(out, b.p + 1, b.n - 1);
    free(b.p);
    return code;
}

int remote_send(const char *name, const strlist *commands)
{
    const char *title = *name ? name : APP_NAME;
    buf out = {0};
    int code = ask(name, commands, &out);
    if (code < 0) fprintf(stderr, code == -1 ? "%s is not running\n" : "%s does not answer\n", title);
    else if (code) fprintf(stderr, "%s: ", title);
    if (out.n) fwrite(out.p, 1, out.n, code ? stderr : stdout);
    free(out.p);
    return code != 0;
}

/* The value of a line key=value, cut out of the text. */
static const char *field(const char *text, const char *key, char *out, size_t size)
{
    size_t n = strlen(key);
    *out = 0;
    for (const char *l = text; l && *l; l = strchr(l, '\n'), l += l != NULL)
        if (!strncmp(l, key, n) && l[n] == '=') snprintf(out, size, "%.*s", (int)strcspn(l + n + 1, "\n"), l + n + 1);
    return out;
}

int remote_list(void)
{
    strlist names = {0}, status = {0};
    remote_names(&names);
    strlist_push(&status, xstrdup("status"));
    char *pick = remote_pick();
    int w = 0;
    for (size_t i = 0; i < names.n; i++) w = MAX(w, str_width(*names.v[i] ? names.v[i] : APP_NAME));
    for (size_t i = 0; i < names.n; i++) {
        const char *title = *names.v[i] ? names.v[i] : APP_NAME;
        char state[32], artist[256], song[256], output[256], volume[16], waiting[8];
        buf b = {0};
        buf_str(&b, "");
        if (ask(names.v[i], &status, &b) == 0) {
            field(b.p, "artist", artist, sizeof artist);
            if (!*field(b.p, "title", song, sizeof song)) snprintf(song, sizeof song, "%s", path_base(field(b.p, "file", song, sizeof song)));
            printf("%c %s%*s  %-7s %3s%%  %s%s", strcmp(pick, names.v[i]) ? ' ' : '*', title, w - str_width(title), "",
                   field(b.p, "state", state, sizeof state), field(b.p, "volume", volume, sizeof volume),
                   field(b.p, "output", output, sizeof output),
                   strcmp(field(b.p, "waiting", waiting, sizeof waiting), "yes") ? "" : " (not connected)");
            if (*song) printf("  %s%s%s", artist, *artist ? " - " : "", song);
            puts("");
        }
        free(b.p);
    }
    if (!names.n) fputs(APP_NAME " is not running\n", stderr);
    int code = names.n ? 0 : 1;
    free(pick);
    strlist_free(&names), strlist_free(&status);
    return code;
}
