#!/usr/bin/env bash
#
# Builds guest/build/libguest_platform_glue.a: the platform-glue layer of the
# arm64 guest (the non-JNI half of the HarmonyOS adapter).
#
# Sources: guest/src/platform/*.cpp plus guest/src/platform_stubs.cpp when it
# exists (that file carries the lifecycle / frame-clock / touch / video-texture
# / FMOD-shim ports). The archive is compiled against bionic only; every OH_*
# symbol resolves to guest/compat, never to a HarmonyOS SDK library.
#
# Note: guest/build_guest.sh also compiles src/platform/*.cpp and
# src/platform_stubs.cpp directly into the executable.  Having them in this
# archive as well stays harmless because an archive member is only pulled in
# when a symbol is still undefined, and both builds use the same language level
# and feature flags - but the duplication is deliberate-ish, so `--no-stubs`
# builds an archive of guest/src/platform only.
#
# After archiving the script audits the result:
#   * `llvm-nm -u` over the archive must leave only libc/libm/liblog/libz-class
#     dependencies (nothing OH_*, nothing from another guest archive);
#   * a link probe (--link-probe, on by default) links the archive with
#     build/libguest_support.a plus the JNI port object if present, and reports
#     which symbols jni_emu_port.cpp still lacks a provider for.
#
# Usage:
#   bash guest/build_platform_glue.sh                 # build + audit
#   bash guest/build_platform_glue.sh --clean         # remove output first
#   bash guest/build_platform_glue.sh --no-link-probe # skip the link audit
#   bash guest/build_platform_glue.sh --no-stubs       # archive guest/src/platform only
#
# Environment:
#   NDK   Android NDK root (default: ../dl/android-ndk-r27c next to this repo,
#         then $HOME/android-ndk-r27c, then $ANDROID_NDK_HOME)
#   API   bionic API level (default 29)
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/.." && pwd)"
out="$here/build"
obj="$out/platform"
archive="$out/libguest_platform_glue.a"

api="${API:-29}"
clean=0
link_probe=1
with_stubs=1
for argument in "$@"; do
  case "$argument" in
    --clean) clean=1 ;;
    --no-link-probe) link_probe=0 ;;
    --no-stubs) with_stubs=0 ;;
    *)
      echo "build_platform_glue.sh: unknown argument $argument" >&2
      exit 2
      ;;
  esac
done

if [[ -z "${NDK:-}" ]]; then
  for candidate in "$repo/../dl/android-ndk-r27c" "$HOME/android-ndk-r27c" "${ANDROID_NDK_HOME:-}"; do
    if [[ -n "$candidate" && -x "$candidate/toolchains/llvm/prebuilt/linux-x86_64/bin/clang" ]]; then
      NDK="$(cd "$candidate" && pwd)"
      break
    fi
  done
fi
if [[ -z "${NDK:-}" || ! -x "$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang" ]]; then
  echo "build_platform_glue.sh: no NDK found; set NDK=/path/to/android-ndk-r27c" >&2
  exit 1
fi

toolchain="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
cxx="$toolchain/bin/aarch64-linux-android${api}-clang++"
ar="$toolchain/bin/llvm-ar"
nm="$toolchain/bin/llvm-nm"
sysroot="$toolchain/sysroot"
for tool in "$cxx" "$ar" "$nm"; do
  if [[ ! -x "$tool" ]]; then
    echo "build_platform_glue.sh: missing $tool" >&2
    exit 1
  fi
done

if [[ "$clean" == 1 ]]; then
  rm -rf "$obj" "$archive"
fi
mkdir -p "$obj"

# -Wno-format is required, not cosmetic: guest/compat errors go through
# OH_LOG_Print with the HarmonyOS "%{public}s" convention, which the compat
# implementation strips at runtime. -Wno-format-security likewise.
cxxflags=(
  -std=c++20 -O2 -g -fPIC -fPIE -pipe
  -Wall -Wextra -Wno-unused-parameter -Wno-format-security -Wno-format
  -Wno-deprecated-declarations -Wno-missing-field-initializers
  -I"$here/compat/include" -I"$here/src/include" -I"$here/support"
  -DANDROID -D__BIONIC__
  --sysroot="$sysroot"
)

