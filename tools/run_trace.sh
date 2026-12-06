#!/bin/bash
# Boot the game and每s record: RSS, busiest guest threads (utime delta), top mapping.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
limit="${LIMIT_MB:-6000}"
export XDG_RUNTIME_DIR="$here/xdg-tr-$$"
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
  --arena-size 65536 /system/bin/phigros_main >"$here/.trace-run.log" 2>&1 &
run_pid=$!
: > "$here/.trace.txt"
prev=""
for i in $(seq 1 90); do
  sleep 1
  kill -0 $run_pid 2>/dev/null || break
  rss=$(awk '/^VmRSS:/{print int($2/1024)}' /proc/$run_pid/status 2>/dev/null)
  [ -z "${rss:-}" ] && continue
  cur=$(awk '{n=$2; sub(/\).*/,"",$0); print n, $14, $15}' /proc/$run_pid/task/*/stat 2>/dev/null | sort)
  top=""
  if [ -n "$prev" ]; then
    top=$(join <(echo "$prev") <(echo "$cur") 2>/dev/null | awk '{d=($4-$2)+($5-$3); if (d>5) print d, $1}' | sort -rn | head -3 | tr '\n' ' ')
  fi
  prev="$cur"
  big=$(awk '/^[0-9a-f]+-[0-9a-f]+ /{nm=$0} /^Rss:/{if ($2+0>20000) printf "%d %s;", $2/1024, nm}' /proc/$run_pid/smaps 2>/dev/null | tr ';' '\n' | sort -rn | head -2 | tr '\n' ' ')
  echo "t=${i}s rss=${rss}MB hot=[$top] big=[$big]" >> "$here/.trace.txt"
  if [ "$rss" -gt "$limit" ]; then echo "t=${i}s LIMIT ${limit}MB" >> "$here/.trace.txt"; break; fi
done
kill -9 $run_pid 2>/dev/null; wait $run_pid 2>/dev/null
kill $sway_pid 2>/dev/null; wait $sway_pid 2>/dev/null
rm -rf "$XDG_RUNTIME_DIR"
