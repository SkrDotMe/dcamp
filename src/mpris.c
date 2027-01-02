#include "mpris.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "app.h"
#include "dbus.h"

#define OBJECT "/org/mpris/MediaPlayer2"
#define ROOT_IFACE "org.mpris.MediaPlayer2"
#define PLAYER_IFACE "org.mpris.MediaPlayer2.Player"
#define PROPS_IFACE "org.freedesktop.DBus.Properties"
#define BUS "org.freedesktop.DBus"
#define TRACK_PATH "/org/" APP_NAME "/track/"
#define MAX_BACKLOG ((size_t)4 << 20) /* unsent bytes after which we give up */

/* What was last announced. */
typedef struct {
    const char *state, *loop; /* compared by address, they are constants */
    bool shuffle, can_go, can_seek;
    int volume;
    uint32_t track;
    unsigned tags;
    int64_t length;
} announcement;

static struct {
    int fd;
    buf in, out;
    uint32_t serial, name_request;
    announcement told;
    unsigned told_jumps;
    bool ready; /* the name is ours */
} M = {.fd = -1};

/* ---------------------------------------------------------- connection --- */

static void disconnect(void)
{
    if (M.fd >= 0) close(M.fd);
    M.fd = -1;
    free(M.in.p);
    free(M.out.p);
    M.in = M.out = (buf){0};
}

static void flush_out(void)
{
    size_t at = 0;
    while (M.fd >= 0 && at < M.out.n) {
        ssize_t w = send(M.fd, M.out.p + at, M.out.n - at, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && errno == EAGAIN) break;
        if (w <= 0) {
            disconnect();
            return;
        }
        at += (size_t)w;
    }
    if (at) memmove(M.out.p, M.out.p + at, M.out.n - at);
    M.out.n -= at;
    if (M.out.n > MAX_BACKLOG) disconnect();
}

/* Queues a message and releases its body. Returns the serial number. */
static uint32_t post(dbus_header h, buf *body)
{
    h.serial = ++M.serial;
    dbus_put_message(&M.out, &h, body);
    if (body) free(body->p);
    return h.serial;
}

static void request_name(const char *name)
{
    buf b = {0};
    dbus_put_string(&b, name);
    dbus_put_u32(&b, 4); /* do not queue for it */
    dbus_header h = {.type = DBUS_CALL, .destination = BUS, .path = "/org/freedesktop/DBus", .interface = BUS,
                     .member = "RequestName", .signature = "su"};
    M.name_request = post(h, &b);
}

static void reply(const dbus_header *to, const char *signature, buf *body)
{
    if (to->flags & DBUS_NO_REPLY) {
        if (body) free(body->p);
        return;
    }
    dbus_header h = {.type = DBUS_RETURN, .flags = DBUS_NO_REPLY, .reply_to = to->serial,
                     .destination = to->sender, .signature = signature};
    post(h, body);
}

static void reply_error(const dbus_header *to, const char *name, const char *text)
{
    if (to->flags & DBUS_NO_REPLY) return;
    char full[96];
    buf b = {0};
    snprintf(full, sizeof full, "org.freedesktop.DBus.Error.%s", name);
    dbus_put_string(&b, text);
    dbus_header h = {.type = DBUS_ERROR, .flags = DBUS_NO_REPLY, .reply_to = to->serial, .error = full,
                     .destination = to->sender, .signature = "s"};
    post(h, &b);
}

/* -------------------------------------------------------------- values --- */

static void put_text(buf *b, const char *s)
{
    dbus_put_signature(b, "s");
    dbus_put_string(b, s);
}

static void put_flag(buf *b, bool v)
{
    dbus_put_signature(b, "b");
    dbus_put_bool(b, v);
}

static void put_number(buf *b, double v)
{
    dbus_put_signature(b, "d");
    dbus_put_double(b, v);
}

static void put_list(buf *b, const char *const *v, size_t n)
{
    dbus_put_signature(b, "as");
    dbus_array a = dbus_array_begin(b, 4);
    for (size_t i = 0; i < n; i++) dbus_put_string(b, v[i]);
    dbus_array_end(b, a);
}

