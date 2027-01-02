# Architecture

## Threads

| Thread         | Work                                          | Blocks on                 |
|----------------|-----------------------------------------------|---------------------------|
| UI (main)      | input, all application state, drawing         | `poll()`                  |
| Decoder        | opens files and stations, decodes, owns the sound device | condition variable, network |
| Audio callback | equalizes and copies samples from the ring buffer | never                 |
| Worker         | walks folders, reads tags and lyrics, counts tracks | condition variable        |
| Library        | keeps the search index up to date             | condition variable        |
| Stations       | one search in the station directory, then ends | network                  |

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
| `output.c`          | the outputs of the system, and finding one by its name             |
| `sound.c`           | volume of the output in use, through `wpctl` or `pactl`            |
| `eq.c`              | equalizer: presets, filter design and processing                   |
| `decoder.c`         | one interface over the bundled decoders                            |
| `stream.c`          | radio stations: HTTP, TLS, redirects, playlists, song titles       |
| `stations.c`        | search in the directory of radio-browser.info                      |
| `tags.c`            | ID3, Vorbis comments and durations, without decoding audio         |
| `lyrics.c`          | finds lyrics and parses LRC                                        |
| `stats.c`           | play counts and favourites                                         |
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
- **Crossfades** are mixed by the decoder. Close to the end of a track its decoder
  becomes the "tail", the next track starts a new segment, and both are added with
  equal power. If the user picks another successor in the meantime, the write
  position moves back to where the fade began and the old decoder seeks there.
- **Efficient sleeping:** the decoder refills the buffer when it is half empty
  and sleeps for the computed time in between, about every two seconds.
- **Pausing** fades out and, after 1.5 seconds, closes the device. A paused
  player causes no wakeups at all.
- **Visualization** reads the samples behind the read position, which the writer
  leaves untouched for 2^15 frames. The callback therefore does no extra work.
  The position is interpolated between callbacks and corrected for the output
  latency, which keeps picture and sound together.

## Several players

Every player is a process of its own, so one that fails does not silence the others.
`--name` decides where it keeps its state (`players/NAME` in the state folder) and its
control socket (`dcamp-NAME.sock`, without a name `dcamp.sock`). A lock beside the socket
prevents two players with the same name. A second one without a name is a guest: it plays,
but has no socket and saves no settings.

- **Finding them:** `remote_names` tries every socket in the folder. There is no list
  that could be out of date after a crash.
- **The selected one** is a name in the file `dcamp.selected` beside the sockets. The
  command `select` writes it, and `selected=` in the status tells it to other programs.
  If that player is gone, the one without a name follows, and then the first by name.
- **A new player with a name** starts with the settings of the ordinary one, except for
  its queue and output. The library folder follows that of the ordinary one until another
  is chosen.
- **The history file** may be written by a guest too. Since a line replaces all that was
  known of a file, `stats.c` reads the lines that are new before it adds one.

## Chosen output

A chosen output is kept as a name and an id. The id decides first; the name finds
headphones that come back under another id. Before the device is opened, the decoder
thread asks for the current outputs over a new connection, because an old one may belong
to a sound server that is gone.

- **Nothing plays elsewhere:** miniaudio opens a stream for a given output with
  `PA_STREAM_DONT_MOVE`, so the sound server ends the stream when the output goes, and
  does not move it to the speakers.
- **Noticing it:** the server says nothing that miniaudio passes on, but the callback is
  no longer called. While a chosen output plays, the decoder thread wakes up twice a
  second and looks at the outputs again if the callback has been quiet for a second. If
  the output is there but stays quiet for three seconds, the device is opened again.
- **Waiting:** the player goes to the paused state with `resume` set and looks for the
  output every two seconds. Any pause, stop or new track of the user clears `resume`.
  Without it nothing is looked for until somebody presses play.
- **The menu** gets its list from the worker thread, so a slow sound server does not stop
  the interface.

## Radio stations

A station is a track whose path is an address, so the queue, playlists and history
need few special cases. `stream.c` turns the connection into a plain sequence of audio
bytes: it follows redirects and playlists, undoes the chunked encoding and removes the
song titles that Icecast and SHOUTcast servers put between the audio data. In Ogg
streams every song is a file of its own, and its tags contain the title.

- **TLS** comes from the OpenSSL of the system, loaded with `dlopen()` when it is first
  needed. Certificates and host names are always verified.
- **Blocking calls** are only made on the decoder thread. Every wait also watches an
  event file descriptor, which the UI thread raises to play something else, to stop or
  to quit. Looking up host names cannot be interrupted, so a detached thread does it.
