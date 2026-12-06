#!/usr/bin/env python3
"""Generate C stub definitions for a library's exported function list.

The vendor .so export tables name ~1200 functions; most of them exist only so the
guest linker can resolve them (AAsset/AActivityManager/ANpu/AMediaCodec...).  Rather
than hand-write those, this script asks clang for the exact prototype of every
exported name that the NDK headers declare, and emits a definition with a stub body
chosen from the return type.  Names the NDK does not declare get a documented
`int32_t name(void) { return -1; }` fallback.

Usage: gen_stubs.py <exports.txt> <out.c> [--handwritten <names.txt>] [--header <h>]...
"""
import argparse, os, re, subprocess, sys, tempfile

NDK = os.environ.get("ANDROID_NDK_HOME") or os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "..",
    "dl", "android-ndk-r27c")
NDK = os.path.abspath(NDK)
CC = os.path.join(NDK, "toolchains", "llvm", "prebuilt", "linux-x86_64", "bin", "clang")
SYSROOT = os.path.join(NDK, "toolchains", "llvm", "prebuilt", "linux-x86_64", "sysroot")

FUNC_DECL = re.compile(r"FunctionDecl\b.*?\b([A-Za-z_][A-Za-z0-9_]*) '(.+)'$")


def ast_types(headers):
    """name -> C type string ('ret (params)') for every function declared."""
    src = "".join("#include <%s>\n" % h for h in headers)
    with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
        f.write(src)
        path = f.name
    try:
        out = subprocess.run(
            [CC, "--target=aarch64-linux-android29", "--sysroot=" + SYSROOT,
             "-std=c11", "-Xclang", "-ast-dump", "-fsyntax-only", path],
            capture_output=True, text=True).stdout
    finally:
        os.unlink(path)
    types = {}
    for line in out.splitlines():
        m = FUNC_DECL.search(line)
        if m:
            types[m.group(1)] = m.group(2)
    return types


def split_ret(type_string):
    """'media_status_t (AMediaCodec *, const uint8_t *)' -> (ret, params).

    The return type can itself end in a pointer ('const char *(AAssetDir *)'), so
    the parameter list is the parenthesised group that starts right after a space
    or a star AND closes at the very end of the string.
    """
    if "(*" in type_string:  # a function-pointer return: not representable here
        return type_string, None
    for i, ch in enumerate(type_string):
        if ch != "(":
            continue
        if i == 0 or type_string[i - 1] not in " *":
            continue
        # does this group close at the end?
        depth = 0
        for j in range(i, len(type_string)):
            if type_string[j] == "(":
                depth += 1
            elif type_string[j] == ")":
                depth -= 1
                if depth == 0:
                    if j == len(type_string) - 1:
                        return type_string[:i].strip(), type_string[i + 1:j]
                    break
    return type_string, None



def name_params(params):
    """Turn 'AAssetManager *, const char *, int' into 'AAssetManager *a0, const char *a1, int a2'.

    clang prints *definition* parameter names, which C rejects (an unnamed parameter
    in a definition is a C23 extension), so every parameter gets a positional name.
    Function-pointer parameters ('void (*)(int)') get the name inside the inner
    parentheses.
    """
    if not params or not params.strip():
        return ""
    if params.strip() == "void":
        return "void"
    parts, depth, cur = [], 0, ""
    for ch in params:
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if cur.strip():
        parts.append(cur.strip())
    named = []
    for i, part in enumerate(parts):
        if "(*)" in part:
            named.append(part.replace("(*)", "(*a%d)" % i, 1))
        elif part.endswith("..."):
            named.append(part)
        elif "[" in part:  # array parameter
            named.append(part.replace("[", " a%d[" % i, 1))
        else:
            named.append("%s a%d" % (part, i))
    return ", ".join(named)


