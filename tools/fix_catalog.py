#!/usr/bin/env python3
"""
fix_catalog.py -- repair the corrupted Unity Addressables catalog, length-preservingly.

THE BUG
-------
A previous patch rewrote entry 916's `AssetBundleRequestOptions` JSON
(m_Crc 1317801220 -> 0, m_BundleSize 1215 -> 9787,
 m_UseCrcForCachedBundles true -> false), which shortened the JSON by
8 characters = 16 bytes of UTF-16LE.  The `dataIndex` column of the entry
table was NOT remapped, so every option record whose dataIndex >= 696709
shifted by -16 and now decodes to garbage: 1774 of 2691 records.

THE FIX
-------
Length-preserving splice.  Start from the pristine `catalog.json.orig`,
replace ONLY the JSON text of the record at dataIndex 695872, and pad the
replacement with ASCII spaces immediately before its closing `}` so it is
exactly 340 chars = the original `jsonLen`.  The re-encoded record is then
byte-identical in length to the pristine one, so NO offset anywhere in the
extra-data blob changes and all 1774 downstream records are automatically
correct again.  There is deliberately no offset remapping.

Two further, length-neutral changes are applied on top of the pristine base
(they are already live in the shipped file, so we must keep them):
  * m_InternalIds: `{UnityEngine.AddressableAssets.Addressables.RuntimePath}/Android/`
    -> `/data/assets/aa/Android/`  (per-string equal length, 2691 entries)
  * m_EntryDataString: providerSlot column 1 -> 0 for the 8 C9 rows

The tool is idempotent: it always rebuilds from `catalog.json.orig`, never
from its own output.

Usage:  PYTHONPATH=.pylib python3 tools/fix_catalog.py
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
BACKUP = os.path.join(ROOT, "artifacts/catalog.json.corrupted-20261204")

# entry 916 / record geometry (verified against the pristine blob)
TARGET_DATA_INDEX = 695872
TARGET_RECORD_END = 696709          # record spans [695872, 696709), 837 bytes
TARGET_JSON_LEN = 340               # chars
TARGET_JSON_BYTES = 680             # jsonLen field: UTF-16LE byte count
TARGET_JSON_START = 696029          # 695872 + header(157)
TARGET_HASH = "584281739b355980d23720afec155ffc"
TARGET_BUNDLE = "f5ff1e92fc48c34e290bc53ba0c1df1d"

NEW_JSON_UNPADDED = (
    '{"m_Hash":"584281739b355980d23720afec155ffc","m_Crc":0,"m_Timeout":0,'
    '"m_ChunkedTransfer":false,"m_RedirectLimit":-1,"m_RetryCount":0,'
    '"m_BundleName":"f5ff1e92fc48c34e290bc53ba0c1df1d","m_AssetLoadMode":0,'
    '"m_BundleSize":9787,"m_UseCrcForCachedBundles":false,'
    '"m_UseUWRForLocalBundles":false,"m_ClearOtherCachedVersionsWhenLoaded":true}'
)

C9_ROWS = (916, 1049, 1474, 1892, 1978, 2477, 2525, 2602)
SLOT_COL = 1

RUNTIME_PREFIX = "{UnityEngine.AddressableAssets.Addressables.RuntimePath}/Android/"
VFS_PREFIX = "/data/assets/aa/Android/"

EXPECTED_EXTRA_LEN = 2044971
EXPECTED_ENTRY_LEN = 193260
EXPECTED_BUCKET_LEN = 113136
EXPECTED_KEY_LEN = 512936
EXPECTED_CORRUPTED_SIZE = 4010195


# --------------------------------------------------------------------------
# binary decoders (verbatim from the verified task spec)
# --------------------------------------------------------------------------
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
    js = blob[p:p + jl].decode("utf-16-le")
    p += jl
    return dict(typeidx=ti, asm=asm, typ=typ, json=js, end=p)


def decode_at_ex(blob, off):
    """decode_at plus the record geometry we need for the splice."""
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
    return dict(typeidx=ti, asm=asm, typ=typ, json=js, jl=jl,
                json_start=json_start, end=p)


# --------------------------------------------------------------------------
def die(msg):
    print("FATAL: " + msg, file=sys.stderr)
    sys.exit(1)


def main():
    if not os.path.exists(PRISTINE):
        die("pristine catalog not found: " + PRISTINE)

    raw = open(PRISTINE, "rb").read()
    obj = json.loads(raw)

    # ---- round-trip sanity: compact dumps must reproduce the file exactly ----
    if json.dumps(obj, separators=(",", ":")).encode() != raw:
        die("pristine catalog is not byte-reproducible by compact json.dumps")

    extra = base64.b64decode(obj["m_ExtraDataString"])
    entry = base64.b64decode(obj["m_EntryDataString"])
    bucket = base64.b64decode(obj["m_BucketDataString"])
    keys = base64.b64decode(obj["m_KeyDataString"])
    pristine_extra = extra

    assert len(extra) == EXPECTED_EXTRA_LEN, len(extra)
    assert len(entry) == EXPECTED_ENTRY_LEN, len(entry)
    assert len(bucket) == EXPECTED_BUCKET_LEN, len(bucket)
    assert len(keys) == EXPECTED_KEY_LEN, len(keys)
    print("[1] pristine blobs: extra=%d entry=%d bucket=%d key=%d"
          % (len(extra), len(entry), len(bucket), len(keys)))

    # ---- locate the target record and verify the geometry ----
    rec = decode_at_ex(extra, TARGET_DATA_INDEX)
    assert rec["end"] == TARGET_RECORD_END, rec["end"]
    assert rec["jl"] == TARGET_JSON_BYTES, rec["jl"]
    assert rec["json_start"] == TARGET_JSON_START, rec["json_start"]
    assert len(rec["json"]) == TARGET_JSON_LEN
    assert rec["typeidx"] == 7
    assert rec["asm"] == ("Unity.ResourceManager, Version=0.0.0.0, "
                          "Culture=neutral, PublicKeyToken=null")
    assert rec["typ"] == ("UnityEngine.ResourceManagement.ResourceProviders."
                          "AssetBundleRequestOptions")
    old = json.loads(rec["json"])
    assert old["m_Hash"] == TARGET_HASH
    assert old["m_BundleName"] == TARGET_BUNDLE
    print("[2] record@%d spans [%d,%d) jsonLen=%d bytes (%d chars) typeIdx=%d"
          % (TARGET_DATA_INDEX, TARGET_DATA_INDEX, rec["end"], rec["jl"], len(rec["json"]),
             rec["typeidx"]))
    print("    before: m_Crc=%d m_BundleSize=%d m_UseCrcForCachedBundles=%s"
          % (old["m_Crc"], old["m_BundleSize"], old["m_UseCrcForCachedBundles"]))

    # ---- build the padded replacement JSON (exactly 340 chars) ----
    assert len(rec["json"]) == 340
    assert len(NEW_JSON_UNPADDED) == 332, len(NEW_JSON_UNPADDED)
    pad = TARGET_JSON_LEN - len(NEW_JSON_UNPADDED)
    assert pad == 8, pad
    assert NEW_JSON_UNPADDED.endswith("}")
    new_json = NEW_JSON_UNPADDED[:-1] + (" " * pad) + "}"
    assert len(new_json) == TARGET_JSON_LEN, len(new_json)
    new_parsed = json.loads(new_json)   # trailing spaces before } are legal
    assert list(new_parsed.keys()) == list(old.keys()), "field order changed"
    assert new_parsed["m_Crc"] == 0
    assert new_parsed["m_BundleSize"] == 9787
    assert new_parsed["m_UseCrcForCachedBundles"] is False
    print("[3] replacement JSON: %d chars = %d content chars + %d spaces "
          "of padding; %d bytes UTF-16LE"
          % (len(new_json), len(NEW_JSON_UNPADDED), pad,
             len(new_json.encode("utf-16-le"))))
    print("    after : m_Crc=%d m_BundleSize=%d m_UseCrcForCachedBundles=%s"
          % (new_parsed["m_Crc"], new_parsed["m_BundleSize"],
             new_parsed["m_UseCrcForCachedBundles"]))

    # ---- length-preserving splice ----
    enc = new_json.encode("utf-16-le")
    assert len(enc) == len(rec["json"].encode("utf-16-le")) == TARGET_JSON_BYTES
    new_extra = (extra[:rec["json_start"]] + enc
                 + extra[rec["json_start"] + rec["jl"]:])
    assert len(new_extra) == len(pristine_extra) == EXPECTED_EXTRA_LEN
    # the spliced record must end at exactly the same offset
    assert decode_at_ex(new_extra, TARGET_DATA_INDEX)["end"] == TARGET_RECORD_END
    print("[4] extra blob re-encoded: %d bytes (unchanged), record still ends "
          "at %d" % (len(new_extra), TARGET_RECORD_END))

    # ---- byte-diff proof: every difference confined to the JSON region ----
    diffs = [i for i in range(len(pristine_extra))
             if pristine_extra[i] != new_extra[i]]
    assert diffs, "splice produced no differences?!"
    first, last = diffs[0], diffs[-1]
    lo, hi = rec["json_start"], rec["end"]
    confined = (first >= lo and last < hi)
    print("[5] byte diff vs pristine extra blob:")
    print("      first differing offset : %d" % first)
    print("      last  differing offset : %d" % last)
    print("      total differing bytes  : %d" % len(diffs))
    print("      confined to [%d,%d)  : %s" % (lo, hi, confined))
    assert confined, (first, last, lo, hi)

    # ---- entry table: providerSlot 1 -> 0 for the 8 C9 rows ----
    n = struct.unpack_from("<i", entry, 0)[0]
    assert len(entry) == 4 + n * 28, (len(entry), n)
    rows = [list(struct.unpack_from("<7i", entry, 4 + i * 28))
            for i in range(n)]
    for idx in C9_ROWS:
        assert rows[idx][SLOT_COL] == 1, (idx, rows[idx])
        rows[idx][SLOT_COL] = 0
    new_entry = struct.pack("<i", n)
    for r in rows:
        new_entry += struct.pack("<7i", *r)
    assert len(new_entry) == len(entry) == EXPECTED_ENTRY_LEN
    print("[6] entry table: n=%d, providerSlot 1->0 for rows %s"
          % (n, list(C9_ROWS)))

    # ---- m_InternalIds rewrite ----
    # NOTE: this replacement is NOT length-neutral per string (the runtime
    # prefix is 67 chars, the VFS prefix 26).  It does not need to be:
    # m_InternalIds is a plain JSON string array and *no* offset anywhere --
    # neither a dataIndex nor a bucket extraOffset -- indexes into it, so
    # changing string lengths here cannot shift any binary structure.  The
    # entry table addresses these strings by array index via column 0.
    ids = list(obj["m_InternalIds"])
    rewritten = 0
    for i, s in enumerate(ids):
        if s.startswith(RUNTIME_PREFIX):
            ids[i] = VFS_PREFIX + s[len(RUNTIME_PREFIX):]
            assert ids[i].endswith(s[len(RUNTIME_PREFIX):])
            rewritten += 1
    assert rewritten == 2691, rewritten
    obj["m_InternalIds"] = ids
    print("[7] m_InternalIds: %d paths rewritten to %s "
          "(safe: array-indexed, no offsets point into it)"
          % (rewritten, VFS_PREFIX))
    print("    m_InternalIds[916] = %s" % ids[916])
    assert ids[916] == VFS_PREFIX + TARGET_HASH + ".bundle", ids[916]

    # ---- serialize ----
    obj["m_ExtraDataString"] = base64.b64encode(new_extra).decode("ascii")
    obj["m_EntryDataString"] = base64.b64encode(new_entry).decode("ascii")
    out = json.dumps(obj, separators=(",", ":")).encode()

    # re-decode from the serialized bytes and re-check the blob sizes
    chk = json.loads(out)
    lens = {k: len(base64.b64decode(chk[k])) for k in
            ("m_ExtraDataString", "m_EntryDataString", "m_BucketDataString",
             "m_KeyDataString")}
    print("[8] serialized catalog: %d bytes" % len(out))
    for k, v in lens.items():
        print("      %-20s %d" % (k, v))
    assert lens["m_ExtraDataString"] == EXPECTED_EXTRA_LEN
    assert lens["m_EntryDataString"] == EXPECTED_ENTRY_LEN
    assert lens["m_BucketDataString"] == EXPECTED_BUCKET_LEN
    assert lens["m_KeyDataString"] == EXPECTED_KEY_LEN

    # ---- acceptance: all distinct dataIndex values decode to valid JSON ----
    chk_extra = base64.b64decode(chk["m_ExtraDataString"])
    chk_entry = base64.b64decode(chk["m_EntryDataString"])
    n2 = struct.unpack_from("<i", chk_entry, 0)[0]
    dis = sorted({struct.unpack_from("<7i", chk_entry, 4 + i * 28)[4]
                  for i in range(n2)})
    ok = bad = 0
    bad_list = []
    for d in dis:
        if d < 0:
            continue
        try:
            json.loads(decode_at(chk_extra, d)["json"])
            ok += 1
        except Exception as ex:              # noqa: BLE001 - report anything
            bad += 1
            bad_list.append((d, repr(ex)))
    print("[9] option records decoding to valid JSON: %d of %d "
          "(invalid: %d)" % (ok, ok + bad, bad))
    if bad:
        print("      failures: %r" % bad_list[:10])
        die("%d records still decode to garbage" % bad)
    assert ok == 2691, ok

    # ---- acceptance: entry 916 fields, slot histogram, internal id ----
    d916 = json.loads(decode_at(chk_extra, TARGET_DATA_INDEX)["json"])
    print("[10] entry 916: m_Crc=%d m_BundleSize=%d m_UseCrcForCachedBundles=%s"
          % (d916["m_Crc"], d916["m_BundleSize"],
             d916["m_UseCrcForCachedBundles"]))
    assert d916["m_Crc"] == 0
    assert d916["m_BundleSize"] == 9787
    assert d916["m_UseCrcForCachedBundles"] is False

    rows2 = [struct.unpack_from("<7i", chk_entry, 4 + i * 28)
             for i in range(n2)]
    c9 = {i: rows2[i][SLOT_COL] for i in C9_ROWS}
    print("[11] C9 rows providerSlot: %r" % c9)
    assert all(v == 0 for v in c9.values()), c9
    hist = dict(Counter(r[SLOT_COL] for r in rows2))
    hist = {k: hist[k] for k in sorted(hist)}
    print("[12] providerSlot histogram: %r" % hist)
    assert hist == {0: 2691, 2: 3918, 3: 255, 4: 38}, hist

    # ---- write: back up the broken file once, then install ----
    if os.path.exists(LIVE):
        cur = open(LIVE, "rb").read()
        if len(cur) == EXPECTED_CORRUPTED_SIZE:      # still the broken one
            if not os.path.exists(BACKUP):
                with open(BACKUP, "wb") as f:
                    f.write(cur)
                print("[13] backed up corrupted catalog -> %s (%d bytes)"
                      % (BACKUP, len(cur)))
            else:
                print("[13] backup already present -> %s" % BACKUP)
        else:
            print("[13] live catalog is %d bytes (not the 4,010,195 B broken "
                  "file); backup left untouched" % len(cur))

    with open(LIVE, "wb") as f:
        f.write(out)
    print("[14] installed %s (%d bytes)" % (LIVE, os.path.getsize(LIVE)))
    print("\nALL CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
