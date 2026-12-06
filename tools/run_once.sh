#!/bin/bash
# One-shot: boot a private headless sway, run a guest binary, tear down.
# Usage: tools/run_once.sh <seconds> <guest-binary> [extra phx-run args...]
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
secs="$1"; shift
bin="$1"; shift
export XDG_RUNTIME_DIR="$here/xdg-run-$$"
mkdir -p "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER_ALLOW_SOFTWARE=1
sway -c "$here/tools/sway-headless.conf" >"$here/logs/sway-$$.log" 2>&1 &
sway_pid=$!
for i in $(seq 1 50); do [ -S "$XDG_RUNTIME_DIR/wayland-1" ] && break; sleep 0.1; done
export WAYLAND_DISPLAY=wayland-1
export PHX_ASSET_ROOT=/data/assets
export PHX_ASSET_CACHE=/data/data/com.PigeonGames.Phigros/cache/rea-apk-assets
export PHX_PREFS_ROOT=/data/data/com.PigeonGames.Phigros/files/rea-jprefs
export PHX_IL2CPP_DATA_DIR=/data/data/com.PigeonGames.Phigros/files/rea/4.1.0.1-apk-v1
timeout "$secs" "$here/build-full/phx-run" --sysroot "$here/runtime/sysroot" --data "$here/runtime/data" \
  --arena-size 65536 "$@" "$bin"
rc=$?
kill $sway_pid 2>/dev/null
wait $sway_pid 2>/dev/null
rm -rf "$XDG_RUNTIME_DIR"
exit $rc
