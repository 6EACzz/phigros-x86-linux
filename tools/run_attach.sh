#!/bin/bash
# Boot the game, and as soon as RSS crosses TRIGGER_MB, snapshot every thread with gdb.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
trigger="${TRIGGER_MB:-1800}"
export XDG_RUNTIME_DIR="$here/xdg-at-$$"
mkdir -p "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER_ALLOW_SOFTWARE=1
sway -c "$here/tools/sway-headless.conf" >/dev/null 2>&1 &
sway_pid=$!
for i in $(seq 1 50); do [ -S "$XDG_RUNTIME_DIR/wayland-1" ] && break; sleep 0.1; done
export WAYLAND_DISPLAY=wayland-1 PHX_ASSET_ROOT=/data/assets
export PHX_ASSET_CACHE=/data/data/com.PigeonGames.Phigros/cache/rea-apk-assets
export PHX_PREFS_ROOT=/data/data/com.PigeonGames.Phigros/files/rea-jprefs
export PHX_IL2CPP_DATA_DIR=/data/data/com.PigeonGames.Phigros/files/rea/4.1.0.1-apk-v1
"$here/build-full/phx-run" --sysroot "$here/runtime/sysroot" --data "$here/runtime/data" \
  --arena-size 65536 /system/bin/phigros_main >"$here/.attach-run.log" 2>&1 &
run_pid=$!
caught=0
for i in $(seq 1 400); do
  sleep 0.2
  kill -0 $run_pid 2>/dev/null || break
  rss=$(awk '/^VmRSS:/{print int($2/1024)}' /proc/$run_pid/status 2>/dev/null)
  [ -z "${rss:-}" ] && continue
  if [ "${rss:-0}" -gt "$trigger" ]; then
    caught=1
    gdb -p $run_pid -batch -ex "thread apply all bt 14" > "$here/.attach-bt.txt" 2>&1
    echo "t=${i} rss=${rss}MB captured" >> "$here/.attach-bt.txt"
    break
  fi
done
kill -9 $run_pid 2>/dev/null; wait $run_pid 2>/dev/null
kill $sway_pid 2>/dev/null; wait $sway_pid 2>/dev/null
rm -rf "$XDG_RUNTIME_DIR"
echo "caught=$caught"
