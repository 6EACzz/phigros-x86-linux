#!/usr/bin/env python3
"""Generate guest/proxy/gen/out/opensles_iids.inc: the SL_IID_* interface-ID objects.

libOpenSLES.so exports 53 interface-ID *pointer* objects (see
gen/exports/libOpenSLES_exports.txt).  Their GUIDs must match the ones the
guest's own <SLES/OpenSLES.h> declares, because OpenSL ES compares interface IDs
by 16-byte value: the game hands GetInterface() a pointer and we compare its
target against our table.  A wrong GUID does not fail to link -- it silently
disables an interface.

GUID source (authoritative)
---------------------------
    gen/aosp_OpenSLES_IID.c   AOSP frameworks/wilhelm
                              "const struct SLInterfaceID_ SL_IID_array[MPH_MAX]"
                              (90 initializers, each preceded by a "// SL_IID_X"
                              or "// XA_IID_X" comment)
    gen/aosp_sl_iid.c         the same revision's
                              "const SLInterfaceID SL_IID_X = &SL_IID_array[MPH_X];"

This script parses the array into an ordered list of GUIDs, maps every exported
name onto an array index through the MPH_* token in aosp_sl_iid.c, and checks
that the two files agree.  The table is deliberately NOT copied from
../axrb/direct/guest/proxy/libOpenSLES.c, which has at least two wrong GUIDs
(SL_IID_ANDROIDBUFFERQUEUESOURCE and SL_IID_ANDROIDEFFECT).

What gets emitted
-----------------
struct SLInterfaceID_ is, per the NDK's <SLES/OpenSLES.h>:

    typedef const struct SLInterfaceID_ {
        SLuint32 time_low;
        SLuint16 time_mid;
        SLuint16 time_hi_and_version;
        SLuint16 clock_seq;
        SLuint8  node[6];
    } * SLInterfaceID;

The vendor library exports `const SLInterfaceID SL_IID_X`, i.e. one 8-byte
OBJECT symbol holding the address of a 16-byte struct.  So for each name:

    static const struct SLInterfaceID_ phx_iid_X_data = { ... };
    extern const struct SLInterfaceID_ *const SL_IID_X;
    const struct SLInterfaceID_ *const SL_IID_X = &phx_iid_X_data;

Three names shipped by the vendor library have no AOSP slot (see SYNTHETIC_*
below); they get stable, obviously-synthetic GUIDs.

The output is checked in -- the guest build does not run python.

Usage:  python3 guest/proxy/gen/gen_opensles_iids.py [--check]
        --check  verify the checked-in .inc is current; write nothing
"""

import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ARRAY_C = os.path.join(HERE, "aosp_OpenSLES_IID.c")
MAP_C = os.path.join(HERE, "aosp_sl_iid.c")
EXPORTS_TXT = os.path.join(HERE, "exports", "libOpenSLES_exports.txt")
OUT_DIR = os.path.join(HERE, "out")
OUT_INC = os.path.join(OUT_DIR, "opensles_iids.inc")

# AOSP's array carries one comment-only typo: "// SL_IID_ANDROIDSIMPLEBUFERQUEUE"
# (one F).  The MPH_ token and the exported symbol both spell it correctly.  The
# alias maps the correct spelling back to the spelling in the source file.
ARRAY_NAME_ALIASES = {"ANDROIDSIMPLEBUFFERQUEUE": "ANDROIDSIMPLEBUFERQUEUE"}

# One exported name differs from the name AOSP uses for the same array slot.
# The GUID is shared between the SL and OpenMAX AL spellings ("GUID and MPH
# shared by SL and XA" in aosp_OpenSLES_IID.c); aosp_sl_iid.c publishes it under
# the XA-ish short name, while <SLES/OpenSLES_Android.h> and the vendor library
# use the SL spelling the guest imports.
EXPORT_NAME_ALIASES = {"ANDROIDBUFFERQUEUESOURCE": "ANDROIDBUFFERQUEUE"}

# The three names only the vendor library exports.  <SLES/OpenSLES_Android.h>
# declares them, but AOSP's SL_IID_array has no slot for them, so there is no
# upstream value to copy: synthesise one.  time_low is 0x70687801/02/03 -- the
# "phx" marker plus a counter -- so the values are unique, stable across runs and
# obviously not Khronos/AOSP GUIDs.  Nothing outside this library compares them:
# the guest's only copy is the one defined here, and the interfaces they name
# are SL_RESULT_FEATURE_UNSUPPORTED stubs.
SYNTHETIC_NAMES = (
    "ANDROIDACOUSTICECHOCANCELLATION",
    "ANDROIDAUTOMATICGAINCONTROL",
    "ANDROIDNOISESUPPRESSION",
)

