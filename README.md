# dcamp

A fast music player for the Linux terminal, written in plain C11. It draws its
own interface with ANSI escape codes and compiles every audio library from
source, so there is nothing to install besides the program itself.

![Main view: folders, play queue and spectrum, Midnight theme](docs/screenshots/main.png)

- **Formats:** MP3, Opus, Ogg Vorbis, FLAC, WAV and AIFF
- **Gapless playback** between tracks with the same sample rate
- **File browser, play queue and playlists** side by side, with marking,
  moving, sorting, filtering and 50 levels of undo
- **Seven visualizers:** spectrum, mirrored stereo spectrum, wave, spectrogram,
  stereo field, VU meter and fire
- **14 colour themes** with live preview, plus your own
- **Keyboard and mouse**, Unicode file names, terminals from 24x8 upwards
- **Light:** about 1-2 % of one CPU core with a visualizer running, none while
  paused, and around 10 MB of memory

## Screenshots

![Animation: spectrum, mirrored spectrum, stereo field, spectrogram and fire, each in another theme](docs/screenshots/visualizers.webp)

| | |
|---|---|
| ![Theme menu](docs/screenshots/themes.png) Choosing a theme with live preview, next to an open playlist | ![Light theme](docs/screenshots/light.png) Light theme "Paper" with the VU meter |
| ![Fire](docs/screenshots/fire.png) Full-screen fire, "Ember" theme | ![Spectrogram](docs/screenshots/spectrogram.png) Full-screen spectrogram, "Synthwave" theme |

Captured in Windows Terminal running Ubuntu. The artists and tracks are made up.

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

## Use

```sh
dcamp                          # continue where you left off
dcamp ~/Music/Album song.opus  # add to the queue and play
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
| `t`             | choose a theme                                              |
| `v` `f` `b`     | visualizer style, full screen, show or hide the panel       |
| `/` `Esc`       | filter the list, clear the filter                           |

**In the file browser,** `Enter` opens a folder or plays a file, and
`Backspace` goes up. `a` adds the file or a whole folder tree to the queue, `i`
plays it next, and `A` plays the current folder from the cursor on. `P` adds to
a playlist and `o` opens a typed path, with `Tab` completion.

**In the queue and in playlists,** `x` marks tracks, and every command then acts
on all marked ones. `d` removes, `J` and `K` move, `S` sorts or removes
duplicates, `u` and `U` undo and redo. `w` saves the queue as a playlist.

**In the list of playlists,** `Enter` plays one and the right arrow opens it for
editing. Changes are saved immediately. `N`, `R` and `d` create, rename and
delete.

## Files

| Path                                   | Content                                      |
|----------------------------------------|----------------------------------------------|
| `~/.local/share/dcamp/playlists/`      | playlists as ordinary `.m3u8` files          |
| `~/.local/state/dcamp/`                | settings, queue and position, saved on exit  |
| `~/.config/dcamp/themes/*.theme`       | your own themes                              |

The `XDG_DATA_HOME`, `XDG_STATE_HOME` and `XDG_CONFIG_HOME` variables are
respected.

### Custom themes

The file name becomes the theme name. Keys that are left out come from the
default theme. A colour is `#rrggbb`, `ansi0` to `ansi15`, or `default` for the
terminal's own, which also keeps a transparent background.

```ini
# ~/.config/dcamp/themes/Forest.theme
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

- AAC/M4A, WMA and network streams are not supported.
- The player does not resample. If neighbouring tracks have different sample
  rates, the sound device is reopened between them, which causes a short pause.
- Multichannel files are mixed down to stereo.
- Run-time SIMD selection (SSE4.1, AVX2) is built in for x86-64. Other
  processors use the portable C code.
- Colours adapt to the terminal. If detection fails, use `--color true`, `256`,
  `16` or `none`. `NO_COLOR` is respected.

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for how the program works and
[third_party/README.md](third_party/README.md) for the bundled libraries and
their licenses.
