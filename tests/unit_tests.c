/* Unit tests for the parts that work without a terminal or a sound card. */
#include <arpa/inet.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <ogg/ogg.h>
#include <opus.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "common.h"
#include "theme.h"
#include "dbus.h"
#include "eq.h"
#include "fft.h"
#include "library.h"
#include "lyrics.h"
#include "app.h"
#include "output.h"
#include "player.h"
#include "playlist.h"
#include "sound.h"
#include "stations.h"
#include "stats.h"
#include "stream.h"
#include "tags.h"
#include "vis.h"

static int checks, failures;
#define CHECK(c)                                                         \
    do {                                                                 \
        checks++;                                                        \
        if (!(c)) {                                                      \
            failures++;                                                  \
            printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #c);       \
        }                                                                \
    } while (0)

static char dir[] = "/tmp/dcamp-test-XXXXXX";

static void test_text(void)
{
    const char *s = "a\xc3\xa4\xe2\x82\xac\xf0\x9f\x8e\xb5\xff\xc3";
    CHECK(utf8_next(&s) == 'a');
    CHECK(utf8_next(&s) == 0xe4);
    CHECK(utf8_next(&s) == 0x20ac);
    CHECK(utf8_next(&s) == 0x1f3b5);
    CHECK(utf8_next(&s) == 0xfffd);
    CHECK(utf8_next(&s) == 0xfffd); /* truncated sequence stops at the end */
    CHECK(utf8_next(&s) == 0 && !*s);
    CHECK(str_width("a\xcc\x88" "b") == 2);
    CHECK(str_width("\xe6\x97\xa5\xe6\x9c\xac") == 4);
    CHECK(natural_cmp("2 b", "10 a") < 0);
    CHECK(natural_cmp("Track 007", "track 8") < 0);
    CHECK(natural_cmp("abc", "ABD") < 0);
    CHECK(natural_cmp("a", "ab") < 0);
    CHECK(natural_cmp("x1", "x1") == 0);
    CHECK(str_contains_fold("M\xc3\x96TT\xc3\x96NEN", "\xc3\xb6tt\xc3\xb6"));
    CHECK(str_contains_fold("aab", "ab"));
    CHECK(!str_contains_fold("abc", "abd"));
    CHECK(!str_contains_fold("ab", "abc"));

    char *v[] = {"Jazz", "jazz", "Evening Jazz", "J\xc3\xa4rvi", "Radio"};
    strlist names = {.v = v, .n = LEN(v)};
    CHECK(find_name(&names, "jazz") == 1 && find_name(&names, "Jazz") == 0);
    CHECK(find_name(&names, "JAZZ") == -2 && find_name(&names, "a") == -2);
    CHECK(find_name(&names, "j\xc3\x84RVI") == 3 && find_name(&names, "even") == 2);
    CHECK(find_name(&names, "rock") == -1 && find_name(&names, "") == -1);
}

static void check_time(const char *s, double want)
{
    double got = -1;
    bool ok = parse_time(s, &got);
    if (ok ? got != want : want >= 0) printf("  %s -> %g\n", s, got);
    CHECK(ok ? got == want : want < 0);
}

static void test_parsing(void)
{
    check_time("90", 90);
    check_time("1:30", 90);
    check_time("1:02:03.5", 3723.5);
    check_time("", -1);
    check_time("1:60", -1);
    check_time("1:", -1);
    check_time("-5", -1);
    check_time("1:2:3:4", -1);
    check_time("nan", -1);
    buf b = {0};
    str_fold(&b, "\xc3\x84\xc3\x84NI 7");
    CHECK(!strcmp(b.p, "\xc3\xa4\xc3\xa4ni 7"));
    free(b.p);
    char s[] = "a%20b%C3%a4%zz%4";
    percent_decode(s);
    CHECK(!strcmp(s, "a b\xc3\xa4%zz%4"));
}

static void check_path(const char *in, const char *base, const char *want)
{
    char *p = path_normalize(in, base);
    if (strcmp(p, want)) printf("  %s -> %s\n", in, p);
    CHECK(!strcmp(p, want));
    free(p);
}

static void test_paths(void)
{
    check_path("/a/./b//c/../d/", NULL, "/a/b/d");
    check_path("../x", "/m/n", "/m/x");
    check_path("/../..", NULL, "/");
    check_path("a/..", "/", "/");
    check_path("song.mp3", "/m/", "/m/song.mp3");
    CHECK(!strcmp(path_ext("/a.b/c"), ""));
    CHECK(!strcmp(path_ext(".hidden"), ""));
    CHECK(!strcmp(path_ext("x.tar.gz"), "gz"));
}

static void names(const tracklist *l, char *out)
{
    *out = 0;
    for (int i = 0; i < l->n; i++) strcat(out, path_base(l->v[i]->path));
}

static void expect(const tracklist *l, const char *want)
{
    char got[64];
    names(l, got);
    if (strcmp(got, want)) printf("  got %s, want %s\n", got, want);
    CHECK(!strcmp(got, want));
}

static void add(tracklist *l, const char *path)
{
    track *t = track_new(path);
    tl_append(l, t);
    track_unref(t);
}

static void test_player_names(void)
{
    CHECK(player_name_ok("Anna") && player_name_ok("J\xc3\xa4rvi 2") && player_name_ok("a.b"));
    CHECK(!player_name_ok("") && !player_name_ok("a/b") && !player_name_ok("..") && !player_name_ok(" a") && !player_name_ok("a "));
    CHECK(!player_name_ok("a\nb") && !player_name_ok("a\xff") && !player_name_ok("12345678901234567890123456789012345678901"));
    CHECK(!strcmp(player_name(), "") && !strcmp(player_title(), APP_NAME));
    char *base = dir_state();
    player_rename("Anna");
    char *own = dir_state(), *want = path_join(base, "players/Anna"), *other = dir_state_of("");
    CHECK(!strcmp(own, want) && !strcmp(base, other) && !strcmp(player_title(), "Anna"));
    player_rename("");
    free(base), free(own), free(want), free(other);
}

static void test_lists(void)
{
    tracklist l = {0};
    for (const char *c = "abcde"; *c; c++) add(&l, (char[]){'/', *c, 0});
    expect(&l, "abcde");

    tl_checkpoint(&l);
    l.v[1]->marked = l.v[3]->marked = true;
    CHECK(tl_move_marked(&l, -1));
    expect(&l, "badce");
    CHECK(!tl_move_marked(&l, -1)); /* at the edge */
    CHECK(tl_undo(&l));
    expect(&l, "abcde");
    CHECK(tl_redo(&l));
    expect(&l, "badce");
    CHECK(!tl_redo(&l));

    CHECK(tl_marked(&l) == 2);
    tl_checkpoint(&l);
    tl_remove_marked(&l);
    expect(&l, "ace");
    CHECK(tl_undo(&l));
    expect(&l, "badce");

    tl_sort(&l, SORT_PATH);
    expect(&l, "abcde");
    tl_sort(&l, SORT_REVERSE);
    expect(&l, "edcba");
    add(&l, "/c");
    CHECK(tl_remove_duplicates(&l) == 1);
    expect(&l, "edcba");
    for (int i = 0; i < UNDO_LEVELS * 2; i++) tl_checkpoint(&l);
    CHECK(l.nundo == UNDO_LEVELS);
    tl_free(&l);
}

static void test_playlist_files(void)
{
    char *path = path_join(dir, "list.m3u8");
    const char *text = "\xef\xbb\xbf#EXTM3U\r\n#EXTINF:65,Some Artist - Song\r\nsub/song.mp3\r\n"
                       "rtsp://example.com/stream\r\n\r\nfile:///x/a%20b.opus\n/abs/\xc3\xa4.flac";
    CHECK(write_file(path, text, strlen(text)));
    tracklist l = {0}, again = {0};
    CHECK(playlist_load(&l, path));
    CHECK(l.n == 3);
    char *want = path_join(dir, "sub/song.mp3");
    CHECK(l.n == 3 && !strcmp(l.v[0]->path, want) && l.v[0]->duration == 65);
    CHECK(l.n == 3 && !strcmp(l.v[1]->path, "/x/a b.opus") && l.v[1]->duration == 0);
    CHECK(l.n == 3 && !strcmp(l.v[2]->path, "/abs/\xc3\xa4.flac"));
    CHECK(playlist_save(&l, path));
    CHECK(playlist_load(&again, path) && again.n == 3 && !strcmp(again.v[1]->path, "/x/a b.opus"));
    CHECK(!playlist_load(&again, "/nonexistent/file.m3u"));
    int tracks;
    double secs;
    CHECK(playlist_summary(path, &tracks, &secs) && tracks == 3 && secs == 0); /* not all are known */
    for (int i = 0; i < l.n; i++) l.v[i]->duration = 100;
    CHECK(playlist_save(&l, path) && playlist_summary(path, &tracks, &secs) && tracks == 3 && secs == 300);
    CHECK(!playlist_summary("/nonexistent/file.m3u", &tracks, &secs));
    tl_free(&l);
    tl_free(&again);
    free(want);
    unlink(path);
    free(path);
}

static void test_fft(void)
{
    static float in[FFT_SIZE * 2], l[FFT_BINS], r[FFT_BINS];
    for (int i = 0; i < FFT_SIZE; i++) {
        in[i * 2] = sinf(2 * (float)M_PI * 100 * (float)i / FFT_SIZE);
        in[i * 2 + 1] = 0.5f * cosf(2 * (float)M_PI * 700 * (float)i / FFT_SIZE);
    }
    fft_stereo_power(in, l, r);
    CHECK(fabsf(l[100] - 1.0f) < 0.01f);
    CHECK(fabsf(r[700] - 0.25f) < 0.01f);
    CHECK(l[700] < 1e-6f && r[100] < 1e-6f); /* no crosstalk */
    CHECK(l[300] < 1e-6f);
}

static void test_notes(void)
{
    static float in[FFT_SIZE * 2], l[FFT_BINS], r[FFT_BINS];
    static const unsigned rates[] = {44100, 48000, 96000};
    float v[12];
    for (size_t k = 0; k < LEN(rates); k++)
        for (int midi = 60; midi < 96; midi++) { /* C4 to B6, one at a time */
            float hz = 440.0f * exp2f((float)(midi - 69) / 12.0f);
            for (int i = 0; i < FFT_SIZE * 2; i++) in[i] = 0.3f * sinf(2 * (float)M_PI * hz * (float)(i / 2) / (float)rates[k]);
            fft_stereo_power(in, l, r);
            fft_notes(l, rates[k], v);
            int best = 0;
            float others = 0;
            for (int i = 1; i < 12; i++) best = v[i] > v[best] ? i : best;
            for (int i = 0; i < 12; i++) others = i == best ? others : MAX(others, v[i]);
            CHECK(best == midi % 12 && v[best] > 0.2f && others < v[best] * 0.1f);
        }
    memset(l, 0, sizeof l);
    fft_notes(l, 48000, v);
    for (int i = 0; i < 12; i++) CHECK(v[i] == 0);
}