static void put_key(buf *b, const char *key)
{
    dbus_align(b, 8);
    dbus_put_string(b, key);
}

static char *file_uri(const char *path)
{
    buf b = {0};
    buf_str(&b, "file://");
    for (const char *c = path; *c; c++) {
        bool plain = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
                     strchr("/-._~", *c);
        if (plain) buf_add(&b, c, 1);
        else buf_printf(&b, "%%%02X", (unsigned)(unsigned char)*c);
    }
    return b.p;
}

static void track_path(char *out, size_t n, const track *t) { snprintf(out, n, TRACK_PATH "%u", t->id); }

static int64_t track_length(void) /* microseconds */
{
    if (!A.current) return 0;
    bool audible = A.st.duration > 0 && A.st.id == A.current->id;
    return (int64_t)((audible ? A.st.duration : (double)A.current->duration) * 1e6);
}

static void put_metadata(buf *b)
{
    dbus_put_signature(b, "a{sv}");
    dbus_array a = dbus_array_begin(b, 8);
    const track *t = A.current;
    if (t) {
        char id[64], label[1024];
        track_path(id, sizeof id, t);
        put_key(b, "mpris:trackid");
        dbus_put_signature(b, "o");
        dbus_put_string(b, id);
        if (track_length() > 0) {
            put_key(b, "mpris:length");
            dbus_put_signature(b, "x");
            dbus_put_i64(b, track_length());
        }
        bool song = app_on_air() && A.st.title[0];
        track_label(t, label, sizeof label);
        put_key(b, "xesam:title");
        put_text(b, song ? A.st.title : t->title ? t->title : label);
        if (song) { /* the closest thing to a field for the station */
            put_key(b, "xesam:album");
            put_text(b, label);
        }
        if (t->artist) {
            const char *one[] = {t->artist};
            put_key(b, "xesam:artist");
            put_list(b, one, 1);
        }
        if (t->album) {
            put_key(b, "xesam:album");
            put_text(b, t->album);
        }
        if (t->number > 0) {
            put_key(b, "xesam:trackNumber");
            dbus_put_signature(b, "i");
            dbus_put_u32(b, (uint32_t)t->number);
        }
        char *uri = path_is_url(t->path) ? xstrdup(t->path) : file_uri(t->path);
        put_key(b, "xesam:url");
        put_text(b, uri);
        free(uri);
    }
    dbus_array_end(b, a);
}

/* ---------------------------------------------------------- properties --- */

static const char *playback_status(void)
{
    if (A.st.busy || A.st.state == PLAYER_PLAYING) return "Playing";
    return A.st.state == PLAYER_PAUSED ? "Paused" : "Stopped";
}

static const char *loop_status(void)
{
    return A.repeat == REPEAT_ONE ? "Track" : A.repeat == REPEAT_ALL ? "Playlist" : "None";
}

static bool can_go(void) { return A.queue.n > 0; }
static bool can_seek(void) { return A.st.state != PLAYER_STOPPED && !app_on_air(); }

static const char *const root_props[] = {
    "CanQuit", "CanRaise", "HasTrackList", "Identity", "SupportedUriSchemes", "SupportedMimeTypes",
};
static const char *const player_props[] = {
    "PlaybackStatus", "LoopStatus", "Rate",      "Shuffle",       "Metadata", "Volume",  "Position",   "MinimumRate",
    "MaximumRate",    "CanGoNext",  "CanGoPrevious", "CanPlay",   "CanPause", "CanSeek", "CanControl",
};

