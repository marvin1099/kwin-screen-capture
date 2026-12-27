# KWin Screen Capture

**Direct KWin screen capture for OBS Studio on Linux/KDE Plasma (Wayland).**

> **AI disclosure:** This project was mainly generated with AI.
> Architecture, implementation, and debugging were done in an interactive
> LLM pair-programming session, directed, tested, and validated by hand.
> It's a tool I wanted, and I'm sharing it in case it's useful to others.
>
> I take responsibility for all AI-generated code and will provide bug
> fixes as needed.

This plugin adds an OBS source that captures monitors or individual windows
by talking to KWin's private Wayland protocols directly and pulling frames
over PipeWire:

```
KWin ──(zkde_screencast_unstable_v1)──► node id ──► PipeWire ──► OBS source
```

No `xdg-desktop-portal` round-trip is involved: no permission dialog per
source, no portal dependency at capture time, and capture works even when the
portal service misbehaves.

## Advantages over portal-based capture

- **OBS stays out of the picture by default.** The compositor hides the
  recording client's own windows from the stream, so your capture shows
  exactly what a viewer would see. (Need OBS in frame? Enable
  *Capture OBS (helper process)*.)
- **No permission dialog.** Portal screen capture asks for confirmation
  on every new stream; this plugin talks to KWin directly and just runs.
- **A shorter, more direct pipeline.** Frames come straight out of the
  compositor over PipeWire instead of being relayed through
  xdg-desktop-portal. That removes an entire moving part; fewer places
  for things to go wrong (no guarantees, but it is less machinery).
- **Stable under heavy compositing.** The portal ScreenCast path is known
  to flicker when the desktop does a lot of compositing at once (heavy
  blur effects, for example). This has not been observed with the direct
  path, possibly luck, but the shorter pipeline gives fewer reasons for
  it to happen.

### Download precompiled

Releases are published on Codeberg:
<https://codeberg.org/marvin1099/kwin-screen-capture/releases>

Download the `kwin-screen-capture-<version>-linux-x86_64.tar.gz` archive,
extract it into your plugin directory, and restart OBS:

```sh
mkdir -p ~/.config/obs-studio/plugins
tar -xzf kwin-screen-capture-<version>-linux-x86_64.tar.gz \
  -C ~/.config/obs-studio/plugins
```

The archive contains the plugin and its helper binary; no build step needed.

## Features

- Monitor and individual-window capture straight from the compositor (SDR,
  packed RGB)
- Optional per-monitor region capture for screen mode, with a dimmed drag
  selector, editable logical X/Y/width/height coordinates, optional resolution
  rescaling, and a full-monitor reset; window capture remains window-relative
  and is not cropped
- Per-source **Capture window** checkbox switches the target selector. The
  selected monitor and window are remembered independently; unplugged
  monitors and closed windows remain selected and restore when they return
- DMA-BUF GPU import: frames are sampled into OBS-owned textures without
  CPU readback; automatic fallback to shared memory when imports fail
- **Capture OBS** mode: routes the capture through a small helper process
  so KWin's screencast filter no longer hides OBS itself; enable it to
  record OBS while it records the screen (see below)
- Cursor rendered into the stream or hidden entirely
- **Priority N monitor** aliases follow KDE's user-visible output order
  (`kde_output_order_v1`), alongside explicit physical-monitor choices
- Automatic retry when the compositor ends a stream
- First-class support for KWin's interface permission system
- 10-bit formats are plumbed through the capture/import path, but HDR is
  not currently verified: tested KWin 6.7 sessions negotiate 8-bit formats
  even on PQ outputs

## Requirements

- KDE Plasma / KWin on Wayland (Plasma 6.x recommended)
- OBS Studio 28+ (libobs), tested against 32.x
- PipeWire 0.3.49+
- wayland-client 1.20+
- Qt 6.9+ Widgets and D-Bus (region selector)
- KWin's Plasma window-management protocol v17+ for window capture
- A working Wayland session; capture uses KWin's private protocol directly,
  not xdg-desktop-portal

## Selecting a window

Enable **Capture window** in the source properties to switch from the display
list to the current window list. Window entries show their title and app id.
The selected display and window are stored separately, so switching modes
doesn't overwrite the other choice. If a selected target is absent, its list
entry remains visible as **Monitor unplugged** or **Not opened**; the saved
window is resolved again when its app window reopens.

## Capturing a screen region

