#!/bin/bash
# Boot the game with an RSS guard and record where the resident memory is.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
limit="${LIMIT_MB:-2800}"
export XDG_RUNTIME_DIR="$here/xdg-pr-$$"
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
  --arena-size 65536 /system/bin/phigros_main >"$here/.probe-run.log" 2>&1 &
run_pid=$!
: > "$here/.smaps.txt"
for i in $(seq 1 60); do
  sleep 1
  kill -0 $run_pid 2>/dev/null || break
  rss=$(awk '/^VmRSS:/{print int($2/1024)}' /proc/$run_pid/status 2>/dev/null)
  [ -z "${rss:-}" ] && continue
  echo "=== t=${i}s rss=${rss}MB" >> "$here/.smaps.txt"
  awk '
    /^[0-9a-f]+-[0-9a-f]+ / { name=$0 }
    /^Rss:/ { if ($2+0 > 30000) printf "  %7dMB  %s\n", $2/1024, name }
  ' /proc/$run_pid/smaps 2>/dev/null | sort -rn | head -8 >> "$here/.smaps.txt"
  if [ "$rss" -gt "$limit" ]; then
    echo "=== HARD LIMIT ${limit}MB at t=${i}s" >> "$here/.smaps.txt"
    break
  fi
done
kill -9 $run_pid 2>/dev/null; wait $run_pid 2>/dev/null
kill $sway_pid 2>/dev/null; wait $sway_pid 2>/dev/null
rm -rf "$XDG_RUNTIME_DIR"
echo "[probe] done"