/* Appends the property as a variant. Returns false if there is none. */
static bool put_property(buf *b, const char *iface, const char *name)
{
    static const char *const schemes[] = {"file", "http", "https"};
    static const char *const types[] = {"audio/mpeg", "audio/ogg",   "audio/opus", "audio/vorbis",
                                        "audio/flac", "audio/x-wav", "audio/x-aiff"};
#define IS(s) (!strcmp(name, s))
    if (!strcmp(iface, ROOT_IFACE)) {
        if (IS("CanQuit")) put_flag(b, true);
        else if (IS("CanRaise") || IS("HasTrackList")) put_flag(b, false);
        else if (IS("Identity")) {
            char who[MAX_PLAYER_NAME + 20];
            snprintf(who, sizeof who, *player_name() ? APP_NAME " (%s)" : APP_NAME "%s", player_name());
            put_text(b, who);
        }
        else if (IS("SupportedUriSchemes")) put_list(b, schemes, LEN(schemes));
        else if (IS("SupportedMimeTypes")) put_list(b, types, LEN(types));
        else return false;
        return true;
    }
    if (strcmp(iface, PLAYER_IFACE)) return false;
    if (IS("PlaybackStatus")) {
        put_text(b, playback_status());
    } else if (IS("LoopStatus")) {
        put_text(b, loop_status());
    } else if (IS("Rate") || IS("MinimumRate") || IS("MaximumRate")) {
        put_number(b, 1.0);
    } else if (IS("Shuffle")) {
        put_flag(b, A.shuffle);
    } else if (IS("Metadata")) {
        put_metadata(b);
    } else if (IS("Volume")) {
        put_number(b, A.muted ? 0.0 : A.volume / 100.0);
    } else if (IS("Position")) {
        dbus_put_signature(b, "x");
        dbus_put_i64(b, (int64_t)((A.st.state == PLAYER_STOPPED ? A.resume_at : A.st.position) * 1e6));
    } else if (IS("CanGoNext") || IS("CanGoPrevious") || IS("CanPlay") || IS("CanPause")) {
        put_flag(b, can_go());
    } else if (IS("CanSeek")) {
        put_flag(b, can_seek());
    } else if (IS("CanControl")) {
        put_flag(b, true);
    } else {
        return false;
    }
#undef IS
    return true;
}

static void get_all(const dbus_header *h, const char *iface)
{
    bool root = !strcmp(iface, ROOT_IFACE), player = !strcmp(iface, PLAYER_IFACE);
    const char *const *names = root ? root_props : player_props;
    size_t n = root ? LEN(root_props) : player ? LEN(player_props) : 0;
    buf b = {0};
    dbus_array a = dbus_array_begin(&b, 8);
    for (size_t i = 0; i < n; i++) {
        put_key(&b, names[i]);
        put_property(&b, iface, names[i]);
    }
    dbus_array_end(&b, a);
    reply(h, "a{sv}", &b);
}

static void set_property(const dbus_header *h, dbus_reader *r, const char *iface, const char *name)
{
    const char *type = dbus_get_signature(r);
    bool known = !strcmp(iface, PLAYER_IFACE);
    if (known && !strcmp(name, "Volume") && !strcmp(type, "d")) {
        double v = dbus_get_double(r);
        if (!r->bad && isfinite(v)) app_set_volume((int)(CLAMP(v, 0.0, 1.0) * 100 + 0.5));
    } else if (known && !strcmp(name, "Shuffle") && !strcmp(type, "b")) {
        bool on = dbus_get_u32(r) != 0;
        if (!r->bad && on != A.shuffle) app_set_shuffle(on);
    } else if (known && !strcmp(name, "LoopStatus") && !strcmp(type, "s")) {
        const char *s = dbus_get_string(r);
        if (!strcmp(s, "None")) app_set_repeat(REPEAT_OFF);
        else if (!strcmp(s, "Playlist")) app_set_repeat(REPEAT_ALL);
        else if (!strcmp(s, "Track")) app_set_repeat(REPEAT_ONE);
    } else if (!known || strcmp(name, "Rate")) { /* only the rate 1.0 exists, so setting it does nothing */
        reply_error(h, "PropertyReadOnly", "The property cannot be changed to this value");
        return;
    }
    reply(h, NULL, NULL);
}

/* ------------------------------------------------------------- methods --- */

