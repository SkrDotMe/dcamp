# Architecture

## Threads

| Thread         | Work                                          | Blocks on                 |
|----------------|-----------------------------------------------|---------------------------|
| UI (main)      | input, all application state, drawing         | `poll()`                  |
| Decoder        | opens files, decodes, owns the sound device   | condition variable        |
| Audio callback | copies samples from the ring buffer           | never                     |
| Worker         | walks folders, reads tags                     | condition variable        |
| Library        | keeps the search index up to date             | condition variable        |

The UI thread talks to the others through short critical sections and is woken
by event file descriptors. Application state needs no locks, because only the UI
thread touches it.

ThreadSanitizer reports one race, inside stb_vorbis: every opened file fills the
same global CRC table. All threads write identical values, so it is harmless.

## Modules

| File                | Responsibility                                                     |
|---------------------|--------------------------------------------------------------------|
| `main.c`            | command line, startup, event loop                                  |
| `app.c`             | queue logic, shuffle, playlists, saving of state                   |
| `input.c`, `draw.c` | keys and mouse to operations; state to screen                      |
| `term.c`            | raw mode, input decoding, cell grid with differential output       |
| `theme.c`           | built-in and user themes, colour interpolation                     |
| `vis.c`, `fft.c`    | visualizers and the spectrum analysis behind them                  |
| `player.c`          | ring buffer, decoder thread, sound device                          |
| `decoder.c`         | one interface over the bundled decoders                            |
| `tags.c`            | ID3, Vorbis comments and durations, without decoding audio         |
| `playlist.c`        | reference-counted tracks, list editing, undo, M3U                  |
| `worker.c`          | background jobs                                                    |
| `library.c`         | index of the music library, its cache and the search               |
| `remote.c`          | control socket: both the running player and `dcamp --next`         |
| `mpris.c`, `dbus.c` | media keys and desktop controls; the D-Bus protocol beneath        |
| `common.c`          | memory, UTF-8, paths, natural sorting                              |

## Audio path

The decoder writes straight into a ring buffer of 2^18 stereo frames (5.4 s at
48 kHz). Read and write positions are 64-bit counters that only grow; the index
is the counter modulo the size.

- **Seeking** does not clear the buffer. The decoder raises a `skip` position,
  and the callback jumps there and cross-fades a few milliseconds to avoid a
  click.
- **Gapless transitions** need no special case: the next file continues at the
  same write position. A list of segments maps buffer positions to tracks, so
  the interface changes exactly when the new track becomes audible.
- **Efficient sleeping:** the decoder refills the buffer when it is half empty
  and sleeps for the computed time in between, about every two seconds.
- **Pausing** fades out and, after 1.5 seconds, closes the device. A paused
  player causes no wakeups at all.
- **Visualization** reads the samples behind the read position, which the writer
  leaves untouched for 2^15 frames. The callback therefore does no extra work.
  The position is interpolated between callbacks and corrected for the output
  latency, which keeps picture and sound together.

## Loudness

`tags.c` reads ReplayGain values from Vorbis comments, ID3v2 and APEv2 tags and
the R128 values of Opus, which refer to -23 LUFS and are raised by 5 dB to match.
`loudness_db()` turns them into one gain that never lets the peak exceed full
scale. The decoder applies it before the samples enter the ring buffer, so
neighbouring tracks can differ without a step at the wrong moment. Changing the
mode decodes again from the current position.

## Library

The library thread walks the folder, compares the size and modification time of
each file with its index and reads tags only where they differ. It publishes
finished catalogs that are never modified afterwards, so a search runs on the UI
thread without holding a lock. Each song has one case-folded string of all its
fields, and a query matches when every word occurs in it. The index is stored in
`~/.cache/dcamp/library` and can be deleted at any time.

Scanning starts when the search is opened, not at program start.

## Control from outside

`dcamp --next` connects to the Unix socket of the running player, sends commands
separated by NUL bytes, closes its sending side and prints the answer. Only the
same user can open the socket. The first player that starts owns it, which a lock
file decides.

`mpris.c` publishes `org.mpris.MediaPlayer2.dcamp` on the session bus. After each
round of the event loop it compares the state with what was last announced and
sends the differences, so no other module has to know about D-Bus. Without a
session bus the player works as usual.

## Drawing

Every frame is composed into a grid of cells and compared with the previous one.
Only differences are sent, with the fewest possible cursor movements and colour
changes, in one `write()` inside a synchronized update. The program redraws when
something changes, or at the chosen frame rate while a visualizer is moving.

Text from files and tags is never sent raw: control characters are replaced and
bidirectional controls dropped, so a file name cannot manipulate the terminal.

## Shuffle

Each track has a sort key. Played tracks get small, increasing keys; the others
have large random ones. The next track is the one with the smallest key above the
current. This gives a stable look-ahead for gapless playback, a history that can
be walked in both directions, and no repeats before every track was heard.

## Adding a format

1. Add the decoder source to `third_party/` and to the `Makefile`.
2. Extend `audio_format`, `format_sniff()` and the switch statements in
   `decoder.c`.
3. Add a reader to `tags.c`.

Output must be interleaved float at the native rate.

## Adding a visualizer

Add a value to `vis_mode`, a name to `names` and a draw function to `vis.c`. The
function gets a rectangle and the elapsed time, and returns `false` when the
picture has come to rest, so that the program can go back to sleep.