/* Every visualizer in every size, without a player: must stay inside its
 * rectangle's limits and come to rest in silence. */
static void test_visualizers(void)
{
    static const rect sizes[] = {{0, 0, 4, 1}, {0, 0, 5, 9}, {2, 1, 11, 3}, {1, 1, 60, 5}, {1, 2, 200, 60}, {0, 0, 900, 2}};
    for (int m = 0; m < VIS_COUNT; m++) {
        CHECK(*vis_name((vis_mode)m) && vis_find(vis_name((vis_mode)m)) == m);
        bool alive = true;
        for (size_t k = 0; k < LEN(sizes); k++)
            for (int i = 0; i < 8; i++) alive = vis_draw((vis_mode)m, sizes[k], i & 1 ? 0.2f : 0.03f);
        CHECK(!alive);
    }
    CHECK(vis_find("landscape") == VIS_LANDSCAPE && vis_find("nothing") < 0);
}

static void put16(buf *b, unsigned v) { buf_add(b, (uint8_t[]){(uint8_t)v, (uint8_t)(v >> 8)}, 2); }
static void put32(buf *b, unsigned v) { put16(b, v & 0xffff), put16(b, v >> 16); }

/* Writes a stereo WAV with a sawtooth. */
static char *make_wav(const char *name, unsigned rate, unsigned frames)
{
    buf b = {0};
    buf_str(&b, "RIFF");
    put32(&b, 36 + frames * 4);
    buf_str(&b, "WAVEfmt ");
    put32(&b, 16), put16(&b, 1), put16(&b, 2), put32(&b, rate), put32(&b, rate * 4), put16(&b, 4), put16(&b, 16);
    buf_str(&b, "data");
    put32(&b, frames * 4);
    for (unsigned i = 0; i < frames; i++) put16(&b, i % 30000), put16(&b, i % 30000);
    char *path = path_join(dir, name);
    CHECK(write_file(path, b.p, b.n));
    free(b.p);
    return path;
}

static void id3_text(buf *b, const char *id, const char *body, size_t n)
{
    buf_str(b, id);
    buf_add(b, (uint8_t[]){0, 0, (uint8_t)(n >> 8), (uint8_t)n, 0, 0}, 6);
    buf_add(b, body, n);
}

static void write_mp3(const char *path, const buf *frames, const buf *tail)
{
    buf b = {0};
    buf_add(&b, "ID3\3\0\0", 6);
    buf_add(&b, (uint8_t[]){0, 0, (uint8_t)(frames->n >> 7), (uint8_t)(frames->n & 127)}, 4);
    buf_add(&b, frames->p ? frames->p : "", frames->n);
    buf_add(&b, tail->p ? tail->p : "", tail->n);
    CHECK(write_file(path, b.p, b.n));
    free(b.p);
}

static bool near(float a, float b) { return fabsf(a - b) < 0.01f; }

static void test_loudness(void)
{
    loudness l = {0};
    CHECK(loudness_db(&l, GAIN_ALBUM) == 0);
    l = (loudness){.has_track = true, .track_gain = -7, .track_peak = 1.1f};
    CHECK(near(loudness_db(&l, GAIN_TRACK), -7) && near(loudness_db(&l, GAIN_ALBUM), -7));
    CHECK(loudness_db(&l, GAIN_OFF) == 0);
    l.has_album = true, l.album_gain = 8, l.album_peak = 0.5f;
    CHECK(near(loudness_db(&l, GAIN_ALBUM), 6.02f)); /* limited by the peak */
    l.album_peak = 0;
    CHECK(near(loudness_db(&l, GAIN_ALBUM), 0)); /* unknown peak: never louder */

    char *path = path_join(dir, "gain.mp3");
    buf frames = {0}, tail = {0};
    tags t;
    static const char latin[] = "\0replaygain_track_gain\0-6.50 dB";
    static const char utf16[] = "\1\xff\xfe" "R\0E\0P\0L\0A\0Y\0G\0A\0I\0N\0_\0T\0R\0A\0C\0K\0_\0P\0E\0A\0K\0\0\0"
                                "\xff\xfe" "0\0.\0" "9\0";
    id3_text(&frames, "TIT2", "\0Title", 6);
    id3_text(&frames, "TXXX", latin, sizeof latin - 1);
    id3_text(&frames, "TXXX", utf16, sizeof utf16 - 1);
    id3_text(&frames, "TXXX", "\0broken", 7);
    write_mp3(path, &frames, &tail);
    tags_read(path, &t);
    CHECK(t.title && !strcmp(t.title, "Title"));
    CHECK(t.loud.has_track && near(t.loud.track_gain, -6.5f) && near(t.loud.track_peak, 0.9f) && !t.loud.has_album);
    tags_free(&t);

    /* An APEv2 tag, as MP3Gain writes it, in front of an ID3v1 tag. */
    static const char key[] = "REPLAYGAIN_ALBUM_GAIN", val[] = "+1.25 dB";
    frames.n = 0;
    put32(&tail, sizeof val - 1), put32(&tail, 0);
    buf_add(&tail, key, sizeof key);
    buf_add(&tail, val, sizeof val - 1);
    unsigned size = (unsigned)tail.n + 32;
    buf_str(&tail, "APETAGEX");
    put32(&tail, 2000), put32(&tail, size), put32(&tail, 1), put32(&tail, 0), put32(&tail, 0), put32(&tail, 0);
    write_mp3(path, &frames, &tail);
    tags_read(path, &t);
    CHECK(t.loud.has_album && near(t.loud.album_gain, 1.25f));
    tags_free(&t);
    char id3v1[128] = "TAG";
    buf_add(&tail, id3v1, 128);
    write_mp3(path, &frames, &tail);
    tags_read(path, &t);
    CHECK(t.loud.has_album && near(t.loud.album_gain, 1.25f));
    tags_free(&t);
    free(frames.p), free(tail.p);
    unlink(path);
    free(path);
}

/* Gain in dB that the filter really applies to a sine. */
static float measure(const eq_filter *f, float hz, uint32_t rate)
{
    static float x[2 * 16384];
    eq_state s = {0};
    double in = 0, out = 0;
    for (int i = 0; i < 16384; i++) x[i * 2] = x[i * 2 + 1] = 0.5f * sinf(6.2831853f * hz * (float)i / (float)rate);
    for (int i = 8192; i < 16384; i++) in += (double)x[i * 2] * x[i * 2];
    for (int i = 0; i < 16384; i += 1000) eq_run(f, &s, x + i * 2, (size_t)MIN(1000, 16384 - i));
    for (int i = 8192; i < 16384; i++) out += (double)x[i * 2 + 1] * x[i * 2 + 1];
    return (float)(10 * log10(out / in));
}

static void test_equalizer(void)
{
    eq_settings s = {.on = true};
    eq_filter f, flat;
    eq_design(&flat, &s, 48000);
    CHECK(!flat.active && flat.preamp == 1);
    CHECK(eq_preset_of(&s) == 0 && eq_preset_find("bass") > 0 && eq_preset_find("nonsense") < 0);
    s.db[5] = -12; /* 1 kHz */
    eq_design(&f, &s, 48000);
    CHECK(near(eq_response(&f, 1000, 48000), -12) && f.preamp == 1);
    CHECK(fabsf(measure(&f, 1000, 48000) + 12) < 0.05f && fabsf(measure(&f, 60, 48000)) < 0.1f);

    /* No preset may amplify any frequency, or loud music would clip. */
    static const uint32_t rates[] = {8000, 44100, 48000, 192000};
    for (int p = 0; p < eq_preset_count(); p++)
        for (size_t r = 0; r < LEN(rates); r++) {
            eq_preset_apply(&s, p);
            CHECK(eq_preset_of(&s) == p);
            eq_design(&f, &s, rates[r]);
            float top = -100;
            for (float hz = 20; hz < (float)rates[r] * 0.49f; hz *= 1.01f) top = MAX(top, eq_response(&f, hz, rates[r]));
            if (top > 0.1f || top < -0.2f) printf("  %s at %u Hz: %.2f dB\n", eq_preset_name(p), rates[r], top);
            CHECK(top < 0.1f && top > -0.2f);
        }

    /* A change must not make the signal jump. */
    static float x[2 * 4096];
    eq_state st = {0};
    for (int i = 0; i < 4096; i++) x[i * 2] = x[i * 2 + 1] = 0.5f * sinf(6.2831853f * 200 * (float)i / 48000);
    eq_preset_apply(&s, eq_preset_find("Bass"));
    eq_design(&f, &s, 48000);
    eq_run(&flat, &st, x, 2048);
    eq_run_change(&flat, &f, &st, x + 4096, 2048);
    float jump = 0;
    for (int i = 1; i < 4096; i++) jump = MAX(jump, fabsf(x[i * 2] - x[i * 2 - 2]));
    CHECK(jump < 0.02f); /* the sine itself moves by 0.013 */
}

static void check_lyrics(const char *text, const char *want, bool synced)
{
    lyrics l;
    buf b = {0};
    lyrics_parse(&l, text);
    for (int i = 0; i < l.n; i++) {
        if (l.synced) buf_printf(&b, "%.2f ", l.v[i].time);
        buf_printf(&b, "%s|", l.v[i].text);
    }
    if (strcmp(b.p ? b.p : "", want)) printf("  got  %s\n  want %s\n", b.p ? b.p : "", want);
    CHECK(!strcmp(b.p ? b.p : "", want) && l.synced == synced);
    free(b.p);
    lyrics_free(&l);
}

