#!/bin/bash
# Build the fmod_audio_host.cpp plumbing probe (guest/tests/fmod_probe.cpp).
#
# The probe links the REAL guest/src/platform/fmod_audio_host.cpp, but replaces
# the three providers it calls (ReaFrameworkEnv, ReaCreateDirectAudioBuffer,
# ReaFmodNative) with synthetic ones, so the worker loop and the phx.audio.*
# hostcalls run exactly as in the game while FMOD is a sine generator.  It
# deliberately does not link jni_emu_port.cpp (same three symbols there).
#
# Usage: bash guest/tests/build_fmod_probe.sh
#        cp guest/build/fmod-probe/fmod_probe runtime/sysroot/system/bin/
#        ./build-full/phx-run --sysroot runtime/sysroot --data runtime/data \
#            --arena-size 65536 /system/bin/fmod_probe 3 44100 2
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
ndk="${NDK:-$repo/../dl/android-ndk-r27c}"
toolchain="$ndk/toolchains/llvm/prebuilt/linux-x86_64"
cxx="$toolchain/bin/aarch64-linux-android34-clang++"
out="$repo/guest/build/fmod-probe"
mkdir -p "$out"

# Same dialect/flags as guest/build_guest.sh; API 34 matches the runtime libs.
flags=(-std=c++20 -O2 -g -fPIC -pipe -Wall -Wextra -Wno-unused-parameter
       -Wno-format -Wno-format-security -Wno-deprecated-declarations
       -Wno-missing-field-initializers
       -I"$repo/guest/compat/include" -I"$repo/guest/src/include"
       -I"$repo/guest/src/compat" -DANDROID -D__BIONIC__)

"$cxx" "${flags[@]}" -c "$here/fmod_probe.cpp" -o "$out/fmod_probe.o"
"$cxx" "${flags[@]}" -c "$repo/guest/src/platform/fmod_audio_host.cpp" \
    -o "$out/fmod_audio_host.o"
"$cxx" -std=c++20 -O2 -pie -static-libstdc++ -Wl,--export-dynamic \
    -Wl,--no-undefined -Wl,--gc-sections -Wl,-z,noexecstack -Wl,--build-id=sha1 \
    "$out/fmod_probe.o" "$out/fmod_audio_host.o" \
    "$repo/guest/build/libguest_support.a" \
    "$toolchain/sysroot/usr/lib/aarch64-linux-android/libz.a" \
    -o "$out/fmod_probe"
printf 'ok: %s\n' "$out/fmod_probe"
