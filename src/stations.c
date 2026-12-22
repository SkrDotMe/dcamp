#include "stations.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "stream.h"

#ifndef STATIONS_SERVER
#define STATIONS_SERVER NULL
#endif

#define MAX_ANSWER (8u << 20)
#define ANSWER_NS 20000000000u
#define MAX_WORDS 8

const char *stations_server = STATIONS_SERVER;

/* The first name leads to all servers of the directory; the others help if
 * that one is out of order. */
static const char *const servers[] = {
    "https://all.api.radio-browser.info",
    "https://de1.api.radio-browser.info",
    "https://fi1.api.radio-browser.info",
};

static struct {
    pthread_mutex_t mx;
    pthread_t thread;
    bool running; /* UI thread only: the thread has not been joined */
    bool ready;
    station_list result;
    int cancel_fd, event_fd;
} S = {.mx = PTHREAD_MUTEX_INITIALIZER, .cancel_fd = -1, .event_fd = -1};

/* ----------------------------------------------------------- countries --- */

/* Code, then the names: English first, in small letters. */
static const char *const countries[] = {
    "AE united arab emirates|emirates|uae|الإمارات",
    "AF afghanistan|افغانستان",
    "AL albania|shqipëria|shqiperia",
    "AM armenia|հայաստան",
    "AR argentina",
    "AT austria|österreich|oesterreich",
    "AU australia",
    "AZ azerbaijan|azərbaycan",
    "BA bosnia and herzegovina|bosnia|bosna i hercegovina|bosna",
    "BD bangladesh|বাংলাদেশ",
    "BE belgium|belgië|belgie|belgique",
    "BG bulgaria|българия",
    "BO bolivia",
    "BR brazil|brasil",
    "BY belarus|беларусь",
    "CA canada",
    "CH switzerland|schweiz|suisse|svizzera",
    "CL chile",
    "CN china|中国",
    "CO colombia",
    "CR costa rica",
    "CU cuba",
    "CY cyprus|κύπρος|kıbrıs",
    "CZ czechia|czech republic|česko|cesko|česká republika",
    "DE germany|deutschland",
    "DK denmark|danmark",
    "DO dominican republic|república dominicana",
    "DZ algeria|algérie|algerie|الجزائر",
    "EC ecuador",
    "EE estonia|eesti",
    "EG egypt|مصر",
    "ES spain|españa|espana",
    "FI finland|suomi",
    "FO faroe islands|føroyar",
    "FR france",
    "GB united kingdom|great britain|britain|england|scotland|wales|uk",
    "GE georgia|საქართველო",
    "GH ghana",
    "GL greenland|kalaallit nunaat",
    "GR greece|ελλάδα|hellas",
    "GT guatemala",
    "HK hong kong|香港",
    "HN honduras",
    "HR croatia|hrvatska",
    "HT haiti|haïti",
    "HU hungary|magyarország",
    "ID indonesia",
    "IE ireland|éire",
    "IL israel|ישראל",
    "IN india|भारत",
    "IQ iraq|العراق",
    "IR iran|ایران",
    "IS iceland|ísland",
    "IT italy|italia",
    "JM jamaica",
    "JP japan|日本",
    "KE kenya",
    "KR south korea|korea|대한민국|한국",
    "KW kuwait|الكويت",
    "KZ kazakhstan|қазақстан",
    "LB lebanon|liban|لبنان",
    "LK sri lanka",
    "LT lithuania|lietuva",
    "LU luxembourg|lëtzebuerg|luxemburg",
    "LV latvia|latvija",
    "MA morocco|maroc|المغرب",
    "MD moldova",
    "ME montenegro|crna gora",
    "MK north macedonia|macedonia|македонија",
    "MT malta",
    "MX mexico|méxico",
    "MY malaysia",
    "NG nigeria",
    "NI nicaragua",
    "NL netherlands|the netherlands|nederland|holland",
    "NO norway|norge|noreg",
    "NP nepal|नेपाल",
    "NZ new zealand|aotearoa",
    "PA panama|panamá",
    "PE peru|perú",
    "PH philippines|pilipinas",
    "PK pakistan|پاکستان",
    "PL poland|polska",
    "PR puerto rico",
    "PT portugal",
    "PY paraguay",
    "RO romania|românia",
    "RS serbia|srbija|србија",
    "RU russia|россия",
    "SA saudi arabia|السعودية",
    "SE sweden|sverige",
    "SG singapore",
    "SI slovenia|slovenija",
    "SK slovakia|slovensko",
    "SN senegal|sénégal",
    "SV el salvador",
    "TH thailand|ไทย",
    "TN tunisia|tunisie|تونس",
    "TR turkey|türkiye|turkiye",
    "TW taiwan|台灣",
    "UA ukraine|україна",
    "UG uganda",
    "US united states|united states of america|usa|america",
    "UY uruguay",
    "VE venezuela",
    "VN vietnam|việt nam",
    "ZA south africa|suid-afrika",
};