sources=()
for source in "$here"/src/platform/*.cpp; do
  [[ -e "$source" ]] && sources+=("$source")
done
if [[ "$with_stubs" == 1 && -f "$here/src/platform_stubs.cpp" ]]; then
  sources+=("$here/src/platform_stubs.cpp")
fi
if [[ ${#sources[@]} -eq 0 ]]; then
  echo "build_platform_glue.sh: no sources under $here/src/platform" >&2
  exit 1
fi

objects=()
failed=0
for source in "${sources[@]}"; do
  object="$obj/$(basename "${source%.cpp}").o"
  printf '  cc  %s\n' "${source#$here/}"
  if ! "$cxx" "${cxxflags[@]}" -c "$source" -o "$object"; then
    failed=1
    continue
  fi
  objects+=("$object")
done
if [[ "$failed" != 0 ]]; then
  echo "build_platform_glue.sh: compile failed" >&2
  exit 1
fi

rm -f "$archive"
"$ar" rcs "$archive" "${objects[@]}"

echo
echo "ok: $archive ($("$ar" t "$archive" | wc -l) members)"

# ---------------------------------------------------------------------------
# Audit 1: unresolved symbols must be libc/libm/liblog/libz-class only.
# ---------------------------------------------------------------------------
# nm prints a "member.o:" header line per archive member; strip those and sort.
unresolved() {
  "$nm" -u "$@" 2>/dev/null |
    awk '{ if (NF >= 2 && $2 == "U") print $3; else if (NF == 2 && $1 == "U") print $2 }' |
    grep -v ':' | sort -u || true
}

echo "--- audit: unresolved symbols in the archive"
unresolved "$archive" >"$obj/unresolved.txt"
suspicious=0
while read -r symbol; do
  if [[ -z "$symbol" ]]; then continue; fi
  case "$symbol" in
    # bionic C/C++ runtime and its unwinder
    __*|_Unwind_*|_Z*|std::*|operator*|pthread_*|vtable\ for*|typeinfo\ for*) continue ;;
    memcpy|memmove|memset|memcmp|memchr|strlen|strcmp|strncmp|strcpy|strdup|strtoull|strtol|strtoul|strchr|strrchr|strstr|strcspn|snprintf|vsnprintf|printf|fprintf|sscanf) continue ;;
    malloc|calloc|realloc|free|abort|_exit|exit|sysconf|getpagesize|clock_gettime|time|usleep|nanosleep) continue ;;
    close|open|opendir|readdir|read|pread|write|fwrite|fopen|fclose|fflush|fgets|fileno|fsync|lseek|dup) continue ;;
    fstat|stat|mkdir|unlink|rename|fork|waitpid|kill|raise|getpid|signal|sigaction|sigemptyset) continue ;;
    mmap|munmap|mprotect|syscall|ptrace|connect|getenv|sleep) continue ;;
    getaddrinfo|freeaddrinfo|gai_strerror|getnameinfo|inet_ntop|ntohs) continue ;;
    inflate|inflateInit2_|inflateEnd) continue ;;            # libz
    dlopen|dlsym|dlclose|dlerror|eglGet*|eglQueryAPI) continue ;;  # libEGL/libdl
    # HarmonyOS-compat surface expected from guest/compat (oh_compat.o)
    OH_*|napi_*) printf '    compat    %s\n' "$symbol"; continue ;;
    # Symbols the JNI port or the compat pump provide; the link probe decides.
    Rea*) printf '    guest     %s\n' "$symbol"; continue ;;
  esac
  printf '    SUSPICIOUS  %s\n' "$symbol"
  suspicious=1
done <"$obj/unresolved.txt"
if [[ "$suspicious" == 0 ]]; then
  echo "    ok: nothing undefined outside libc/libm/liblog/libz/libEGL and guest/compat"
fi

# ---------------------------------------------------------------------------
# Audit 2: who provides what. Linking an aarch64 shared object here would drag
# in libc++/PIC constraints that say nothing about coverage, so the audit
# resolves symbols by set arithmetic instead: every symbol the new archive (and
# the JNI port) leaves undefined must be defined by the platform archive, the
# support archive, one of the NDK's own stub libraries, or guest/compat.
# ---------------------------------------------------------------------------
defined_of() {
  if [[ "$1" == *.a || "$1" == *.o ]]; then
    "$nm" --defined-only "$1" 2>/dev/null |
      awk 'NF >= 3 && $2 ~ /^[TtWwDdBbRrVv]$/ { print $3 }' | grep -v ':' || true
  else
    "$nm" --defined-only --dynamic "$1" 2>/dev/null |
      awk 'NF >= 3 && $2 ~ /^[TtWwDdBbRrVv]$/ { print $3 }' | sed 's/@@.*//' | grep -v ':' || true
  fi
}

support="$out/libguest_support.a"
libdir="$sysroot/usr/lib/aarch64-linux-android/${api}"
jni="$obj/jni_emu_port_probe.o"

echo "--- audit: provider set"
providers=()
[[ -f "$support" ]] && providers+=("$support")
for stub in libc libm libdl liblog libz libEGL libGLESv2 libnativewindow libmediandk \
            libaaudio libOpenSLES libandroid libc++; do
  [[ -f "$libdir/$stub.so" ]] && providers+=("$libdir/$stub.so")
