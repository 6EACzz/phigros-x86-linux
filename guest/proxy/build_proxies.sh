#!/usr/bin/env bash
# Build the guest-side proxy libraries (everything except GL/EGL, which
# platform-gl owns under guest/proxy/gl).
#
#   guest/proxy/out/libandroid.so      platform service surface: window, looper,
#                                      hardware buffers, sensors
#   guest/proxy/out/liblog.so          logging -> phx.log.write
#   guest/proxy/out/libmediandk.so     media framework: honest stubs + data symbols
#   guest/proxy/out/libOpenSLES.so     OpenSL ES engine/player over phx.sl.*
#   guest/proxy/out/libaaudio.so       AAudio over phx.aaudio.*
#   guest/proxy/out/libphx_props.so    bionic property service stand-in (LD_PRELOAD)
#
# Toolchain: the NDK's clang for arm64 Android 29.  The proxies are plain C on
# purpose -- no libc++ dependency, and no link against the platform libraries they
# replace (liblog/libandroid/... would be circular) or against the vendor sysroot.
#
# Usage:  guest/proxy/build_proxies.sh [-v] [--clean]
#   -v      verbose (echo every compile line)
#   --clean remove guest/proxy/out and rebuild from scratch
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../.." && pwd)"

verbose=0
clean=0
for arg in "$@"; do
  case "$arg" in
    -v|--verbose) verbose=1 ;;
    --clean) clean=1 ;;
    -h|--help) sed -n '2,26p' "${BASH_SOURCE[0]}"; exit 0 ;;
    *) echo "build_proxies.sh: unknown argument '$arg'" >&2; exit 2 ;;
  esac
done

# ---------------------------------------------------------------------------
# Toolchain discovery (same search order as guest/build_support.sh).
# ---------------------------------------------------------------------------
NDK="${ANDROID_NDK_HOME:-}"
if [ -z "$NDK" ] || [ ! -d "$NDK" ]; then
  for candidate in "$repo/../dl/android-ndk-r27c" "$repo/../../dl/android-ndk-r27c"; do
    if [ -d "$candidate" ]; then NDK="$(cd "$candidate" && pwd)"; break; fi
  done
fi
if [ -z "$NDK" ] || [ ! -d "$NDK" ]; then
  echo "build_proxies.sh: Android NDK not found (set ANDROID_NDK_HOME)" >&2
  exit 1
fi

toolchain="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
api="${API:-29}"
target="aarch64-linux-android${api}"
cc="$toolchain/bin/${target}-clang"
strip="$toolchain/bin/llvm-strip"
readelf="$toolchain/bin/llvm-readelf"

for tool in "$cc" "$strip" "$readelf"; do
  if [ ! -x "$tool" ]; then
    echo "build_proxies.sh: missing toolchain binary $tool" >&2
    exit 1
  fi
done

out="$here/out"
if [ "$clean" = 1 ]; then
  rm -rf "$out"
fi
mkdir -p "$out"

# ---------------------------------------------------------------------------
# Flags.
#
# -fPIC/-shared plus -nostdlib would drop the C runtime; the proxies do use
# snprintf/memcpy from bionic libc, so they link against it normally but are told
# to keep undefined symbols unresolved at link time only where that is intended
# (none: the link test in tests/proxy_link_test.c is what proves completeness).
# ---------------------------------------------------------------------------
common_cflags=(
  -std=c11
  -O2
  -g
  -fPIC
  -fvisibility=default
  -fno-strict-aliasing
  -Wall
  -Wextra
  -Wno-unused-parameter
  -Wno-cast-function-type
  -I"$here/include"
  -I"$repo/guest/compat/include"
  -D__ANDROID_API__=$api
)

ldflags_shared=(
  -shared
  -Wl,-soname,SONAME_PLACEHOLDER
  -Wl,-z,noexecstack
  -Wl,--build-id=sha1
  # The bionic linker resolves DT_NEEDED entries by soname inside the guest
  # sysroot; libc.so is the only one the proxies need.
  -Wl,--no-undefined
)

build_lib() {
  local name="$1"; shift
  local soname="$1"; shift
  local srcs=("$@")
  local sofile="$out/$name"
  echo "==> $soname ($name) from ${#srcs[@]} source(s)"
  local flags=()
  for f in "${common_cflags[@]}"; do flags+=("$f"); done
  local ld=()
  for f in "${ldflags_shared[@]}"; do
    ld+=("${f//SONAME_PLACEHOLDER/$soname}")
  done
  if [ "$verbose" = 1 ]; then
    echo "    $cc ${flags[*]} ${srcs[*]} ${ld[*]}"
  fi
  "$cc" "${flags[@]}" "${srcs[@]}" "${ld[@]}" -o "$sofile"
  "$strip" --strip-debug "$sofile"
}

# ---------------------------------------------------------------------------
# The libraries.
# ---------------------------------------------------------------------------
build_lib libandroid.so libandroid.so \
  "$here/src/android_proxy.c" \
  "$here/src/android_asset.c" \
  "$here/src/android_window.c" \
  "$here/src/android_looper.c" \
  "$here/src/android_hardware_buffer.c" \
  "$here/src/android_sensor.c"

build_lib liblog.so liblog.so \
  "$here/src/log_proxy.c"

build_lib libmediandk.so libmediandk.so \
  "$here/src/mediandk_format.c" \
  "$here/src/mediandk_keys.c" \
  "$here/src/mediandk_codec.c"

build_lib libOpenSLES.so libOpenSLES.so \
  "$here/src/opensles_proxy.c"

build_lib libaaudio.so libaaudio.so \
  "$here/src/aaudio_proxy.c"

# libphx_props.so publishes __system_property_get/find/read under the "LIBC"
# version node: libunity.so imports `__system_property_get@LIBC`, and the bionic
# linker only hands out a versioned definition when both sides agree.
build_lib libphx_props.so libphx_props.so \
  "$here/src/props_proxy.c"

echo
echo "==> built:"
for so in "$out"/*.so; do
  printf '    %-24s %8d bytes  soname=%s\n' "$(basename "$so")" "$(stat -c%s "$so")" \
    "$("$readelf" -d "$so" | sed -n 's/.*SONAME.*\[\(.*\)\].*/\1/p')"
done
