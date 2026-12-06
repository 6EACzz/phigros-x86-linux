#!/bin/bash
# Boot the game, tap once at TAP_AT seconds, then capture at every time in TIMES.
# Usage: tools/run_sequence.sh TAP_AT "t1 t2 t3" OUTPREFIX
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
tap_at="${1:-12}"
times="${2:-12 16 22 30 40}"
prefix="${3:-docs/seq}"
export XDG_RUNTIME_DIR="$here/xdg-sq-$$"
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
  --arena-size 65536 /system/bin/phigros_main > "$here/.seq-run.log" 2>&1 &
game_pid=$!
start=$(date +%s)
for t in $times; do
  while [ $(( $(date +%s) - start )) -lt "$t" ]; do sleep 0.1; done
  "$here/.gl-debug/shot/shot" "$here/${prefix}-${t}.ppm" > /dev/null 2>&1
  echo "t=$t rss=$(awk '/VmRSS/{print $2}' /proc/$game_pid/status 2>/dev/null) $(python3 - "$here/${prefix}-${t}.ppm" <<'PY'
import sys
d=open(sys.argv[1],'rb').read(); p=d.split(b'\n',3); px=p[3]
nb=sum(1 for i in range(0,len(px),3*11) if px[i] or px[i+1] or px[i+2])
print("nonblack~%d"%(nb*11))
PY
)"
done
kill $game_pid 2>/dev/null; wait $game_pid 2>/dev/null
kill $sway_pid 2>/dev/null; wait $sway_pid 2>/dev/null
rm -rf "$XDG_RUNTIME_DIR"
