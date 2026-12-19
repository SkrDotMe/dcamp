/* Unit tests for the parts that work without a terminal or a sound card. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "common.h"
#include "fft.h"
#include "player.h"
#include "playlist.h"
#include "tags.h"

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
                       "http://example.com/stream\r\n\r\nfile:///x/a%20b.opus\n/abs/\xc3\xa4.flac";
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

static bool wait_for(uint32_t id, player_state state, double pos, int ms)
{
    for (; ms > 0; ms -= 10, usleep(10000)) {
        player_status s;
        player_get_status(&s);
        if (!s.busy && s.state == state && s.id == id && s.position >= pos) return true;
    }
    return false;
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

    player_play(c, 7, 12, true);
    CHECK(wait_for(7, PLAYER_PAUSED, 12, 1000));
    for (int i = 0; i < 200; i++) { /* hammer the command interface */
        if (i % 3 == 0) player_seek(i % 20);
        if (i % 7 == 0) player_play(i % 2 ? a : c, 8, 0, false);
        if (i % 5 == 0) player_set_next(i % 2 ? b : NULL, 9);
        if (i % 11 == 0) player_set_paused(i % 2);
        static float tap[FFT_SIZE * 2];
        player_tap(tap, FFT_SIZE);
        usleep(2000);
    }
    player_shutdown();
    unlink(a), unlink(b), unlink(c), unlink(bad);
    free(a), free(b), free(c), free(bad);
}

int main(void)
{
    if (!mkdtemp(dir)) return 1;
    test_text();
    test_paths();
    test_lists();
    test_playlist_files();
    test_fft();
    test_player();
    rmdir(dir);
    printf("%d checks, %d failed\n", checks, failures);
    return failures != 0;
}
