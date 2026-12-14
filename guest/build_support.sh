#!/usr/bin/env bash
#
# Builds guest/build/libguest_support.a: the platform-compat and support layer for
# the arm64 guest, compiled with the Android NDK (bionic, API 21).
#
# Everything here is guest-side and links against bionic only; HarmonyOS' NDK
# libraries (libhilog_ndk.z.so, libnative_window.so, libohaudio.so, libace_napi.z.so)
# are replaced by guest/compat, so the archive has no HarmonyOS dependency.
#
# Usage:
#   bash guest/build_support.sh            # build the archive
#   bash guest/build_support.sh --clean    # remove build output first
#   bash guest/build_support.sh --test     # build and run the host-side unit tests
#
# Environment:
#   NDK        Android NDK root (default: ../dl/android-ndk-r27c next to this repo,
#              or $ANDROID_NDK_HOME)
#   API        bionic API level (default 21)
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/.." && pwd)"
out="$here/build"
obj="$out/obj"

api="${API:-21}"
if [[ -z "${NDK:-}" ]]; then
  for candidate in "$repo/../dl/android-ndk-r27c" "$HOME/android-ndk-r27c" "${ANDROID_NDK_HOME:-}"; do
    if [[ -n "$candidate" && -x "$candidate/toolchains/llvm/prebuilt/linux-x86_64/bin/clang" ]]; then
      NDK="$(cd "$candidate" && pwd)"
      break
    fi
  done
fi
if [[ -z "${NDK:-}" || ! -x "$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang" ]]; then
  echo "build_support.sh: no NDK found; set NDK=/path/to/android-ndk-r27c" >&2
  exit 1
fi

toolchain="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
cxx="$toolchain/bin/aarch64-linux-android${api}-clang++"
ar="$toolchain/bin/llvm-ar"
strip="$toolchain/bin/llvm-strip"
sysroot="$toolchain/sysroot"
for tool in "$cxx" "$ar"; do
  if [[ ! -x "$tool" ]]; then
    echo "build_support.sh: missing $tool" >&2
    exit 1
  fi
done

if [[ "${1:-}" == "--clean" ]]; then
  rm -rf "$out"
  echo "cleaned $out"
  shift || true
fi

mkdir -p "$obj"

# -fPIC because the guest runs as a PIE executable; -fno-exceptions is not used
# (managed_exception_trace.cpp observes real C++ throw sites).
# -Wno-format-security: the adapter logs through wrappers whose format string is
# validated at the OH_LOG_Print call site instead.
cxxflags=(
  -std=c++17 -O2 -g -fPIC -fPIE -pipe
  -Wall -Wextra -Wno-unused-parameter -Wno-format-security
  # The adapter's log call sites carry HarmonyOS' "%{public}s" markers.  They are
  # not printf conversions; OH_LOG_VPrint strips them before formatting, so the
  # compiler must not diagnose them as format errors.
  -Wno-format
  -I"$here/compat/include"
  -I"$here/support"
  -DANDROID -D__BIONIC__
  --sysroot="$sysroot"
)

sources=(
  "$here/compat/oh_compat.cpp"
  "$here/support/asset_zip.cpp"
  "$here/support/java_preferences.cpp"
  "$here/support/il2cpp_data.cpp"
  "$here/support/il2cpp_lookup_hook.cpp"
  "$here/support/engine_state.cpp"
  "$here/support/game_state.cpp"
  "$here/support/managed_exception_trace.cpp"
  "$here/support/tap_sdk_bridge.cpp"
  "$here/support/tapsdk_pump.cpp"
  "$here/support/egl_diagnostics.cpp"
)

objects=()
failed=0
for source in "${sources[@]}"; do
  object="$obj/$(basename "${source%.cpp}").o"
  echo "  CXX  ${source#$here/}"
  if ! "$cxx" "${cxxflags[@]}" -c "$source" -o "$object"; then
    echo "build_support.sh: failed to compile ${source#$here/}" >&2
    failed=1
    continue
  fi
  objects+=("$object")
done
if (( failed )); then
  exit 1
fi

arm_dir="$out/aarch64"
mkdir -p "$arm_dir"
rm -f "$arm_dir/libguest_support.a"
"$ar" rcs "$arm_dir/libguest_support.a" "${objects[@]}"

# The archive is placed where the guest link step expects it; a copy at
# guest/build/libguest_support.a keeps the documented path true.
cp "$arm_dir/libguest_support.a" "$out/libguest_support.a"

# Prove the objects are aarch64 rather than trusting the compiler invocation.
file "$out/libguest_support.a" "$obj/asset_zip.o" | sed 's/^/  file /'
members=$("$ar" t "$out/libguest_support.a" | wc -l)
if ! file "$obj/asset_zip.o" | grep -q 'ARM aarch64'; then
  echo "build_support.sh: asset_zip.o is not ARM aarch64" >&2
  exit 1
fi
echo "ok: $out/libguest_support.a ($members members, aarch64)"

if [[ "${1:-}" == "--test" ]]; then
  echo "building host tests"
  bash "$here/support/tests/run_tests.sh"
fi