Leave **Capture window** disabled, select a monitor or a **Priority N monitor**
alias, then enable **Capture region**. **Select region** opens a dimmed
ScreenShot2 image of that monitor; drag a rectangle to crop it. The logical
X/Y/width/height fields can also be edited directly. Region coordinates and the
enabled state are saved per physical monitor, so changing the display choice
does not reuse another monitor's crop. Enable **Rescale selection if resolution
changes** to scale the saved coordinates when that monitor's logical resolution
changes; when disabled, the coordinates are preserved and KWin clips the crop
to the output. **Full monitor (reset)** resets the selection to the full
monitor without changing whether **Capture region** is enabled. Uncheck
**Capture region** to return to the full selected monitor. The region is sent
to KWin through `stream_region`; captured frames continue to use the existing
PipeWire and DMA-BUF/shared-memory paths.

## Automating with OBS WebSocket

The source uses regular OBS input settings; it does not run its own WebSocket
server. Enable OBS's built-in WebSocket server under **Tools → WebSocket Server
Settings** and keep authentication enabled. Use OBS WebSocket 5's
`GetInputSettings` and `SetInputSettings` requests; updates restart an active
capture. Get `output` and `window_target` choices with
`GetInputPropertiesListPropertyItems`: use `capture_window: false` with an
`output` value for a monitor, or `capture_window: true` with a `window_target`
value for a window. Other settings include `capture_cursor` and `use_helper`.