#define IN(type) "<arg type=\"" type "\" direction=\"in\"/>"
#define OUT(type) "<arg type=\"" type "\" direction=\"out\"/>"
#define RO(name, type) "<property name=\"" name "\" type=\"" type "\" access=\"read\"/>"
#define RW(name, type) "<property name=\"" name "\" type=\"" type "\" access=\"readwrite\"/>"
static const char introspection[] =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
    "<node>\n"
    "<interface name=\"" PROPS_IFACE "\">"
    "<method name=\"Get\">" IN("s") IN("s") OUT("v") "</method>"
    "<method name=\"GetAll\">" IN("s") OUT("a{sv}") "</method>"
    "<method name=\"Set\">" IN("s") IN("s") IN("v") "</method>"
    "<signal name=\"PropertiesChanged\"><arg type=\"s\"/><arg type=\"a{sv}\"/><arg type=\"as\"/></signal>"
    "</interface>\n"
    "<interface name=\"" ROOT_IFACE "\">"
    "<method name=\"Raise\"/><method name=\"Quit\"/>"
    RO("CanQuit", "b") RO("CanRaise", "b") RO("HasTrackList", "b") RO("Identity", "s")
    RO("SupportedUriSchemes", "as") RO("SupportedMimeTypes", "as")
    "</interface>\n"
    "<interface name=\"" PLAYER_IFACE "\">"
    "<method name=\"Next\"/><method name=\"Previous\"/><method name=\"Pause\"/><method name=\"PlayPause\"/>"
    "<method name=\"Stop\"/><method name=\"Play\"/>"
    "<method name=\"Seek\">" IN("x") "</method>"
    "<method name=\"SetPosition\">" IN("o") IN("x") "</method>"
    "<method name=\"OpenUri\">" IN("s") "</method>"
    "<signal name=\"Seeked\"><arg type=\"x\"/></signal>"
    RO("PlaybackStatus", "s") RW("LoopStatus", "s") RW("Rate", "d") RW("Shuffle", "b") RO("Metadata", "a{sv}")
    RW("Volume", "d") RO("Position", "x") RO("MinimumRate", "d") RO("MaximumRate", "d")
    RO("CanGoNext", "b") RO("CanGoPrevious", "b") RO("CanPlay", "b") RO("CanPause", "b") RO("CanSeek", "b")
    RO("CanControl", "b")
    "</interface>\n</node>\n";

static bool open_uri(const char *uri)
{
    if (path_is_url(uri)) {
        app_open_path(uri);
        return true;
    }
    if (strncmp(uri, "file://", 7)) return false;
    char *path = xstrdup(uri + 7);
    percent_decode(path);
    bool ok = path[0] == '/' && access(path, R_OK) == 0;
    if (ok) {
        strlist l = {0};
        strlist_push(&l, path);
        app_add_paths(l, ADD_PLAY);
    } else {
        free(path);
    }
    return ok;
}

/* Returns false if the player interface has no such method. */
static bool player_method(const dbus_header *h, dbus_reader *r, const char *member)
{
#define IS(s) (!strcmp(member, s))
    if (IS("Next")) {
        app_next();
    } else if (IS("Previous")) {
        app_prev();
    } else if (IS("Play")) {
        app_set_playing(true);
    } else if (IS("Pause")) {
        app_set_playing(false);
    } else if (IS("PlayPause")) {
        app_set_playing(strcmp(playback_status(), "Playing") != 0);
    } else if (IS("Stop")) {
        app_stop();
    } else if (IS("Seek")) {
        double s = (double)dbus_get_i64(r) / 1e6;
        if (!r->bad) app_seek_by(s);
    } else if (IS("SetPosition")) {
        char id[64] = "";
        const char *want = dbus_get_string(r);
        int64_t at = dbus_get_i64(r);
        if (A.current) track_path(id, sizeof id, A.current);
        /* Requests that were meant for an earlier track are ignored. */
        if (!r->bad && !strcmp(want, id) && at >= 0 && at <= track_length()) app_seek_to((double)at / 1e6);
    } else if (IS("OpenUri")) {
        if (!open_uri(dbus_get_string(r))) {
            reply_error(h, "InvalidArgs", "Only readable local files and http addresses are supported");
            return true;
        }
    } else {
        return false;
    }
#undef IS
    reply(h, NULL, NULL);
    return true;
}