static void test_lyrics(void)
{
    check_lyrics("[ar:Someone]\n[ti:Song]\n[00:12.50]First\r\n[00:10]Intro\r\n[01:02:25] Third \n", "10.00 Intro|12.50 First|62.25 Third|", true);
    check_lyrics("[00:05.00][00:15.00]Chorus\n[00:10.00]\n[offset:500]\nno time\n", "4.50 Chorus|9.50 |14.50 Chorus|", true);
    check_lyrics("[00:01.00]<00:01.00>Word <00:01.50>by <00:02.00>word\n", "1.00 Word by word|", true);
    check_lyrics("[00:01]a\n[00:01]b\n[00:01]c\n[00:01]d\n", "1.00 a|1.00 b|1.00 c|1.00 d|", true);
    check_lyrics("\n\n[Verse 1: Someone]\nLa la\n\nLa <3\n\n", "[Verse 1: Someone]|La la||La <3|", false);
    check_lyrics("", "", false);
    check_lyrics("[", "[|", false);
    check_lyrics("[00:", "[00:|", false);
    check_lyrics("[99999:00]x\n[1:2:3:4]y", "[99999:00]x|[1:2:3:4]y|", false);

    lyrics l;
    lyrics_parse(&l, "[00:01.00]a\n[00:02.00]b\n[00:02.00]c\n[00:04.00]d");
    CHECK(lyrics_at(&l, 0) == -1 && lyrics_at(&l, 1) == 0 && lyrics_at(&l, 3) == 2 && lyrics_at(&l, 99) == 3);
    lyrics_free(&l);

    /* Where they come from: tags first, then a file beside the music. */
    char *mp3 = path_join(dir, "song.mp3"), *lrc = path_join(dir, "song.lrc"), *txt = path_join(dir, "song.txt");
    buf frames = {0}, none = {0};
    write_mp3(mp3, &none, &none);
    CHECK(!lyrics_load(&l, mp3));
    write_file(txt, "Plain", 5);
    CHECK(lyrics_load(&l, mp3) && !l.synced && !strcmp(l.v[0].text, "Plain"));
    lyrics_free(&l);
    id3_text(&frames, "USLT", "\0engabout\0One\nTwo", 17);
    write_mp3(mp3, &frames, &none);
    CHECK(lyrics_load(&l, mp3) && !l.synced && l.n == 2 && !strcmp(l.v[1].text, "Two"));
    lyrics_free(&l);
    /* Syllables; the times are 1000, 1500 and 2000 ms. */
    id3_text(&frames, "SYLT", "\0eng\2\1\0\nHel\0\0\0\3\xe8lo\0\0\0\5\xdc\nyou\0\0\0\7\xd0", 32);
    write_mp3(mp3, &frames, &none);
    CHECK(lyrics_load(&l, mp3) && l.synced && l.n == 2 && !strcmp(l.v[0].text, "Hello") && l.v[1].time == 2);
    lyrics_free(&l);
    write_file(lrc, "\xff\xfe[\0" "0\0:\0" "1\0]\0\xe4\0", 14); /* UTF-16 */
    CHECK(lyrics_load(&l, mp3) && l.synced && l.n == 1 && !strcmp(l.v[0].text, "\xc3\xa4"));
    lyrics_free(&l);
    tags t;
    tags_read(mp3, &t);
    CHECK(!t.lyrics); /* not wasted on ordinary reading */
    tags_free(&t);
    unlink(mp3), unlink(lrc), unlink(txt);
    free(mp3), free(lrc), free(txt), free(frames.p);
}

static void expect_auto(void (*list)(tracklist *), const char *want)
{
    tracklist l = {0};
    list(&l);
    char got[64];
    names(&l, got);
    if (strcmp(got, want)) printf("  got '%s', want '%s'\n", got, want);
    CHECK(!strcmp(got, want));
    tl_free(&l);
}
static void most_played(tracklist *l) { stats_most_played(l, 3); }

static void test_stats(void)
{
    char *file = path_join(dir, "state/history"), *sub = path_join(dir, "state"), *p[5];
    for (int i = 0; i < 5; i++) {
        char name[2] = {(char)('a' + i), 0};
        p[i] = path_join(dir, name);
        if (i < 4) write_file(p[i], "", 0); /* the last one does not exist */
    }
    stats_init(file);
    expect_auto(most_played, "");
    for (int i = 0; i < 5; i++)
        for (int k = 0; k < i + 1; k++) stats_add_play(p[i]);
    stats_like(p[2], true), stats_like(p[0], true), stats_like(p[1], true);
    stats_like(p[1], false);
    expect_auto(most_played, "dcb");
    expect_auto(stats_favourites, "ac");
    stats_free();

    /* A line that was cut off by a crash is dropped and the rest survives. */
    size_t n;
    char *text = read_file(file, 1 << 20, &n);
    buf b = {0};
    buf_add(&b, text, n);
    buf_str(&b, "77\t1");
    write_file(file, b.p, b.n);
    stats_init(file);
    CHECK(stats_plays(p[3]) == 4 && stats_plays("/none") == 0 && stats_liked(p[0]) && !stats_liked(p[1]));

    /* Another player writes to the same file. */
    int fd = open(file, O_WRONLY | O_APPEND);
    char *line = xasprintf("9\t5\t6\t%s\n3\t1\t0\t%s\n", p[3], p[1]);
    CHECK(fd >= 0 && write(fd, line, strlen(line)) == (ssize_t)strlen(line));
    close(fd);
    free(line);
    stats_add_play(p[3]), stats_like(p[1], true);
    CHECK(stats_plays(p[3]) == 10 && stats_liked(p[3]) && stats_plays(p[1]) == 3);
    size_t whole;
    char *now = read_file(file, 1 << 20, &whole);
    CHECK(write_file(file, now, whole)); /* or writes it anew */
    free(now);
    stats_like(p[3], false);
    CHECK(stats_plays(p[3]) == 10 && !stats_liked(p[3]) && stats_liked(p[1]));
    stats_like(p[1], false);
    for (int i = 0; i < 1000; i++) stats_add_play(p[0]);
    stats_free();
    stats_init(file); /* compacts */
    CHECK(stats_plays(p[0]) == 1001);
    for (int i = 0; i < 2000; i++) { /* the table grows */
        char name[32];
        snprintf(name, sizeof name, "/x/%d", i);
        stats_like(name, true);
    }
    CHECK(stats_liked("/x/0") && stats_liked("/x/1999") && !stats_liked("/x/2000") && stats_plays(p[0]) == 1001);
    stats_free();
    free(text);
    free(b.p);
    text = read_file(file, 1 << 20, &n);
    CHECK(n < 60000 + 2000 * 40 && strstr(text, "1001\t"));
    free(text);
    unlink(file);
    rmdir(sub);
    for (int i = 0; i < 5; i++) unlink(p[i]), free(p[i]);
    free(file), free(sub);
}

static void test_dbus(void)
{
    buf body = {0}, out = {0};
    dbus_put_string(&body, "caf\xe9"); /* invalid UTF-8 */
    dbus_array a = dbus_array_begin(&body, 8);
    dbus_align(&body, 8);
    dbus_put_string(&body, "key");
    dbus_put_signature(&body, "x");
    dbus_put_i64(&body, -5000000000);
    dbus_array_end(&body, a);
    dbus_put_double(&body, 0.25);
    dbus_header h = {.type = DBUS_CALL, .serial = 7, .reply_to = 3, .destination = "a.b", .path = "/x", .interface = "i.f",
                     .member = "Go", .signature = "sa{sv}d"}, got;
    dbus_reader r;
    dbus_put_message(&out, &h, &body);
    const uint8_t *p = (const uint8_t *)out.p;
    CHECK(dbus_message_size(p, 15) == 0);
    CHECK(dbus_message_size(p, out.n) == out.n);
    CHECK(dbus_parse(p, out.n, &got, &r));
    CHECK(got.serial == 7 && got.reply_to == 3 && !strcmp(got.member, "Go") && !strcmp(got.path, "/x") && !got.sender);
    CHECK(!strcmp(dbus_get_string(&r), "caf\xef\xbf\xbd"));
    CHECK(dbus_get_u32(&r) > 0);
    r.i = (r.i + 7) & ~(size_t)7;
    CHECK(!strcmp(dbus_get_string(&r), "key") && !strcmp(dbus_get_signature(&r), "x"));
    CHECK(dbus_get_i64(&r) == -5000000000 && dbus_get_double(&r) == 0.25);
    CHECK(!r.bad && r.i == r.n);
    CHECK(dbus_get_u32(&r) == 0 && r.bad); /* past the end */

    /* Damaged messages must not be read beyond their end. */
    for (int i = 0; i < 200000; i++) {
        uint8_t *copy = xmalloc(out.n);
        memcpy(copy, out.p, out.n);
        for (int k = 0; k < 3; k++) copy[rng_next() % out.n] = (uint8_t)rng_next();
        size_t size = dbus_message_size(copy, out.n);
        if (size && size <= out.n && dbus_parse(copy, size, &got, &r)) {
            while (!r.bad && r.i < r.n) {
                dbus_get_string(&r);
                dbus_get_signature(&r);
                dbus_get_double(&r);
            }
        }
        free(copy);
    }
    free(body.p), free(out.p);
    checks++;
}

static int search(const char *query, char *first, size_t n)
{
    tracklist l = {0};
    int hits = library_search(query, &l, 100);
    snprintf(first, n, "%s", l.n ? path_base(l.v[0]->path) : "");
    CHECK(l.n == hits);
    tl_free(&l);
    return hits;
}

static bool scan_done(void)
{
    size_t done, total;
    for (int ms = 0; ms < 5000; ms += 5, usleep(5000))
        if (library_poll() && !library_progress(&done, &total)) return done == total;
    return false;
}

/* Waits for the last of several requests; results of earlier ones may still
 * arrive before. */
static bool scan_finds(int n)
{
    char name[256];
    size_t done, total;
    for (int ms = 0; ms < 5000; ms += 5, usleep(5000)) {
        library_poll();
        if (!library_progress(&done, &total) && done == total && search("", name, sizeof name) == n) return true;
    }
    return false;
}