def param_names(params):
    """The bare names of name_params(), for the (void)aN casts in a stub body."""
    named = name_params(params)
    if not named or named == "void":
        return []
    out = []
    depth = 0
    cur = ""
    for ch in named:
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur)
            cur = ""
        else:
            cur += ch
    out.append(cur)
    names = []
    for seg in out:
        seg = seg.strip()
        m = re.search(r"\ba(\d+)\b", seg)
        if m:
            names.append("a" + m.group(1))
    return names


def body_for(ret, name):
    r = ret.strip()
    if r == "void":
        return "  (void)0;"
    if "(*" in r:
        return None  # function-pointer return: needs a hand-written body
    if r == "bool":
        return "  return false;"
    if "*" in r:
        return "  return NULL;"
    if r in ("media_status_t",):
        return "  return AMEDIA_ERROR_UNSUPPORTED;"
    if r in ("float", "double"):
        return "  return 0.0f;"
    if r.startswith("AAudio") or r.startswith("SLresult") or r.startswith("EGL"):
        return "  return 0;"
    return "  return -1;"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exports")
    ap.add_argument("out")
    ap.add_argument("--handwritten", default=None)
    ap.add_argument("--header", action="append", default=[])
    ap.add_argument("--banner", default="")
    args = ap.parse_args()

    names = []
    for line in open(args.exports):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        kind, _, name = line.partition(" ")
        if kind == "FUNC":
            names.append(name)

    hand = set()
    if args.handwritten and os.path.exists(args.handwritten):
        hand = {l.strip() for l in open(args.handwritten) if l.strip() and not l.startswith("#")}

    types = ast_types(args.header)

    typed, untyped, unrepresentable = [], [], []
    for n in names:
        if n in hand:
            continue
        t = types.get(n)
        if t is None:
            untyped.append(n)
            continue
        ret, params = split_ret(t)
        body = body_for(ret, n)
        if params is None or body is None:
            unrepresentable.append((n, t))
            continue
        typed.append((n, ret, params, body))

    with open(args.out, "w") as f:
        f.write("// GENERATED by guest/proxy/gen/gen_stubs.py -- do not edit.\n")
        f.write("//\n%s//\n" % ("// " + args.banner + "\n" if args.banner else ""))
        f.write("// Stub count: %d typed, %d untyped.  See the source file that implements the\n"
                "// real entry points next to this one.\n\n" % (len(typed), len(untyped)))
        for h in args.header:
            f.write("#include <%s>\n" % h)
        f.write('#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n\n')
        f.write("#ifndef AMEDIA_ERROR_UNSUPPORTED\n#define AMEDIA_ERROR_UNSUPPORTED (-1000)\n#endif\n\n")
        f.write("// ---------------------------------------------------------------------------\n")
        f.write("// Typed stubs: prototypes taken from the NDK headers, so the ABI is exact.\n")
        f.write("// ---------------------------------------------------------------------------\n")
        for n, ret, params, body in typed:
            names = param_names(params)
            casts = "".join("  (void)%s;\n" % p for p in names)
            f.write("%s %s(%s) {\n%s%s\n}\n\n" % (ret, n, name_params(params), casts, body))
        if untyped:
            f.write("// ---------------------------------------------------------------------------\n")
            f.write("// Untyped stubs: the NDK headers do not declare these (newer than API 29),\n")
            f.write("// so the signature is unknown.  A caller in the guest cannot be using them\n")
            f.write("// for anything that works here; -1 keeps the symbol resolvable.\n")
            f.write("// ---------------------------------------------------------------------------\n")
            for n in untyped:
                f.write("int32_t %s(void) { return -1; }\n" % n)
        if unrepresentable:
            f.write("\n// Function-pointer returns (hand-written in the main source):\n")
            for n, t in unrepresentable:
                f.write("//   %s : %s\n" % (n, t))
    print("%s: %d typed, %d untyped, %d unrepresentable, %d handwritten"
          % (args.out, len(typed), len(untyped), len(unrepresentable), len(hand)))


if __name__ == "__main__":
    main()