/* Leads browsers of the object tree to the only object. */
static bool introspect_parent(const dbus_header *h)
{
    size_t n = h->path ? strlen(h->path) : 0;
    if (!n || (n > 1 && (strncmp(OBJECT, h->path, n) || OBJECT[n] != '/'))) return false;
    const char *child = OBJECT + (n == 1 ? 1 : n + 1);
    char xml[64];
    buf b = {0};
    snprintf(xml, sizeof xml, "<node><node name=\"%.*s\"/></node>", (int)strcspn(child, "/"), child);
    dbus_put_string(&b, xml);
    reply(h, "s", &b);
    return true;
}

static void handle_call(const dbus_header *h, dbus_reader *r)
{
    const char *iface = h->interface ? h->interface : "", *member = h->member ? h->member : "";
    bool introspect = !strcmp(iface, "org.freedesktop.DBus.Introspectable") && !strcmp(member, "Introspect");
    bool props = !strcmp(iface, PROPS_IFACE), root = !*iface || !strcmp(iface, ROOT_IFACE);
    if (!strcmp(iface, "org.freedesktop.DBus.Peer") && !strcmp(member, "Ping")) {
        reply(h, NULL, NULL);
    } else if (!h->path || strcmp(h->path, OBJECT)) {
        if (!introspect || !introspect_parent(h)) reply_error(h, "UnknownObject", "No such object");
    } else if (introspect) {
        buf b = {0};
        dbus_put_string(&b, introspection);
        reply(h, "s", &b);
    } else if (props && !strcmp(member, "GetAll")) {
        const char *of = dbus_get_string(r);
        if (r->bad) reply_error(h, "InvalidArgs", "Expected an interface name");
        else get_all(h, of);
    } else if (props && (!strcmp(member, "Get") || !strcmp(member, "Set"))) {
        const char *of = dbus_get_string(r), *name = dbus_get_string(r);
        buf b = {0};
        if (r->bad) {
            reply_error(h, "InvalidArgs", "Expected an interface and a property name");
        } else if (!put_property(&b, of, name)) {
            reply_error(h, "UnknownProperty", "No such property");
        } else if (!strcmp(member, "Get")) {
            reply(h, "v", &b);
            return;
        } else {
            set_property(h, r, of, name);
        }
        free(b.p);
    } else if (root && !strcmp(member, "Quit")) {
        A.quit = true;
        reply(h, NULL, NULL);
    } else if (root && !strcmp(member, "Raise")) {
        reply(h, NULL, NULL);
    } else if ((*iface && strcmp(iface, PLAYER_IFACE)) || !player_method(h, r, member)) {
        reply_error(h, "UnknownMethod", "No such method");
    }
}

static void handle(const dbus_header *h, dbus_reader *r)
{
    if (h->type == DBUS_CALL) {
        player_get_status(&A.st);
        handle_call(h, r);
        A.dirty = true;
    } else if (h->type == DBUS_RETURN && M.name_request && h->reply_to == M.name_request) {
        M.name_request = 0;
        if (dbus_get_u32(r) == 1) {
            M.ready = true;
        } else { /* another instance has the plain name */
            char name[96];
            snprintf(name, sizeof name, ROOT_IFACE "." APP_NAME ".instance%d", (int)getpid());
            request_name(name);
        }
    }
}

/* ----------------------------------------------------------- interface --- */