COMMENT_RE = re.compile(r"//\s*((?:SL|XA)_IID_[A-Za-z0-9_]+)")
ENTRY_RE = re.compile(
    r"\{\s*(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+)\s*,"
    r"\s*\{\s*((?:0x[0-9a-fA-F]+\s*,\s*){5}0x[0-9a-fA-F]+)\s*\}\s*\}"
)
MAP_RE = re.compile(
    r"SL_IID_([A-Za-z0-9_]+)\s*=\s*&SL_IID_array\[\s*MPH_([A-Za-z0-9_]+)\s*\]"
)
EXPECTED_ARRAY_ENTRIES = 90


def fail(message):
    sys.stderr.write("gen_opensles_iids.py: error: %s\n" % message)
    raise SystemExit(1)


def read(path):
    try:
        with open(path, "r", encoding="utf-8") as f:
            return f.read()
    except OSError as exc:
        fail("cannot read %s: %s" % (path, exc))


def parse_array(path):
    """[(index, name, (time_low, time_mid, time_hi, clock_seq, node[6]))]."""
    text = read(path)
    comments = [(m.start(), m.group(1)) for m in COMMENT_RE.finditer(text)]

    entries = []
    next_comment = 0
    name = None
    for match in ENTRY_RE.finditer(text):
        # Attach the nearest preceding comment.  That is the correct rule even
        # where AOSP has a comment with no initializer of its own (XA_IID_NULL,
        # "shared with OpenSL ES"): the entry after it belongs to the next
        # comment, which is closer.
        while next_comment < len(comments) and comments[next_comment][0] < match.start():
            name = comments[next_comment][1]
            next_comment += 1
        if name is None:
            fail("array entry %d in %s has no name comment" % (len(entries), path))
        time_low, time_mid, time_hi, clock_seq = (int(match.group(i), 16) for i in range(1, 5))
        node = [int(b, 16) for b in match.group(5).replace(" ", "").split(",")]
        entries.append((len(entries), name, (time_low, time_mid, time_hi, clock_seq, node)))
    return entries


def parse_map(path):
    """{exported suffix: MPH suffix} from aosp_sl_iid.c."""
    pairs = {}
    for symbol, mph in MAP_RE.findall(read(path)):
        pairs[symbol] = mph
    return pairs


def parse_exports(path):
    objects, functions = [], []
    for line in read(path).splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        kind, _, name = line.partition(" ")
        if kind == "OBJECT" and name.startswith("SL_IID_"):
            objects.append(name)
        elif kind == "FUNC":
            functions.append(name)
        else:
            fail("unexpected export line %r in %s" % (line, path))
    return objects, functions


def synthetic_guid(ordinal):
    """Stable, obviously-fake GUID: time_low 0x7068780N, node "phx" + counter."""
    return (0x70687800 + ordinal, 0x7068, 0x7878, ordinal,
            [0x70, 0x68, 0x78, 0x00, 0x00, ordinal])


def guid_fields(guid):
    time_low, time_mid, time_hi, clock_seq, node = guid
    return "0x%08xu, 0x%04xu, 0x%04xu, 0x%04xu, { %s }" % (
        time_low, time_mid, time_hi, clock_seq,
        ", ".join("0x%02xu" % b for b in node),
    )


def resolve(objects):
    """[(name, suffix, index|None, guid, is_synthetic)] in exports-file order."""
    entries = parse_array(ARRAY_C)
    if len(entries) != EXPECTED_ARRAY_ENTRIES:
        fail("%s has %d initializers, expected %d -- did the source change?"
             % (os.path.basename(ARRAY_C), len(entries), EXPECTED_ARRAY_ENTRIES))

    # name -> (array index, guid), OpenSL ES entries only.
    aosp = {}
    for index, name, guid in entries:
        if not name.startswith("SL_IID_"):
            continue  # XA_IID_* entries are not this library's
        suffix = name[len("SL_IID_"):]
        if suffix in aosp:
            fail("duplicate SL_IID_%s in the array" % suffix)
        aosp[suffix] = (index, guid)

    mapping = parse_map(MAP_C)
    resolved_aosp = {}
    for symbol, mph in mapping.items():
        key = mph if mph in aosp else ARRAY_NAME_ALIASES.get(mph)
        if key is None or key not in aosp:
            fail("aosp_sl_iid.c maps SL_IID_%s to MPH_%s, which has no array slot" % (symbol, mph))
        resolved_aosp[symbol] = aosp[key]

    out = []
    for name in objects:
        suffix = name[len("SL_IID_"):]
        if suffix in SYNTHETIC_NAMES:
            ordinal = SYNTHETIC_NAMES.index(suffix) + 1
            out.append((name, suffix, None, synthetic_guid(ordinal), True))
            continue
        key = suffix if suffix in resolved_aosp else EXPORT_NAME_ALIASES.get(suffix)
        if key is None or key not in resolved_aosp:
            fail("exported %s is neither in AOSP's array nor a synthetic name" % name)
        index, guid = resolved_aosp[key]
        out.append((name, suffix, index, guid, False))
    if len(out) != len(objects):
        fail("resolved %d of %d exported interface IDs" % (len(out), len(objects)))
    return out


