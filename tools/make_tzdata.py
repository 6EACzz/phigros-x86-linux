#!/usr/bin/env python3
"""Build an Android "tzdata" packed file from the host's zoneinfo directory.

The guest's bionic does not read a zoneinfo *directory*: it looks for a single
packed file and gives up otherwise, which is where

    __bionic_open_tzdata: couldn't find any tzdata when looking for GMT!

comes from.  It searches exactly two paths (read out of the guest libc.so):

    /apex/com.android.tzdata/etc/tz/tzdata
    /system/usr/share/zoneinfo/tzdata

and the format is the one libcore's ZoneInfoDB.java defines, which Go's
src/time/zoneinfo_android.go implements and which is therefore known to work on
real devices:

    header (24 bytes)
        byte[12]  "tzdata" + 5 version chars + NUL   (byte 11 must be NUL)
        int32 BE  index_offset
        int32 BE  data_offset
        int32 BE  final_offset        (end of file; bionic and Go both ignore it)

    index at index_offset, 52 bytes per entry, sorted by name
        byte[40]  zone name, NUL padded
        int32 BE  offset   relative to data_offset
        int32 BE  length   of the raw TZif blob
        int32 BE  unused

    data at data_offset
        the raw TZif bytes of each zone, concatenated

Name length is capped at 40 bytes; longer names are skipped because a truncated
name would silently shadow a different zone.

Usage:
    make_tzdata.py [SOURCE_ZONEINFO_DIR] [OUTPUT_FILE]

Defaults to /usr/share/zoneinfo and ./tzdata.
"""

import os
import struct
import sys

MAGIC = b"tzdata"
VERSION_LEN = 5
NAME_LEN = 40
ENTRY_LEN = NAME_LEN + 3 * 4
HEADER_LEN = 12 + 3 * 4
TZIF_MAGIC = b"TZif"

# Subdirectories that only duplicate the canonical zones under different names.
# Including them would double the file size and add names no caller asks for.
SKIP_DIRS = ("posix", "right")


def collect(source):
    """Yields (zone_name, absolute_path) for every TZif file under source."""
    out = []
    for root, dirs, files in os.walk(source):
        rel = os.path.relpath(root, source)
        if rel != ".":
            # Do not descend into the duplicate trees.
            dirs[:] = [d for d in dirs if d not in SKIP_DIRS]
            if rel.split(os.sep)[0] in SKIP_DIRS:
                continue
        for name in files:
            path = os.path.join(root, name)
            zone = os.path.relpath(path, source).replace(os.sep, "/")
            if len(zone.encode()) > NAME_LEN:
                # Cannot be represented; a truncated name would alias another
                # zone, so drop it instead.
                continue
            try:
                with open(path, "rb") as fh:
                    if fh.read(4) != TZIF_MAGIC:
                        continue
            except OSError:
                continue
            out.append((zone, path))
    out.sort()
    return out


def build(source, version):
    zones = collect(source)
    if not zones:
        raise SystemExit("no TZif files found under %s" % source)

    blobs = []
    for zone, path in zones:
        with open(path, "rb") as fh:
            blobs.append(fh.read())

    index_offset = HEADER_LEN
    index_size = len(zones) * ENTRY_LEN
    data_offset = index_offset + index_size

    index = bytearray()
    data = bytearray()
    for (zone, _), blob in zip(zones, blobs):
        name = zone.encode()
        index += name + b"\0" * (NAME_LEN - len(name))
        index += struct.pack(">iii", len(data), len(blob), 0)
        data += blob

    final_offset = data_offset + len(data)
    version_bytes = version.encode()[:VERSION_LEN].ljust(VERSION_LEN, b"0")
    header = MAGIC + version_bytes + b"\0"
    header += struct.pack(">iii", index_offset, data_offset, final_offset)
    assert len(header) == HEADER_LEN, len(header)
    return header + bytes(index) + bytes(data), zones


def main(argv):
    source = argv[1] if len(argv) > 1 else "/usr/share/zoneinfo"
    output = argv[2] if len(argv) > 2 else "tzdata"
    version = os.environ.get("PHX_TZDATA_VERSION", "2024a")

    blob, zones = build(source, version)
    os.makedirs(os.path.dirname(os.path.abspath(output)), exist_ok=True)
    with open(output, "wb") as fh:
        fh.write(blob)
    os.chmod(output, 0o644)

    # Read the file back through the same offsets a reader would use, so a
    # layout mistake fails here rather than as a silent lookup miss in the game.
    with open(output, "rb") as fh:
        head = fh.read(HEADER_LEN)
        magic = head[:6]
        assert magic == MAGIC, magic
        assert head[11] == 0, head[11]
        index_off, data_off, final_off = struct.unpack(">iii", head[12:])
        assert index_off == HEADER_LEN, index_off
        count = (data_off - index_off) // ENTRY_LEN
        fh.seek(index_off)
        table = fh.read(data_off - index_off)
        for probe in ("GMT", "posixrules", "Asia/Shanghai", "UTC"):
            found = False
            for i in range(count):
                entry = table[i * ENTRY_LEN:(i + 1) * ENTRY_LEN]
                name = entry[:NAME_LEN].split(b"\0", 1)[0].decode()
                if name != probe:
                    continue
                off, size, _ = struct.unpack(">iii", entry[NAME_LEN:])
                fh.seek(data_off + off)
                if fh.read(4) != TZIF_MAGIC:
                    raise SystemExit("entry %s does not point at TZif data" % probe)
                found = True
                break
            if not found:
                raise SystemExit("zone %s missing from the generated index" % probe)

    sys.stderr.write("wrote %s: %d zones, %d bytes, version %s\n"
                     % (output, len(zones), len(blob), version))


if __name__ == "__main__":
    main(sys.argv)