static void test_library(void)
{
    char *music = path_join(dir, "music"), *sub = path_join(music, "\xc3\x84lbum 1"), *cache = path_join(dir, "cache"), name[256];
    setenv("XDG_CACHE_HOME", cache, 1);
    CHECK(mkdir_p(sub));
    char *a = make_wav("music/Northern Song.wav", 8000, 8000), *b = make_wav("music/\xc3\x84lbum 1/Second.wav", 8000, 16000);
    char *bad = path_join(music, "broken.mp3");
    write_file(bad, "nonsense", 8);
    library_init();
    library_scan(music);
    CHECK(scan_done());
    CHECK(search("", name, sizeof name) == 2); /* without the broken file */
    CHECK(search("north SONG", name, sizeof name) == 1 && !strcmp(name, "Northern Song.wav"));
    CHECK(search("\xc3\xa4lbum sec", name, sizeof name) == 1 && !strcmp(name, "Second.wav"));
    CHECK(search("northern second", name, sizeof name) == 0);
    tracklist l = {0};
    CHECK(library_search("", &l, 1) == 2 && l.n == 1);
    tl_free(&l);
    library_shutdown();

    /* What appears after the first scan is new, however old the file is. */
    struct timespec old[2] = {{1000, 0}, {1000, 0}};
    char *late = make_wav("music/Late.wav", 8000, 8000);
    utimensat(AT_FDCWD, late, old, 0);
    library_init();
    library_scan(music);
    CHECK(scan_done());
    library_recent(&l, 2);
    CHECK(l.n == 2 && !strcmp(path_base(l.v[0]->path), "Late.wav"));
    tl_free(&l);
    library_shutdown();
    unlink(late);
    free(late);

    /* The second time the index comes from the cache; changes are noticed. */
    char *c = make_wav("music/Third.wav", 8000, 24000);
    unlink(a);
    library_init();
    library_scan(music);
    CHECK(scan_done());
    CHECK(search("", name, sizeof name) == 2);
    CHECK(search("third", name, sizeof name) == 1 && search("northern", name, sizeof name) == 0);
    /* A new request replaces a running one. */
    for (int i = 0; i < 50; i++) library_scan(i % 2 ? music : sub);
    CHECK(scan_finds(2));
    library_scan(sub);
    CHECK(scan_finds(1));
    library_scan("/nonexistent");
    library_shutdown(); /* while busy */

    char *file = path_join(cache, APP_NAME "/library"), *cdir = path_join(cache, APP_NAME);
    CHECK(access(file, R_OK) == 0);
    write_file(file, "dcamp-library-2\0/x\0" "1", 20); /* cut off */
    library_init();
    library_scan(music);
    CHECK(scan_done() && search("", name, sizeof name) == 2);
    library_shutdown();
    unlink(b), unlink(c), unlink(bad), unlink(file);
    rmdir(cdir), rmdir(cache), rmdir(sub), rmdir(music);
    free(music), free(sub), free(cache), free(a), free(b), free(c), free(bad), free(file), free(cdir);
}

/* A silent MP3 with tags. The fields after the title are "TPE1", "Name", ... */
static void tagged_mp3(const char *name, const char *title, const char *const *fields)
{
    buf frames = {0}, tail = {0}, text = {0};
    for (const char *const *f = (const char *const[]){"TIT2", title, NULL}; f; f = f == fields ? NULL : fields)
        for (const char *const *k = f; k[0]; k += 2) {
            text.n = 0;
            buf_add(&text, "\3", 1);
            buf_str(&text, k[1]);
            id3_text(&frames, k[0], text.p, text.n);
        }
    uint8_t frame[417] = {0xff, 0xfb, 0x90, 0};
    for (int i = 0; i < 77; i++) buf_add(&tail, frame, sizeof frame); /* two seconds */
    char *path = path_join(dir, name), *in = path_dir(path);
    CHECK(mkdir_p(in));
    write_mp3(path, &frames, &tail);
    free(in), free(path), free(frames.p), free(tail.p), free(text.p);
}
#define MP3(name, title, ...) tagged_mp3(name, title, (const char *const[]){__VA_ARGS__, NULL})

static void remove_tree(const char *name)
{
    char *cmd = xasprintf("rm -rf '%s/%s'", dir, name);
    CHECK(system(cmd) == 0);
    free(cmd);
}

/* "Artist: album year tracks, ..." of every artist. */
static void expect_groups(const char *want)
{
    const library_group *by, *on;
    size_t n = library_artists(&by);
    buf b = {0};
    library_albums(&on);
    for (size_t i = 0; i < n; i++) {
        buf_printf(&b, "%s%s:", i ? "; " : "", by[i].artist);
        int sum = 0;
        for (int k = 0; k < by[i].albums; k++) {
            const library_group *g = &on[by[i].first + (size_t)k];
            CHECK(!strcmp(g->artist, by[i].artist) && fabs(g->duration - 2.0 * g->tracks) < 0.1);
            buf_printf(&b, "%s %s %d %d", k ? "," : "", g->album, g->year, g->tracks);
            sum += g->tracks;
        }
        CHECK(sum == by[i].tracks);
    }
    if (!b.p || strcmp(b.p, want)) printf("  got  %s\n  want %s\n", b.p ? b.p : "", want);
    CHECK(b.p && !strcmp(b.p, want));
    free(b.p);
}

static void expect_tracks(const char *artist, const char *album, const char *want)
{
    tracklist l = {0};
    library_tracks(artist, album, &l);
    expect(&l, want);
    tl_free(&l);
}

static void key(uint32_t k) { input_event(&(event){.type = EV_KEY, .key = k}), app_sync_views(); }

/* The open playlist at the right is where the left panel adds to. */
static void test_side_by_side(const char *music)
{
    char *data = path_join(dir, "data"), *state = path_join(dir, "state"), *one = path_join(music, "b/1.mp3");
    setenv("XDG_DATA_HOME", data, 1);
    setenv("XDG_STATE_HOME", state, 1);
    worker_init();
    app_init();
    A.library = xstrdup(music);
    app_open_dir(one, NULL); /* not a folder */
    CHECK(!A.dir);
    char *folder = path_join(music, "b");
    app_open_dir(folder, NULL);
    CHECK(A.files.n == 4 && A.files.v[1].t && !strcmp(A.files.v[1].t->path, one));
    app_reload_lists(NULL);
    CHECK(!app_list_open() && app_right() == &A.queue);

    key('2'), key('N');
    input_event(&(event){.type = EV_PASTE, .text = "Evening"});
    key(KEY_ENTER);
    CHECK(app_target() && !strcmp(path_base(app_target()), "Evening.m3u8") && A.focus == FOCUS_LEFT);
    key('1'), key(KEY_DOWN), key('x'), key('x'), key('a');
    CHECK(A.edit.n == 2 && !A.queue.n && app_in_target(one) && !app_in_target(folder));
    CHECK(A.lists.v[A.lists.n - 1].count == 2);
    key('u');
    CHECK(!A.edit.n && !app_in_target(one));
    key('U');
    CHECK(A.edit.n == 2);
    key('O'); /* the queue is at the right now */
    CHECK(!app_target() && app_list_open() && !app_in_target(one));
    key('O');

    int tracks;
    double secs;
    key('8'), key(KEY_END), key('k'), key('a'); /* all of an artist, here Various artists */
    CHECK(A.left == LEFT_LIBRARY && A.edit.n == 5);
    CHECK(playlist_summary(A.edit_path, &tracks, &secs) && tracks == 5);
    key('k'), key(KEY_RIGHT); /* Kaiku has one album, so its tracks follow at once */
    CHECK(A.lib_level == LIB_TRACKS && A.songs.n == 3 && A.lib_album && !strcmp(A.lib_album, "J\xc3\xa4rvi"));
    key(KEY_LEFT);
    int i = view_index(&A.groups_view);
    CHECK(A.lib_level == LIB_ARTISTS && i >= 0 && !strcmp(A.groups.v[i].name, "Kaiku"));
    key('k'), key('k'), key(KEY_RIGHT); /* Aurora has two */
    CHECK(A.lib_level == LIB_ALBUMS && A.groups.n == 5 && A.groups.v[1].type == ENTRY_ALL && A.groups.v[2].year == 2018);
    key(KEY_END), key(KEY_RIGHT), key('8');
    i = view_index(&A.groups_view);
    CHECK(A.lib_level == LIB_ALBUMS && i == A.groups.n - 1);
    key(KEY_HOME), key(KEY_ENTER), key(KEY_HOME), key(KEY_ENTER); /* up, and into all albums */
    CHECK(A.lib_all && A.lib_level == LIB_ALBUMS && !strcmp(A.groups.v[1].name, "Alpha"));

    key(KEY_TAB), key(KEY_END), key('d');
    CHECK(A.focus == FOCUS_RIGHT && A.edit.n == 4);

    /* What --playlist opens. */
    strlist names = {0};
    bool several;
    char *list = app_find_list("even", &names, &several);
    CHECK(list && !strcmp(list, A.edit_path) && names.n == AUTO_COUNT && !strcmp(names.v[0], "Evening"));
    free(list);
    CHECK(!app_find_list("rock", &names, &several) && !several);
    CHECK(!app_find_list("e", &names, &several) && several);
    strlist_free(&names);
    CHECK((list = app_find_list("Evening.m3u8", &names, &several)) && !strcmp(list, A.edit_path));
    unsigned version = A.edit.version;
    key('O'), key('1');
    A.vis_full = true;
    app_show_list(list, false); /* it is open already and keeps its undo steps */
    CHECK(A.list_shown && A.edit.version == version && A.left == LEFT_PLAYLISTS && A.focus == FOCUS_RIGHT && !A.vis_full);
    i = view_index(&A.lists_view);
    CHECK(i >= 0 && !strcmp(A.lists.v[i].name, "Evening.m3u8") && !A.queue.n);
    char *elsewhere = path_join(data, "other.m3u");
    CHECK(playlist_save(&A.edit, elsewhere));
    free(list);
    CHECK((list = app_find_list(elsewhere, &names, &several)) && !strcmp(list, elsewhere));
    app_show_list(list, false);
    CHECK(A.edit.n == 4 && !strcmp(A.edit_path, elsewhere));
    free(list);
    CHECK((list = app_find_list("recently", &names, &several)) && !strcmp(list, "Recently added"));
    app_show_list(list, false);
    CHECK(A.edit_auto == AUTO_RECENT && !A.edit_path && A.edit.n && !A.auto_play);
    free(list);
    CHECK((list = app_find_list("Evening", &names, &several)) != NULL);
    app_show_list(list, false);
    CHECK(A.edit.n == 4);
    free(list), free(elsewhere);
    strlist_free(&names);
    key('2'), key(KEY_END), key('R');
    input_event(&(event){.type = EV_PASTE, .text = " 2"});
    key(KEY_ENTER); /* the open list follows its file */
    CHECK(app_target() && !strcmp(path_base(app_target()), "Evening 2.m3u8"));
    key('d'), key(KEY_DOWN), key(KEY_ENTER);
    CHECK(!app_list_open() && !A.list_shown && A.lists.n == AUTO_COUNT - 1);
    worker_shutdown();
    app_free();
    memset(&A, 0, sizeof A);
    remove_tree("data");
    free(data), free(state), free(one), free(folder);
}

