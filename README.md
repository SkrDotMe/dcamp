# dcamp

A fast music player for the Linux terminal, written in plain C11. It draws its
own interface with ANSI escape codes and compiles every audio library from
source, so there is nothing to install besides the program itself.

![Main view: folders, play queue and spectrum, midnight theme](docs/screenshots/main.png)

- **Formats:** MP3, Opus, Ogg Vorbis, FLAC, WAV and AIFF
- **Internet radio** over http and https, with the name of the song that is playing and
  a search for stations by country, name or style
- **Gapless playback** between tracks with the same sample rate, and an optional
  crossfade that leaves albums alone
- **Ten-band equalizer** with presets; changes are heard and seen at once
- **Lyrics** in time with the music, from `.lrc` files or tags
- **File browser next to the play queue or a playlist:** what you add on the left
  appears on the right, with marking, moving, sorting, filtering and 50 levels of undo
- **Artists and albums** of the whole music library, in any folder structure
- **Search over the whole music library** while you type; 30 000 songs take
  a few milliseconds
- **Favourites, most played and recently added** as playlists that make
  themselves
- **Sleep timer** that fades the music out
- **Several players at once**, each with its own headphones, queue and volume, so that
  everybody hears their own music
- **Plays through the headphones you choose**, by name, and waits for them when the
  connection is lost
- **Even loudness** from ReplayGain and R128 tags, by album or by track
- **Media keys and desktop controls** through MPRIS, and control from scripts
  with commands such as `dcamp --next`
- **Fourteen visualizers:** spectrum, mirrored stereo spectrum, circle, wave, loudness
  history, spectrogram, landscape, notes, stereo field, VU meter, fire, fireworks,
  stars and rain; or none
- **27 colour themes** with live preview, plus your own
- **Keyboard and mouse**, Unicode file names, terminals from 24x8 upwards
- **Light:** about 1-2 % of one CPU core with a visualizer running, none while
  paused, and around 10 MB of memory

## Screenshots

![Animation: spectrum, landscape, circle, fireworks, rain and fire, each in another theme](docs/screenshots/visualizers.webp)

| | |
|---|---|
| ![Library](docs/screenshots/library.png) The library by artist and album, next to an open playlist with album headings, "dracula" theme | ![Playlist beside the files](docs/screenshots/playlist.png) Filling a playlist from the files; a check mark shows what is already on it, "rose-pine" theme |
| ![Lyrics](docs/screenshots/lyrics.png) Lyrics that follow the music, with favourites starred in the queue | ![Equalizer](docs/screenshots/equalizer.png) The equalizer with the "Rock" preset, "nord" theme |
| ![Station search](docs/screenshots/stations.png) Searching for radio stations in Finland, "tokyo-night" theme | ![Internet radio](docs/screenshots/radio.png) Radio stations in the queue, with the current song in the bottom line, "catppuccin" theme |
| ![Theme menu](docs/screenshots/themes.png) Choosing a theme with live preview, next to an open playlist | ![Light theme](docs/screenshots/light.png) Light theme "paper" with the VU meter |
| ![Landscape](docs/screenshots/landscape.png) The spectrum as a landscape, "aurora" theme | ![Fireworks](docs/screenshots/fireworks.png) Fireworks on every beat, "neon" theme |
| ![Rain](docs/screenshots/rain.png) Rain, one column for every frequency, "forest" theme | ![Notes](docs/screenshots/notes.png) The notes that are heard, "gruvbox" theme |
| ![Fire](docs/screenshots/fire.png) Full-screen fire, "ember" theme | ![Spectrogram](docs/screenshots/spectrogram.png) Full-screen spectrogram, "candy" theme |

Drawn from the real output of the program. The artists, tracks, lyrics and
radio stations are made up.

## Build and install

You need a C compiler, GNU make and the C library headers. On Debian and Ubuntu
that is `sudo apt install build-essential`.

```sh
make -j"$(nproc)"
sudo make install          # /usr/local/bin/dcamp and the manual page
```

| Command               | Purpose                                              |
|-----------------------|------------------------------------------------------|
| `make NATIVE=1`       | tune for this machine's CPU (binary not portable)    |
| `make check`          | run the unit tests                                   |
| `make debug`          | build with address and undefined-behaviour sanitizers |
| `make PREFIX=~/.local install` | install without root                        |
| `make uninstall`      | remove the installed files                           |

The binary links only to libc and libm. Sound goes to PulseAudio, PipeWire
(through its PulseAudio service), ALSA or JACK, whichever is found at run time.
Radio stations with an https address need OpenSSL 1.1 or 3, which practically every
distribution installs by default. It is loaded when the first such station is
played; everything else works without it.

### Optional: libraries for the debug build