done
# libc++ is a static archive with a linker script at <api>/libc++.a; the real
# inputs live one directory up.
parentdir="$(dirname "$libdir")"
for archive_stub in libc++_static libc++abi libcompiler_rt-extras libstdc++; do
  [[ -f "$parentdir/$archive_stub.a" ]] && providers+=("$parentdir/$archive_stub.a")
done

provided="$obj/provided.txt"
{ defined_of "$archive"; for extra in "${providers[@]}"; do defined_of "$extra"; done; } | sort -u >"$provided"
# guest/src/jni_args_selftest.cpp is compiled straight into the executable by
# build_guest.sh (it is not in any archive), so count it as a provider too -
# otherwise ReaJniArgsSelfTest looks like a gap.
selftest="$obj/jni_args_selftest_probe.o"
if [[ -f "$here/src/jni_args_selftest.cpp" ]] &&
   "$cxx" "${cxxflags[@]}" -c "$here/src/jni_args_selftest.cpp" -o "$selftest" 2>/dev/null; then
  defined_of "$selftest" >>"$provided"
  sort -u "$provided" -o "$provided"
fi
echo "    $(wc -l <"$provided") symbols defined by: platform glue, guest/compat+support, NDK stubs"

report() {
  local label="$1" blob="$2" out="$3"
  unresolved "$blob" | comm -23 - "$provided" >"$out"
  if [[ -s "$out" ]]; then
    printf '    %s: %d symbol(s) unprovided\n' "$label" "$(wc -l <"$out")"
    sed 's/^/      /' "$out"
  else
    printf '    %s: every undefined symbol has a provider\n' "$label"
  fi
}

# Symbols a guest archive is expected to leave to its peers: the JNI port owns
# the touch queue, guest/compat owns the OH_* surface, and libc++/the unwinder
# own everything mangled.
expected_for_archive() {
  grep -vE '^(_Z|_Unwind_|__)' |
    grep -vE '^(ReaQueueTouch|ReaQueueTouchSnapshot|ReaJniArgsSelfTest|ReaLogSyncState)$' || true
}
echo "--- audit: platform glue archive"
unresolved "$archive" | comm -23 - "$provided" >"$obj/unprovided_platform.txt"
if [[ -s "$obj/unprovided_platform.txt" ]]; then
  expected_for_archive <"$obj/unprovided_platform.txt" >"$obj/unexpected_platform.txt"
  if [[ -s "$obj/unexpected_platform.txt" ]]; then
    echo "    UNEXPECTED unprovided symbol(s):"
    sed 's/^/      /' "$obj/unexpected_platform.txt"
    unexpected=1
  else
    echo "    ok: only JNI-port (ReaQueueTouch*), libc++ and unwinder symbols are left open"
  fi
else
  echo "    ok: self-contained"
fi

if [[ "$link_probe" == 1 && -f "$here/src/jni_emu_port.cpp" ]]; then
  echo "--- audit: jni_emu_port.cpp needs"
  if "$cxx" "${cxxflags[@]}" -c "$here/src/jni_emu_port.cpp" -o "$jni" 2>"$obj/jni_emu_port.cc.log"; then
    unresolved "$jni" | comm -23 - "$provided" >"$obj/unprovided_jni.txt"
    grep -vE '^(_Z|_Unwind_|__)' "$obj/unprovided_jni.txt" | grep -vE '^(backtrace|backtrace_symbols)$' \
      >"$obj/unprovided_jni_real.txt" || true
    if [[ -s "$obj/unprovided_jni_real.txt" ]]; then
      printf '    %s: %d real symbol(s) with no provider (excluding libc++/unwinder/backtrace)\n' \
        "jni_emu_port.cpp" "$(wc -l <"$obj/unprovided_jni_real.txt")"
      sed 's/^/      /' "$obj/unprovided_jni_real.txt"
    else
      echo "    jni_emu_port.cpp: ok; only libc++/unwinder/backtrace symbols (supplied by the NDK runtime)"
    fi
  else
    echo "    skipped: jni_emu_port.cpp did not compile (see $obj/jni_emu_port.cc.log)"
  fi
fi

# The support archive is a peer, but its own unresolved Rea* symbols are the
# ones nobody owns at all, so report them separately rather than hiding them in
# the combined set above.
if [[ -f "$support" && "$link_probe" == 1 ]]; then
  echo "--- audit: guest support archive leaves"
  unresolved "$support" | comm -23 - "$provided" >"$obj/unprovided_support.txt"
  grep -vE '^(_Z|_Unwind_|__)' "$obj/unprovided_support.txt" |
    grep -vE '^(backtrace|backtrace_symbols|eglGet|eglQueryAPI)$' >"$obj/unprovided_support_real.txt" || true
  if [[ -s "$obj/unprovided_support_real.txt" ]]; then
    sed 's/^/      /' "$obj/unprovided_support_real.txt"
  else
    echo "    nothing"
  fi
fi

echo
echo "objects: $obj/*.o"
echo "archive: $archive"
