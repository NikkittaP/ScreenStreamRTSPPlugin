#!/usr/bin/env bash
#
# build-gst-webrtc-plugins.sh — build the GStreamer Rust plugins that
# ScreenStreamRTSPPlugin's WebRTC (WHIP) mode needs on Linux, and put them NEXT
# TO YOUR PACKAGED GAME/SERVER BINARY.
#
#   whipclientsink  ← libgstrswebrtc.so (gst-plugins-rs, net/webrtc)
#   rtpgccbwe       ← libgstrsrtp.so    (gst-plugins-rs, net/rtp; congestion
#                                         control — optional, but on by default
#                                         in the Windows GStreamer build too)
#
# Ubuntu/Debian don't package gst-plugins-rs, so these are built on the host,
# against the system GStreamer (tag gstreamer-<system version>). Nothing is
# installed into the system except apt build dependencies: the Rust toolchain
# lives in a temporary cache dir that is deleted afterwards, and the two .so
# files go to <binary dir>/gstreamer-1.0/, which the plugin scans at startup.
#
# Usage:
#   ./build-gst-webrtc-plugins.sh --dest DIR      # DIR = folder with <Project>-Linux-Shipping
#   ./build-gst-webrtc-plugins.sh                 # auto-detect: ./Binaries/Linux or ./<*>/Binaries/Linux
#   ./build-gst-webrtc-plugins.sh --force         # rebuild even if already built for this GStreamer
#   ./build-gst-webrtc-plugins.sh --keep-cache    # keep toolchain + sources (faster rebuilds)
#   ./build-gst-webrtc-plugins.sh -h | --help
#
# Re-run after a GStreamer upgrade (apt upgrade) — the script notices the version
# change and rebuilds. Takes ~10–20 min and a few GB of temp disk the first time.

set -euo pipefail

REPO_URL="https://gitlab.freedesktop.org/gstreamer/gst-plugins-rs.git"
DEST=""
FORCE=0
KEEP_CACHE=0

usage() { sed -n '2,26p' "$0" | sed 's/^# \{0,1\}//'; exit "${1:-0}"; }

while [ $# -gt 0 ]; do
  case "$1" in
    --dest)       DEST="${2:-}"; shift ;;
    --dest=*)     DEST="${1#--dest=}" ;;
    --force)      FORCE=1 ;;
    --keep-cache) KEEP_CACHE=1 ;;
    -h|--help)    usage 0 ;;
    *) echo "Unknown option: $1" >&2; usage 1 ;;
  esac
  shift
done

log()  { echo "==> $*"; }
die()  { echo "ERROR: $*" >&2; exit 1; }

# ── Where does the packaged binary live? ─────────────────────────────────────
# A UE Linux build dir holds <Project>-Linux-<Config> (or <Project> for
# Development) plus the usual lib*.so / *.sym files.
has_binary() { compgen -G "$1/*-Linux-*" >/dev/null 2>&1; }