**You can skip this.** Building with `make`, installing and using dcamp do not need it.
Only `make debug`, a build for developers, uses AddressSanitizer and
UndefinedBehaviorSanitizer, which look for memory errors. If the linker then says
`cannot find libasan.so`, install them:

| System | Command |
|---|---|
| Fedora, RHEL, Rocky, Alma | `sudo dnf install libasan libubsan` |
| Debian, Ubuntu | `sudo apt install build-essential`, which has them |

## Use

```sh
dcamp                          # continue where you left off
dcamp ~/Music/Album song.opus  # add to the queue and play
dcamp https://example.com/live.mp3   # listen to a radio station
dcamp --theme Gruvbox --visualizer Fire
dcamp --probe song.mp3         # show file details and test decoding
```

Press `?` in the program for all keys. The most important ones:

| Key             | Action                                                      |
|-----------------|-------------------------------------------------------------|
| `Space`         | play or pause                                               |
| `n` `p`         | next or previous track                                      |
| `[` `]`         | seek 5 seconds; `{` `}` one minute                          |
| `+` `-` `m`     | volume, mute                                                |
| `s` `r`         | shuffle, repeat                                             |
| `1` `2` `3` `4` | files, playlists, queue, visualizer; `Tab` switches panels  |
| `5` `8`         | search the music library, browse its artists and albums     |
| `6` `7`         | show the lyrics, find radio stations                        |
| `a` `u`         | add to the queue or playlist on the right, undo             |
| `O` `H`         | swap the queue and the open playlist, album names above tracks |
| `*`             | add to the favourites, or remove from them                  |
| `e` `E`         | equalizer, turn it on or off                                |
| `X`             | crossfade                                                   |
| `D`             | choose the speakers or headphones to play through           |
| `z`             | sleep timer                                                 |
| `M`             | even out loudness by album, by track, or not at all         |
| `t`             | choose a theme                                              |
| `v` `f` `b`     | visualizer style, full screen, turn it off or on            |
| `/` `Esc`       | filter the list, clear the filter                           |

**Without a visualizer** there is more room for the lists. `b` turns it off, also from
full screen, and brings the same style back; stepping through the styles with `v`
gets to "off" as well. The style, off and full screen are remembered for the next time.

**In the file browser,** `Enter` opens a folder or plays a file, and
`Backspace` goes up. `a` adds the file or a whole folder tree to what the right panel
shows, `i` plays it next, and `A` plays the current folder from the cursor on. `P` adds
to any playlist and `o` opens a typed path, with `Tab` completion, or a radio address.
Files appear with the number and title from their tags, and `N` shows the file names
instead. Folders tell how many tracks they have, with a `+` if there was no time to count
them all.

**In the queue and in playlists,** `x` marks tracks, and every command then acts
on all marked ones. `d` removes, `J` and `K` move, `S` sorts or removes
duplicates, `u` and `U` undo and redo. `w` saves the queue as a playlist. `H` shows the
name of each album above its tracks.

**In the list of playlists,** `Enter` plays one, the right arrow opens it on the right,
and `N`, `R` and `d` create, rename and delete. The three lists with a star make themselves: your favourites, the 200
most played tracks and the 200 that were added to the library last. A track counts
as played when half of it, or four minutes, has been heard; a radio station after one
minute.

### Putting a playlist together

1. Press `2` and then `N` for a new playlist, or the right arrow to open one. It takes
   the place of the queue on the right.
2. Go to the files with `1`, to the artists and albums with `8`, or search with `5`.
3. `a` adds the track, folder, album or artist to the playlist. Files that it already
   has are marked with `✓`, and `u` takes the last addition back.

`Tab` moves to the playlist, where tracks can be moved and removed. Every change is saved
immediately. `O` shows the queue on the right again, and then `a` adds to the queue; the
title of the panel always names both. In the queue `a` copies tracks to the open playlist,
and in the playlist to the queue. `Backspace` closes the playlist.

### Artists and albums

`8` lists the artists of the music library. The right arrow or `Enter` opens an artist and
then an album, the left arrow goes back, and "All albums" shows the albums of everyone.
`a` adds a whole artist or album, `i` plays it next and `A` plays it now.

Names and years come from the tags, so the folders may be arranged in any way. An album
is listed under its album artist. Without that tag, a guest ("feat.") does not count, and
an album by three or more artists, none of whom has more than half of it, belongs to
"Various artists".

### Internet radio

`7` finds stations. Type a country, a name or a style, or several of them, and press
`Enter`: `finland`, `suomi`, `jazz` or `france rock`. Countries are understood in
English and in their own language, and as a code of two letters if nothing else is
typed. Without any words the search shows what is popular in the country of your
locale. In the results `Enter` plays a station, `a` adds it to the queue and `/`
changes the search.

