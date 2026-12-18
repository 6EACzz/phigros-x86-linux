#!/bin/bash
# Materialise the game's assets/ tree from the split APKs into the runtime data dir.
# Phigros 4.2.0 is distributed as: base APK (assets/bin/Data base files),
# UnityDataAssetPack.apk (assets/bin/Data bundles), UnityStreamingAssetsPack.apk (assets/aa/...).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="${PHX_APK_DIR:-$ROOT/../upgrade-20261218/xapk-4.2.0}"
BASE_APK="${PHX_BASE_APK:-com.PigeonGames.Phigros.apk}"
OUT="${PHX_ASSET_ROOT:-$ROOT/runtime/data/assets}"
mkdir -p "$OUT"
for a in "$BASE_APK" UnityDataAssetPack.apk UnityStreamingAssetsPack.apk; do
  [ -f "$SRC/$a" ] || { echo "missing $SRC/$a" >&2; exit 1; }
  echo "== $a"
  unzip -o -q "$SRC/$a" 'assets/*' -d "$OUT/.."
done
# unzip writes assets/... relative to OUT/.. ; normalise
if [ -d "$OUT/../assets" ] && [ "$OUT/../assets" != "$OUT" ]; then
  :
fi
# Replace the one C9 bundle with the plaintext repack, then generate the live
# catalog from the pristine copy.
if [ -f "$ROOT/tools/c9/584281739b355980d23720afec155ffc.bundle" ]; then
  install -m 0644 "$ROOT/tools/c9/584281739b355980d23720afec155ffc.bundle" \
    "$OUT/aa/Android/584281739b355980d23720afec155ffc.bundle"
fi
if [ -f "$OUT/aa/catalog.json" ]; then
  cp -f "$OUT/aa/catalog.json" "$OUT/aa/catalog.json.orig"
  python3 "$ROOT/tools/fix_catalog.py"
fi
du -sh "$OUT" 2>/dev/null || true
find "$OUT" -type f | wc -l
