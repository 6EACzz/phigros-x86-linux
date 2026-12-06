#!/bin/bash
# Materialise the game's assets/ tree from the split APKs into the runtime data dir.
# Phigros 4.0.1.2 is distributed as: base.apk (assets/bin/Data base files),
# UnityDataAssetPack.apk (assets/bin/Data bundles), UnityStreamingAssetsPack.apk (assets/aa/...).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="${PHX_APK_DIR:-/static/Dev/Temp/xapk-extract-20261116}"
OUT="${PHX_ASSET_ROOT:-$ROOT/runtime/data/assets}"
mkdir -p "$OUT"
for a in Phigros_4.0.1.2_base.apk UnityDataAssetPack.apk UnityStreamingAssetsPack.apk; do
  [ -f "$SRC/$a" ] || { echo "missing $SRC/$a" >&2; exit 1; }
  echo "== $a"
  unzip -o -q "$SRC/$a" 'assets/*' -d "$OUT/.."
done
# unzip writes assets/... relative to OUT/.. ; normalise
if [ -d "$OUT/../assets" ] && [ "$OUT/../assets" != "$OUT" ]; then
  :
fi
du -sh "$OUT" 2>/dev/null || true
find "$OUT" -type f | wc -l