- **Buffering:** the callback stays silent until 1.5 seconds have arrived, and again
  after the buffer has run dry.
- **Titles** start a new segment, like a new track does, so they change when the song
  becomes audible and not when its name arrives.
- **Lost connections** are opened again after 0, 1, 2, 4, 8 and 15 seconds. The clock
  starts over once ten seconds have been received. While paused, the connection is
  closed together with the sound device.

The station directory is asked through the same HTTP client. It compares names literally
and knows styles only as tags, so `stations.c` first separates a country from the query,
then asks for names and for tags, and checks the words of every answer itself. A small
JSON reader picks the few fields that matter. Every search has a thread of its own; a new
search cancels the previous one through its event descriptor and waits for its end, which
takes a few milliseconds. For tests, `STATIONS_SERVER` and `USER_AGENT` can be set when
compiling.

## Loudness

`tags.c` reads ReplayGain values from Vorbis comments, ID3v2 and APEv2 tags and
the R128 values of Opus, which refer to -23 LUFS and are raised by 5 dB to match.
`loudness_db()` turns them into one gain that never lets the peak exceed full
scale. The decoder applies it before the samples enter the ring buffer, so
neighbouring tracks can differ without a step at the wrong moment. Changing the
mode decodes again from the current position.

## Equalizer

Ten peaking filters run in the callback, not in the decoder, so a change is heard
within one period although seconds of audio are already decoded. The callback
filters the samples in place, just ahead of the read position. That way the
visualizer sees the result without knowing about the equalizer.

`eq_design()` runs on the thread that makes the change. Finished filters reach the
callback through three slots whose indexes are exchanged atomically, so neither
side ever waits. For 512 frames the old and the new filter are cross-faded. The
whole curve is lowered until its highest point is at 0 dB, which rules out
clipping. Bands at 0 dB cost nothing.

## Lyrics

The worker thread looks for lyrics only while they are visible. Every source is
turned into LRC or plain text first, including the binary `SYLT` frames of ID3, so
one parser is enough. The event loop wakes up when the next line begins.

## Listening history

`stats.c` keeps a hash table in memory and appends one line per change to
`~/.local/state/dcamp/history`; the last line of a file counts. Nothing is lost in
a crash, and no large file is written while music plays. Loading removes outdated
lines once they outnumber the others.

"Recently added" comes from the library index. It stores when a scan first saw a
file. For the first scan of a folder, when everything is new, the modification time
is used instead.

## Library

The library thread walks the folder, compares the size and modification time of
each file with its index and reads tags only where they differ. It publishes
finished catalogs that are never modified afterwards, so a search runs on the UI
thread without holding a lock. Each song has one case-folded string of all its
fields, and a query matches when every word occurs in it. The index is stored in
`~/.cache/dcamp/library` and can be deleted at any time.

Each catalog also has its songs sorted by artist, album, disc and number, which the
library thread does before publishing. `library_artists()` and `library_albums()` return
groups that point into that order. They are only valid until the next catalog arrives, so
the interface remembers names and not positions. Before sorting, `unite_album()` finds one
artist for the songs of an album whose files do not tell the album artist.

Scanning starts when the search, the artists or "Recently added" is opened, not at program
start.

## Panels

The left panel shows one of several lists, and the right one the queue or the open
playlist (`A.list_shown`). `app_right()` is the list that is shown there and `app_target()`
the playlist that `a` adds to, if it is a playlist. Every change of a list is wrapped in
`app_edit_begin()` and `app_edit_end()`, which make it undoable and save a playlist.

Tags are read and tracks counted only for the rows that have been on the screen. Counting a
folder is the least urgent work of the worker and stops after 20,000 directory entries or
0.15 seconds, because the folder may be anything, even `/`.

## Control from outside

`dcamp --next` connects to the Unix socket of the running player, sends commands
separated by NUL bytes, closes its sending side and prints the answer. Only the
same user can open the socket. The first player that starts owns it, which a lock
file decides. Another program can draw a visualizer of its own: `levels 24` answers
`levels=` and the spectrum at that moment in 24 bars (1 to 128) from the low sounds
to the high ones, 0 to 100 each. dcos asks for them 10 times a second.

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

`band_level` gives the spectrum, `pulse_step` the loudness and the beats, `canvas_*`
draws dots and lines with braille characters. The unit tests draw every visualizer in
several sizes and check that it comes to rest in silence.