static void test_artists(void)
{
    char *music = path_join(dir, "groups"), *cache = path_join(dir, "cache"), name[256];
    setenv("XDG_CACHE_HOME", cache, 1);
    MP3("groups/a/2.mp3", "Two", "TPE1", "aurora", "TALB", "Zenith", "TRCK", "1/9", "TYER", "2021");
    MP3("groups/a/1.mp3", "One", "TPE1", "Aurora feat. Kaiku", "TALB", "zenith", "TRCK", "2", "TYER", "2021");
    MP3("groups/a/3.mp3", "Old", "TPE1", "Aurora", "TALB", "Alpha", "TDRC", "2018-05-02");
    MP3("groups/a/4.mp3", "No", "TPE1", "Aurora");
    MP3("groups/b/1.mp3", "A", "TPE1", "The Aces", "TALB", "Mix");
    MP3("groups/b/2.mp3", "B", "TPE1", "Kaiku", "TALB", "Mix");
    MP3("groups/b/3.mp3", "C", "TPE1", "Nobody", "TALB", "Mix");
    MP3("groups/c/CD1/5.mp3", "D", "TPE1", "Kaiku", "TPE2", "Kaiku", "TALB", "J\xc3\xa4rvi", "TRCK", "5", "TPOS", "1/2");
    MP3("groups/c/CD2/1.mp3", "E", "TPE1", "Guest", "TPE2", "Kaiku", "TALB", "J\xc3\xa4rvi", "TRCK", "1", "TPOS", "2/2");
    MP3("groups/c/CD2/2.mp3", "F", "TPE1", "Kaiku", "TPE2", "Kaiku", "TALB", "J\xc3\xa4rvi", "TRCK", "2", "TPOS", "2/2");
    MP3("groups/d.mp3", "G", "TCON", "none");
    MP3("groups/e.mp3", "H", "TPE1", "The Bell", "TALB", "Bell");
    static const char want[] = "Aurora: Alpha 2018 1, Zenith 2021 2,  0 1; The Bell: Bell 0 1; Kaiku: J\xc3\xa4rvi 0 3; "
                               "Various artists: Mix 0 3; :  0 1";
    library_init();
    library_scan(music);
    CHECK(scan_done());
    expect_groups(want);
    expect_tracks("Aurora", "Zenith", "2.mp31.mp3"); /* by number, not by name */
    expect_tracks("Kaiku", NULL, "5.mp31.mp32.mp3");
    expect_tracks(LIBRARY_VARIOUS, "Mix", "1.mp32.mp33.mp3");
    expect_tracks("", "", "d.mp3");
    expect_tracks("Nobody", NULL, "");
    test_side_by_side(music);
    library_shutdown();

    /* The same from the cache. */
    library_init();
    library_scan(music);
    CHECK(scan_done());
    expect_groups(want);
    library_shutdown();

    /* The index of version 2 has no years, but knows when a file was added. */
    char *file = path_join(cache, APP_NAME "/library"), *song = path_join(music, "b/3.mp3");
    struct stat st;
    CHECK(stat(song, &st) == 0);
    buf old = {0};
    buf_add(&old, "dcamp-library-2", 16);
    buf_add(&old, music, strlen(music) + 1);
    buf_add(&old, song, strlen(song) + 1);
    buf_printf(&old, "%lld%c%lld%c1%c7%c2.00%cOld%cOld%cOld%c%lld%c", (long long)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec, 0,
               (long long)st.st_size, 0, 0, 0, 0, 0, 0, 0, 4000000000000000000ll, 0);
    CHECK(write_file(file, old.p, old.n));
    library_init();
    library_scan(music);
    CHECK(scan_done());
    expect_groups(want);
    CHECK(search("old nobody", name, sizeof name) == 0 && search("nobody", name, sizeof name) == 1);
    tracklist l = {0};
    library_recent(&l, 1);
    expect(&l, "3.mp3");
    tl_free(&l);
    library_shutdown();
    remove_tree("groups"), remove_tree("cache");
    free(old.p), free(song), free(file), free(music), free(cache);
}

static bool wait_for(uint32_t id, player_state state, double pos, int ms)
{
    for (; ms > 0; ms -= 10, usleep(10000)) {
        player_status s;
        player_get_status(&s);
        if (!s.busy && s.state == state && s.id == id && s.position >= pos) return true;
    }
    return false;
}

/* A WAV file with a constant level and optionally an album. */
static char *make_level(const char *name, float level, unsigned frames, const char *album)
{
    buf b = {0};
    unsigned info = album ? 4 + 8 + 8 : 0; /* albums have 8 characters here */
    buf_str(&b, "RIFF");
    put32(&b, 36 + frames * 4 + (info ? info + 8 : 0));
    buf_str(&b, "WAVEfmt ");
    put32(&b, 16), put16(&b, 1), put16(&b, 2), put32(&b, 48000), put32(&b, 48000 * 4), put16(&b, 4), put16(&b, 16);
    if (album) buf_str(&b, "LIST"), put32(&b, info), buf_str(&b, "INFOIPRD"), put32(&b, 8), buf_add(&b, album, 8);
    buf_str(&b, "data");
    put32(&b, frames * 4);
    for (unsigned i = 0; i < frames * 2; i++) put16(&b, (unsigned)(level * 32767));
    char *path = path_join(dir, name);
    CHECK(write_file(path, b.p, b.n));
    free(b.p);
    return path;
}

/* The level that is heard right now. */
static float heard(void)
{
    float x[2];
    player_tap(x, 1);
    return x[0];
}

static void test_crossfade(void)
{
    char *a = make_level("a.wav", 0.2f, 48000 * 3, NULL), *b = make_level("b.wav", 0.6f, 48000 * 3, NULL),
         *c = make_level("c.wav", 0.2f, 48000 * 2, "Album 1"), *d = make_level("d.wav", 0.6f, 48000 * 2, "Album 1");
    player_status s;
    CHECK(player_init(true));
    player_set_crossfade(1);

    /* The new track starts one second early and rises steadily. */
    player_play(a, 1, 1.5, false);
    player_set_next(b, 2);
    CHECK(wait_for(1, PLAYER_PLAYING, 1.7, 1500) && fabsf(heard() - 0.2f) < 0.01f);
    CHECK(wait_for(2, PLAYER_PLAYING, 0.02, 1500));
    player_get_status(&s);
    float early = heard();
    CHECK(s.position < 0.3 && early > 0.19f && early < 0.45f);
    CHECK(wait_for(2, PLAYER_PLAYING, 0.45, 1000));
    float middle = heard();
    CHECK(middle > early && middle > 0.5f && middle < 0.65f); /* (0.2 + 0.6) * 0.7071 */
    CHECK(wait_for(2, PLAYER_PLAYING, 1.2, 1500) && fabsf(heard() - 0.6f) < 0.01f);

    /* A fade that is already in the buffer can be taken back: the old track
     * goes on, and another one follows. */
    player_play(a, 3, 0, false);
    player_set_next(b, 4);
    CHECK(wait_for(3, PLAYER_PLAYING, 0.3, 1500));
    player_set_next(NULL, 0);
    CHECK(wait_for(3, PLAYER_PLAYING, 2.6, 4000) && fabsf(heard() - 0.2f) < 0.01f);
    CHECK(wait_for(0, PLAYER_STOPPED, 0, 2000));

    /* Seeking back out of a fade. */
    player_play(a, 5, 1.7, false);
    player_set_next(b, 6);
    CHECK(wait_for(6, PLAYER_PLAYING, 0.2, 2000));
    player_seek(1.5);
    CHECK(wait_for(6, PLAYER_PLAYING, 1.6, 1000) && fabsf(heard() - 0.6f) < 0.01f);

    /* An album stays gapless. */
    player_play(c, 7, 0.8, false);
    player_set_next(d, 8);
    CHECK(wait_for(7, PLAYER_PLAYING, 1.7, 2000) && fabsf(heard() - 0.2f) < 0.01f);
    CHECK(wait_for(8, PLAYER_PLAYING, 0.05, 1000) && fabsf(heard() - 0.6f) < 0.01f);
    player_shutdown();
    unlink(a), unlink(b), unlink(c), unlink(d);
    free(a), free(b), free(c), free(d);
}

static void test_outputs(void)
{
    output_info v[] = {{"Built-in Audio", "alsa_output.pci", true}, {"Kaiku \xc3\x84\xc3\xa4ni", "bluez_output.1", false},
                       {"Kaiku", "bluez_output.2", false}, {"Monitor", "hdmi.1", false}, {"Monitor", "hdmi.2", false}};
    output_list l = {.v = v, .n = LEN(v)};
    CHECK(output_find(&l, "built-in audio") == 0);
    CHECK(output_find(&l, "\xc3\xa4\xc3\x84NI") == 1);
    CHECK(output_find(&l, "kaiku") == 2); /* the whole name wins */
    CHECK(output_find(&l, "kai") == -2 && output_find(&l, "monitor") == -2);
    CHECK(output_find(&l, "hdmi.2") == 4);
    CHECK(output_find(&l, "kaikuu") == -1 && output_find(&l, "") == -1);
    CHECK(output_again(&l, "Monitor", "hdmi.2") == 4 && output_again(&l, "Monitor", "hdmi.3") == 3);
    CHECK(output_again(&l, "Renamed", "hdmi.1") == 3 && output_again(&l, "Renamed", "") == -1);

    /* Nothing plays while the chosen output is not there, not even elsewhere. */
    char *a = make_wav("a.wav", 48000, 48000 * 9), *b = make_wav("b.wav", 44100, 44100 * 9);
    player_status s;
    output_list one;
    CHECK(output_read(&one, true) && one.n == 1);
    CHECK(player_init(true));
    player_set_output("Kaiku", "bluez_output.2");
    player_play(a, 1, 2, false);
    CHECK(wait_for(1, PLAYER_PAUSED, 2, 1000));
    player_get_status(&s);
    CHECK(s.absent && s.position < 2.01);
    player_seek(4);
    usleep(200000);
    player_get_status(&s);
    CHECK(s.absent && s.position >= 4 && s.position < 4.01);
    player_play(b, 2, 3, false);
    CHECK(wait_for(2, PLAYER_PAUSED, 3, 1000));
    if (one.n) player_set_output(one.v[0].name, one.v[0].id);
    CHECK(wait_for(2, PLAYER_PLAYING, 3.1, 1000));
    player_get_status(&s);
    CHECK(!s.absent);

    /* Whoever pauses meanwhile is not surprised by music later. */
    player_set_output("Kaiku", "");
    CHECK(wait_for(2, PLAYER_PAUSED, 3.1, 1000));
    player_set_paused(true);
    player_get_status(&s);
    CHECK(!s.absent && s.state == PLAYER_PAUSED);
    player_set_output(NULL, NULL);
    usleep(300000);
    player_get_status(&s);
    CHECK(s.state == PLAYER_PAUSED);
    player_set_paused(false);
    CHECK(wait_for(2, PLAYER_PLAYING, 3.2, 1000));
    player_set_output("Kaiku", "");
    CHECK(wait_for(2, PLAYER_PAUSED, 3.2, 1000));
    player_set_paused(false); /* still not there */
    usleep(200000);
    player_get_status(&s);
    CHECK(s.absent && s.state == PLAYER_PAUSED);
    player_stop();
    CHECK(wait_for(0, PLAYER_STOPPED, 0, 1000));
    uint32_t id;
    char msg[160];
    CHECK(!player_take_error(&id, msg, sizeof msg));
    player_shutdown();
    output_list_free(&one);
    unlink(a), unlink(b);
    free(a), free(b);
}

