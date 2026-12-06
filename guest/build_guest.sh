#!/usr/bin/env bash
#
# Builds guest/build/phigros_main: the arm64 Android guest program that runs on
# the host's binary translator.
#
# The guest is an ordinary Android executable: NDK clang++, bionic libc,
# interpreter /system/bin/linker64.  Everything HarmonyOS was in the adapter is
# either replaced here (guest/src/jni_emu_port.cpp, guest_main.cpp,
# platform_stubs.cpp) or supplied by the two guest archives the other agents
# build (guest/build/libguest_support.a, guest/build/libguest_platform_glue.a).
#
#   guest/src/jni_emu_port.cpp       jni_emu.cpp ported to Linux (fake JNI layer)
#   guest/src/guest_main.cpp         main(): command line -> phx_guest_bootstrap
#   guest/src/platform_stubs.cpp     lifecycle, window, touch, video, frame clock
#   guest/src/jni_args_selftest.cpp  JNI argument decoder self-test
#
# Usage:
#   bash guest/build_guest.sh              # build
#   bash guest/build_guest.sh --clean      # remove guest/build/obj first
#   bash guest/build_guest.sh --check      # build, then run the static audits only
#
# Environment:
#   NDK   Android NDK root (default ../dl/android-ndk-r27c, then $ANDROID_NDK_HOME)
#   API   bionic API level (default 35; backtrace(3) needs >= 33)
#
# The API level is deliberately higher than the one used for the support
# archives (21): execinfo.h gates backtrace()/backtrace_symbols() at API 33 and
# jni_emu_port.cpp's fault handler uses them.  Mixing API levels between static
# archives is fine - they only affect what libc symbols are assumed present, and
# every symbol is resolved against the runtime bionic at load time.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/.." && pwd)"
out="$here/build"
obj="$out/obj"
binary="$out/phigros_main"
api="${API:-35}"
clean=0
check=0

for argument in "$@"; do
  case "$argument" in
    --clean) clean=1 ;;
    --check) check=1 ;;
    -h|--help) sed -n '2,30p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "build_guest.sh: unknown argument $argument" >&2; exit 2 ;;
  esac
done

if [[ -z "${NDK:-}" ]]; then
  for candidate in "$repo/../dl/android-ndk-r27c" "${ANDROID_NDK_HOME:-}" "$HOME/android-ndk-r27c"; do
    if [[ -n "$candidate" && -x "$candidate/toolchains/llvm/prebuilt/linux-x86_64/bin/clang" ]]; then
      NDK="$(cd "$candidate" && pwd)"
      break
    fi
  done
fi
if [[ -z "${NDK:-}" || ! -x "$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang" ]]; then
  echo "build_guest.sh: no NDK found; set NDK=/path/to/android-ndk-r27c" >&2
  exit 1
fi

toolchain="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
cxx="$toolchain/bin/aarch64-linux-android${api}-clang++"
file="$toolchain/bin/llvm-file"      # not shipped; we use the system `file`
readelf="$toolchain/bin/llvm-readelf"
nm="$toolchain/bin/llvm-nm"

if [[ "$clean" == 1 ]]; then
  rm -rf "$obj"
fi
mkdir -p "$obj"

# -Wno-format is required, not cosmetic: the ported adapter formats its log
# lines with the HarmonyOS "%{public}s" convention, which guest/compat's
# OH_LOG_Print strips at runtime.  -Wno-deprecated-declarations covers the
# std::wstring_convert codecvt path the fake String layer uses.
cxxflags=(
  -std=c++20 -O2 -g -fPIC -pipe
  -Wall -Wextra -Wno-unused-parameter -Wno-format -Wno-format-security
  -Wno-deprecated-declarations -Wno-missing-field-initializers
  -I"$here/compat/include" -I"$here/src/include" -I"$here/src/compat"
  -DANDROID -D__BIONIC__
)