static const char *find_code(const char *code, size_t n)
{
    static _Thread_local char out[3];
    for (size_t i = 0; n == 2 && i < LEN(countries); i++)
        if (!strncasecmp(countries[i], code, 2)) {
            snprintf(out, sizeof out, "%.2s", countries[i]);
            return out;
        }
    return NULL;
}

const char *stations_country_name(const char *code)
{
    static _Thread_local char out[48];
    out[0] = 0;
    for (size_t i = 0; i < LEN(countries) && strlen(code) == 2; i++) {
        if (strncasecmp(countries[i], code, 2)) continue;
        const char *name = countries[i] + 3;
        snprintf(out, sizeof out, "%.*s", (int)strcspn(name, "|"), name);
        for (char *c = out; *c; c++)
            if (c == out || (c[-1] == ' ' && strncmp(c, "and ", 4) && strncmp(c, "of ", 3))) *c = (char)toupper((unsigned char)*c);
        break;
    }
    return out;
}

const char *stations_home(void)
{
    static const char *const vars[] = {"LC_ALL", "LC_ADDRESS", "LANG"};
    for (size_t i = 0; i < LEN(vars); i++) {
        const char *v = getenv(vars[i]); /* such as fi_FI.UTF-8 */
        if (!v || !*v) continue;
        const char *u = strchr(v, '_');
        return u ? find_code(u + 1, strcspn(u + 1, ".@")) : NULL;
    }
    return NULL;
}

/* Finds `name` as whole words. */
static const char *find_words(const char *text, const char *name, size_t n)
{
    for (const char *p = text; *p; p++)
        if ((p == text || p[-1] == ' ') && !strncmp(p, name, n) && (!p[n] || p[n] == ' ')) return p;
    return NULL;
}

/* In small letters, with single spaces and without punctuation between words. */
static char *simplify(const char *query)
{
    buf folded = {0}, out = {0};
    str_fold(&folded, query);
    for (const char *p = folded.p ? folded.p : ""; *p; p++) {
        bool gap = (unsigned char)*p <= ' ' || *p == ',' || *p == ';' || *p == '"';
        if (!gap) buf_add(&out, p, 1);
        else if (out.n && out.p[out.n - 1] != ' ') buf_str(&out, " ");
    }
    if (out.n && out.p[out.n - 1] == ' ') out.p[--out.n] = 0;
    free(folded.p);
    return out.p ? out.p : xstrdup("");
}

const char *stations_country(const char *query, char *rest, size_t size)
{
    char *q = simplify(query);
    const char *found = NULL, *at = NULL;
    size_t longest = 0;
    for (size_t i = 0; i < LEN(countries); i++)
        for (const char *name = countries[i] + 3; *name;) {
            size_t n = strcspn(name, "|");
            buf f = {0}; /* folding may change more than the case, such as in Turkish */
            char *plain = xstrndup(name, n);
            str_fold(&f, plain);
            const char *p = f.n > longest ? find_words(q, f.p, f.n) : NULL;
            if (p) at = p, longest = f.n, found = countries[i];
            free(plain);
            free(f.p);
            name += n + (name[n] == '|');
        }
    const char *code = found ? find_code(found, 2) : NULL;
    /* Two letters are only a code if nothing else is there: "it", "no" and
     * "de" are words, too. */
    if (!code && (code = find_code(q, strlen(q)))) at = q, longest = 2;
    if (at) {
        size_t before = (size_t)(at - q);
        while (before && q[before - 1] == ' ') before--;
        const char *after = at + longest;
        after += strspn(after, " ");
        snprintf(rest, size, "%.*s%s%s", (int)before, q, before && *after ? " " : "", after);
    } else {
        snprintf(rest, size, "%s", q);
    }
    free(q);
    return code;
}