if [ -z "$DEST" ]; then
  for cand in "$PWD/Binaries/Linux" "$PWD"/*/Binaries/Linux "$PWD"; do
    if [ -d "$cand" ] && has_binary "$cand"; then DEST="$(cd "$cand" && pwd)"; break; fi
  done
  [ -n "$DEST" ] || die "binary dir not found. Run from the packaged project folder or pass --dest <dir with <Project>-Linux-Shipping>."
else
  [ -d "$DEST" ] || die "--dest '$DEST' is not a directory."
  DEST="$(cd "$DEST" && pwd)"
  has_binary "$DEST" || echo "WARNING: no *-Linux-* binary in $DEST — installing there anyway."
fi
PLUGIN_DIR="$DEST/gstreamer-1.0"
log "Binary dir:         $DEST"
log "Plugins will go to: $PLUGIN_DIR"

# ── Root / sudo (apt only) ───────────────────────────────────────────────────
command -v apt-get >/dev/null 2>&1 || die "apt-get not found — this script targets Ubuntu/Debian."
SUDO=""
if [ "$(id -u)" -ne 0 ]; then
  command -v sudo >/dev/null 2>&1 || die "not root and sudo is unavailable."
  SUDO="sudo"
fi
# When run via sudo, hand the results back to the real user.
OWNER="${SUDO_USER:-}"

# ── Build dependencies (apt) ─────────────────────────────────────────────────
BUILD_PKGS=(
  git curl ca-certificates build-essential pkg-config libssl-dev
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libgstreamer-plugins-bad1.0-dev
  gstreamer1.0-tools
  gstreamer1.0-plugins-bad gstreamer1.0-nice   # runtime: webrtcbin + ICE (nicesrc/nicesink)
)
log "Installing build dependencies: ${BUILD_PKGS[*]}"
$SUDO apt-get update -qq
DEBIAN_FRONTEND=noninteractive $SUDO apt-get install -y --no-install-recommends "${BUILD_PKGS[@]}"

# ── Which GStreamer? → which gst-plugins-rs tag ──────────────────────────────
GST_VER="$(pkg-config --modversion gstreamer-1.0)"
GST_MM="$(echo "$GST_VER" | cut -d. -f1,2)"
GST_MICRO="$(echo "$GST_VER" | cut -d. -f3)"
log "System GStreamer: $GST_VER"

TAGS="$(git ls-remote --tags --refs "$REPO_URL" "refs/tags/gstreamer-$GST_MM.*" | sed 's#.*refs/tags/##' | sort -V)"
[ -n "$TAGS" ] || die "gst-plugins-rs has no gstreamer-$GST_MM.* tag (GStreamer $GST_VER too new or too old?)."
TAG=""
if echo "$TAGS" | grep -qx "gstreamer-$GST_VER"; then
  TAG="gstreamer-$GST_VER"
else
  # Closest release not newer than the system one (plugins built for an older
  # micro load fine on a newer core; never the other way round).
  for t in $TAGS; do
    m="${t##*.}"
    if [ "$m" -le "${GST_MICRO:-0}" ] 2>/dev/null; then TAG="$t"; fi
  done
  [ -n "$TAG" ] || TAG="$(echo "$TAGS" | head -1)"
fi
log "gst-plugins-rs tag: $TAG"

# Bump PATCH_REV whenever the local patches below change: the stamp then no
# longer matches and existing installs rebuild without --force.
PATCH_REV="ws1"   # historical id; changing it forces a rebuild on existing hosts
BUILD_ID="$TAG+$PATCH_REV"

STAMP="$PLUGIN_DIR/.built-from"
if [ "$FORCE" -eq 0 ] && [ -f "$STAMP" ] && [ "$(cat "$STAMP")" = "$BUILD_ID" ] \
   && [ -f "$PLUGIN_DIR/libgstrswebrtc.so" ] && [ -f "$PLUGIN_DIR/libgstrsrtp.so" ]; then
  log "Already built for $BUILD_ID — nothing to do (use --force to rebuild)."
  exit 0
fi

# ── Private Rust toolchain + sources in a throw-away cache dir ───────────────
CACHE="${XDG_CACHE_HOME:-$HOME/.cache}/screenstream-gst-rs"
export RUSTUP_HOME="$CACHE/rustup" CARGO_HOME="$CACHE/cargo"
export PATH="$CARGO_HOME/bin:$PATH"
export CARGO_PROFILE_RELEASE_STRIP=symbols   # unstripped .so files are ~200 MB
mkdir -p "$CACHE"

cleanup() {
  if [ "$KEEP_CACHE" -eq 0 ]; then
    log "Removing build cache $CACHE"
    rm -rf "$CACHE"
  else
    log "Build cache kept in $CACHE"
  fi
}
trap cleanup EXIT

if [ ! -x "$CARGO_HOME/bin/cargo" ]; then
  log "Installing a private Rust toolchain into $CACHE (not system-wide)"
  curl -sSf https://sh.rustup.rs | sh -s -- -y -q --no-modify-path --profile minimal --default-toolchain stable
fi
rustup -q update stable >/dev/null 2>&1 || true
log "Rust: $(rustc --version)"

SRC="$CACHE/src-$TAG"
if [ ! -d "$SRC/.git" ]; then
  log "Fetching gst-plugins-rs $TAG"
  rm -rf "$SRC"
  git clone -q --depth 1 --branch "$TAG" "$REPO_URL" "$SRC"
fi
cd "$SRC"

# ── Local patch (ws1): no nested block_on in utils::wait ─────────────────────
# Upstream bug (seen with 1.28.2, still present in 1.28.9): when a WHIP
# session's pipeline posts ERROR/EOS, webrtcsink's per-session bus task — a
# tokio worker — calls remove_session → signaller "end-session" →
# WhipClient::terminate_session → utils::wait → RUNTIME.block_on(). Tokio
# panics ("Cannot start a runtime from within a runtime"), the panic crosses
# the GObject signal trampoline and aborts the WHOLE process (the game dies
# instead of just dropping the WebRTC publish and retrying).
# Fix: inside a runtime, leave the worker via block_in_place first.
UTILS_RS="net/webrtc/src/utils.rs"
if grep -q 'screenstream-patch: nested-block-on' "$UTILS_RS"; then
  log "Patch nested-block-on already applied"
else
  [ "$(grep -c '    let res = RUNTIME.block_on(future);' "$UTILS_RS")" = "1" ] \
    || die "Patch nested-block-on: anchor not found in $UTILS_RS (upstream changed — update the patch)."
  perl -0pi -e 's/\n    let res = RUNTIME\.block_on\(future\);\n/\n    \/\/ screenstream-patch: nested-block-on (see build-gst-webrtc-plugins.sh)\n    let res = if tokio::runtime::Handle::try_current().is_ok() {\n        tokio::task::block_in_place(|| RUNTIME.block_on(future))\n    } else {\n        RUNTIME.block_on(future)\n    };\n/' "$UTILS_RS"
  grep -q 'screenstream-patch: nested-block-on' "$UTILS_RS" || die "Patch nested-block-on failed to apply."
  log "Applied patch nested-block-on to $UTILS_RS"
fi

# whipclientsink only needs the "whip" signaller; skip janus/livekit/aws/web
# servers (much smaller build). Newer releases also need a rustls crypto
# provider — "ring" builds without cmake/nasm, unlike the default aws-lc-rs.
WEBRTC_FEATURES="whip"
if grep -q '^rustls-ring' net/webrtc/Cargo.toml; then WEBRTC_FEATURES="$WEBRTC_FEATURES,rustls-ring"; fi

log "Building gst-plugin-webrtc (features: $WEBRTC_FEATURES) — this takes a while"
cargo build --release --locked -p gst-plugin-webrtc --no-default-features --features "$WEBRTC_FEATURES"
log "Building gst-plugin-rtp (rtpgccbwe)"
cargo build --release --locked -p gst-plugin-rtp

# ── Install next to the binary ───────────────────────────────────────────────
mkdir -p "$PLUGIN_DIR"
install -m 755 target/release/libgstrswebrtc.so "$PLUGIN_DIR/"
install -m 755 target/release/libgstrsrtp.so    "$PLUGIN_DIR/"
echo "$BUILD_ID" > "$STAMP"
if [ -n "$OWNER" ]; then chown -R "$OWNER": "$PLUGIN_DIR" || true; fi
cd "$DEST"

# ── Verify with a throw-away registry (doesn't touch ~/.cache/gstreamer-1.0) ─
TMP_REG="$(mktemp)"
verify() { GST_REGISTRY_1_0="$TMP_REG" GST_PLUGIN_PATH="$PLUGIN_DIR" gst-inspect-1.0 "$1" >/dev/null 2>&1; }
ok=1
for e in whipclientsink rtpgccbwe webrtcbin nicesrc; do
  if verify "$e"; then echo "    OK    $e"; else echo "    MISS  $e"; ok=0; fi
done
rm -f "$TMP_REG"

if [ "$ok" -eq 1 ]; then
  log "Done: plugins for $BUILD_ID in $PLUGIN_DIR"
else
  echo "Some elements are missing. whipclientsink/rtpgccbwe → build problem above;" >&2
  echo "webrtcbin/nicesrc → sudo apt install gstreamer1.0-plugins-bad gstreamer1.0-nice" >&2
  exit 2
fi
