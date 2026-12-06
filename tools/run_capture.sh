#!/bin/bash
# Boot the game, let it run for N seconds, grab the compositor output, then stop.
# The capture happens while phx-run is still alive so the frame is a real game frame.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
secs="${1:-45}"
out="${2:-docs/game_capture.ppm}"
export XDG_RUNTIME_DIR="$here/xdg-cap-$$"
mkdir -p "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER_ALLOW_SOFTWARE=1
sway -c "$here/tools/sway-headless.conf" >/dev/null 2>&1 &
sway_pid=$!
for i in $(seq 1 50); do [ -S "$XDG_RUNTIME_DIR/wayland-1" ] && break; sleep 0.1; done
export WAYLAND_DISPLAY=wayland-1
export PHX_ASSET_ROOT=/data/assets
export PHX_ASSET_CACHE=/data/data/com.PigeonGames.Phigros/cache/rea-apk-assets
export PHX_PREFS_ROOT=/data/data/com.PigeonGames.Phigros/files/rea-jprefs
export PHX_IL2CPP_DATA_DIR=/data/data/com.PigeonGames.Phigros/files/rea/4.1.0.1-apk-v1
"$here/build-full/phx-run" --sysroot "$here/runtime/sysroot" --data "$here/runtime/data" \
  --arena-size 65536 /system/bin/phigros_main > "$here/.cap-run.log" 2>&1 &
game_pid=$!
sleep "$secs"
"$here/.gl-debug/shot/shot" "$here/$out" > "$here/.cap-shot.txt" 2>&1
shot_rc=$?
rss=$(awk '/VmRSS/{print $2}' /proc/$game_pid/status 2>/dev/null)
kill $game_pid 2>/dev/null; wait $game_pid 2>/dev/null
kill $sway_pid 2>/dev/null; wait $sway_pid 2>/dev/null
rm -rf "$XDG_RUNTIME_DIR"
echo "shot_rc=$shot_rc game_rss_kb=${rss:-gone}"
cat "$here/.cap-shot.txt"