void mpris_init(void)
{
    M.fd = dbus_connect_session();
    if (M.fd < 0) return;
    dbus_header hello = {.type = DBUS_CALL, .destination = BUS, .path = "/org/freedesktop/DBus", .interface = BUS,
                         .member = "Hello"};
    post(hello, NULL);
    /* playerctl -p dcamp.Anna; other names cannot be a part of this one. */
    const char *name = player_name();
    bool plain = *name && !(*name >= '0' && *name <= '9');
    for (const char *c = name; *c; c++)
        plain &= (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '_';
    char full[128];
    if (plain) snprintf(full, sizeof full, ROOT_IFACE "." APP_NAME ".%s", name);
    else if (*name) snprintf(full, sizeof full, ROOT_IFACE "." APP_NAME ".instance%d", (int)getpid());
    else snprintf(full, sizeof full, ROOT_IFACE "." APP_NAME);
    request_name(full);
    flush_out();
}

void mpris_shutdown(void)
{
    flush_out(); /* the answer to "Quit" */
    disconnect();
}

int mpris_fds(struct pollfd *p)
{
    if (M.fd < 0) return 0;
    *p = (struct pollfd){M.fd, (short)(POLLIN | (M.out.n ? POLLOUT : 0)), 0};
    return 1;
}

void mpris_poll(void)
{
    char chunk[8192];
    bool gone = false;
    while (M.fd >= 0 && M.in.n <= DBUS_MAX_MESSAGE) {
        ssize_t r = recv(M.fd, chunk, sizeof chunk, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            gone = r == 0 || errno != EAGAIN;
            break;
        }
        buf_add(&M.in, chunk, (size_t)r);
    }
    size_t at = 0;
    while (M.in.n > at) {
        const uint8_t *p = (const uint8_t *)M.in.p + at;
        size_t size = dbus_message_size(p, M.in.n - at);
        if (size == SIZE_MAX) {
            gone = true;
            break;
        }
        if (!size || size > M.in.n - at) break;
        dbus_header h;
        dbus_reader body;
        if (dbus_parse(p, size, &h, &body)) handle(&h, &body);
        at += size;
    }
    if (at) memmove(M.in.p, M.in.p + at, M.in.n - at);
    M.in.n -= at;
    flush_out();
    if (gone) disconnect();
}

void mpris_update(void)
{
    if (M.fd < 0 || !M.ready) return;
    announcement now = {
        .state = playback_status(),
        .loop = loop_status(),
        .shuffle = A.shuffle,
        .can_go = can_go(),
        .can_seek = can_seek(),
        .volume = A.muted ? 0 : A.volume,
        .track = A.current ? A.current->id : 0,
        .tags = A.tags_version,
        .length = track_length(),
    };
    const announcement *old = &M.told;
    const char *changed[10];
    int n = 0;
    if (now.state != old->state) changed[n++] = "PlaybackStatus";
    if (now.loop != old->loop) changed[n++] = "LoopStatus";
    if (now.shuffle != old->shuffle) changed[n++] = "Shuffle";
    if (now.volume != old->volume) changed[n++] = "Volume";
    if (now.track != old->track || now.tags != old->tags || now.length != old->length) changed[n++] = "Metadata";
    if (now.can_seek != old->can_seek) changed[n++] = "CanSeek";
    if (now.can_go != old->can_go) {
        changed[n++] = "CanGoNext";
        changed[n++] = "CanGoPrevious";
        changed[n++] = "CanPlay";
        changed[n++] = "CanPause";
    }
    if (n) {
        buf b = {0};
        dbus_put_string(&b, PLAYER_IFACE);
        dbus_array a = dbus_array_begin(&b, 8);
        for (int i = 0; i < n; i++) {
            put_key(&b, changed[i]);
            put_property(&b, PLAYER_IFACE, changed[i]);
        }
        dbus_array_end(&b, a);
        dbus_array_end(&b, dbus_array_begin(&b, 4)); /* nothing is merely invalidated */
        dbus_header h = {.type = DBUS_SIGNAL, .flags = DBUS_NO_REPLY, .path = OBJECT, .interface = PROPS_IFACE,
                         .member = "PropertiesChanged", .signature = "sa{sv}as"};
        post(h, &b);
        M.told = now;
    }
    if (A.jumps != M.told_jumps && !A.st.busy) {
        buf b = {0};
        dbus_put_i64(&b, (int64_t)(A.st.position * 1e6));
        dbus_header h = {.type = DBUS_SIGNAL, .flags = DBUS_NO_REPLY, .path = OBJECT, .interface = PLAYER_IFACE,
                         .member = "Seeked", .signature = "x"};
        post(h, &b);
        M.told_jumps = A.jumps;
    }
    flush_out();
}