/* ---------------------------------------------------------------- JSON --- */

/* Just enough to read a list of flat objects. The text ends with a NUL, which
 * is not valid anywhere, so that no function runs past the end. */

static void skip_space(const char **p) { *p += strspn(*p, " \t\r\n"); }

static bool hex4(const char *p, uint32_t *out)
{
    *out = 0;
    for (int i = 0; i < 4; i++) {
        if (!isxdigit((unsigned char)p[i])) return false;
        *out = *out * 16 + (uint32_t)(isdigit((unsigned char)p[i]) ? p[i] - '0' : tolower((unsigned char)p[i]) - 'a' + 10);
    }
    return true;
}

/* Reads a string into b, or skips it if b is NULL. Control characters become
 * spaces. */
static bool read_string(const char **pp, buf *b)
{
    const char *p = *pp;
    if (*p++ != '"') return false;
    while (*p != '"') {
        char c = *p++;
        if (!c) return false;
        if (c != '\\') {
            if (b) buf_add(b, (unsigned char)c < ' ' || c == 0x7f ? " " : &c, 1);
            continue;
        }
        c = *p++;
        if (!c) return false;
        if (c == 'u') {
            uint32_t cp, low;
            if (!hex4(p, &cp)) return false;
            p += 4;
            if (cp >= 0xd800 && cp < 0xdc00 && p[0] == '\\' && p[1] == 'u' && hex4(p + 2, &low) && low >= 0xdc00 && low < 0xe000) {
                cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                p += 6;
            } else if (cp >= 0xd800 && cp < 0xe000) {
                cp = 0xfffd;
            }
            if (cp < ' ' || (cp >= 0x7f && cp < 0xa0)) cp = ' ';
            char u[4];
            if (b) buf_add(b, u, (size_t)utf8_put(u, cp));
        } else if (b) {
            buf_add(b, strchr("bfnrt", c) ? " " : &c, 1);
        }
    }
    *pp = p + 1;
    return true;
}

/* Skips anything but a string. */
static bool skip_value(const char **pp)
{
    int depth = 0;
    do {
        skip_space(pp);
        if (**pp == '"') {
            if (!read_string(pp, NULL)) return false;
        } else if (**pp == '[' || **pp == '{') {
            depth++, ++*pp;
        } else if (**pp == ']' || **pp == '}') {
            depth--, ++*pp;
        } else if (depth && (**pp == ',' || **pp == ':')) {
            ++*pp;
        } else {
            size_t n = strspn(*pp, "+-.0123456789abcdefghijklmnopqrstuvwxyzE");
            if (!n) return false;
            *pp += n;
        }
    } while (depth > 0);
    return depth == 0;
}

enum { F_NAME, F_URL, F_TAGS, F_COUNTRY, F_CODE, F_CODEC, F_STATE, F_LANGUAGE, TEXTS };
static const char *const text_keys[TEXTS] = {"name", "url", "tags", "country", "countrycode", "codec", "state", "language"};

typedef struct {
    buf text[TEXTS]; /* never NULL while a callback sees them */
    long kbps, hls;
} record;

static bool read_record(const char **pp, record *r)
{
    buf key = {0};
    bool ok = false;
    for (int i = 0; i < TEXTS; i++) r->text[i].n = 0, buf_str(&r->text[i], "");
    r->kbps = r->hls = 0;
    skip_space(pp);
    if (*(*pp)++ != '{') return false;
    for (;;) {
        skip_space(pp);
        if (**pp == '}' && !key.n) {
            ok = true;
            ++*pp;
            break;
        }
        key.n = 0;
        if (!read_string(pp, &key)) break;
        buf_add(&key, "", 1);
        skip_space(pp);
        if (*(*pp)++ != ':') break;
        skip_space(pp);
        if (**pp == '"') {
            buf *to = NULL;
            for (int i = 0; i < TEXTS; i++)
                if (!strcmp(key.p, text_keys[i])) to = &r->text[i], to->n = 0, buf_str(to, "");
            if (!read_string(pp, to)) break;
        } else {
            if (!strcmp(key.p, "bitrate")) r->kbps = strtol(*pp, NULL, 10);
            if (!strcmp(key.p, "hls")) r->hls = strtol(*pp, NULL, 10);
            if (!skip_value(pp)) break;
        }
        skip_space(pp);
        char c = *(*pp)++;
        if (c == '}') {
            ok = true;
            break;
        }
        if (c != ',') break;
    }
    free(key.p);
    return ok;
}

