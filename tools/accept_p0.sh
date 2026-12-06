#!/bin/bash
# P0 acceptance: bionic linker64 and a dynamic arm64 hello must run on the
# Linux host through the Dynarmic engine.
#
#   tools/accept_p0.sh [build-dir]
#
# Success criteria
#   * linker64 with --help prints its usage text (proves ELF+PT_INTERP loading,
#     bionic init, mmap/mprotect/read/write/exit syscalls, TLS setup)
#   * tests/hello_dyn with two args prints them and exits 0 (proves libc init,
#     stdio, argv passing, exit_group)
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${1:-$ROOT/build-p0}"
SYSROOT="$ROOT/runtime/sysroot"
DATA="$ROOT/runtime/data"
TIMEOUT=${TIMEOUT:-60}

cd "$ROOT"
echo "== configure ($BUILD)"
cmake -S . -B "$BUILD" -G Ninja \
      -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DPHX_ENGINE_DYNARMIC=ON -DPHX_ENGINE_DIGITALIS=OFF -DPHX_PLATFORM=ON \
      >"$BUILD.cmake.log" 2>&1 || { tail -30 "$BUILD.cmake.log"; exit 1; }

echo "== build phx-run"
cmake --build "$BUILD" -j6 --target phx-run 2>&1 | tail -20
[ -x "$BUILD/phx-run" ] || { echo "FAIL: phx-run not built"; exit 1; }

run() {
  local title="$1"; shift
  echo "== $title"
  timeout "$TIMEOUT" "$@" >"$BUILD.out" 2>"$BUILD.err"
  local rc=$?
  echo "exit=$rc  stdout=$(wc -l <"$BUILD.out") lines  stderr=$(wc -l <"$BUILD.err") lines"
  head -5 "$BUILD.out" | sed 's/^/  out| /'
  head -8 "$BUILD.err" | sed 's/^/  err| /'
  return $rc
}

PHX_ENGINE=${PHX_ENGINE:-dynarmic}
export PHX_ENGINE
RUN=("$BUILD/phx-run" --sysroot "$SYSROOT" --data "$DATA" --apk "$ROOT/../vendor/apk/config.arm64_v8a.apk")

echo "== linker64 --help"
run "linker64 --help" "${RUN[@]}" /system/bin/arm64/linker64 --help
LINKER_RC=$?
if grep -qi "usage\|linker" "$BUILD.out"; then LINKER_OK=1; else LINKER_OK=0; fi

echo "== hello_dyn alpha beta"
run "hello_dyn" "${RUN[@]}" "$ROOT/../tests/hello_dyn" alpha beta
HELLO_RC=$?
if grep -q "alpha" "$BUILD.out" && grep -q "beta" "$BUILD.out"; then HELLO_OK=1; else HELLO_OK=0; fi

echo
echo "---- summary ----"
echo "linker64: rc=$LINKER_RC usage_text=$LINKER_OK"
echo "hello   : rc=$HELLO_RC args_printed=$HELLO_OK"
if [ "$LINKER_OK" = 1 ] && [ "$HELLO_OK" = 1 ] && [ "$HELLO_RC" = 0 ]; then
  echo "P0 PASS"; exit 0
else
  echo "P0 FAIL"; exit 1
fi
