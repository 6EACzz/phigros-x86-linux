#!/bin/bash
# Run any guest binary under phx-run with the game's environment; args after the
# binary are forwarded to the guest.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
bin="$1"; shift || true
export XDG_RUNTIME_DIR="$here/xdg-gs-$$"
mkdir -p "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER_ALLOW_SOFTWARE=1
sway -c "$here/tools/sway-headless.conf" >/dev/null 2>&1 &
sway_pid=$!
for i in $(seq 1 50); do [ -S "$XDG_RUNTIME_DIR/wayland-1" ] && break; sleep 0.1; done
export WAYLAND_DISPLAY=wayland-1 PHX_ASSET_ROOT=/data/assets
export PHX_ASSET_CACHE=/data/data/com.PigeonGames.Phigros/cache/rea-apk-assets
export PHX_PREFS_ROOT=/data/data/com.PigeonGames.Phigros/files/rea-jprefs
export PHX_IL2CPP_DATA_DIR=/data/data/com.PigeonGames.Phigros/files/rea/4.1.0.1-apk-v1
timeout "${GUEST_TIMEOUT:-60}" "$here/build-full/phx-run" --sysroot "$here/runtime/sysroot" \
  --data "$here/runtime/data" --arena-size "${ARENA_MB:-65536}" "$bin" "$@"
rc=$?
kill $sway_pid 2>/dev/null; wait $sway_pid 2>/dev/null
rm -rf "$XDG_RUNTIME_DIR"
exit $rc