/* ------------------------------------------------------------- results --- */

static void free_station(radio_station *s)
{
    free(s->name);
    free(s->url);
    free(s->about);
}

void station_list_free(station_list *l)
{
    for (size_t i = 0; i < l->n; i++) free_station(&l->v[i]);
    free(l->v);
    *l = (station_list){0};
}

typedef struct {
    char *word[MAX_WORDS];
    int n;
    const char *country; /* that was asked for */
} wanted;

static bool has_words(const record *r, const wanted *w)
{
    for (int i = 0; i < w->n; i++) {
        static const int in[] = {F_NAME, F_TAGS, F_STATE, F_LANGUAGE};
        bool found = false;
        for (size_t k = 0; k < LEN(in) && !found; k++) found = str_contains_fold(r->text[in[k]].p, w->word[i]);
        if (!found) return false;
    }
    return true;
}

static char *describe(const record *r, const wanted *w)
{
    buf b = {0};
    buf_str(&b, "");
    const char *country = stations_country_name(r->text[F_CODE].p);
    if (!w->country) buf_str(&b, *country ? country : r->text[F_COUNTRY].p);
    const char *t = r->text[F_TAGS].p;
    for (int i = 0; i < 3 && *t; i++) {
        size_t n = strcspn(t, ",");
        if (n) buf_printf(&b, "%s%.*s", !b.n ? "" : i ? ", " : " \xc2\xb7 ", (int)n, t);
        t += n;
        t += strspn(t, ", ");
    }
    return b.p;
}

static void take(station_list *l, const record *r, const wanted *w)
{
    const char *name = r->text[F_NAME].p, *url = r->text[F_URL].p, *codec = r->text[F_CODEC].p;
    name += strspn(name, " ");
    if (!path_is_url(url) || strlen(url) > 1000 || strchr(url, ' ') || !has_words(r, w)) return;
    for (size_t i = 0; i < l->n; i++)
        if (!strcmp(l->v[i].url, url)) return;
    static const char *const known[] = {"MP3", "OGG", "OPUS", "FLAC"};
    bool ok = false;
    for (size_t i = 0; i < LEN(known); i++) ok |= !strcasecmp(codec, known[i]);
    if (!ok || r->hls) {
        l->unsupported = true;
        return;
    }
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 128;
        l->v = xrealloc(l->v, l->cap * sizeof *l->v);
    }
    radio_station *s = &l->v[l->n++];
    *s = (radio_station){.name = xstrdup(*name ? name : strstr(url, "//") + 2), .url = xstrdup(url), .about = describe(r, w)};
    for (size_t n = strlen(s->name); n && s->name[n - 1] == ' ';) s->name[--n] = 0;
    if (r->kbps > 0 && r->kbps < 1000 && strcasecmp(codec, "FLAC")) snprintf(s->format, sizeof s->format, "%.4s %ld", codec, r->kbps);
    else snprintf(s->format, sizeof s->format, "%.4s", codec);
}

static bool parse_answer(const char *text, station_list *l, const wanted *w)
{
    record r = {0};
    bool ok = false;
    skip_space(&text);
    if (*text++ == '[') {
        skip_space(&text);
        ok = *text == ']';
        while (!ok && read_record(&text, &r)) {
            take(l, &r, w);
            skip_space(&text);
            if (*text == ']') ok = true;
            else if (*text++ != ',') break;
        }
    }
    for (int i = 0; i < TEXTS; i++) free(r.text[i].p);
    return ok;
}

/* ------------------------------------------------------------ requests --- */

static void put_value(buf *b, const char *key, const char *value)
{
    buf_printf(b, "&%s=", key);
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        if (isalnum(*p) || strchr("-._~", *p)) buf_add(b, p, 1);
        else buf_printf(b, "%%%02X", *p);
    }
}

/* The whole answer of one server, or NULL. */
static char *download(const char *url, const char **err)
{
    stream *s = stream_open(url, S.cancel_fd, err);
    if (!s) return NULL;
    buf b = {0};
    char part[16384];
    uint64_t until = now_ns() + ANSWER_NS;
    for (size_t r; b.n < MAX_ANSWER && now_ns() < until && (r = stream_read(s, part, sizeof part));) buf_add(&b, part, r);
    stream_close(s);
    if (!b.p) *err = "the answer is empty";
    return b.p;
}

