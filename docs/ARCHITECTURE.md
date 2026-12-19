# Architecture

## Threads

| Thread         | Work                                          | Blocks on                 |
|----------------|-----------------------------------------------|---------------------------|
| UI (main)      | input, all application state, drawing         | `poll()`                  |
| Decoder        | opens files, decodes, owns the sound device   | condition variable        |
| Audio callback | copies samples from the ring buffer           | never                     |
| Worker         | walks folders, reads tags                     | condition variable        |

The UI thread talks to the others through short critical sections and is woken
by event file descriptors. Application state needs no locks, because only the UI
thread touches it.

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