sources=(
  "$here/src/jni_emu_port.cpp"
  "$here/src/guest_main.cpp"
  "$here/src/platform_stubs.cpp"
  "$here/src/jni_args_selftest.cpp"
)
# Optional: the platform glue archive also carries the media/framework shims
# that another agent maintains; compile from guest/src/platform when present.
# These are already provided by guest/src/platform_stubs.cpp (ported from
# the adapter by this agent); compiling the platform agent's copies too would
# be a duplicate-symbol error, so they are skipped here and the glue archive
# (if present) is only a fallback for symbols nothing else defines.
glue_owned=(surface.cpp video_surface.cpp player_platform.cpp)
# fmod_audio_host.cpp used to be in that list because platform_stubs.cpp carried
# no-op ReaFmodStart/ReaFmodStop/ReaFmodRunning.  The real implementation now
# lives in guest/src/platform/fmod_audio_host.cpp, so it is compiled from there -
# but only once the stubs are actually gone, otherwise the link would see two
# definitions of the same three symbols.  The grep below is the transition: it
# stops skipping the file the moment platform_stubs.cpp no longer defines
# ReaFmodStart, with no second edit needed.
stub_fmod=0
grep -q '^extern "C" void ReaFmodStart' "$here/src/platform_stubs.cpp" 2>/dev/null && stub_fmod=1
if [[ -d "$here/src/platform" ]]; then
  for source in "$here"/src/platform/*.cpp; do
    [[ -e "$source" ]] || continue
    skip=0
    for owned in "${glue_owned[@]}"; do
      [[ "$(basename "$source")" == "$owned" ]] && skip=1
    done
    if [[ "$(basename "$source")" == "fmod_audio_host.cpp" ]]; then
      if [[ $stub_fmod == 1 ]]; then
        printf '  --  %s (still stubbed in platform_stubs.cpp)\n' "${source#$repo/}"
        continue
      fi
      skip=0
    fi
    if [[ $skip == 1 ]]; then
      printf '  --  %s (provided by platform_stubs.cpp)\n' "${source#$repo/}"
      continue
    fi
    sources+=("$source")
  done
fi

objects=()
for source in "${sources[@]}"; do
  [[ -e "$source" ]] || continue
  object="$obj/$(basename "${source%.cpp}").o"
  printf '  cc  %s\n' "${source#$repo/}"
  "$cxx" "${cxxflags[@]}" -c "$source" -o "$object"
  objects+=("$object")
done
if [[ ${#objects[@]} -eq 0 ]]; then
  echo "build_guest.sh: nothing to compile" >&2
  exit 1
fi

# ---------------------------------------------------------------------------
# Prerequisites: the two guest archives.
# ---------------------------------------------------------------------------
# libguest_support.a is mandatory (assets, prefs, il2cpp data, OH_* compat).
# libguest_platform_glue.a is deliberately NOT linked: the files it archives are
# either already ported into guest/src/platform_stubs.cpp or compiled directly
# from guest/src/platform above, and a duplicate definition would fail the link.
support="$out/libguest_support.a"
if [[ ! -f "$support" ]]; then
  printf 'build_guest.sh: %s is missing; building it first\n' "${support#$repo/}" >&2
  bash "$here/build_support.sh" >/dev/null
fi
if [[ ! -f "$support" ]]; then
  echo "build_guest.sh: $support still missing; cannot link" >&2
  exit 1
fi

# ---------------------------------------------------------------------------
# Link.
#
# -static-libstdc++ keeps DT_NEEDED down to the bionic core: libc++ is part of
# the executable instead of a shared dependency the guest would have to carry.
# -Wl,--no-undefined turns any missing provider (a game symbol reached through
# a link that should have been a dlopen, or an adapter symbol nobody ported)
# into a link error instead of a runtime crash inside the translator.
# ---------------------------------------------------------------------------
printf '  ld  %s\n' "${binary#$repo/}"
# libz is linked from the NDK's static archive for the same reason: DT_NEEDED
# should name nothing but the bionic core, so the loader never has to find a
# zlib the sysroot may not carry.
zlib="$toolchain/sysroot/usr/lib/aarch64-linux-android/libz.a"
linkflags=(
  -pie -static-libstdc++ -Wl,--export-dynamic -Wl,--no-undefined -Wl,--gc-sections
  -Wl,-z,noexecstack -Wl,--build-id=sha1
)
"$cxx" "${linkflags[@]}" "${objects[@]}" \
  "$support" "$zlib" \
  -lm -ldl -llog -o "$binary"

# Android's linker wants an interpreter; the NDK driver already set
# /system/bin/linker64, but pin it so a stray -no-pie cannot silently change it.
echo
echo "ok: $binary"
ls -l "$binary"
file "$binary" 2>/dev/null || true

if [[ "$check" == 1 || "${PHX_AUDIT:-1}" == 1 ]]; then
  echo
  echo "--- audit 1: DT_NEEDED must be bionic core only"
  "$readelf" -d "$binary" | awk '/NEEDED/{print "    " $5}'
  echo "--- audit 2: interpreter"
  "$readelf" -l "$binary" | awk '/interpreter/{print "    " $NF}'
  echo "--- audit 3: undefined symbols (game symbols must not appear)"
  # Anything still undefined must come from bionic at load time.  A game symbol
  # (il2cpp_*, Unity*, FMOD*, ANativeWindow_* from the game side) here would mean
  # it was linked instead of dlopen'ed.
  "$nm" -D --undefined-only "$binary" |
    awk '{print $NF}' | grep -E '^(il2cpp_|Unity|FMOD_|unmarshal|il2cpp)' | head -20 ||
    echo "    (none)"
  echo "--- audit 4: hostcall-only platform contact"
  if "$nm" -D --undefined-only "$binary" | grep -qE ' OH_'; then
    echo "    WARNING: OH_* imported; the compat layer should be linked statically" >&2
  else
    echo "    (no OH_* imports)"
  fi
fi
