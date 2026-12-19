# Vendored libraries

Everything dcamp needs to decode and output audio is compiled from this
directory. The sources are unmodified upstream releases; only files that are
not needed for a Linux x86-64 / portable C build (tests, tools, fixed-point and
ARM/MIPS/Xtensa variants, the HTTP client of opusfile) were left out.

| Directory    | Project    | Version  | Upstream commit                            | License                 |
|--------------|------------|----------|--------------------------------------------|-------------------------|
| `miniaudio/` | miniaudio  | 0.11.26  | `877ea4a7c2601c7b0f2a44e83dfac42e6470fea6` | Public domain or MIT-0  |
| `dr_libs/`   | dr_mp3, dr_flac, dr_wav | see headers | `dfbebc36e7a17a0f9511798c1bd77d96f0e74413` | Public domain or MIT-0  |
| `opus/`      | libopus    | 1.6.1    | `22244de5a79bd1d6d623c32e72bf1954b56235be` | BSD-3-Clause            |
| `ogg/`       | libogg     | 1.3.6    | `be05b13e98b048f0b5a0f5fa8ce514d56db5f822` | BSD-3-Clause            |
| `opusfile/`  | opusfile   | 0.12     | `a55c164e9891a9326188b7d4d216ec9a88373739` | BSD-3-Clause            |
| `stb/`       | stb_vorbis | 1.25     | `21866938dc8288aec83f31bb02e655a0d3847cd7` | Public domain or MIT    |

`config/` is ours: it holds the small headers that the upstream `./configure`
scripts would otherwise generate.
