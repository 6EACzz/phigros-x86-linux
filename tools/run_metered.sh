#!/bin/bash
# Run the game with an RSS watchdog: sample VmRSS, kill if it exceeds LIMIT_MB.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
secs="${1:-30}"
limit_mb="${LIMIT_MB:-3000}"
bin="${2:-/system/bin/phigros_main}"
export XDG_RUNTIME_DIR="$here/xdg-mt-$$"
mkdir -p "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER_ALLOW_SOFTWARE=1
sway -c "$here/tools/sway-headless.conf" >"$here/logs/sway-mt-$$.log" 2>&1 &
sway_pid=$!
for i in $(seq 1 50); do [ -S "$XDG_RUNTIME_DIR/wayland-1" ] && break; sleep 0.1; done
export WAYLAND_DISPLAY=wayland-1
export PHX_ASSET_ROOT=/data/assets
export PHX_ASSET_CACHE=/data/data/com.PigeonGames.Phigros/cache/rea-apk-assets
export PHX_PREFS_ROOT=/data/data/com.PigeonGames.Phigros/files/rea-jprefs
export PHX_IL2CPP_DATA_DIR=/data/data/com.PigeonGames.Phigros/files/rea/4.1.0.1-apk-v1
"$here/build-full/phx-run" --sysroot "$here/runtime/sysroot" --data "$here/runtime/data" \
  --arena-size "${ARENA_MB:-65536}" "$bin" >"$here/.meter-run.log" 2>&1 &
run_pid=$!
peak=0
for i in $(seq 1 "$secs"); do
  sleep 1
  if ! kill -0 $run_pid 2>/dev/null; then break; fi
  rss=$(awk '/^VmRSS:/{print int($2/1024)}' /proc/$run_pid/status 2>/dev/null)
  [ -z "${rss:-}" ] && continue
  echo "[meter] t=${i}s rss=${rss}MB"
  [ "$rss" -gt "$peak" ] && peak=$rss
  if [ "$rss" -gt "$limit_mb" ]; then
    echo "[meter] RSS ${rss}MB > ${limit_mb}MB, killing"
    kill -9 $run_pid 2>/dev/null
    break
  fi
done
kill $run_pid 2>/dev/null; wait $run_pid 2>/dev/null
kill $sway_pid 2>/dev/null; wait $sway_pid 2>/dev/null
rm -rf "$XDG_RUNTIME_DIR"
echo "[meter] peak_rss=${peak}MB"