static void test_player(void)
{
    char *a = make_wav("a.wav", 44100, 44100), *b = make_wav("b.wav", 44100, 44100),
         *c = make_wav("c.wav", 48000, 48000 * 20), *bad = path_join(dir, "bad.mp3");
    write_file(bad, "nonsense", 8);
    tags t;
    tags_read(a, &t);
    CHECK(t.playable && fabsf(t.duration - 1.0f) < 0.01f);
    tags_free(&t);
    tags_read(bad, &t);
    CHECK(!t.playable);
    tags_free(&t);

    CHECK(player_init(true));
    player_play(a, 1, 0, false);
    player_set_next(b, 2);
    CHECK(wait_for(1, PLAYER_PLAYING, 0.2, 2000));
    CHECK(wait_for(2, PLAYER_PLAYING, 0.2, 3000)); /* gapless: same rate */
    player_set_next(c, 3);
    CHECK(wait_for(3, PLAYER_PLAYING, 0.2, 3000)); /* the rate changes */
    player_seek(15);
    CHECK(wait_for(3, PLAYER_PLAYING, 15.2, 2000));
    player_set_paused(true);
    CHECK(wait_for(3, PLAYER_PAUSED, 15.2, 1000));
    player_status s1, s2;
    usleep(200000);
    player_get_status(&s1);
    usleep(200000);
    player_get_status(&s2);
    CHECK(s1.position == s2.position);
    player_seek(5);
    player_set_paused(false);
    CHECK(wait_for(3, PLAYER_PLAYING, 5.1, 1000));
    player_get_status(&s1);
    CHECK(s1.position < 8);

    /* A successor that was already queued can still be replaced. */
    player_set_next(b, 4);
    player_seek(17.5);
    usleep(600000);
    player_set_next(a, 5);
    CHECK(wait_for(5, PLAYER_PLAYING, 0.1, 5000));
    CHECK(wait_for(0, PLAYER_STOPPED, 0, 4000)); /* nothing follows */

    uint32_t id = 0;
    char msg[160];
    CHECK(!player_take_error(&id, msg, sizeof msg));
    player_play(bad, 6, 0, false);
    usleep(300000);
    CHECK(player_take_error(&id, msg, sizeof msg) && id == 6);
    CHECK(wait_for(0, PLAYER_STOPPED, 0, 100));

    /* The equalizer acts at once, on audio that has long been decoded. */
    char *level = make_level("level.wav", 0.5f, 48000 * 3, NULL);
    player_play(level, 10, 0, false);
    CHECK(wait_for(10, PLAYER_PLAYING, 0.3, 1000) && fabsf(heard() - 0.5f) < 0.01f);
    eq_settings boost = {.on = true, .db = {[5] = 12}}; /* makes room by 12 dB */
    player_set_eq(&boost);
    usleep(300000);
    CHECK(fabsf(heard() - 0.5f * 0.2512f) < 0.01f);
    unlink(level);
    free(level);

    player_play(c, 7, 12, true);
    CHECK(wait_for(7, PLAYER_PAUSED, 12, 1000));
    for (int i = 0; i < 200; i++) { /* hammer the command interface */
        if (i % 3 == 0) player_seek(i % 20);
        if (i % 7 == 0) player_play(i % 2 ? a : c, 8, 0, false);
        if (i % 5 == 0) player_set_next(i % 2 ? b : NULL, 9);
        if (i % 11 == 0) player_set_paused(i % 2);
        if (i % 13 == 0) player_set_gain_mode((gain_mode)(i % 3));
        if (i % 17 == 0) player_set_crossfade(i % 3);
        eq_settings eq = {.on = i % 4, .db = {[3] = (int8_t)(i % 12)}};
        player_set_eq(&eq);
        static float tap[FFT_SIZE * 2];
        player_tap(tap, FFT_SIZE);
        usleep(2000);
    }
    player_shutdown();
    unlink(a), unlink(b), unlink(c), unlink(bad);
    free(a), free(b), free(c), free(bad);
}

/* ------------------------------------------------------------- stations --- */

static buf songs[2]; /* two seconds of Ogg Opus each */
static int server_fd;
static char server_url[64];
static _Atomic int visits;

static void flush_pages(ogg_stream_state *os, buf *out, bool all)
{
    ogg_page p;
    while (all ? ogg_stream_flush(os, &p) : ogg_stream_pageout(os, &p)) {
        buf_add(out, p.header, (size_t)p.header_len);
        buf_add(out, p.body, (size_t)p.body_len);
    }
}

static void make_song(buf *out, int serial, const char *title)
{
    int e;
    OpusEncoder *enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &e);
    ogg_stream_state os;
    ogg_stream_init(&os, serial);
    static const uint8_t head[] = "OpusHead\x01\x02\x00\x00\x80\xbb\x00\x00\x00\x00";
    buf comment = {0};
    buf_str(&comment, "OpusTags");
    put32(&comment, 1), buf_str(&comment, "x"), put32(&comment, 1), put32(&comment, (unsigned)strlen(title) + 6);
    buf_printf(&comment, "TITLE=%s", title);
    ogg_stream_packetin(&os, &(ogg_packet){.packet = (uint8_t *)head, .bytes = 19, .b_o_s = 1});
    flush_pages(&os, out, true);
    ogg_stream_packetin(&os, &(ogg_packet){.packet = (uint8_t *)comment.p, .bytes = (long)comment.n, .packetno = 1});
    flush_pages(&os, out, true);
    for (int i = 0; i < 100; i++) {
        static float pcm[960 * 2];
        uint8_t data[1500];
        for (int k = 0; k < 960; k++) pcm[k * 2] = pcm[k * 2 + 1] = 0.3f * sinf((float)(i * 960 + k) * 0.06f);
        int n = opus_encode_float(enc, pcm, 960, data, sizeof data);
        ogg_stream_packetin(&os, &(ogg_packet){.packet = data, .bytes = n, .e_o_s = i == 99,
                                               .granulepos = (i + 1) * 960, .packetno = i + 2});
        flush_pages(&os, out, i % 10 == 9);
    }
    flush_pages(&os, out, true);
    ogg_stream_clear(&os);
    opus_encoder_destroy(enc);
    free(comment.p);
}

static bool send_data(int fd, const void *data, size_t n)
{
    for (const char *p = data; n;) {
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);
        if (r <= 0) return false;
        p += r, n -= (size_t)r;
    }
    return true;
}
static bool send_text(int fd, const char *s) { return send_data(fd, s, strlen(s)); }

/* Plays the station directory. The searches name what should come back. */
static void serve_directory(int fd, const char *q)
{
#define ONE "{\"name\":\" Jazz \\\"One\\\" \",\"url\":\"http://a/1\",\"votes\":5,\"tags\":\"jazz,smooth,night,late\",\"country\":\"x\"," \
            "\"countrycode\":\"FI\",\"codec\":\"MP3\",\"bitrate\":128,\"hls\":0,\"geo\":{\"a\":[1,{\"b\":\"]\"}],\"c\":null}}"
#define TWO "{ \"codec\" : \"FLAC\", \"bitrate\" : 1411 , \"url\" : \"https://b/2\", \"name\" : \"Y\\u00f6\\ud83c\\udfb5\\u0007\\ud800!\"," \
            " \"tags\" : \"smooth jazz\", \"country\" : \"Atlantis\", \"countrycode\" : \"\", \"hls\" : 0 }"
#define BAD "{\"name\":\"Jazz A\",\"url\":\"http://a/3\",\"codec\":\"AAC\",\"hls\":0},{\"name\":\"Jazz B\",\"url\":\"http://a/4\"," \
            "\"codec\":\"MP3\",\"hls\":1},{\"name\":\"Jazz C\",\"url\":\"ftp://a/5\",\"codec\":\"MP3\"},{},{\"url\":\"http://a/ 6\",\"codec\":\"MP3\"}"
    static const char head[] = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n";
    if (strstr(q, "&name=silent")) {
        char c;
        recv(fd, &c, 1, 0);
        return;
    }
    send_text(fd, head);
    if (strstr(q, "&name=damaged")) send_text(fd, "[" ONE ",{\"name\":\"cut o");
    else if (strstr(q, "&name=aac")) send_text(fd, "[{\"name\":\"aac\",\"url\":\"http://a/3\",\"codec\":\"AAC+\",\"hls\":0}]");
    else if (strstr(q, "&countrycode=FI")) send_text(fd, "[" ONE "]");
    else if (strstr(q, "&name=jazz ")) send_text(fd, " [ " BAD " , " ONE " ] ");
    else if (strstr(q, "&tagList=smooth%2Cjazz ") || strstr(q, "&tagList=jazz ")) send_text(fd, "[" TWO "," ONE "]");
    else send_text(fd, "[]");
#undef ONE
#undef TWO
#undef BAD
}

