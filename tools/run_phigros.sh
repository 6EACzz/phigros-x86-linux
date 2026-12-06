#!/usr/bin/env bash
# Run Phigros on the phx host. Usage: tools/run_phigros.sh [extra phx-run args...]
set -euo pipefail
repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$repo"
run="${PHX_RUNTIME_DIR:-$repo/xdg}"
if [ ! -S "$run/wayland-1" ]; then
  mkdir -p "$run"; chmod 700 "$run"
  XDG_RUNTIME_DIR="$run" WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 \
    WLR_RENDERER_ALLOW_SOFTWARE=1 sway -c "$repo/tools/sway-headless.conf" >/dev/null 2>&1 &
  for _ in $(seq 1 50); do [ -S "$run/wayland-1" ] && break; sleep 0.1; done
fi
export XDG_RUNTIME_DIR="$run" WAYLAND_DISPLAY=wayland-1
export PHX_ASSET_ROOT=/data/assets
export PHX_ASSET_CACHE=/data/data/com.PigeonGames.Phigros/cache/rea-apk-assets
export PHX_PREFS_ROOT=/data/data/com.PigeonGames.Phigros/files/rea-jprefs
export PHX_IL2CPP_DATA_DIR=/data/data/com.PigeonGames.Phigros/files/rea/4.1.0.1-apk-v1
exec "${PHX_RUN:-$repo/build-full/phx-run}" --sysroot runtime/sysroot --data runtime/data \
  --arena-size 65536 /system/bin/phigros_main "$@"
