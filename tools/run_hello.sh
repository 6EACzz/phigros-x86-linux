#!/bin/bash
# Smoke test: run the arm64 hello binary inside the emulated Android userspace.
set -e
cd "$(dirname "$0")/.."
BIN=${1:-build/phx-run}
SYSROOT=${SYSROOT:-runtime/sysroot}
PROG=${2:-../tests/hello_dyn}
exec "$BIN" --sysroot "$SYSROOT" --data runtime/data/data/com.PigeonGames.Phigros "$PROG" alpha beta