The stations come from the public directory [radio-browser.info](https://www.radio-browser.info).
Those that dcamp cannot play, because they use AAC or HLS, are left out.

If you know the address of a station, press `o` and paste it, or give it on the
command line. Both the address of the stream itself and that of an `.m3u` or `.pls`
file on a web server work. The station joins the queue under the name that it gives
itself, and the bottom line shows the current song if the station announces it.

Stations can be kept like tracks: `*` adds one to the favourites and `P` to a playlist,
for example one called "Radio". Playlists with stations from other programs work too.

A station cannot be rewound. After a pause it continues with what is on the air then.
If the connection breaks down, dcamp tries to restore it for about half a minute.

### Choosing the output

Music goes to the default output of the system. `D` chooses another one, such as
Bluetooth headphones or a USB sound card, also while something is playing. The choice
is remembered. For one session it can be made on the command line, where a part of the
name is enough:

```sh
dcamp --list-devices           # the names, * marks the default
dcamp --dev "WH-1000XM4"
```

When the connection to the chosen output is lost, the music pauses instead of moving to
the speakers, and goes on when the output is back. `Space` cancels that, and `D` chooses
another one.

The names come from PipeWire or PulseAudio, where headphones have the name that was
given to them in the Bluetooth settings. Without either, dcamp uses ALSA, which usually
knows sound cards but no Bluetooth devices.

### Volume

The volume is that of the output in use, the same that the keys of the keyboard
change, so it follows when headphones are plugged in. It comes from PipeWire
(`wpctl`) or PulseAudio (`pactl`), and `m` mutes that output. Without them, dcamp has
a volume of its own.

### Equalizer

`e` opens ten sliders from 31 Hz to 16 kHz. The left and right arrows choose a
band, up and down change it by up to 12 dB, and `p` steps through presets such as
Bass, Speech and Headphones. `Space` turns the equalizer off and on for comparison.
The spectrum below shows the effect immediately.

Raising a band lowers everything else by the same amount, so that loud music
never distorts. Turn up the volume to make up for it.

### Lyrics

`6` or `y` shows the lyrics of the current track. They come from a file with the same
name and the ending `.lrc` beside the music, from the tags of the file, or from a
`.txt` file. If they contain times, the line that is being sung is highlighted and
stays in the middle. Scroll with the arrow keys and press `Enter` to continue the
music from another line. dcamp never downloads lyrics.

### Crossfade

`X` lets tracks overlap by 2 to 12 seconds. Consecutive tracks of an album are still
joined without a gap, because they often flow into each other; the album and track
number tags decide. Tracks with different sample rates do not overlap.

### Searching the library

`5` opens the search. Type words from the title, artist, album or path in any
order, choose with the arrow keys and press `Enter`. After that `Enter` plays the
track, `a` adds it to the queue, `i` makes it the next one, and `/` changes the
search.

The library is the music folder of your desktop, usually `~/Music`. To use another
one, open it in the file browser and press `L`, or start with `--library DIR`.
Tags are read once and kept in a cache; later only changed files are read.

### Starting with a playlist

```sh
dcamp --playlist Jazz          # opens the playlist
dcamp --playlist Jazz --play   # and plays it at once
dcamp --play                   # goes on where the last session ended
```

A part of the name is enough, and `"Most played"`, `"Recently added"` and `Favourites`
work too, as does the path of an M3U file. If the name is not clear, dcamp lists the
playlists. If dcamp is already running, the playlist opens there instead of in a second
player.

### Several players at once

Give each player a name, and everybody can listen to their own music from the same
computer:

```sh
dcamp --name Anna --dev "WH-1000XM4" --playlist Jazz --play
dcamp --name Ville --dev "JBL Tune" --playlist Rock --play
```

A player with a name keeps its own queue, position, output, volume, theme, favourites
and listening history, so the next time `dcamp --name Anna` is enough. The music library
and the playlists are shared. Each player runs in a terminal of its own.

```sh
dcamp --players                # all of them, * marks the selected one
dcamp --name Anna --next       # commands for one
dcamp --all --pause            # and for every one
dcamp --name Ville --select    # commands without a name go to Ville from now on
```

`+` and `-` change the volume of the output of that player. The volume keys of the
keyboard belong to the desktop, which changes the default output. To have them change the
selected player instead, bind them to `dcamp --volume +5` and `dcamp --volume -5` in the
settings of the desktop. Media keys go to the player that the desktop chooses, usually
the one used last.

How many Bluetooth headphones can play at once depends on the adapter; if the sound
breaks up, a second adapter helps. A second `dcamp` without a name works too, but it
cannot be controlled from outside and remembers nothing.

### Control from the command line

These commands act on the player that is already running, so they can be bound to
keys in a window manager or used in scripts:

```sh
dcamp --toggle                 # also --play, --pause, --stop, --quit
dcamp --next                   # or --prev
dcamp --seek +30               # or a time such as 1:30
dcamp --volume -5              # or a level such as 60
dcamp --sleep 30               # minutes, or: track, off
dcamp --add ~/Music/Album      # to the end of the queue
dcamp --status                 # key=value lines: state, title, artist, ...
```

On desktops with MPRIS support the media keys and the player controls in the panel
work without any setup, and so does `playerctl`.

## Files

| Path                                   | Content                                      |
|----------------------------------------|----------------------------------------------|
| `~/.local/share/dcamp/playlists/`      | playlists as ordinary `.m3u8` files          |
| `~/.local/state/dcamp/`                | settings, queue and position, saved on exit; play counts and favourites |
| `~/.local/state/dcamp/players/NAME/`   | the same of the player with that name        |
| `~/.cache/dcamp/library`               | search index, can be deleted at any time     |
| `~/.config/dcamp/themes/*.theme`       | your own themes                              |
| `~/.config/dc/config`                  | optional settings shared by the dc programs  |

The `XDG_DATA_HOME`, `XDG_STATE_HOME`, `XDG_CACHE_HOME` and `XDG_CONFIG_HOME`
variables are respected.

### Themes

| Theme | |
|---|---|
| `default` | the original dcamp colours, on dark blue |
| `midnight` | dark blue with clear colors |
| `nord`, `gruvbox`, `dracula`, `solarized`, `tokyo-night`, `catppuccin`, `rose-pine` | the well-known palettes |
| `ember` | glowing reds and yellows |
| `paper`, `snow` | light: warm and cool |
| `green`, `amber` | old monitors |
| `contrast` | strong colors on black, the easiest to read |
| `colorblind` | nothing depends on telling red from green |
| `mono` | grays only |
| `terminal` | the 16 colors and the background of your terminal |
| `aurora`, `forest`, `candy`, `lagoon`, `neon`, `fjord`, `harvest` | more colorful ones |
| `slate`, `teletext` | calm grays; bright colors on black, like on an old TV |

Press `t` and go through them with the arrow keys:

- `shared` is the first one, and what dcamp uses if you choose nothing: the theme that
  the dc programs have in common, or `default` if there is none.
- `Enter` keeps the one on the screen for dcamp only.
- `s` makes it the shared theme of all dc programs.
- `Esc` brings the old one back.

A new shared theme that is saved in another dc program, such as dcos, is taken at once.

### Settings shared by the dc programs

This is optional. All dc programs that know the file `~/.config/dc/config` take their
theme from there. `s` in the choice of themes makes it, or you can write it yourself:

```ini
theme = nord
background = theme   # or terminal: leave the background alone
color = auto         # or none, 16, 256, true
```

A theme chosen only for dcamp, or with `--theme`, goes before it. A theme of your own that
only dcamp has cannot be shared. Your own themes can be in `~/.config/dc/themes/NAME.theme`, with lines such as
`background = #101418`; the names of the colors are in `dckit.h`.

### Custom themes

These are only for dcamp, and can also set the colours of the visualizers.

The file name becomes the theme name. Keys that are left out come from the
default theme. A colour is `#rrggbb`, `ansi0` to `ansi15`, or `default` for the
terminal's own, which also keeps a transparent background.

```ini
# ~/.config/dcamp/themes/Moss.theme
background   = #101a14
foreground   = #dfe9dc
dim          = #73866f
border       = #2b3d30
accent       = #8fd18a
accent2      = #d9c27a
selection_fg = #ffffff
selection_bg = #2d4a35
playing      = #f0e08a
warning      = #ef7b6c
gradient1    = #2f7d4f
gradient2    = #8fd18a
gradient3    = #f0e08a
```

## Good to know

- AAC/M4A and WMA are not supported. That includes radio stations that send AAC and
  those that use HLS (addresses ending in `.m3u8`). Many of them also offer an MP3
  stream.
- dcamp goes online only to play a station or when you search for one. It tells the
  server its own name and version, and the directory also gets your search words, or
  your country if you search without words. The certificates of https servers are checked.
- The player does not resample. If neighbouring tracks have different sample
  rates, the sound device is reopened between them, which causes a short pause.
- Loudness is evened out only for files that carry ReplayGain or R128 tags. The
  player does not write them; tools such as `rsgain` do.
- Play counts and favourites belong to a file path. They do not follow a file that
  is moved or renamed.
- Multichannel files are mixed down to stereo.
- Run-time SIMD selection (SSE4.1, AVX2) is built in for x86-64. Other
  processors use the portable C code.
- Colours adapt to the terminal. If detection fails, use `--color true`, `256`,
  `16` or `none`. `NO_COLOR` is respected.

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for how the program works and
[third_party/README.md](third_party/README.md) for the bundled libraries.

## License

dcamp is released under the [MIT License](LICENSE). The bundled libraries keep
their own licenses, listed in [third_party/README.md](third_party/README.md).
