#include "sound.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common.h"

#define PATIENCE_MS 3000 /* a sound server that is stuck does not answer */
#define RETRY_MS 10000   /* when nothing has ever answered */

extern char **environ;

/* The default output is another one when headphones are plugged in, so it is
 * always asked by that name. wpctl belongs to PipeWire; pactl knows both. */
static const char get_script[] =
    "LC_ALL=C; export LC_ALL; wpctl get-volume @DEFAULT_AUDIO_SINK@ || {"
    " pactl get-sink-volume @DEFAULT_SINK@ && pactl get-sink-mute @DEFAULT_SINK@; }";
/* $1 is as 0.75 and $2 as 75%, $3 is 1 or 0 for the mute. What is empty stays. */
static const char set_script[] =
    "[ -z \"$1\" ] || wpctl set-volume @DEFAULT_AUDIO_SINK@ \"$1\" || pactl set-sink-volume @DEFAULT_SINK@ \"$2\";"
    "[ -z \"$3\" ] || wpctl set-mute @DEFAULT_AUDIO_SINK@ \"$3\" || pactl set-sink-mute @DEFAULT_SINK@ \"$3\"";

static struct {
    bool on, known, muted;
    int volume;
    int fd; /* a program on its way, if pid is set */
    pid_t pid;
    bool setting;
    int want_volume, want_mute; /* to set when it has ended, or -1 */
    uint64_t since;             /* when the last one was started */
    char answer[1024];
    size_t len;
} S = {.fd = -1, .want_volume = -1, .want_mute = -1};

static bool in_path(const char *name)
{
    const char *p = getenv("PATH");
    char file[4096];
    while (p && *p) {
        size_t n = strcspn(p, ":");
        if (n && snprintf(file, sizeof file, "%.*s/%s", (int)n, p, name) < (int)sizeof file && !access(file, X_OK))
            return true;
        p += n + (p[n] == ':');
    }
    return false;
}

static void finish(bool stop)
{
    if (!S.pid) return;
    if (stop) kill(-S.pid, SIGKILL);
    close(S.fd);
    S.fd = -1;
    /* Its output has ended, so it ends at once too. */
    while (waitpid(S.pid, NULL, 0) < 0 && errno == EINTR) {}
    S.pid = 0;
}

/* Sets what is wanted, or asks how it is. */
static void start(void)
{
    char part[16] = "", cent[16] = "", mute[4] = "";
    if (S.want_volume >= 0) {
        snprintf(part, sizeof part, "%d.%02d", S.want_volume / 100, S.want_volume % 100);
        snprintf(cent, sizeof cent, "%d%%", S.want_volume);
    }
    if (S.want_mute >= 0) snprintf(mute, sizeof mute, "%d", S.want_mute != 0);
    S.setting = *part || *mute;
    S.want_volume = S.want_mute = -1;
    S.since = now_ns();
    S.len = 0;

    int p[2];
    if (pipe2(p, O_CLOEXEC)) return;
    posix_spawn_file_actions_t files;
    posix_spawnattr_t attr;
    sigset_t none, all;
    sigemptyset(&none);
    sigfillset(&all);
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&files, p[1], 1);
    posix_spawn_file_actions_addopen(&files, 2, "/dev/null", O_WRONLY, 0);
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setsigdefault(&attr, &all);
    char sh[] = "sh", c[] = "-c", script[sizeof set_script + sizeof get_script];
    snprintf(script, sizeof script, "%s", S.setting ? set_script : get_script);
    char *argv[] = {sh, c, script, sh, part, cent, mute, NULL};
    int bad = posix_spawn(&S.pid, "/bin/sh", &files, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&files);
    close(p[1]);
    if (bad) {
        S.pid = 0;
        close(p[0]);
        return;
    }
    S.fd = p[0];
    fcntl(S.fd, F_SETFL, O_NONBLOCK);
}

/* "Volume: 0.70 [MUTED]" from wpctl. From pactl "Volume: front-left: 45875 /  70% /
 * -9.29 dB, front-right: ..." and "Mute: no"; the loudest channel is the volume. */
static void read_answer(void)
{
    const char *s = strstr(S.answer, "Volume: ");
    int v = -1;
    if (!s) return; /* what was known stays */
    s += 8;
    if (*s >= '0' && *s <= '9') {
        char *dot; /* not strtod, which follows the language */
        long whole = strtol(s, &dot, 10);
        v = (int)CLAMP(whole, 0L, 9L) * 100;
        if (*dot == '.' && dot[1] >= '0' && dot[1] <= '9')
            v += (dot[1] - '0') * 10 + (dot[2] >= '0' && dot[2] <= '9' ? dot[2] - '0' : 0);
    } else {
        for (const char *p = s; (p = strchr(p, '%')); p++) {
            const char *n = p;
            while (n > s && n[-1] >= '0' && n[-1] <= '9') n--;
            if (n == p) continue;
            long one = strtol(n, NULL, 10);
            v = MAX(v, (int)CLAMP(one, 0L, 999L));
        }
    }
    if (v < 0) return;
    S.known = true;
    S.volume = v;
    S.muted = strstr(S.answer, "[MUTED]") || strstr(S.answer, "Mute: yes");
}

void sound_init(void)
{
    S.on = in_path("wpctl") || in_path("pactl");
    if (S.on) start();
}

void sound_quit(void)
{
    /* What was just set must still arrive, but nothing may keep the program open. */
    for (int i = 0; i < 50 && S.pid && (S.setting || S.want_volume >= 0 || S.want_mute >= 0); i++) {
        usleep(10000);
        sound_poll(1000000);
    }
    finish(true);
    S.on = S.known = false;
}

bool sound_get(int *volume, bool *muted)
{
    if (!S.known) return false;
    *volume = S.volume;
    *muted = S.muted;
    return true;
}

void sound_set(int volume, bool muted)
{
    if (!S.known) return;
    if (volume != S.volume) S.want_volume = volume;
    if (muted != S.muted) S.want_mute = muted;
    S.volume = volume;
    S.muted = muted;
    if (!S.pid && (S.want_volume >= 0 || S.want_mute >= 0)) start();
}

int sound_fd(void) { return S.fd; }

static int wait_ms(int every_ms)
{
    return S.pid ? PATIENCE_MS : S.known ? every_ms : RETRY_MS;
}

void sound_poll(int every_ms)
{
    if (!S.on) return;
    if (S.pid) {
        char part[256];
        ssize_t n;
        while ((n = read(S.fd, part, sizeof part)) > 0) {
            size_t fits = MIN((size_t)n, sizeof S.answer - 1 - S.len);
            memcpy(S.answer + S.len, part, fits);
            S.len += fits;
        }
        if (n == 0) {
            S.answer[S.len] = 0;
            finish(false);
            bool more = S.want_volume >= 0 || S.want_mute >= 0;
            if (!S.setting && !more) read_answer(); /* otherwise it is older than what was set */
            if (more) start();
            return;
        }
    }
    if (now_ns() - S.since < (uint64_t)wait_ms(every_ms) * 1000000) return;
    if (S.pid) finish(true);
    else start();
}

int sound_timeout(int every_ms)
{
    if (!S.on) return -1;
    uint64_t gone = (now_ns() - S.since) / 1000000, wait = (uint64_t)wait_ms(every_ms);
    return gone < wait ? (int)(wait - gone) + 1 : 0;
}
