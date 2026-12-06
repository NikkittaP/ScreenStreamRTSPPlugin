# ScreenStreamRTSPPlugin

**Version:** 1.5.0  
**Engine Version:** Unreal Engine 5.5+ (developed on 5.7, in production on 5.8)  
**Platforms:** Win64, Linux  
**License:** MIT License

## Description

ScreenStreamRTSPPlugin streams an Unreal `SceneCapture2D` render out of the engine
over **RTSP**, **WebRTC (WHIP)**, or both at once — no external media server
(MediaMTX, etc.) required. It can alpha-composite one or more UMG `UUserWidget`
overlays onto every frame (HUD labels, telemetry, annotations) and can change the
stream resolution at runtime without dropping the connection.

It is the RTSP/H.264 sibling of
[ScreenStreamMJPEGPlugin](https://github.com/NikkittaP/ScreenStreamMJPEGPlugin) and
reuses the same SceneCapture front-end.

## Two transports, one actor

Everything is configured on a single `StreamManagerRTSP` actor. The **Stream Mode**
dropdown picks the transport; the Details panel then shows only the settings that
apply to it.

| | **RTSP** | **WebRTC (WHIP)** |
|---|---|---|
| Server | embedded `gst-rtsp-server` inside the engine | none — the engine *publishes* to your WHIP ingest |
| Ports bound | one TCP port per actor (`ServerPort`) | **none** |
| Actors per process | one per port | unlimited — a rig per camera is the intended use |
| Encoding | in-plugin H.264 (NVENC or `x264enc`), fixed `TargetBitrateKbps` | `whipclientsink` encodes (H.264 by default → NVENC when present) and runs congestion control (adaptive) |
| Encodes when | only while a client is connected | continuously while enabled (a WHIP ingest has no "client connected" signal) |
| Viewer | any RTSP player (VLC, ffplay, `gst-launch`) | subscribes on the SFU / media-server side |
| Extra deps | none beyond core GStreamer | `whipclientsink` (gst-plugins-rs) + `webrtcbin` (gst-plugins-bad); on Linux built by [`Scripts/build-gst-webrtc-plugins.sh`](Scripts/build-gst-webrtc-plugins.sh) |

**Which mode do I want?**

- **RTSP only** (default) — one camera, classic pull-based playback, no infrastructure.
- **WebRTC only** — many cameras from one process, browser viewers, NAT traversal, or
  an SFU (LiveKit etc.) fanning the stream out. Binds no port, so N actors coexist.
- **Both** — the same captured frame feeds both pipelines (zero-copy; one encode each).

Choosing a mode sets the two independent runtime flags `bEnableRtsp` /
`bEnableWebRtc`, which are what the actor reads at `BeginPlay`. Setting those flags
directly from C++/Blueprint still works exactly as before — see
[Transport mode API](#transport-mode-api).

## Features

- Real-time `SceneCapture2D` capture → H.264 → **RTSP** (`rtsp://host:8554/cam0`)
  and/or **WebRTC** publish over **WHIP** to any ingest (e.g. a LiveKit Ingress)
- **Embedded RTSP server** (GStreamer `gst-rtsp-server`) — self-contained, no proxy
- **Port-free WebRTC mode** — run one actor per camera in a single process
- Hardware (**NVENC**) or software (`x264enc`) encoding for RTSP, selectable; the NVENC
  variant is auto-picked (`nvautogpuh264enc` → `nvcudah264enc` → `nvh264enc`) with
  automatic fallback to `x264enc` when no NVENC factory is available (e.g. GPU-less host)
- **Configurable WebRTC congestion-control window** (min / start / max bitrate) so a
  fresh publish doesn't start blocky while GCC ramps
- **Multiple UMG/Slate overlays** composited into the stream (stacked, add-order = z-order)
- **Runtime resolution change** — RTSP renegotiates caps in place (the session stays up);
  WHIP restarts the publish at the new size by default (`bRestartWhipOnResize`)
- Captures only while someone is consuming the stream — no GPU/CPU cost when idle
- Keeps streaming when the game viewport skips world rendering
  (`UGameViewportClient::bDisableWorldRendering`), e.g. a headless/monitor-only window
- **WebRTC codec pinned to H.264 by default** (`WebRtcVideoCaps`) so the WHIP path is
  hardware-encoded instead of the ingest picking software VP8
- **Self-healing WHIP publish**: automatic retry with capped exponential backoff
  (2 s → 30 s) when a publish dies, plus a connect watchdog that restarts a session
  whose peer never reaches CONNECTED
- Blueprint and C++ API
- Low-latency `zerolatency` tuning, regular SPS/PPS so late joiners decode quickly
- Win64 and Linux

## Requirements — GStreamer

This plugin links GStreamer (core, `app`, `rtsp-server`, `rtp`). Install the
**development** runtime before building.

### Windows (MSVC)

1. Install the **GStreamer 1.x MSVC 64-bit *development*** runtime from
   <https://gstreamer.freedesktop.org/download/> (the "complete" / development
   installer, not the MinGW or runtime-only build) — e.g. to `C:\gstreamer`.
2. Ensure the installer set the environment variable
   `GSTREAMER_1_0_ROOT_MSVC_X86_64` (e.g. `C:\gstreamer\1.0\msvc_x86_64\`) and added
   `…\msvc_x86_64\bin` to `PATH`. The `Build.cs` reads that variable; the editor
   needs `bin` on `PATH` at runtime. Restart the IDE/editor after changing them.

### Ubuntu 24.04 / Linux (native build)

```bash
sudo apt install -y \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libgstrtspserver-1.0-dev \
  gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-plugins-bad \
  gstreamer1.0-plugins-ugly gstreamer1.0-libav pkg-config
# NVENC (nvh264enc) lives in gstreamer1.0-plugins-bad (nvcodec) and needs the NVIDIA driver.
```
When building **on** Linux, `Build.cs` resolves include/lib paths via `pkg-config`
(with a hardcoded fallback for the stock `/usr/lib/x86_64-linux-gnu` layout) — these
`-dev` packages are all it needs.

> Verify the encoders are present: `gst-inspect-1.0 x264enc` and `gst-inspect-1.0 nvh264enc`.

### Cross-compiling for Linux from a Windows host

A Windows machine cannot use `pkg-config` or `/usr` to find the Linux GStreamer, so
for a cross-compiled Linux target the plugin links against a **prebuilt GStreamer tree
bundled inside the plugin** at `ThirdParty/GStreamerLinux/`. `Build.cs` auto-detects it
(priority 1, ahead of `pkg-config`); if you cross-compile without it the build fails
loudly with the path it expected.

GStreamer/GLib are **pure C** — their public ABI is C (glibc), not C++ — so the stock
Ubuntu `.so` files link cleanly from Unreal's clang/libc++ toolchain. No libc++ rebuild
and no custom toolchain image are needed: just extract the dev libs from an Ubuntu 24.04
install. Expected layout:

```
ThirdParty/GStreamerLinux/
  VERSION                                  # e.g. 1.24.2-ubuntu24.04 (informational)
  include/
    gstreamer-1.0/                         # gst/*.h
    glib-2.0/                              # glib.h, gobject/*, ...
  lib/
    libgstreamer-1.0.so  libgstapp-1.0.so  libgstrtspserver-1.0.so
    libgstrtp-1.0.so     libgobject-2.0.so libglib-2.0.so
    glib-2.0/include/glibconfig.h          # generated GLib config header
```

> The bundle is **not** committed — `ThirdParty/` is git-ignored (third-party binaries
> are not vendored). Each developer/CI produces it once per GStreamer revision.

**Producing the bundle from Ubuntu 24.04** (run on a Linux box, in WSL, or in a
throwaway `ubuntu:24.04` Docker container — no NVIDIA/GPU needed, dev headers only):

```bash
apt-get update
apt-get install -y libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
                   libgstrtspserver-1.0-dev libglib2.0-dev

mkdir -p out/include out/lib/glib-2.0/include
# Headers
cp -r /usr/include/gstreamer-1.0 out/include/
cp -r /usr/include/glib-2.0      out/include/
cp /usr/lib/x86_64-linux-gnu/glib-2.0/include/glibconfig.h out/lib/glib-2.0/include/
# Core libraries — copy the real object (follow the symlink) as lib<name>.so.
# The linker records each .so's embedded SONAME (libgstreamer-1.0.so.0, ...) as the
# runtime DT_NEEDED regardless of the on-disk name, so lib<name>.so is enough to link.
for n in gstreamer-1.0 gstapp-1.0 gstrtspserver-1.0 gstrtp-1.0 gobject-2.0 glib-2.0; do
  cp -L "/usr/lib/x86_64-linux-gnu/lib$n.so" "out/lib/lib$n.so"
done
echo "$(gst-inspect-1.0 --version | awk '/version/{print $NF}')-ubuntu24.04" > out/VERSION
```

Then move `out/{include,lib,VERSION}` into `ThirdParty/GStreamerLinux/` on the Windows
host (e.g. copy the folder out of WSL/Docker, or `tar -xzf` it there — `tar` ships with
Windows 10+). `Build.cs` picks it up automatically on the next cross-build.

> The bundle only satisfies **link time**. The deployed Ubuntu box still needs the real
> GStreamer libraries and element plugins installed at runtime — see
> [Packaged / deployed builds](#packaged--deployed-builds).

### WebRTC / WHIP (optional — only if you use a WebRTC mode)

WHIP publishing additionally needs the **`whipclientsink`** element (from
[`gst-plugins-rs`](https://gitlab.freedesktop.org/gstreamer/gst-plugins-rs)) and the
**`webrtcbin`** element it builds on (from `gst-plugins-bad`). Plain RTSP does **not**
need either — if they are missing, WHIP start fails (logged) and RTSP is unaffected.

- **Windows:** the official GStreamer 1.22+ MSVC *development* installer ships both.
  Verify: `gst-inspect-1.0 whipclientsink` and `gst-inspect-1.0 webrtcbin`.
- **Ubuntu/Linux:** `webrtcbin` comes with `gstreamer1.0-plugins-bad` (ICE needs
  `gstreamer1.0-nice`). `whipclientsink` and `rtpgccbwe` come from `gst-plugins-rs`, which
  Ubuntu/Debian do **not** package. Build them on the target host with the script shipped
  in this plugin:

  ```bash
  # on the Linux box that runs the packaged game/server (Ubuntu/Debian, needs sudo for apt)
  Plugins/ScreenStreamRTSPPlugin/Scripts/build-gst-webrtc-plugins.sh \
      --dest /path/to/MyProject/Binaries/Linux      # folder with MyProject-Linux-Shipping
  ```

  It installs the apt build deps, builds the two plugins against the **system** GStreamer
  version in a private, throw-away Rust toolchain (~10–20 min the first time), and puts
  `libgstrswebrtc.so` + `libgstrsrtp.so` into `<binary dir>/gstreamer-1.0/`. The plugin
  scans that folder at startup, so nothing is installed system-wide. Re-run it after a
  GStreamer upgrade (it notices the version change); `--force` rebuilds,
  `--keep-cache` speeds up rebuilds.

  The script also applies a small local patch to `gst-plugins-rs` (nested
  `block_on` in `utils::wait`): without it, a WHIP session that ends with an error can
  **abort the whole process** with a tokio "Cannot start a runtime from within a runtime"
  panic instead of just dropping the publish. If you install `whipclientsink` some other
  way, make sure your build carries an equivalent fix.

> `webrtcbin` needs `libnice >= 0.1.23`. Some older/stripped distributions build
> GStreamer's webrtc without a usable `nice` backend, in which case `webrtcbin` is absent
> even though `whipclientsink` is present — verify **both** elements resolve.

## Installation

1. Copy the `ScreenStreamRTSPPlugin` folder into your project's `Plugins` directory.
2. Install GStreamer (see **Requirements** above).
3. Enable the plugin (Edit → Plugins → "ScreenStreamRTSPPlugin") and restart the editor.
4. Regenerate project files and rebuild (a new module is added).

If you use the overlay feature, add `"UMG"` to your module's `PrivateDependencyModuleNames`.

## Usage

### Quick start — RTSP

1. Place a **Scene Capture 2D** actor in your level (position/aim it).
2. Place a **Stream Manager (RTSP / WebRTC)** actor (Place Actors → All Classes).
3. In Details:
   - **Stream → Source → Capture Component** → your Scene Capture 2D
   - **Stream → Transport → Stream Mode** → `RTSP only` (the default)
   - **Stream → Video** → `Frame Width` / `Frame Height` (1920×1080), `Target FPS` (30)
   - **Stream → RTSP** → `Server Port` (8554), `Mount Point` (`/cam0`),
     `Target Bitrate (kbps)` (8000), `Use Hardware Encoder (NVENC)`
4. Press **Play**. Capture/encode starts the moment a client connects — you do **not**
   need to call capture each tick; the actor self-drives while a client is watching.
5. Open `rtsp://localhost:8554/cam0`.

### Quick start — WebRTC (WHIP)

1. Stand up a WHIP ingest (e.g. a [LiveKit](https://livekit.io/) Ingress) and get its
   ingest URL **including the stream key**, e.g. `http://host:8080/w/<STREAM_KEY>`.
2. Same actor setup as above, but:
   - **Stream → Transport → Stream Mode** → `WebRTC (WHIP) only`
   - **Stream → WebRTC → WHIP URL** → the URL from step 1
   - optionally `WHIP Auth Token` and the `Min / Start / Max Bitrate (kbps)` window
3. Press **Play**. The pipeline publishes continuously while enabled (no client gate)
   and retries automatically if the ingest drops it.
4. Watch on the SFU/media-server side. No RTSP port is bound in this mode, so you can
   place one actor per camera in the same level.

> For **both** transports, pick `RTSP + WebRTC (WHIP)` and fill in both sections. The
> same captured frame is pushed to both pipelines zero-copy.

### Accessing the stream

- **GStreamer (low latency):**
  `gst-launch-1.0 rtspsrc location=rtsp://localhost:8554/cam0 latency=50 ! decodebin ! autovideosink`
- **ffplay:** `ffplay -fflags nobuffer -flags low_delay rtsp://localhost:8554/cam0`
- **VLC:** Open Network Stream → `rtsp://localhost:8554/cam0` (raise/lower the network
  caching value to trade latency for smoothness)

> RTSP clients default to a ~2 s jitter buffer. The producer is already low-latency;
> set a small client-side latency (e.g. `latency=50`) for near-real-time playback.
> For remote access, replace `localhost` with the machine's reachable IP and open
> TCP `8554` (and the UDP RTP range if you use UDP transport).

### Overlays (multiple)

The stream composites any number of `UUserWidget` overlays (stacked into one
`SOverlay`; add order = z-order). The widgets are rendered off-screen into the frame —
do **not** add them to the viewport.

| Function | Description |
|----------|-------------|
| `AddOverlayWidget(UUserWidget*)` | Add an overlay (composited into the stream). |
| `RemoveOverlayWidget(UUserWidget*)` | Remove a previously added overlay. |
| `ClearOverlayWidgets()` | Remove all overlays. |
| `SetOverlayWidget(UUserWidget*)` | Back-compat convenience: clear, then add one. |

```cpp
// Use a DEDICATED instance per stream — a widget can only have one parent, so don't
// reuse one you AddToViewport. Design it as a full-screen canvas at the stream size.
UUserWidget* Hud = CreateWidget<UUserWidget>(GetWorld(), MyHudClass);
StreamManagerRTSP->AddOverlayWidget(Hud);
```
- The widget background must be transparent (alpha 0) so only its elements appear.
- `OverlayRefreshInterval` (default 1) controls overlay GPU-readback frequency in frames.
- Overlays work identically in every transport mode — they are composited into the
  frame *before* it reaches either pipeline.
- **Multi-camera:** give every stream manager its own widget instance. If the overlay
  projects world positions onto the frame (labels, markers), project through *that*
  actor's `SceneCapture2D` and frame size — nothing in the plugin ties overlays to the
  player camera.
- Widgets are only drawn while `IsStreaming()` is true, so an idle stream costs
  nothing. Refresh their contents at your stream FPS rather than every engine tick.

### Runtime resolution change

`SetStreamResolution(NewWidth, NewHeight)` resizes the capture + stream at runtime (e.g.
to match the active sensor). Dimensions are clamped and rounded to even (H.264
requirement); no-op when unchanged.

- **RTSP** renegotiates the live appsrc caps in place: the encoder emits a fresh keyframe
  and connected players recover after a short glitch (no reconnect).
- **WHIP** restarts the publish at the new size by default (`bRestartWhipOnResize = true`;
  the viewer gets a fresh track after ~1 s). `webrtcsink` does not reliably forward
  renegotiated caps to the remote peer, so in-place renegotiation (`false`) can leave
  viewers on the old resolution.

### WebRTC / WHIP publishing

WebRTC publishing uses **WHIP** (WebRTC-HTTP Ingestion Protocol): the engine is the
*publisher*, your ingest is the server. Point `WhipUrl` at any WHIP-compatible
endpoint — for example a [LiveKit](https://livekit.io/) Ingress (its `provision.py` /
`up.sh` prints the exact `http://host:8080/w/<KEY>` URL). Viewers subscribe on the
media-server / SFU side; the plugin only publishes.

Settings (**Stream|WebRTC**):

- `WhipUrl` — full ingest URL **including the stream key**. Empty disables the publish
  even when the mode selects WebRTC.
- `WhipAuthToken` — optional Bearer token, for ingests that take the key out-of-band.
- `WebRtcMinBitrateKbps` / `WebRtcStartBitrateKbps` / `WebRtcMaxBitrateKbps`
  (1000 / 3000 / 6000) — the congestion-control window. `Start` seeds the GCC
  estimator so the first seconds aren't blocky; `Min` keeps a transient loss from
  dropping the stream to a slideshow. Applied only when the installed
  `whipclientsink` exposes those properties (older builds silently keep defaults).
- `WebRtcVideoCaps` (`video/x-h264`) — codecs offered to the ingest, as GStreamer caps
  (`;`-separated). With no restriction an SFU such as LiveKit tends to pick VP8, which
  `webrtcsink` can only encode in software (several CPU cores per 720p stream). H.264
  lets it use NVENC (`nvh264enc`) when available, `x264enc` otherwise. Empty = offer all.
- `WebRtcStunServer` (empty) — `stun://host:port` for ICE. Empty = no STUN: gathering
  finishes immediately and the WHIP POST goes out without waiting; the ingest still
  learns our address from host candidates. Set one only if your network really needs
  server-reflexive candidates.
- `bRestartWhipOnResize` (true) — see [Runtime resolution change](#runtime-resolution-change).

> `TargetBitrateKbps` and `bUseHardwareEncoder` are **RTSP-only** — the WebRTC path
> uses `whipclientsink`'s own encoder and adapts its bitrate. That is why the Details
> panel hides them in WebRTC-only mode.

Behaviour notes:

- Unlike RTSP — which encodes only while a client is connected — the WHIP pipeline
  publishes **continuously** while enabled. `IsStreaming()` is `true` when an RTSP
  client is connected **or** WHIP is publishing, and it drives the capture cadence
  and overlay refresh.
- A publish that dies (ingest restart, 503 while ICE gathers, network blip) is
  re-created automatically with capped exponential backoff (2 s → 4 s → … → 30 s).
  The backoff is reset only after a session has stayed connected for 20 s, so a
  publish that "starts" but dies within seconds (e.g. NVENC out of sessions) keeps
  backing off instead of restarting every 2 s. `IsWebRtcPublishing()` reports the
  live state.
- **Connect watchdog:** a session can hang before ICE/the WHIP POST completes without
  ever posting a bus error (seen when many actors start at the same moment). If the
  peer is not CONNECTED within 8 s, the publisher is torn down and started again.
- If `whipclientsink` / `webrtcbin` are missing, or the ingest rejects the connection,
  WHIP fails and logs it — in `RTSP + WebRTC` mode **RTSP is never affected**.
- Pipeline: `appsrc(BGRA) → queue → videoconvert → whipclientsink`. `whipclientsink`
  encodes (codec per `WebRtcVideoCaps`) and runs Google Congestion Control, so the
  plugin feeds it raw frames and never pre-encodes. See
  [Requirements → WebRTC / WHIP](#webrtc--whip-optional--only-if-you-use-a-webrtc-mode).

### Transport mode API

`StreamMode` is the editor-facing selector. At runtime the two independent flags
`bEnableRtsp` / `bEnableWebRtc` are the source of truth, so code written before the
enum existed keeps working unchanged. Editing the mode writes the flags; the flags are
read back into the mode on load and at `BeginPlay`. `GetStreamMode()` derives the
answer from the flags on the spot and is always accurate.

| Member | Purpose |
|--------|---------|
| `SetStreamMode(EScreenStreamMode)` | Preferred setter — writes both flags. Call before `BeginPlay`. |
| `GetStreamMode()` | The mode implied by the current flags (honest even after direct flag writes). |
| `GetRtspUrl(Host)` | `rtsp://Host:ServerPort/MountPoint`, or empty when RTSP is off. |
| `HasClient()` | An RTSP client is connected. Always false without RTSP. |
| `IsWebRtcPublishing()` | The WHIP pipeline is live (not merely enabled). |
| `IsStreaming()` | Either of the above — "does anyone need frames right now". |

`EScreenStreamMode`: `RtspOnly` (default), `WebRtcOnly`, `RtspAndWebRtc`, `Disabled`.

### C++ quick reference

```cpp
#include "StreamManagerRTSP.h"

// ── RTSP only ────────────────────────────────────────────────────────────────
AStreamManagerRTSP* S = GetWorld()->SpawnActor<AStreamManagerRTSP>();
S->CaptureComponent    = MySceneCapture2D;
S->SetStreamMode(EScreenStreamMode::RtspOnly);
S->FrameWidth          = 1920;
S->FrameHeight         = 1080;
S->TargetFPS           = 30;
S->ServerPort          = 8554;
S->MountPoint          = TEXT("/cam0");
S->TargetBitrateKbps   = 8000;
S->bUseHardwareEncoder = true;
// (BeginPlay starts the server and self-drives capture; nothing to tick)

// ── WebRTC only — one actor per camera, no ports ─────────────────────────────
AStreamManagerRTSP* W = GetWorld()->SpawnActorDeferred<AStreamManagerRTSP>(
    AStreamManagerRTSP::StaticClass(), FTransform::Identity);
W->CaptureComponent = MyOtherSceneCapture2D;
W->SetStreamMode(EScreenStreamMode::WebRtcOnly);
W->FrameWidth  = 1280;
W->FrameHeight = 720;
W->TargetFPS   = 30;
W->WhipUrl     = TEXT("http://host:8080/w/<STREAM_KEY>");
UGameplayStatics::FinishSpawningActor(W, FTransform::Identity);
```

## Configuration reference

Details-panel category → property. Sections marked *(RTSP)* / *(WebRTC)* are hidden by
the Stream Mode you pick.

| Category | Property | Type | Default | Description |
|----------|----------|------|---------|-------------|
| Source | `CaptureComponent` | ASceneCapture2D* | null | Scene Capture 2D to stream (required) |
| Transport | `StreamMode` | enum | `RtspOnly` | RTSP only / WebRTC only / both / disabled |
| Transport | `bEnableRtsp` | bool | true | Resolved flag read at `BeginPlay` — read-only in the panel (Advanced), writable from code |
| Transport | `bEnableWebRtc` | bool | false | Resolved flag read at `BeginPlay` — read-only in the panel (Advanced), writable from code |
| Video | `FrameWidth` / `FrameHeight` | int32 | 1920 / 1080 | Capture + stream resolution (even numbers) |
| Video | `TargetFPS` | int32 | 30 | Capture / publish cadence |
| RTSP | `ServerPort` | int32 | 8554 | TCP port bound by the embedded server |
| RTSP | `MountPoint` | FString | `/cam0` | Path; URL = `rtsp://host:Port+MountPoint` |
| RTSP | `TargetBitrateKbps` | int32 | 8000 | H.264 encoder target bitrate (**RTSP only**) |
| RTSP | `bUseHardwareEncoder` | bool | true | NVENC (auto-picked) vs `x264enc` (**RTSP only**) |
| WebRTC | `WhipUrl` | FString | (empty) | Full WHIP ingest URL incl. stream key |
| WebRTC | `WhipAuthToken` | FString | (empty) | Optional Bearer token (`signaller::auth-token`) |
| WebRTC | `WebRtcMinBitrateKbps` | int32 | 1000 | Congestion-control floor |
| WebRTC | `WebRtcStartBitrateKbps` | int32 | 3000 | Seed bitrate — skips the slow GCC ramp |
| WebRTC | `WebRtcMaxBitrateKbps` | int32 | 6000 | Congestion-control ceiling |
| WebRTC | `WebRtcVideoCaps` | FString | `video/x-h264` | Codec(s) offered over WHIP; empty = all |
| WebRTC | `bRestartWhipOnResize` | bool | true | Restart (vs renegotiate) WHIP on `SetStreamResolution` |
| WebRTC | `WebRtcStunServer` | FString | (empty) | `stun://host:port`; empty = no STUN |
| Overlay | `OverlayRefreshInterval` | int32 | 1 | Overlay GPU readback frequency (frames) |
| Diagnostics | `VerboseLogging` | bool | false | Verbose log output |

## Troubleshooting

- **Build error: "GStreamer not found … GSTREAMER_1_0_ROOT_MSVC_X86_64"** — install the
  MSVC *development* runtime and restart the IDE so it inherits the variable.
- **Editor can't load `gst*-1.0-0.dll`** — add `…\msvc_x86_64\bin` to `PATH`, restart.
- **Log: "no element x264enc/nvh264enc" or "appsrc 'src' not found"** — the element
  plugins (`lib/gstreamer-1.0`) aren't on the search path. The plugin resolves this
  automatically (staged folder, then `GSTREAMER_1_0_ROOT_MSVC_X86_64`); if it still
  fails, set `GST_PLUGIN_PATH` to `…\msvc_x86_64\lib\gstreamer-1.0` and restart.
- **`gst_rtsp_server_attach failed (port in use)`** — two managers are binding the same
  `ServerPort`. Give each its own port, or switch the extra ones to
  `WebRTC (WHIP) only`, which binds no port at all.
- **Log: "Both transports are off (Stream Mode = Disabled)"** — the mode is `Disabled`,
  or both `bEnableRtsp` and `bEnableWebRtc` were set to false in code.
- **Black / no frames** — ensure the `SceneCapture2D` renders each frame
  (`bCaptureEveryFrame`); the plugin sets it, but a custom capture setup may override it.
  Note the plugin deliberately keeps the capture off while nothing is consuming the
  stream (`IsStreaming()` false), so an idle stream showing black is expected.
- **Stream frozen after setting `bDisableWorldRendering`** — `bCaptureEveryFrame`
  captures are only rendered while the game viewport renders the world. The plugin
  detects the flag and calls `CaptureScene()` itself at `TargetFPS` (and turns on
  `bAlwaysPersistRenderingState` so TAA/auto-exposure keep their history). A custom
  capture driven outside this actor has to do the same.
- **NVENC errors / no NVIDIA GPU** — the producer auto-falls back to `x264enc` when no
  NVENC factory is found; force software with `bUseHardwareEncoder = false`. Legacy
  `nvh264enc` may fail at runtime on recent drivers (5xx+) with *"Selected preset not
  supported"* — the encoder auto-selection prefers `nvautogpuh264enc`/`nvcudah264enc`
  to avoid that.
- **Logs** — `Log LogStreamRTSP Verbose` in the console (WebRTC lines are tagged `[WHIP]`).
- **WebRTC: "pipeline missing appsrc 'src' or 'whip' sink — is whipclientsink installed?"**
  — `whipclientsink` (`gst-plugins-rs`) or `webrtcbin` (`gst-plugins-bad`) isn't installed
  or isn't on the plugin search path (see [Requirements → WebRTC](#webrtc--whip-optional--only-if-you-use-a-webrtc-mode)). RTSP is unaffected.
- **WebRTC: nothing appears at the viewer / "WHIP pipeline error … 503 … ICE"** — the WHIP
  ingest isn't reachable or isn't provisioned: check `WhipUrl`, the ingest server, and that
  the media UDP ports are open end-to-end. The publish is retried automatically (2 s → 30 s
  backoff), so watch for repeating "WHIP publish retry" lines. RTSP is unaffected.
- **WebRTC: "WebRTC is enabled but WHIP URL is empty"** — the mode selects WebRTC but
  `WhipUrl` was never set. Nothing is published until it is.
- **WebRTC: high CPU / low FPS on the WHIP path** — the ingest negotiated VP8 (software
  `vp8enc`). Keep `WebRtcVideoCaps = video/x-h264` (the default) and check the log line
  `WHIP video-caps: …`.
- **WebRTC: "WHIP session not connected after 8s … restarting publisher"** — the peer
  never reached CONNECTED (ingest overloaded, UDP blocked, many simultaneous starts). The
  plugin keeps retrying; if it never connects, check UDP reachability between the two
  hosts or set `WebRtcStunServer`.
- **Linux: the process aborts with a Rust/tokio panic ("Cannot start a runtime from
  within a runtime") when a WHIP session drops** — your `whipclientsink` lacks the
  nested-`block_on` fix. Rebuild it with `Scripts/build-gst-webrtc-plugins.sh`.
- **WebRTC: first seconds are blocky** — raise `WebRtcStartBitrateKbps`. If it never
  improves, your `whipclientsink` build may not expose the bitrate properties (they are
  applied only when present) — check `gst-inspect-1.0 whipclientsink | grep bitrate`.

## Packaged / deployed builds

The linkable core libraries (`bin\*.dll` / `lib*.so`) are **not** the same files as the
GStreamer *element factories* the pipeline needs at runtime (`appsrc`, `videoconvert`,
`x264enc`, `nvh264enc`, `h264parse`, `rtph264pay`, ...). Those live in separate plugin
modules under `lib/gstreamer-1.0`. If they are missing, the server registers zero plugins
and media setup fails with `appsrc 'src' not found in pipeline`.

### Windows (packaged game/server target)

`Build.cs` stages, next to the executable:
- the GStreamer `bin\*.dll` core libraries, **and**
- the element plugins from `lib/gstreamer-1.0` into a sibling `gstreamer-1.0\` folder
  (non-Editor targets only — the Editor falls back to the dev install via
  `GSTREAMER_1_0_ROOT_MSVC_X86_64`, so it skips the ~110 MB per-build copy).

At runtime `RTSPStreamerImpl.cpp` points `GST_PLUGIN_SYSTEM_PATH_1_0` at that staged
`gstreamer-1.0\` folder (falling back to the dev install), so a packaged Windows build is
self-contained — no GStreamer install required on the target.

### Linux (deployed Ubuntu 24.04 target)

A cross-compiled binary links against the bundle stubs only; the real `.so` files **and**
the element plugins must be installed on the deploy box, or it won't even start
(`error while loading shared libraries: libgstrtspserver-1.0.so.0`). Install the
**runtime** packages (no `-dev` needed at runtime):

```bash
sudo apt update
sudo apt install -y \
  libgstreamer1.0-0 libgstreamer-plugins-base1.0-0 libgstrtspserver-1.0-0 \
  gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
  gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly gstreamer1.0-libav gstreamer1.0-tools
```

For WebRTC/WHIP also install `gstreamer1.0-nice` and build `whipclientsink` into
`<binary dir>/gstreamer-1.0/` with
[`Scripts/build-gst-webrtc-plugins.sh`](#webrtc--whip-optional--only-if-you-use-a-webrtc-mode)
(copy the script to the deploy box if the plugin source isn't there).

> `libgstrtspserver-1.0-0` is **not** pulled in by the plugin metapackages — list it
> explicitly. On Linux `libgstreamer` loads from `/usr/lib`, so plugin discovery is
> native — the Windows `GST_PLUGIN_PATH` staging is a Windows-only concern. On a GPU-less
> host the `nvh264enc` factory is absent and the producer auto-falls back to `x264enc`.

## Changelog

- **1.5.0** — WHIP: H.264 offered by default (`WebRtcVideoCaps`, NVENC instead of
  software VP8), STUN off unless `WebRtcStunServer` is set, 8 s connect watchdog,
  backoff that survives short-lived sessions, WHIP restart on resolution change
  (`bRestartWhipOnResize`). Linux: `<binary dir>/gstreamer-1.0` is scanned at startup;
  `Scripts/build-gst-webrtc-plugins.sh` builds `whipclientsink`/`rtpgccbwe` there.
  Capture: SceneCapture is rendered manually when the viewport has
  `bDisableWorldRendering` set (contributed by @fl32000).
- **1.4.0** — explicit `StreamMode` selector and mode-aware Details panel;
  `bEnableRtsp` toggle for WHIP-only actors; WHIP auto-retry with capped backoff;
  congestion-control bitrate window.
- **1.3.0** — idle capture gating, zero-copy frame push, parallel overlay composite.
- **1.2.0** — optional WebRTC publish over WHIP alongside RTSP.
- **1.1.0** — cross-OS GStreamer build/runtime support, robust encoder selection.

## Based on

- [UnrealImageCapture](https://github.com/TimmHess/UnrealImageCapture) — SceneCapture2D
  capture/readback pattern (shared with the MJPEG sibling plugin).
- [GStreamer](https://gstreamer.freedesktop.org/) — H.264 encoding and `rtsp-server`.

## License

This project is licensed under the [MIT License](LICENSE).

## Support

For support or inquiries, please contact [Nikita Petrov](mailto:nikitapetroff@gmail.com).