static void *serve(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char q[2048];
    size_t n = 0;
    for (ssize_t r; n < sizeof q - 1 && (r = recv(fd, q + n, sizeof q - 1 - n, 0)) > 0;) {
        n += (size_t)r;
        q[n] = 0;
        if (strstr(q, "\r\n\r\n")) break;
    }
    q[n] = 0;
#define PATH(p) (!strncmp(q, "GET " p " ", sizeof p + 4))
    if (PATH("/icy")) { /* metadata in the middle of the words */
        send_text(fd, "ICY 200 OK\r\nicy-name: Caf\xe9 \x01Radio\r\nicy-br: 128,128\r\nicy-metaint: 5\r\n\r\n");
        char meta[33] = "\x02StreamTitle='It's - ok';x"; /* padded to twice 16 bytes */
        send_text(fd, "hello");
        send_data(fd, meta, sizeof meta);
        send_data(fd, "world\0again", 11);
    } else if (PATH("/chunked")) {
        send_text(fd, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Type: Audio/MPEG; x=y\r\n\r\n4;a=b\r\nabcd\r\nA\r\n");
        usleep(20000);
        send_text(fd, "efghijklmn\r\n0\r\n\r\n");
    } else if (PATH("/length")) {
        send_text(fd, "HTTP/1.0 200 OK\nContent-Length: 3\n\nabcdef");
    } else if (PATH("/moved")) {
        send_text(fd, "HTTP/1.1 302 Found\r\nLocation: lists/a.pls?x=1#y\r\n\r\n");
    } else if (PATH("/lists/a.pls?x=1")) {
        send_text(fd, "HTTP/1.1 200 OK\r\n\r\n[playlist]\r\nNumberOfEntries=1\r\nFile1=b.m3u\r\nTitle1=x\r\n");
    } else if (PATH("/lists/b.m3u")) {
        send_text(fd, "HTTP/1.1 200 OK\r\nContent-Type: audio/x-mpegurl\r\n\r\n#EXTM3U\n#EXTINF:-1,x\n\n/icy\n");
    } else if (PATH("/loop")) {
        send_text(fd, "HTTP/1.1 301 Moved\r\nLocation: /loop\r\n\r\n");
    } else if (PATH("/hls")) {
        send_text(fd, "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\n\r\n#EXTM3U\n#EXT-X-VERSION:3\nx.ts\n");
    } else if (PATH("/page")) {
        send_text(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n\r\n<html>");
    } else if (PATH("/aac")) {
        send_text(fd, "HTTP/1.1 200 OK\r\nContent-Type: audio/aacp\r\nicy-name: x\r\n\r\n\xff\xf1xxxxxxxx");
    } else if (PATH("/garbage")) {
        send_text(fd, "SSH-2.0-OpenSSH\r\n");
    } else if (!strncmp(q, "GET /json/stations/search?", 26)) {
        serve_directory(fd, q);
    } else if (PATH("/silent")) {
        recv(fd, q, 1, 0);
    } else if (PATH("/radio") || PATH("/once")) { /* breaks off after two songs */
        atomic_fetch_add(&visits, 1);
        send_text(fd, PATH("/once") ? "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" : "HTTP/1.1 200 OK\r\nicy-name: Test FM\r\n\r\n");
        for (int i = 0; i < 2; i++) {
            char size[32];
            snprintf(size, sizeof size, "%zx\r\n", songs[i].n);
            if (PATH("/once")) send_text(fd, size);
            if (!send_data(fd, songs[i].p, songs[i].n)) break;
            if (PATH("/once")) send_text(fd, "\r\n");
        }
        if (PATH("/once")) send_text(fd, "0\r\n\r\n");
    } else {
        send_text(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
    }
#undef PATH
    close(fd);
    return NULL;
}

static void *serve_all(void *arg)
{
    (void)arg;
    pthread_t t[256];
    int n = 0;
    for (int fd; n < 256 && (fd = accept(server_fd, NULL, NULL)) >= 0;)
        pthread_create(&t[n++], NULL, serve, (void *)(intptr_t)fd);
    while (n) pthread_join(t[--n], NULL);
    return NULL;
}

static stream *visit(const char *path, int cancel, const char **err)
{
    char url[128];
    snprintf(url, sizeof url, "%s%s", server_url, path);
    return stream_open(url, cancel, err);
}

static void check_body(const char *path, const char *want, bool live)
{
    const char *err = "";
    stream *s = visit(path, -1, &err);
    if (!s) printf("  %s: %s\n", path, err);
    CHECK(s != NULL);
    if (!s) return;
    char got[64] = "", first[3] = "";
    CHECK(stream_peek(s, first, 2) == 2 && !strncmp(first, want, 2));
    for (size_t n = 0, r; (r = stream_read(s, got + n, 7)) && n < 50; n += r) got[n + r] = 0;
    if (strcmp(got, want)) printf("  %s: %s\n", path, got);
    CHECK(!strcmp(got, want));
    CHECK(stream_live(s) == live);
    if (!strcmp(want, "helloworldagain")) {
        CHECK(!strcmp(stream_name(s), "Caf\xc3\xa9  Radio"));
        CHECK(!strcmp(stream_title(s), "It's - ok"));
        CHECK(stream_kbps(s) == 128);
    }
    stream_close(s);
}

static void check_refused(const char *path, const char *want)
{
    const char *err = "";
    char url[128];
    snprintf(url, sizeof url, "%s%s", server_url, path);
    decoder *d = decoder_open(url, -1, &err);
    if (d || !strstr(err, want)) printf("  %s: %s\n", path, err);
    CHECK(!d && strstr(err, want));
    decoder_close(d);
}

static void *cancel_soon(void *arg)
{
    uint64_t one = 1;
    usleep(100000);
    return write(*(int *)arg, &one, sizeof one) == sizeof one ? arg : NULL;
}

static void check_country(const char *query, const char *code, const char *rest)
{
    char got[256];
    const char *c = stations_country(query, got, sizeof got);
    if (strcmp(c ? c : "", code) || strcmp(got, rest)) printf("  %s -> %s, %s\n", query, c ? c : "none", got);
    CHECK(!strcmp(c ? c : "", code) && !strcmp(got, rest));
}

/* The names that a search finds, separated by "|", or the error. */
static void check_found(const char *query, const char *want)
{
    station_list l = {0};
    stations_search(query);
    for (int i = 0; i < 300 && !stations_poll(&l); i++) usleep(10000);
    buf b = {0};
    buf_str(&b, l.error);
    for (size_t i = 0; i < l.n; i++) buf_printf(&b, "%s%s/%s/%s", i ? "|" : "", l.v[i].name, l.v[i].about, l.v[i].format);
    if (!l.n && l.unsupported) buf_str(&b, "unsupported");
    if (strcmp(b.p, want)) printf("  %s: %s\n", query, b.p);
    CHECK(!strcmp(b.p, want) && !stations_busy());
    free(b.p);
    station_list_free(&l);
}

static void test_directory(void)
{
    check_country("suomi", "FI", "");
    check_country(" Radio  SUOMI, rock ", "FI", "radio rock");
    check_country("fi", "FI", "");
    check_country("NZ", "NZ", "");
    check_country("no jazz", "", "no jazz");
    check_country("jazz new zealand", "NZ", "jazz");
    check_country("South Korea", "KR", "");
    check_country("\xc3\x96sterreich", "AT", "");
    check_country("T\xc3\x9cRK\xc4\xb0YE", "TR", "");
    check_country("\xd0\xa0\xd0\xbe\xd1\x81\xd1\x81\xd0\xb8\xd1\x8f", "RU", "");
    check_country("finlandia", "", "finlandia");
    check_country("", "", "");
    CHECK(!strcmp(stations_country_name("BA"), "Bosnia and Herzegovina") && !*stations_country_name("XX"));
    setenv("LC_ALL", "fi_FI.UTF-8", 1);
    CHECK(stations_home() && !strcmp(stations_home(), "FI"));
    stations_server = server_url;
    stations_init();
    check_found("", "Jazz \"One\"/jazz, smooth, night/MP3 128"); /* in the country of the locale */
    setenv("LC_ALL", "C.UTF-8", 1);
    CHECK(!stations_home());
    check_found("", "");
    check_found("finland", "Jazz \"One\"/jazz, smooth, night/MP3 128");
    check_found("jazz", "Jazz \"One\"/Finland \xc2\xb7 jazz, smooth, night/MP3 128|"
                        "Y\xc3\xb6\xf0\x9f\x8e\xb5 \xef\xbf\xbd!/Atlantis \xc2\xb7 smooth jazz/FLAC");
    check_found("Smooth Jazz", "Y\xc3\xb6\xf0\x9f\x8e\xb5 \xef\xbf\xbd!/Atlantis \xc2\xb7 smooth jazz/FLAC|"
                               "Jazz \"One\"/Finland \xc2\xb7 jazz, smooth, night/MP3 128");
    check_found("jazz suomi", "Jazz \"One\"/jazz, smooth, night/MP3 128");
    check_found("aac", "unsupported");
    check_found("damaged", "the answer is damaged");
    /* A new search does not wait for the old one, and neither does the end. */
    uint64_t start = now_ns();
    stations_search("silent");
    usleep(100000);
    check_found("finland", "Jazz \"One\"/jazz, smooth, night/MP3 128");
    stations_search("silent");
    usleep(100000);
    stations_shutdown();
    CHECK(now_ns() - start < 1000000000u);
    stations_init();
    stations_server = "http://127.0.0.1:1";
    check_found("x", "cannot connect to 127.0.0.1: Connection refused");
    stations_shutdown();
    unsetenv("LC_ALL");
}

static bool wait_song(const char *title, int ms)
{
    for (; ms > 0; ms -= 10, usleep(10000)) {
        player_status s;
        player_get_status(&s);
        if (!strcmp(s.title, title) && !s.waiting) return true;
    }
    return false;
}

static void test_stations(void)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t n = sizeof a;
    server_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(!bind(server_fd, (struct sockaddr *)&a, sizeof a) && !listen(server_fd, 16) &&
          !getsockname(server_fd, (struct sockaddr *)&a, &n));
    snprintf(server_url, sizeof server_url, "http://127.0.0.1:%d", ntohs(a.sin_port));
    pthread_t server, helper;
    pthread_create(&server, NULL, serve_all, NULL);

    CHECK(path_is_url("http://a") && path_is_url("HTTPS://a/b") && !path_is_url("http:///x") && !path_is_url("/http://a"));
    check_body("/icy", "helloworldagain", true);
    check_body("/chunked", "abcdefghijklmn", false);
    check_body("/length", "abc", false);
    check_body("/moved", "helloworldagain", true);
    check_refused("/loop", "too many");
    check_refused("/hls", "HLS");
    check_refused("/page", "web page");
    check_refused("/aac", "AAC");
    check_refused("/garbage", "not an answer");
    check_refused("/none", "404");
    const char *err = "";
    CHECK(!stream_open("http://127.0.0.1:1/", -1, &err) && strstr(err, "connect"));
    CHECK(!stream_open("http://a b/", -1, &err) && !stream_open("http://a:99999/", -1, &err) && strstr(err, "valid"));
    int cancel = eventfd(0, EFD_CLOEXEC);
    pthread_create(&helper, NULL, cancel_soon, &cancel);
    uint64_t start = now_ns();
    CHECK(!visit("/silent", cancel, &err) && err == stream_cancelled && now_ns() - start < 1000000000u);
    pthread_join(helper, NULL);
    close(cancel);

    test_directory();
    make_song(&songs[0], 1, "First");
    make_song(&songs[1], 2, "Second");
    char radio[128], once[128], silent[128];
    snprintf(radio, sizeof radio, "%s/radio", server_url);
    snprintf(once, sizeof once, "%s/once", server_url);
    snprintf(silent, sizeof silent, "%s/silent", server_url);
    char *file = make_wav("after.wav", 44100, 44100 * 5);
    if (!player_init(true)) return;
    player_play(radio, 1, 30, false);
    CHECK(wait_song("First", 3000));
    player_status s;
    player_get_status(&s);
    CHECK(s.id == 1 && !strcmp(s.station, "Test FM") && s.duration == 0 && s.position < 1.5 && s.info.format == FMT_OPUS);
    CHECK(fabsf(heard()) <= 0.4f);
    uint32_t serial = s.serial;
    player_seek(100); /* has no effect */
    CHECK(wait_song("Second", 3000));
    /* The server has closed the connection, so the player opens another one. */
    CHECK(wait_song("First", 5000) && atomic_load(&visits) >= 2);
    player_get_status(&s);
    CHECK(s.serial == serial && s.position > 3 && s.position < 9);
    /* A long pause disconnects, and the station starts afresh. */
    player_set_paused(true);
    usleep(2200000);
    int before = atomic_load(&visits);
    usleep(500000);
    CHECK(atomic_load(&visits) == before);
    player_set_paused(false);
    for (int i = 0; i < 300 && s.serial == serial; i++, usleep(10000)) player_get_status(&s);
    CHECK(wait_song("First", 3000) && atomic_load(&visits) > before);
    CHECK(s.serial != serial && s.position < 2);

    /* A stream with an end is followed by the next track. */
    player_play(once, 2, 0, false);
    player_set_next(file, 3);
    CHECK(wait_for(2, PLAYER_PLAYING, 0.1, 3000));
    CHECK(wait_for(3, PLAYER_PLAYING, 0.1, 7000));
    /* Commands get through although a server keeps the decoder thread waiting. */
    player_play(silent, 4, 0, false);
    usleep(200000);
    player_get_status(&s);
    CHECK(s.state == PLAYER_PLAYING && s.waiting && !s.id);
    start = now_ns();
    player_play(file, 5, 0, false);
    CHECK(wait_for(5, PLAYER_PLAYING, 0, 1000) && now_ns() - start < 1000000000u);
    uint32_t id;
    char msg[200];
    CHECK(!player_take_error(&id, msg, sizeof msg));
    player_play(silent, 6, 0, false);
    usleep(100000);
    start = now_ns();
    player_shutdown();
    CHECK(now_ns() - start < 1000000000u);

    shutdown(server_fd, SHUT_RDWR);
    pthread_join(server, NULL);
    close(server_fd);
    unlink(file);
    free(file), free(songs[0].p), free(songs[1].p);
}

/* Stations in playlists and in the listening history. */
static void test_station_lists(void)
{
    char *file = path_join(dir, "radio.m3u8");
    static const char text[] = "#EXTM3U\n#EXTINF:-1 logo=\"a,b\",One, FM\nhttp://a/1\n#EXTINF:-1,\nhttps://b/2\nmms://c/3\n";
    tracklist l = {0};
    write_file(file, text, sizeof text - 1);
    for (int i = 0; i < 2; i++) { /* also after saving it */
        CHECK(playlist_load(&l, file) && l.n == 2);
        CHECK(!strcmp(l.v[0]->path, "http://a/1") && l.v[0]->title && !strcmp(l.v[0]->title, "One, FM"));
        CHECK(!strcmp(l.v[1]->path, "https://b/2") && !l.v[1]->title);
        CHECK(tl_remove_missing(&l) == 0);
        CHECK(playlist_save(&l, file));
        tl_clear(&l);
    }
    char *history = path_join(dir, "history");
    stats_init(history);
    stats_name("http://a/1", "Old");
    stats_like("http://a/1", true);
    stats_name("http://a/1", "One\tFM");
    stats_free();
    stats_init(history);
    stats_favourites(&l);
    CHECK(l.n == 1 && !strcmp(l.v[0]->path, "http://a/1") && l.v[0]->title && !strcmp(l.v[0]->title, "One FM"));
    stats_free();
    tl_free(&l);
    unlink(file), unlink(history);
    free(file), free(history);
}

/* What was chosen: a theme, or the one that the dc programs share. */
static void test_theme_choice(void)
{
    char *dc = path_join(dir, "dc"), *conf = path_join(dc, "config"), msg[128], name[80];
    setenv("XDG_CONFIG_HOME", dir, 1);
    theme_init(dir);
    CHECK(theme_current() == -1 && !strcmp(TH.name, "default"));
    theme_restore("nord", true); /* the last one used, before version 1.6 */
    CHECK(!strcmp(TH.name, "nord") && theme_current() >= 0);
    theme_restore("default", true);
    CHECK(theme_current() == -1);
    CHECK(theme_choice("Shared") == -1 && theme_choice("nonsense") == -2);
    theme_select(theme_choice("gruvbox"));
    CHECK(theme_save(false, msg, sizeof msg) && !strcmp(TH.name, "gruvbox") && access(conf, F_OK));
    CHECK(theme_save(true, msg, sizeof msg) && theme_current() == -1 && !strcmp(TH.name, "gruvbox"));
    CHECK(!strcmp(theme_choice_name(-1, name, sizeof name), "shared (gruvbox)"));
    theme_init(dir);
    theme_restore("nord", true);
    CHECK(theme_current() == -1 && !strcmp(TH.name, "gruvbox"));
    theme_restore("nord", false);
    CHECK(theme_current() >= 0 && !strcmp(TH.name, "nord"));
    theme_restore("shared", false);
    CHECK(theme_current() == -1 && !strcmp(TH.name, "gruvbox"));
    theme_restore("gone", false);
    CHECK(theme_current() == -1);
    unsetenv("XDG_CONFIG_HOME");
    unlink(conf);
    rmdir(dc);
    free(conf), free(dc);
}

/* A program that answers as wpctl or pactl does, and writes down what it is told. */
static void fake(const char *name, const char *script)
{
    char *p = path_join(dir, name);
    write_file(p, script, strlen(script));
    chmod(p, 0755);
    free(p);
}

static bool sound_becomes(int volume, bool muted)
{
    int v = -1;
    bool m = false;
    for (int i = 0; i < 500; i++) {
        sound_poll(20);
        if (sound_get(&v, &m) && v == volume && m == muted) return true;
        usleep(10000);
    }
    printf("the volume is %d%s\n", v, m ? ", muted" : "");
    return false;
}

static void test_sound(void)
{
    static const char tool[] = "#!/bin/sh\ncd \"${0%/*}\"\ncase $1 in get-volume|get-sink-volume) cat out;;\n"
                               "get-sink-mute) ;;\n*) echo \"$*\" >> told;; esac\n";
    char *path = xstrdup(getenv("PATH")), *with = NULL, *told = path_join(dir, "told"), *text;
    int v;
    bool m;
    if (asprintf(&with, "%s:/usr/bin:/bin", dir) < 0) return;
    setenv("PATH", dir, 1);
    sound_init();
    CHECK(sound_timeout(1000) == -1 && sound_fd() == -1 && !sound_get(&v, &m));
    setenv("PATH", with, 1);

    fake("out", "Volume: 0.45\n");
    fake("wpctl", tool);
    sound_init();
    CHECK(sound_fd() >= 0 && !sound_get(&v, &m));
    CHECK(sound_becomes(45, false));
    fake("out", "Volume: 1.20 [MUTED]\n"); /* another output */
    CHECK(sound_becomes(120, true));
    sound_set(115, false);
    sound_set(100, false);
    sound_set(5, false); /* the ones between may be left out, the last one not */
    CHECK(sound_get(&v, &m) && v == 5 && !m);
    sound_quit();
    text = read_file(told, 4096, NULL);
    CHECK(text && strstr(text, "set-mute @DEFAULT_AUDIO_SINK@ 0\n"));
    CHECK(text && strstr(text, "set-volume @DEFAULT_AUDIO_SINK@ 0.05\n"));
    free(text);
    unlink(told);

    fake("wpctl", "#!/bin/sh\nexit 1\n");
    fake("pactl", tool);
    fake("out", "Volume: front-left: 39322 /  60% / -13.31 dB,   front-right: 26214 /  40% / -23.88 dB\n"
                "        balance -0.33\nMute: yes\n");
    sound_init();
    CHECK(sound_becomes(60, true));
    sound_set(60, false); /* only the mute */
    sound_quit();
    text = read_file(told, 4096, NULL);
    CHECK(text && !strcmp(text, "set-sink-mute @DEFAULT_SINK@ 0\n"));
    free(text);
    unlink(told);

    /* A chosen output. wpctl finds its number, pactl takes the name. */
    fake("pactl", "#!/bin/sh\nexit 1\n");
    fake("wpctl", "#!/bin/sh\ncd \"${0%/*}\"\ncase \"$*\" in status*) echo ' |  *   46. bluez.AA.1 [vol: 0.40]'; echo ' | 47. usb [vol: 1]';;\n"
                  "'get-volume 46') cat out;;\nget-volume*) exit 1;;\n*) echo \"$*\" >> told;; esac\n");
    fake("out", "Volume: 0.33\n");
    sound_init();
    sound_target("bluez.AA.1");
    CHECK(!sound_get(&v, &m) && sound_becomes(33, false) && !sound_lost());
    sound_set(40, false);
    for (int i = 0; i < 200 && access(told, F_OK); i++) usleep(10000), sound_poll(20);
    sound_target("another");
    for (int i = 0; i < 200 && !sound_lost(); i++) usleep(10000), sound_poll(20);
    CHECK(sound_lost() && !sound_get(&v, &m));
    sound_quit();
    text = read_file(told, 4096, NULL);
    CHECK(text && !strcmp(text, "set-volume 46 0.40\n"));
    free(text);
    unlink(told);
    fake("pactl", tool);
    fake("out", "Volume: front-left: 39322 /  61%\nMute: no\n");
    sound_target("bluez.AA.1");
    sound_init();
    CHECK(sound_becomes(61, false));
    sound_set(50, false);
    sound_quit();
    text = read_file(told, 4096, NULL);
    CHECK(text && !strcmp(text, "set-sink-volume bluez.AA.1 50%\n"));
    free(text);

    setenv("PATH", path, 1);
    static const char *const files[] = {"out", "told", "wpctl", "pactl"};
    for (size_t i = 0; i < LEN(files); i++) {
        char *p = path_join(dir, files[i]);
        unlink(p);
        free(p);
    }
    free(path), free(with), free(told);
}

int main(void)
{
    if (!mkdtemp(dir)) return 1;
    test_theme_choice();
    test_sound();
    test_text();
    test_parsing();
    test_paths();
    test_player_names();
    test_lists();
    test_playlist_files();
    test_fft();
    test_notes();
    test_visualizers();
    test_loudness();
    test_equalizer();
    test_lyrics();
    test_stats();
    test_dbus();
    test_library();
    test_artists();
    test_outputs();
    test_player();
    test_crossfade();
    test_station_lists();
    test_stations();
    rmdir(dir);
    printf("%d checks, %d failed\n", checks, failures);
    return failures != 0;
}
