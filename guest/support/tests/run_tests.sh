#!/usr/bin/env bash
#
# Host-side unit test for the asset resolver: compiles guest/support/asset_zip.cpp
# for x86_64 and runs it against the real distribution APKs.
#
# asset_zip.cpp is guest code, but its work -- EOCD search, central directory
# walk, local header offset, inflate + CRC verification, manifest -- is ordinary
# file IO, so it can be exercised natively.  Only OH_LOG_Print is stubbed (by
# asset_test.cpp); phx_guest_abi.h degrades to a no-op off aarch64 on purpose.
#
# Environment:
#   APK_DIR   directory holding base_arm64.apk / config.arm64_v8a.apk
#             (default: ../vendor/apk relative to this repo)
#   NDK       NDK root, used only for its zlib.h and libz.a (the host has
#             libz.so.1 but no development headers)
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
support="$(cd "$here/.." && pwd)"
guest="$(cd "$support/.." && pwd)"
repo="$(cd "$guest/.." && pwd)"
apk_dir="${APK_DIR:-$repo/../vendor/apk}"
out="$guest/build/tests"
mkdir -p "$out"

base="$apk_dir/base_arm64.apk"
config="$apk_dir/config.arm64_v8a.apk"
for apk in "$base" "$config"; do
  if [[ ! -f "$apk" ]]; then
    echo "run_tests.sh: missing $apk (set APK_DIR)" >&2
    exit 1
  fi
done

# zlib headers: prefer the NDK's sysroot copy; the host image only ships the
# shared library.  Linking uses the host libz.so.1 by soname.
zinc=""
zlib=""
if [[ -z "${NDK:-}" ]]; then
  for candidate in "$repo/../dl/android-ndk-r27c" "${ANDROID_NDK_HOME:-}"; do
    if [[ -n "$candidate" && -f "$candidate/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include/zlib.h" ]]; then
      NDK="$(cd "$candidate" && pwd)"
      break
    fi
  done
fi
# -idirafter (not -I): the NDK sysroot must supply zlib.h/zconf.h only, and must
# never shadow the host's glibc headers.
if [[ -n "${NDK:-}" ]]; then
  zinc="-idirafter $NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include"
fi
if [[ -f /usr/include/zlib.h ]]; then
  zlib="-lz"
elif [[ -e /lib/x86_64-linux-gnu/libz.so.1 || -e /usr/lib/x86_64-linux-gnu/libz.so.1 ]]; then
  zlib="-l:libz.so.1"
else
  echo "run_tests.sh: no host zlib available" >&2
  exit 1
fi

echo "  CXX  asset_test (x86_64)"
c++ -std=c++17 -O1 -g -Wall -Wextra -Wno-format \
  -I"$support" -I"$guest/compat/include" $zinc \
  "$here/asset_test.cpp" "$support/asset_zip.cpp" \
  $zlib -o "$out/asset_test"

# Fresh cache per run, so preparation is exercised rather than verified-and-skipped.
cache="$out/cache"
rm -rf "$cache"
mkdir -p "$cache"
echo "  RUN  asset_test"
"$out/asset_test" "$base" "$config" "$cache"

# The compat layer is ordinary guest-side C++ (a window table plus hilog format
# handling), so it can be exercised natively too.  phx_guest_abi.h degrades to a
# no-op off aarch64, which is the "host has not registered phx.window.*" case.
echo "  CXX  compat_test (x86_64)"
c++ -std=c++17 -O1 -g -Wall -Wextra -Wno-format \
  -I"$guest/compat/include" \
  "$here/compat_test.cpp" "$guest/compat/oh_compat.cpp" \
  -o "$out/compat_test"
echo "  RUN  compat_test"
"$out/compat_test"
