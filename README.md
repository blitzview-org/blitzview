# ⚡ BlitzView <img src="./doc/BlitzView.png" alt="BlitzView Logo" height="56" style="height:3.5em; width:auto;" align="right">

[![CI](../../actions/workflows/ci.yml/badge.svg)](../../actions/workflows/ci.yml)
[![License: GPL v3](https://img.shields.io/badge/License-GPL--3.0--or--later-blue.svg)](LICENSE)

A directory oriented fast image and video browser.

Pick a folder, several folders, or a whole tree; BlitzView shows the images and
videos in them as a single grid. It keeps no library and no database, so there
is nothing to import and nothing to keep in sync.

![BlitzView screenshot](doc/screenshot.png)

> **Note:** this screenshot shows an early working version — the project is
> still in active development and the interface may change.

## Download

To get a first impression, try the
[portable builds for Linux, Windows and macOS](../../releases/tag/latest-dev)
— unzip and run, nothing is installed. These are snapshots of the latest
development commit; there are no version-tagged releases or distribution
packages yet.

## Features

- **Grid and table view** over the same set of files, with sorting and filtering.
- **Fast thumbnails** — background loading, prefetching, and an on-disk cache,
  so scrolling stays smooth in large directories.
- **Directory tree** with recursive or individual selection of any number of
  folders, plus automatic detection of USB drives and other removable media.
- **Fullscreen viewer** for images and videos, with zoom and pan.
- **Metadata** via [lexiftool](https://github.com/blitzview-org/lexiftool)
  (ExifTool as an in-process library), with
  [exiflite](https://github.com/blitzview-org/exiflite) as the fast path for
  JPEG headers: capture time, and user tags you can edit, assign, and filter by.
- **Video thumbnails** extracted with [FFmpeg](https://ffmpeg.org/).
- Live sync: the view follows changes on disk while it is open.

## Building

Requirements: **[Qt 6](https://doc.qt.io/qt-6/)** (Core, Gui, Widgets, Multimedia,
MultimediaWidgets, OpenGLWidgets, Concurrent — plus DBus on Linux),
**[FFmpeg](https://ffmpeg.org/)** development headers, the
**[lexiftool](https://github.com/blitzview-org/lexiftool) C API** (an unpacked
`lexiftool-capi-<platform>-*.zip` release passed as `-DLEXIFTOOL_ROOT=<dir>`,
or a system package providing `lexiftool.pc`), the
**[exiflite](https://github.com/blitzview-org/exiflite) library** (an unpacked
`exiflite-<platform>-*.zip` release passed as `-DEXIFLITE_ROOT=<dir>`, or a
system package providing `exiflite.pc`; its static library needs
[zlib](https://zlib.net/) — on Linux and macOS the system's development
files, on Windows the zip ships one),
**[CMake](https://cmake.org/) ≥ 3.19**, and a C++17 compiler.

```sh
git clone https://github.com/blitzview-org/blitzview.git
cd blitzview
make release
```

This configures and builds `build/release/blitzview` against the system
lexiftool and exiflite packages (pkg-config `lexiftool`, `exiflite`). Without
them, run `make lexiftool-linux` / `make exiflite-linux` once — they download
the latest releases into `downloads/`, which the build then picks up — or
point the build at unpacked releases:
`make release LEXIFTOOL_ROOT=/path/to/lexiftool-capi EXIFLITE_ROOT=/path/to/exiflite`.
Plain CMake works just as well — `build/` holds one subdirectory per build
type, so give it its own:

```sh
cmake -B build/release -DCMAKE_BUILD_TYPE=Release -DLEXIFTOOL_ROOT=/path/to/lexiftool-capi \
    -DEXIFLITE_ROOT=/path/to/exiflite && cmake --build build/release
```

To install system-wide on Linux (binary, desktop entry and icons):

```sh
make install               # PREFIX=/usr/local by default; DESTDIR is honoured
```

It builds Release as your user and then installs, asking for `sudo` only when
the target directory is not writable (so `make install PREFIX=$HOME/.local`
or a `DESTDIR` staging install runs without it). Unless staged with
`DESTDIR`, it also installs `share/blitzview/uninstall.sh`, which removes the
installed files again without a checkout; `make uninstall` runs it and
likewise asks for `sudo` itself when needed. With plain CMake the install
step is `sudo cmake --install build/release --prefix /usr/local`.

See the `Makefile` for the other targets — `make build` for a Debug build in
`build/debug`, and `make linux-portable` / `make windows-portable` /
`make macos-portable` for the self-contained portable packages. The
Linux/Windows targets cross-build inside a container and therefore need
**[podman](https://podman.io/)** plus a one-time `make build-image`; the macOS
target instead requires running natively on a Mac. The portable targets
download the newest regular lexiftool C API and exiflite releases
(`docker/lexiftool.env`, `docker/exiflite.env`; override with e.g.
`LEXIFTOOL_RELEASE=v13.68.1`) into `downloads/` (`curl` + `unzip`). Later
builds only ask the GitHub API whether a newer release exists and reuse the
download otherwise; offline they keep using it. The fetch prints the version
used, and each package names it in `licenses/README.txt`.

Runtime dependencies:

- **None for metadata in the portable packages**: lexiftool and exiflite are
  linked statically into the BlitzView executable there (lexiftool's Lua and
  its other components included), so neither ExifTool, Perl nor a lexiftool
  or exiflite package needs to be installed.
- A build of your own against the system lexiftool / exiflite packages (the
  default of `make build` / `make release` when pkg-config finds them) links
  them dynamically; those packages — including lexiftool's Lua modules — must
  then stay installed. Builds against release zips (`LEXIFTOOL_ROOT`,
  `EXIFLITE_ROOT`) link them statically like the portable packages.
- Optional: [KImageFormats](https://invent.kde.org/frameworks/kimageformats) for
  additional image format plugins. The portable BlitzView packages already 
  bundle the subset of those plugins that needs no extra codec libraries.

## License

Copyright © 2026 Oliver Schmidt

This program is free software: you can redistribute it and/or modify it under
the terms of the [GNU General Public License](https://www.gnu.org/licenses/gpl-3.0.html)
as published by the Free Software Foundation, either version 3 of the License,
or (at your option) any later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE.

BlitzView links dynamically against Qt (LGPL v3) and FFmpeg (LGPL v2.1), and
statically against [lexiftool](https://github.com/blitzview-org/lexiftool),
a port of Phil Harvey's [ExifTool](https://exiftool.org/) by Oliver Schmidt,
and [exiflite](https://github.com/blitzview-org/exiflite), a fast reader with
ExifTool's answers by Oliver Schmidt (both Artistic License 1.0 OR
GPL-1.0-or-later, the Perl license; used here under the GPL). The license
texts of every bundled third-party component, together with the corresponding
source offers, are in [`./licenses/`](licenses/) and ship inside the portable
packages; lexiftool's and exiflite's own texts (their `LICENSE` and
`LICENSE-THIRD-PARTY` — for exiflite zlib's notice — and for lexiftool the
notices of the components embedded in the library) are taken from the release
zips at packaging time.
