#!/usr/bin/env bash
# Install our guest proxy libraries over the AOSP bionic ones in the guest sysroot.
# The AOSP copies stay under system/lib64/aosp-backup/ for comparison.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"; repo="$(cd "$here/.." && pwd)"
sys="$repo/runtime/sysroot/system/lib64"
mkdir -p "$sys/aosp-backup"
for pair in "guest/proxy/gl/out/libEGL.so:libEGL.so" \
            "guest/proxy/gl/out/libGLESv2.so:libGLESv2.so" \
            "guest/proxy/out/libandroid.so:libandroid.so" \
            "guest/proxy/out/liblog.so:liblog.so" \
            "guest/proxy/out/libmediandk.so:libmediandk.so" \
            "guest/proxy/out/libOpenSLES.so:libOpenSLES.so" \
            "guest/proxy/out/libaaudio.so:libaaudio.so"; do
  src="${pair%%:*}"; dst="${pair##*:}"
  [ -f "$repo/$src" ] || { echo "missing $src"; exit 1; }
  if [ -f "$sys/$dst" ] && [ ! -f "$sys/aosp-backup/$dst" ]; then cp -a "$sys/$dst" "$sys/aosp-backup/$dst"; fi
  cp "$repo/$src" "$sys/$dst"; echo "installed $dst"
done