def render(resolved, function_count, object_count):
    synthetic = [(n, g) for n, _, _, g, synth in resolved if synth]
    aosp_count = len(resolved) - len(synthetic)

    lines = [
        "/* GENERATED FILE -- do not edit by hand.",
        " *",
        " * Regenerate:  python3 guest/proxy/gen/gen_opensles_iids.py",
        " *",
        " * The %d SL_IID_* interface-ID objects libOpenSLES.so exports:" % len(resolved),
        " * %d GUIDs parsed out of AOSP frameworks/wilhelm, %d synthetic."
        % (aosp_count, len(synthetic)),
        " *   gen/aosp_OpenSLES_IID.c  const struct SLInterfaceID_ SL_IID_array[MPH_MAX]",
        " *   gen/aosp_sl_iid.c        const SLInterfaceID SL_IID_X = &SL_IID_array[MPH_X];",
        " * Each definition below names the array index it was taken from.",
        " *",
        " * struct SLInterfaceID_ is <SLES/OpenSLES.h>'s",
        " *   { SLuint32 time_low; SLuint16 time_mid; SLuint16 time_hi_and_version;",
        " *     SLuint16 clock_seq; SLuint8 node[6]; }",
        " * and the vendor library exports one 8-byte OBJECT symbol per interface: a",
        " * pointer to that struct, not the struct.  Hence the static storage plus the",
        " * exported pointer.",
        " */",
        "",
        "/*",
        " * The %d synthetic GUIDs below have no AOSP counterpart:" % len(synthetic),
    ]
    for name, _ in synthetic:
        lines.append(" *   %s" % name)
    lines += [
        " * <SLES/OpenSLES_Android.h> declares the names, AOSP's SL_IID_array has no",
        " * slot for them, and the vendor library exports them.  The values are",
        " * invented on purpose (time_low 0x70687801/02/03, the \"phx\" marker):",
        " * unique, stable and obviously fake.  Nothing outside this library compares",
        " * them -- the only copy in the guest is this one, and the interfaces they",
        " * name are SL_RESULT_FEATURE_UNSUPPORTED stubs.",
        " */",
        "",
    ]

    for name, suffix, index, guid, is_synth in resolved:
        if is_synth:
            lines.append("/* %s: synthetic GUID, see above. */" % name)
        else:
            lines.append("/* %s: AOSP SL_IID_array[%d]. */" % (name, index))
        lines.append("static const struct SLInterfaceID_ phx_iid_%s_data = { %s };"
                     % (suffix, guid_fields(guid)))
        lines.append("extern const struct SLInterfaceID_ *const %s;" % name)
        lines.append("const struct SLInterfaceID_ *const %s = &phx_iid_%s_data;"
                     % (name, suffix))
        lines.append("")

    lines.append("/* %d of the %d exports are functions, not interface IDs: slCreateEngine,"
                 % (function_count, object_count + function_count))
    lines.append(" * slQueryNumSupportedEngineInterfaces, slQuerySupportedEngineInterfaces. */")
    lines.append("")
    return "\n".join(lines)


def main(argv):
    check = "--check" in argv[1:]
    unknown = [a for a in argv[1:] if a != "--check"]
    if unknown:
        fail("unknown argument(s): %s" % " ".join(unknown))

    objects, functions = parse_exports(EXPORTS_TXT)
    resolved = resolve(objects)
    text = render(resolved, len(functions), len(objects))

    previous = None
    if os.path.exists(OUT_INC):
        with open(OUT_INC, "r", encoding="utf-8") as f:
            previous = f.read()
    current = previous == text

    if check:
        if not current:
            sys.stderr.write("gen_opensles_iids.py: %s is stale; rerun it\n" % OUT_INC)
            return 1
        print("opensles_iids.inc: current (%d interface IDs, %d functions)"
              % (len(resolved), len(functions)))
        return 0

    if not current:
        os.makedirs(OUT_DIR, exist_ok=True)
        with open(OUT_INC, "w", encoding="utf-8") as f:
            f.write(text)
    print("%s %s" % (OUT_INC, "written" if not current else "unchanged"))
    synthetic = [(n, g) for n, _, _, g, synth in resolved if synth]
    print("  %d interface-ID symbols: %d from AOSP, %d synthetic, %d function exports"
          % (len(resolved), len(resolved) - len(synthetic), len(synthetic), len(functions)))
    for name, guid in synthetic:
        print("  synthetic %-44s time_low 0x%08x (not comparable outside this library)"
              % (name, guid[0]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
