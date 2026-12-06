#!/bin/bash
# Run phx-run against an ALREADY-RUNNING Wayland session (e.g. the desktop-link
# compositor) instead of booting a private headless sway.
#
#   tools/run_external_wl.sh <seconds> [guest-binary] [extra phx-run args...]
#
# Honours the caller's XDG_RUNTIME_DIR / WAYLAND_DISPLAY.  Keeps the RSS guard
# so a runaway guest allocation cannot OOM-kill the host session.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
secs="${1:-30}"; shift || true
bin="${1:-/system/bin/phigros_main}"; shift || true

: "${WAYLAND_DISPLAY:=wayland-1}"
: "${XDG_RUNTIME_DIR:=$here/xdg-ext-$$}"
export WAYLAND_DISPLAY XDG_RUNTIME_DIR
export PHX_ASSET_ROOT="${PHX_ASSET_ROOT:-/data/assets}"
export PHX_ASSET_CACHE="${PHX_ASSET_CACHE:-/data/data/com.PigeonGames.Phigros/cache/rea-apk-assets}"
export PHX_PREFS_ROOT="${PHX_PREFS_ROOT:-/data/data/com.PigeonGames.Phigros/files/rea-jprefs}"
export PHX_IL2CPP_DATA_DIR="${PHX_IL2CPP_DATA_DIR:-/data/data/com.PigeonGames.Phigros/files/rea/4.1.0.1-apk-v1}"

out="${LOG:-$here/.ext-run.log}"
limit_mb="${LIMIT_MB:-4200}"

echo "[ext] display=$WAYLAND_DISPLAY runtime=$XDG_RUNTIME_DIR bin=$bin secs=$secs" >"$out"
echo "[ext] gl info:" >>"$out"
eglinfo -B >>"$out" 2>&1 || true

"$here/build-full/phx-run" --sysroot "$here/runtime/sysroot" --data "$here/runtime/data" \
  --arena-size "${ARENA_MB:-65536}" "$@" "$bin" >>"$out" 2>&1 &
run_pid=$!

peak=0
for i in $(seq 1 "$secs"); do
  sleep 1
  kill -0 "$run_pid" 2>/dev/null || break
  rss=$(awk '/^VmRSS:/{print int($2/1024)}' "/proc/$run_pid/status" 2>/dev/null)
  [ -z "${rss:-}" ] && continue
  echo "[meter] t=${i}s rss=${rss}MB" >>"$out"
  [ "$rss" -gt "$peak" ] && peak=$rss
  if [ "$rss" -gt "$limit_mb" ]; then
    echo "[meter] RSS ${rss}MB > ${limit_mb}MB, killing" >>"$out"
    kill -9 "$run_pid" 2>/dev/null
    break
  fi
done
wait "$run_pid" 2>/dev/null
echo "[meter] peak_rss=${peak}MB" >>"$out"
