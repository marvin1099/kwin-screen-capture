# obs-kwin-capture

**Direct KWin screen capture for OBS Studio on Linux/KDE Plasma (Wayland).**

This plugin adds an OBS source that captures monitors by talking to KWin's
private `zkde_screencast_unstable_v1` Wayland protocol directly and pulling
frames over PipeWire:

```
KWin ──(zkde_screencast_unstable_v1)──► node id ──► PipeWire ──► OBS source
```

No `xdg-desktop-portal` round-trip is involved: no permission dialog per
source, no portal dependency at capture time, and capture works even when the
portal service misbehaves.

## Features

- Monitor capture straight from the compositor (SDR, packed RGB)
- Cursor rendered into the stream or hidden entirely
- Outputs ordered by KDE's user-visible arrangement (`kde_output_order_v1`)
- Automatic retry when the compositor ends a stream
- First-class support for KWin's interface permission system

## Requirements

- KDE Plasma / KWin on Wayland (Plasma 6.x recommended)
- OBS Studio 28+ (libobs) - tested against 32.x
- PipeWire 0.3.49+
- wayland-client 1.20+

## Building (Arch/Garuda)

```sh
sudo pacman -S --needed base-devel cmake ninja pkgconf obs-studio pipewire wayland
cmake --preset linux-default
cmake --build cmake-build-linux
```

Install into your user configuration:

```sh
cmake --install cmake-build-linux --prefix ~/.config/obs-studio/plugins/obs-kwin-capture
# or equivalently:
cmake --build cmake-build-linux --target install-user
```

Resulting layout:

```
~/.config/obs-studio/plugins/obs-kwin-capture/
├── bin/64bit/obs-kwin-capture.so
└── data/locale/en-US.ini
```

Then restart OBS and add the source **"KWin Screen Capture (Direct)"**.

## KWin's permission system

KWin only offers `zkde_screencast_unstable_v1` to applications that present a
`.desktop` entry declaring the interface, whose `Exec=` matches the connecting
binary. The plugin handles this automatically:

1. If a matching system-wide entry exists (`$XDG_DATA_DIRS/applications`), it
   is used as-is.
2. Otherwise a temporary entry is created under
   `$XDG_DATA_HOME/applications/` pointing at the running OBS binary. The very
   first capture after this may be delayed ~3 seconds while KWin picks up the
   new file; stale entries from removed binaries are pruned automatically.

To disable these checks completely (not recommended):

```sh
KWIN_WAYLAND_NO_PERMISSION_CHECKS=1 obs
```

## Project layout

```
src/
├── plugin-main.c              Module entry point (registers the source)
├── plugin-support.{h,c.in}    libobs logging boilerplate
├── source/
│   └── kwin-source.cpp        obs_source_info, properties UI, frame delivery
└── engine/                    Capture engine (no direct <obs.h> includes)
    ├── types.hpp              Shared value types (frames, outputs, cursors)
    ├── log.hpp                Logging seam into libobs
    ├── capture-session.*      Orchestrates permission + Wayland + PipeWire
    ├── kwin/
    │   ├── permission.*       .desktop-file permission management
    │   └── screencast-session.*  Direct zkde-screencast session
    └── pipewire/
        └── consumer.*         Frame consumption from the KWin-created node
```

Wayland protocol marshalling code is generated at build time with
`wayland-scanner` from the XMLs vendored under `src/wayland/protocols/`.

## Limitations & roadmap

- Window and region capture (`stream_window`, `stream_region`) are natural
  next steps; the engine already speaks the required protocol version.
- DMA-BUF zero-copy into OBS textures (currently SHM buffers are copied once).
- HDR / 10-bit formats (XBGR2101010) are rejected for now.
- The private protocol may change across KWin releases without notice; the
  plugin binds conservatively (v6 max, v1 requests).

## Acknowledgements

Architecture inspired by [Sunshine](https://github.com/LizardByte/Sunshine)'s
KWin grabber, the official
[obs-plugintemplate](https://github.com/obsproject/obs-plugintemplate), and
[wlrobs](https://hg.sr.ht/~scoopta/wlrobs). No code was copied from Sunshine
or wlrobs.

## Licensing

- This project is licensed under **AGPL-3.0-only** (see `LICENSE`).
- `src/plugin-support.h` / `src/plugin-support.c.in` are derived from
  obs-plugintemplate and remain **GPL-2.0-or-later**, which is compatible via
  its "or later" clause.
- `src/wayland/protocols/*.xml` are vendored from KDE's
  plasma-wayland-protocols and remain **LGPL-2.1-or-later**
  (see `COPYING.LIB-vendored-protocols` there).