Region settings are per physical monitor. Their keys follow
`region_<lowercase-hex-connector>_<field>`; for `DP-1`, the prefix is
`region_44502d31_`. Fields are `enabled`, `rescale`, `x`, `y`, `width`, and
`height`; coordinates are logical pixels. With Node's
[`obs-websocket-js`](https://github.com/obs-websocket-community-projects/obs-websocket-js):
install with `npm install obs-websocket-js` and set `OBS_WEBSOCKET_PASSWORD` in
the script environment:

```js
import OBSWebSocket from "obs-websocket-js";

const obs = new OBSWebSocket();
await obs.connect("ws://127.0.0.1:4455", process.env.OBS_WEBSOCKET_PASSWORD);
const inputName = "KWin Screen Capture"; // Use the source's name in OBS.
const outputItems = (await obs.call("GetInputPropertiesListPropertyItems", {
  inputName,
  propertyName: "output",
})).propertyItems;
const outputName = outputItems.find((item) => item.itemValue === "DP-1")?.itemValue;
if (outputName === undefined) throw new Error("DP-1 is not available");
const region = `region_${Buffer.from(outputName, "utf8").toString("hex")}_`;

await obs.call("SetInputSettings", {
  inputName,
  overlay: true,
  inputSettings: {
    capture_window: false,
    output: outputName,
    [`${region}enabled`]: true,
    [`${region}rescale`]: true,
    [`${region}x`]: 100,
    [`${region}y`]: 80,
    [`${region}width`]: 900,
    [`${region}height`]: 500,
  },
});
await obs.disconnect();
```

`PressInputPropertiesButton` can invoke `reset_region` or `select_region`;
the latter opens the local interactive picker and still needs a drag on the
OBS desktop.

The selector requires KWin's restricted ScreenShot2 D-Bus interface in
addition to the screencast protocol. On first use, the plugin creates or updates
user-level copies of desktop entries matching OBS, preserving their other
contents while adding the two required interface declarations. This lets KWin's
first-match permission lookup see the grant without changing system-wide files.
Generated shadows are marked and refreshed from their system desktop entry on
later use; stale managed shadows are removed when that system entry disappears
or no longer launches OBS. Unmarked per-user entries are treated as user-owned.
If an unmarked shadow from an older preview build is stale, remove only its
corresponding `.desktop` copy under `$XDG_DATA_HOME/applications/` (or
`~/.local/share/applications/` when unset).

## Building (Arch)

```sh
sudo pacman -S --needed base-devel cmake ninja pkgconf obs-studio pipewire wayland wayland-protocols qt6-base simde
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
├── bin/64bit/
│   ├── obs-kwin-capture.so
│   └── obs-kwin-capture-helper
├── data/locale/en-US.ini
└── share/licenses/obs-kwin-capture/
    ├── LICENSE
    ├── COPYING.GPL-2.0-or-later
    └── vendored protocol license notices
```

Then restart OBS and add the source **"KWin Screen Capture"**.

## Recording OBS itself (helper mode)

KWin's screencast filter removes any window whose surface belongs to the
recording client, so in direct mode OBS is invisible in its own capture.
Enable the **Capture OBS (helper process)** checkbox in the source
properties to work around this:

- The plugin spawns `obs-kwin-capture-helper` (installed next to the
  plugin `.so`) and delegates the whole capture pipeline to it.
- The helper owns the Wayland session and PipeWire stream; frames travel
  to OBS over a private Unix socket as DMA-BUF file descriptors when
  negotiated, or through shared-memory staging otherwise. The DMA-BUF path
  preserves GPU import without CPU pixel readback.
- Buffer circulation is paced with explicit acknowledgements so exactly
  one frame is ever in flight.
- The helper exits automatically when OBS dies (socket EOF), so no orphan
  processes linger.

The toggle works per-source and can be flipped at any time; the capture
restarts transparently.

## KWin's permission system

KWin only offers `zkde_screencast_unstable_v1` to applications that present a
`.desktop` entry declaring the interface, whose `Exec=` matches the connecting
binary. The plugin handles this automatically:

1. If a matching system-wide entry for the plugin exists
   (`org.codeberg.marvin1099.obskwin.kwin.desktop`, shipped by distributions
   packaging it), it is used as-is.
2. Otherwise the process maintains its own dedicated entry under
   `$XDG_DATA_HOME/applications/` pointing at its executable (OBS in direct
   mode, the helper executable in helper mode).
   This screencast-only path does not modify existing application entries.
   The first capture after a fresh entry may be delayed ~3 seconds while KWin
   picks up the new file; stale entries from removed binaries are pruned
   automatically.

The region selector also uses KWin's ScreenShot2 D-Bus interface. Because
KWin uses the first matching desktop service for this permission, selecting a
region creates or updates user-level copies of matching application entries
with the required declarations. The original system-wide desktop files are not
modified, and other metadata in the user entries is preserved.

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
│   ├── kwin-source.cpp        obs_source_info, properties UI, frame delivery
│   └── region-selector.*      KWin ScreenShot2 dimmed region picker
├── helper/
│   └── helper-main.cpp        Standalone capture process (helper mode)
└── engine/                    Capture engine (no direct <obs.h> includes)
    ├── types.hpp              Shared value types (frames, outputs, windows)
    ├── log.hpp                Logging seam into libobs
    ├── capture-session.*      Orchestrates permission + Wayland + PipeWire
    ├── ipc/
    │   ├── protocol.hpp       Wire protocol between plugin and helper
    │   ├── start-payload.hpp  Bounded IPC start payload encoder/decoder
    │   ├── frame-memory.hpp   Validated frame staging/copy seam
    │   └── helper-client.*    Socket transport, spawn/reap, frame pump
    ├── kwin/
    │   ├── permission.*       .desktop-file permission management
    │   ├── window-selection.hpp Persistent window identity and resolution
    │   └── screencast-session.*  Direct KWin window/output streams
    └── pipewire/
        └── consumer.*         Frame consumption from the KWin-created node
```

Wayland protocol marshalling code is generated at build time with
`wayland-scanner` from the XMLs vendored under `src/wayland/protocols/`.

## Environment variables

| Variable | Values | Effect |
| --- | --- | --- |
| `KWIN_WAYLAND_NO_PERMISSION_CHECKS` | `1` | Disables KWin's interface permission checks entirely (see above; not recommended). |
| `OBSKWIN_TRANSPORT` | `shm` | Forces shared-memory frames, disables DMA-BUF import. |
| | `linear` | Restricts DMA-BUF negotiation to explicit linear modifier `0`. |
| | unset / `auto` | Default: whatever the device reports. |

## Limitations & roadmap

- Resizing a captured window can produce distorted frames. This has also
  been observed with portal-based capture and remains unresolved; this
  release does not apply a KWin compositor workaround.
- The private KWin region/output coordinate APIs may vary across Plasma
  releases; region selection currently relies on KWin's ScreenShot2 interface
  and KDE's reported logical output geometry.
- HDR/10-bit import is not currently verified. Tested KWin 6.7 publishes
  only 8-bit (`BGRx`/`BGRA`) screencast formats even when an output runs in
  PQ; the plugin offers packed 10-bit formats if KWin negotiates them, but
  capture color handling may still need work.
  An SDR capture in a Rec. 2100 PQ canvas looks slightly dimmer because
  SDR content is tone-mapped at the configured SDR white level.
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
  its "or later" clause and AGPLv3's compatibility with GPLv3.
- `zkde-screencast-unstable-v1.xml` is **LGPL-2.1-or-later**; generated
  protocol marshalling code is covered by the same notice.
- `plasma-window-management.xml` is **LGPL-2.1-or-later** and is used to
  enumerate windows and resolve their compositor UUIDs.
- `kde-output-order-v1.xml` is **MIT-CMU** (Copyright 2022 Xaver Hugl).
- The full AGPL, GPL, LGPL, and MIT-CMU notices are installed under
  `share/licenses/obs-kwin-capture/` and included in release archives.