/* Adds the stations that one request finds. Returns false on failure. */
static bool ask(station_list *l, const wanted *w, const char *key, const char *value, int limit)
{
    static size_t good; /* the server that answered last */
    const char *err = "";
    buf q = {0};
    buf_printf(&q, "/json/stations/search?hidebroken=true&order=votes&reverse=true&limit=%d", limit);
    if (w->country) put_value(&q, "countrycode", w->country);
    if (key) put_value(&q, key, value);
    bool ok = false;
    size_t n = stations_server ? 1 : LEN(servers);
    for (size_t i = 0; i < n && !ok && err != stream_cancelled; i++) {
        size_t k = (good + i) % n;
        char *url = xasprintf("%s%s", stations_server ? stations_server : servers[k], q.p);
        char *text = download(url, &err);
        ok = text && parse_answer(text, l, w);
        if (ok) good = k;
        else if (text) err = "the answer is damaged";
        free(text);
        free(url);
    }
    free(q.p);
    if (!ok) snprintf(l->error, sizeof l->error, "%s", err);
    return ok;
}

static void search(const char *query, station_list *l)
{
    char rest[256], *save;
    wanted w = {.country = stations_country(query, rest, sizeof rest)};
    if (!*rest) { /* only a country, or nothing */
        if (!w.country) w.country = stations_home();
        ask(l, &w, NULL, NULL, 1000);
        return;
    }
    char *all = simplify(query);
    if (w.country) { /* the country may be part of the name, as in "Radio Luxembourg" */
        wanted name = {0};
        if (!ask(l, &name, "name", all, 100)) goto end;
    }
    /* The directory looks for the text as it is, so ask for the longest word
     * and check the others here. Styles are written in small letters there. */
    char *words = xstrdup(rest), *longest = NULL;
    buf tags = {0};
    for (char *t = strtok_r(words, " ", &save); t && w.n < MAX_WORDS; t = strtok_r(NULL, " ", &save)) {
        w.word[w.n++] = t;
        if (!longest || strlen(t) > strlen(longest)) longest = t;
        buf_printf(&tags, "%s%s", tags.n ? "," : "", t);
    }
    if (ask(l, &w, "name", longest, 500)) ask(l, &w, "tagList", tags.p, 500);
    free(tags.p);
    free(words);
end:
    free(all);
}

static void *run(void *query)
{
    station_list l = {0};
    search(query, &l);
    free(query);
    pthread_mutex_lock(&S.mx);
    S.result = l;
    S.ready = true;
    pthread_mutex_unlock(&S.mx);
    uint64_t one = 1;
    ssize_t r = write(S.event_fd, &one, sizeof one);
    (void)r;
    return NULL;
}

/* ----------------------------------------------------------- interface --- */

void stations_init(void)
{
    S.cancel_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    S.event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
}

/* Every wait of the network code watches cancel_fd, so this is quick. */
static void abandon(void)
{
    if (!S.running) return;
    uint64_t n = 1;
    ssize_t r = write(S.cancel_fd, &n, sizeof n);
    pthread_join(S.thread, NULL);
    r = read(S.cancel_fd, &n, sizeof n);
    (void)r;
    S.running = S.ready = false;
    station_list_free(&S.result);
}

void stations_shutdown(void)
{
    abandon();
    if (S.cancel_fd >= 0) close(S.cancel_fd);
    if (S.event_fd >= 0) close(S.event_fd);
    S.cancel_fd = S.event_fd = -1;
}

int stations_event_fd(void) { return S.event_fd; }
bool stations_busy(void) { return S.running; }

void stations_search(const char *query)
{
    abandon();
    char *own = xstrdup(query);
    S.running = pthread_create(&S.thread, NULL, run, own) == 0;
    if (!S.running) free(own);
}

bool stations_poll(station_list *out)
{
    if (!S.running) return false;
    pthread_mutex_lock(&S.mx);
    bool ready = S.ready;
    pthread_mutex_unlock(&S.mx);
    if (!ready) return false;
    pthread_join(S.thread, NULL);
    *out = S.result;
    S.result = (station_list){0};
    S.running = S.ready = false;
    return true;
}
