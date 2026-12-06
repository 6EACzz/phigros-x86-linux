#!/bin/bash
# Run the game briefly with GL call tracing and summarise the GL/EGL traffic.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
secs="${1:-25}"
export XDG_RUNTIME_DIR="$here/xdg-gl-$$"
mkdir -p "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER_ALLOW_SOFTWARE=1
sway -c "$here/tools/sway-headless.conf" >"$here/logs/sway-gl-$$.log" 2>&1 &
sway_pid=$!
for i in $(seq 1 50); do [ -S "$XDG_RUNTIME_DIR/wayland-1" ] && break; sleep 0.1; done
export WAYLAND_DISPLAY=wayland-1
export PHX_ASSET_ROOT=/data/assets
export PHX_ASSET_CACHE=/data/data/com.PigeonGames.Phigros/cache/rea-apk-assets
export PHX_PREFS_ROOT=/data/data/com.PigeonGames.Phigros/files/rea-jprefs
export PHX_IL2CPP_DATA_DIR=/data/data/com.PigeonGames.Phigros/files/rea/4.1.0.1-apk-v1
export PHX_GL_TRACE="${PHX_GL_TRACE:-1}"
"$here/build-full/phx-run" --sysroot "$here/runtime/sysroot" --data "$here/runtime/data" \
  --arena-size "${ARENA_MB:-65536}" /system/bin/phigros_main >"$here/.gltrace.log" 2>&1 &
run_pid=$!
peak=0
for i in $(seq 1 "$secs"); do
  sleep 1
  kill -0 $run_pid 2>/dev/null || break
  rss=$(awk '/^VmRSS:/{print int($2/1024)}' /proc/$run_pid/status 2>/dev/null)
  [ -z "${rss:-}" ] && continue
  [ "$rss" -gt "$peak" ] && peak=$rss
  if [ "$rss" -gt "${LIMIT_MB:-4000}" ]; then echo "[glt] killing t=$i rss=${rss}"; kill -9 $run_pid 2>/dev/null; break; fi
done
kill $run_pid 2>/dev/null; wait $run_pid 2>/dev/null
kill $sway_pid 2>/dev/null; wait $sway_pid 2>/dev/null
rm -rf "$XDG_RUNTIME_DIR"
echo "[glt] peak_rss=${peak}MB lines=$(wc -l <"$here/.gltrace.log")"
