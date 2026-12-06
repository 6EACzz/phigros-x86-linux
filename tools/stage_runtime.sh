#!/bin/bash
# Assemble the runnable guest system root from the pieces of this project.
#
#   runtime/sysroot           bionic userland copied from the teto bundle
#   runtime/data/assets       game assets (tools/stage_assets.sh)
#   vendor/game/lib/arm64-v8a the game's own .so files
#   guest/proxy/out           our Android-framework proxies (libEGL, libandroid, ...)
#
# The game libraries are installed into /system/lib64/arm64 so that both the
# game's DT_NEEDED entries and an absolute/plain dlopen("libmain.so") resolve
# inside the default linker namespace (ld.config.arm64.txt only permits
# /system/${LIB}/arm64 paths).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SYS="$ROOT/runtime/sysroot"
LIBDIR="$SYS/system/lib64/arm64"
GAMELIB="$ROOT/../vendor/game/lib/arm64-v8a"
PROXY="${PHX_PROXY_DIR:-$ROOT/guest/proxy/out}"

mkdir -p "$LIBDIR"

if [ -d "$GAMELIB" ]; then
  for so in "$GAMELIB"/*.so; do
    [ -e "$so" ] || continue
    install -m 0755 "$so" "$LIBDIR/"
  done
fi

if [ -d "$PROXY" ]; then
  # Our proxies replace the bundle's Android-framework libraries.
  for so in "$PROXY"/*.so; do
    [ -e "$so" ] || continue
    base=$(basename "$so")
    if [ -f "$LIBDIR/$base" ] && [ ! -f "$LIBDIR/$base.bundle" ]; then
      cp -f "$LIBDIR/$base" "$LIBDIR/$base.bundle" 2>/dev/null || true
    fi
    install -m 0755 "$so" "$LIBDIR/$base"
  done
fi

# The guest writes into /data; the host maps that to runtime/data.
mkdir -p "$ROOT/runtime/data/data/com.PigeonGames.Phigros/files" \
         "$ROOT/runtime/data/data/com.PigeonGames.Phigros/cache" \
         "$ROOT/runtime/data/local/tmp"

echo "sysroot libs: $(find "$LIBDIR" -name '*.so' | wc -l) files"
du -sh "$SYS" "$ROOT/runtime/data/assets" 2>/dev/null || true
