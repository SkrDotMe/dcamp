#include "remote.h"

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

static char *socket_path(void)
{
    const char *run = getenv("XDG_RUNTIME_DIR");
    if (run && run[0] == '/' && path_is_dir(run)) return path_join(run, APP_NAME ".sock");
    char *dir = dir_state(), *p = path_join(dir, "socket");
    mkdir_p(dir);
    free(dir);
    return p;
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
    } else if (IS("toggle")) {
        app_set_playing(A.st.state != PLAYER_PLAYING && !A.st.busy);
    } else if (IS("next")) {
        app_next();
    } else if (IS("previous")) {
        app_prev();
    } else if (IS("stop")) {
        app_stop();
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

void remote_init(void)
{
    struct sockaddr_un a;
    R.path = socket_path();
    char *lock = xasprintf("%s.lock", R.path);
    /* Whoever holds the lock owns the socket; a leftover one is replaced. */
    R.lock_fd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    free(lock);
    if (R.lock_fd < 0 || flock(R.lock_fd, LOCK_EX | LOCK_NB) || !address(&a, R.path)) return;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return;
    unlink(R.path);
    mode_t old = umask(0177);
    bool ok = bind(fd, (struct sockaddr *)&a, sizeof a) == 0;
    umask(old);
    if (!ok || listen(fd, MAX_CLIENTS)) close(fd);
    else R.fd = fd;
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

int remote_send(const strlist *commands)
{
    struct sockaddr_un a;
    char *path = socket_path();
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct timeval limit = {5, 0};
    bool ok = fd >= 0 && address(&a, path) && connect(fd, (struct sockaddr *)&a, sizeof a) == 0;
    free(path);
    if (!ok) {
        fputs(APP_NAME " is not running\n", stderr);
        if (fd >= 0) close(fd);
        return 1;
    }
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
    int code = 1;
    if (!b.n) {
        fputs(APP_NAME " does not answer\n", stderr);
    } else {
        code = b.p[0] != '0';
        if (code) fputs(APP_NAME ": ", stderr);
        fwrite(b.p + 1, 1, b.n - 1, code ? stderr : stdout);
    }
    free(b.p);
    return code;
}
