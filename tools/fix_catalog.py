#!/usr/bin/env python3
"""
fix_catalog.py -- prepare the Unity Addressables catalog for the phx runtime.

Version: Phigros 4.2.0 (catalog m_BuildResultHash
4ff37e1e41d0dbbd2bda94488cd7bc58).

Three length-neutral edits are applied on top of the pristine catalog.json.orig:

  * m_InternalIds: `{UnityEngine.AddressableAssets.Addressables.RuntimePath}/Android/`
    -> `/data/assets/aa/Android/`  (array-indexed strings; lengths may change)
  * m_EntryDataString: providerSlot column 1 -> 0 for the C9 rows (the runtime
    does not provide C9SecretAssetBundleProvider; the bundles are loaded as
    ordinary AssetBundles)
  * the option record for the earliest C9 bundle (584281...): point it at the
    plaintext replacement bundle repacked with UnityPy (m_Crc=0,
    m_BundleSize=9787, m_UseCrcForCachedBundles=false), length-preserving

Unlike the 4.0.1.2 catalog, the pristine 4.2.0 extra-data blob decodes cleanly
for every option record.  The replacement bundle lives in assets as
584281739b355980d23720afec155ffc.bundle (9787 bytes, plaintext UnityFS); the
encrypted original is replaced at staging time (see tools/stage_assets.sh).

Usage:  python3 tools/fix_catalog.py
"""

import base64
import json
import os
import struct
import sys
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

PRISTINE = os.path.join(ROOT, "runtime/data/assets/aa/catalog.json.orig")
LIVE = os.path.join(ROOT, "runtime/data/assets/aa/catalog.json")

RUNTIME_PREFIX = "{UnityEngine.AddressableAssets.Addressables.RuntimePath}/Android/"
VFS_PREFIX = "/data/assets/aa/Android/"

EXPECTED_EXTRA_LEN = 2076893
EXPECTED_ENTRY_LEN = 196144
EXPECTED_BUCKET_LEN = 114800
EXPECTED_KEY_LEN = 520719

EXPECTED_ROWS = 7005
EXPECTED_INTERNAL_IDS = 2977
EXPECTED_REWRITTEN = 2733
EXPECTED_C9_ROWS = (926, 1062, 1490, 2005, 2511, 2560, 2606, 2642)
SLOT_COL = 1
EXPECTED_SLOT_HIST = {0: 2733, 2: 3979, 3: 255, 4: 38}

# The one C9 bundle replaced by a plaintext repack (worked since 4.0.1.2).
TARGET_C9_HASH = "584281739b355980d23720afec155ffc"
TARGET_C9_BUNDLE = "f5ff1e92fc48c34e290bc53ba0c1df1d"
TARGET_C9_JSON = (
    '{"m_Hash":"584281739b355980d23720afec155ffc","m_Crc":0,"m_Timeout":0,'
    '"m_ChunkedTransfer":false,"m_RedirectLimit":-1,"m_RetryCount":0,'
    '"m_BundleName":"f5ff1e92fc48c34e290bc53ba0c1df1d","m_AssetLoadMode":0,'
    '"m_BundleSize":9787,"m_UseCrcForCachedBundles":false,'
    '"m_UseUWRForLocalBundles":false,"m_ClearOtherCachedVersionsWhenLoaded":true}'
)


def varint(b, p):
    r = 0
    s = 0
    while True:
        c = b[p]
        p += 1
        r |= (c & 0x7f) << s
        if not (c & 0x80):
            break
        s += 7
    return r, p


def decode_at(blob, off):
    p = off
    ti = blob[p]
    p += 1
    al, p = varint(blob, p)
    asm = blob[p:p + al].decode("utf-8")
    p += al
    tl, p = varint(blob, p)
    typ = blob[p:p + tl].decode("utf-8")
    p += tl
    jl = struct.unpack_from("<i", blob, p)[0]
    p += 4
    json_start = p
    js = blob[p:p + jl].decode("utf-16-le")
    p += jl
    return dict(typeidx=ti, asm=asm, typ=typ, json=js, end=p,
                jsonlen=jl, jsonstart=json_start)


