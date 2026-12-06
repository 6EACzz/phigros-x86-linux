#!/usr/bin/env bash
# Builds the guest-side GL/EGL proxy libraries from the generator's output.
#
#   guest/proxy/gl/gles_proxy.c  -> out/libGLESv2.so  (SONAME libGLESv2.so)
#   guest/proxy/gl/egl_proxy.c   -> out/libEGL.so     (SONAME libEGL.so)
#
# These are the .so files the guest's bionic linker loads in place of the
# Android platform's libGLESv2/libEGL: every entry point is a naked stub that
# forwards to the host through `svc #3` (see docs/HOSTCALL_ABI.md), so the
# guest never needs a real GPU driver or a real EGL implementation.
#
# The sources are generated; regenerate with
#   python3 tools/gen_gl_bridge.py
# and re-run this script.  Nothing here is hand-edited.
#
# Output goes to guest/proxy/gl/out/ (not guest/proxy/out/, which belongs to
# the non-GL proxy task) so the two proxy sets can be built independently.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../../.." && pwd)
out="$here/out"

# NDK: env override, else the vendored copy next to the checkout.
ndk=${PHX_NDK:-}
if [[ -z $ndk ]]; then
  for candidate in "$repo/../dl/android-ndk-r27c" "$repo/../android-ndk-r27c" \
                   "$HOME/android-ndk-r27c"; do
    [[ -d $candidate ]] && ndk=$candidate && break
  done
fi
if [[ -z ${ndk:-} || ! -d $ndk ]]; then
  echo "build_gl_proxies: no NDK found; set PHX_NDK=/path/to/android-ndk-r27c" >&2
  exit 1
fi

cc=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/clang
if [[ ! -x $cc ]]; then
  echo "build_gl_proxies: $cc missing" >&2
  exit 1
fi

# API 29 matches the port's target (the game is built against 29+).
target=aarch64-linux-android29
cflags=(-target "$target" -fPIC -O2 -fvisibility=default -Wall -Wextra
        -Wno-unused-parameter -I"$here")

mkdir -p "$out"

for pair in "gles_proxy.c:libGLESv2.so" "egl_proxy.c:libEGL.so"; do
  src=${pair%%:*}
  soname=${pair##*:}
  echo "build_gl_proxies: $src -> $out/$soname"
  # -nostdlib: the proxies must not pull in libc.  They only touch memory and
  # the hostcall instruction, and linking bionic would make the guest's
  # libGLESv2 depend on a libc version the guest linker may resolve elsewhere.
  "$cc" "${cflags[@]}" -shared -nostdlib -Wl,-soname,"$soname" \
      -o "$out/$soname" "$here/$src"
done

# Report the symbol counts so a regeneration that silently drops functions is
# visible here rather than at guest runtime.
for soname in libGLESv2.so libEGL.so; do
  count=$(${ndk}/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm --dynamic \
            --defined-only "$out/$soname" | wc -l)
  echo "build_gl_proxies: $soname exports $count dynamic symbols"
done

echo "build_gl_proxies: done -> $out"