def die(msg):
    print("FATAL: " + msg, file=sys.stderr)
    sys.exit(1)


def main():
    if not os.path.exists(PRISTINE):
        die("pristine catalog not found: " + PRISTINE)

    raw = open(PRISTINE, "rb").read()
    obj = json.loads(raw)
    if json.dumps(obj, separators=(",", ":")).encode() != raw:
        die("pristine catalog is not byte-reproducible by compact json.dumps")

    extra = base64.b64decode(obj["m_ExtraDataString"])
    entry = base64.b64decode(obj["m_EntryDataString"])
    bucket = base64.b64decode(obj["m_BucketDataString"])
    keys = base64.b64decode(obj["m_KeyDataString"])
    if len(extra) != EXPECTED_EXTRA_LEN:
        die("extra blob len %d != %d" % (len(extra), EXPECTED_EXTRA_LEN))
    if len(entry) != EXPECTED_ENTRY_LEN:
        die("entry blob len %d != %d" % (len(entry), EXPECTED_ENTRY_LEN))
    if len(bucket) != EXPECTED_BUCKET_LEN:
        die("bucket blob len %d != %d" % (len(bucket), EXPECTED_BUCKET_LEN))
    if len(keys) != EXPECTED_KEY_LEN:
        die("key blob len %d != %d" % (len(keys), EXPECTED_KEY_LEN))
    print("[1] pristine blobs: extra=%d entry=%d bucket=%d key=%d"
          % (len(extra), len(entry), len(bucket), len(keys)))

    n = struct.unpack_from("<i", entry, 0)[0]
    if n != EXPECTED_ROWS or len(entry) != 4 + n * 28:
        die("unexpected entry table: n=%d len=%d" % (n, len(entry)))
    rows = [list(struct.unpack_from("<7i", entry, 4 + i * 28)) for i in range(n)]

    # Verify the pristine catalog is intact: every option record decodes.
    dist = sorted({r[4] for r in rows if r[4] >= 0})
    for d in dist:
        try:
            rec = decode_at(extra, d)
            if rec["end"] > len(extra):
                die("record at %d overruns extra blob" % d)
            json.loads(rec["json"])
        except Exception as ex:
            die("record at dataIndex %d does not decode: %r" % (d, ex))
    print("[2] pristine option records: %d distinct dataIndex values, all valid JSON"
          % len(dist))

    # Replace the one C9 option record with the plaintext-repack geometry.
    # Locate it by hash (dataIndex must be verified against the 4.2.0 layout).
    target_rows = []
    for i, r in enumerate(rows):
        if r[4] < 0:
            continue
        rec = decode_at(extra, r[4])
        try:
            j = json.loads(rec["json"])
        except Exception:
            continue
        if j.get("m_Hash") == TARGET_C9_HASH and j.get("m_BundleName") == TARGET_C9_BUNDLE:
            target_rows.append((i, r[4], rec, j))
    if len(target_rows) != 1:
        die("expected exactly one C9 option record for %s, found %d"
            % (TARGET_C9_HASH, len(target_rows)))
    trow, tdata, trec, told = target_rows[0]
    TARGET_JSON_LEN = len(trec["json"])
    if TARGET_JSON_LEN < len(TARGET_C9_JSON):
        die("target record JSON (%d chars) too short for replacement (%d chars)"
            % (TARGET_JSON_LEN, len(TARGET_C9_JSON)))
    if len(TARGET_C9_JSON) != 332:
        die("replacement JSON length changed: %d" % len(TARGET_C9_JSON))
    pad = TARGET_JSON_LEN - len(TARGET_C9_JSON)
    new_json = TARGET_C9_JSON[:-1] + (" " * pad) + "}"
    if len(new_json) != len(trec["json"]):
        die("replacement JSON does not preserve record length")
    new_parsed = json.loads(new_json)
    if new_json != trec["json"]:
        new_enc = new_json.encode("utf-16-le")
        if len(new_enc) != trec["jsonlen"]:
            die("replacement JSON byte length changed")
        extra = (extra[:trec["jsonstart"]] + new_enc
                 + extra[trec["jsonstart"] + trec["jsonlen"]:])
    print("[2b] C9 option record row=%d dataIndex=%d: m_Crc %d->%d, "
          "m_BundleSize %d->%d (JSON %d chars)"
          % (trow, tdata, told.get("m_Crc"), new_parsed.get("m_Crc"),
             told.get("m_BundleSize"), new_parsed.get("m_BundleSize"), len(new_json)))

    # C9 rows: locate by providerSlot 1, verify the expected set, then map to
    # the default AssetBundleProvider (slot 0).
    c9 = [i for i, r in enumerate(rows) if r[SLOT_COL] == 1]
    if tuple(c9) != EXPECTED_C9_ROWS:
        die("unexpected C9 rows: %r (expected %r)" % (c9, EXPECTED_C9_ROWS))
    for i in c9:
        rows[i][SLOT_COL] = 0
    new_entry = struct.pack("<i", n)
    for r in rows:
        new_entry += struct.pack("<7i", *r)
    hist = dict(Counter(r[SLOT_COL] for r in rows))
    hist = {k: hist[k] for k in sorted(hist)}
    if hist != EXPECTED_SLOT_HIST:
        die("unexpected providerSlot histogram: %r" % hist)
    print("[3] C9 rows providerSlot 1->0: %r; histogram %r" % (c9, hist))

    ids = list(obj["m_InternalIds"])
    if len(ids) != EXPECTED_INTERNAL_IDS:
        die("unexpected m_InternalIds count %d" % len(ids))
    rewritten = 0
    for i, s in enumerate(ids):
        if s.startswith(RUNTIME_PREFIX):
            ids[i] = VFS_PREFIX + s[len(RUNTIME_PREFIX):]
            rewritten += 1
    if rewritten != EXPECTED_REWRITTEN:
        die("rewrote %d internal ids, expected %d" % (rewritten, EXPECTED_REWRITTEN))
    obj["m_InternalIds"] = ids
    print("[4] m_InternalIds: %d paths rewritten to %s" % (rewritten, VFS_PREFIX))

    obj["m_EntryDataString"] = base64.b64encode(new_entry).decode("ascii")
    obj["m_ExtraDataString"] = base64.b64encode(extra).decode("ascii")
    out = json.dumps(obj, separators=(",", ":")).encode()

    chk = json.loads(out)
    lens = {k: len(base64.b64decode(chk[k])) for k in
            ("m_ExtraDataString", "m_EntryDataString", "m_BucketDataString",
             "m_KeyDataString")}
    want = {"m_ExtraDataString": EXPECTED_EXTRA_LEN,
            "m_EntryDataString": EXPECTED_ENTRY_LEN,
            "m_BucketDataString": EXPECTED_BUCKET_LEN,
            "m_KeyDataString": EXPECTED_KEY_LEN}
    if lens != want:
        die("serialized blob lengths changed: %r" % lens)
    chk_entry = base64.b64decode(chk["m_EntryDataString"])
    n2 = struct.unpack_from("<i", chk_entry, 0)[0]
    chk_rows = [struct.unpack_from("<7i", chk_entry, 4 + i * 28) for i in range(n2)]
    if any(chk_rows[i][SLOT_COL] != 0 for i in c9):
        die("C9 rows not mapped to slot 0 in serialized catalog")
    if sum(1 for s in chk["m_InternalIds"] if s.startswith(VFS_PREFIX)) != EXPECTED_REWRITTEN:
        die("rewritten internal ids lost during serialization")
    print("[5] serialized catalog: %d bytes, all checks passed" % len(out))

    with open(LIVE, "wb") as f:
        f.write(out)
    print("[6] installed %s (%d bytes)" % (LIVE, os.path.getsize(LIVE)))
    print("\nALL CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
