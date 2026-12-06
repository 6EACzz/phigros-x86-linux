#!/usr/bin/env python3
"""Generate the guest<->host GL/EGL bridge from the Khronos registries.

Inputs (downloaded and cached automatically; override with --gl-xml/--egl-xml):
  gl.xml   https://raw.githubusercontent.com/KhronosGroup/OpenGL-Registry/main/xml/gl.xml
  egl.xml  https://raw.githubusercontent.com/KhronosGroup/EGL-Registry/main/api/egl.xml

Outputs.  Everything is deterministic: running the generator twice produces
byte-identical files, so `--check` can be used from CI or a build step.

  guest/proxy/gl/gl_types.h          self-contained GL/EGL types (C)
  guest/proxy/gl/gles_proxy.c        arm64 hostcall stub per GL entry point
  guest/proxy/gl/egl_proxy.c         arm64 hostcall stub per EGL entry point,
                                     plus eglGetProcAddress and the
                                     ANativeWindow token vocabulary
  host/platform/gl_api_types.h       the same types + PFN typedefs (host)
  host/platform/gl_dispatch.h        H_<name>() declarations
  host/platform/gl_symbols.inc       X-macro list of entry points
  host/platform/gl_dispatch.cpp      dlsym table + typed unmarshalling

----------------------------------------------------------------------------
Wire format
----------------------------------------------------------------------------
Guest -> host is always `svc #3` with x17 = address of the NUL-terminated entry
point name (docs/DESIGN.md invariant 4, docs/HOSTCALL_ABI.md).  Arguments follow
AAPCS64, which is what the guest's C caller already did, so the guest stub
forwards the argument registers untouched:

    integer / pointer argument N -> xN   (N = 0..7)
    float / double argument    N -> vN   (N = 0..7)

A function whose argument list does not fit that file (more than 8 integer or
more than 8 floating-point parameters -- 34 of the entry points, all of them
desktop-GL extensions nobody in Phigros calls) uses the packed form instead:
the guest wrapper builds a uint64_t[] of the argument bit patterns in its own
frame and calls `phx_packed_hostcall`, which passes x0 = &array, x1 = count in
x0/x1 with the name still in x17.

Return values come back in x0 (integers, pointers, enums) or in v0 (float,
double), exactly where the guest caller expects them.  The hostcall registry
copies x0..x7 and v0..v7 back into the guest CpuContext, so a stub is just
`adr x17,1f; svc #3; ret`.

Pointers are passed through verbatim: the address space is identity-mapped, so
a guest pointer is a host pointer (DESIGN.md invariant 1).
"""

from __future__ import annotations

import argparse
import re
import os
import sys
import urllib.request
import xml.etree.ElementTree as ET

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
CACHE = os.path.join(os.path.dirname(REPO), ".deps", "reg")

GL_XML_URL = "https://raw.githubusercontent.com/KhronosGroup/OpenGL-Registry/main/xml/gl.xml"
EGL_XML_URL = "https://raw.githubusercontent.com/KhronosGroup/EGL-Registry/main/api/egl.xml"

GLES_FEATURES = ("GL_ES_VERSION_2_0", "GL_ES_VERSION_3_0",
                 "GL_ES_VERSION_3_1", "GL_ES_VERSION_3_2")
EGL_FEATURES = ("EGL_VERSION_1_0", "EGL_VERSION_1_1", "EGL_VERSION_1_2",
                "EGL_VERSION_1_3", "EGL_VERSION_1_4", "EGL_VERSION_1_5")

MAX_INT_REGS = 8
MAX_FP_REGS = 8

# --- type classes ----------------------------------------------------------

U32, S32, U16, S16, U8, S8, U64, S64, PTR, F32, F64, VOID = (
    "u32", "s32", "u16", "s16", "u8", "s8", "u64", "s64", "ptr", "f32", "f64", "void")

CLASS_OF = {
    # GL
    "void": VOID,
    "GLenum": U32, "GLbitfield": U32, "GLuint": U32,
    "GLint": S32, "GLsizei": S32, "GLfixed": S32, "GLclampx": S32,
    "GLboolean": U8, "GLubyte": U8, "GLbyte": S8, "GLchar": S8,
    "GLshort": S16, "GLushort": U16,
    "GLintptr": S64, "GLsizeiptr": S64, "GLintptrARB": S64, "GLsizeiptrARB": S64,
    "GLint64": S64, "GLint64EXT": S64, "GLuint64": U64, "GLuint64EXT": U64,
    "GLsync": PTR, "GLeglImageOES": PTR, "GLeglClientBufferEXT": PTR,
    "GLDEBUGPROC": PTR, "GLDEBUGPROCKHR": PTR, "GLDEBUGPROCAMD": PTR,
    "GLVULKANPROCNV": PTR,
    "GLfloat": F32, "GLclampf": F32, "GLdouble": F64, "GLclampd": F64,
    # EGL
    "EGLBoolean": U32, "EGLenum": U32, "EGLint": S32,
    "EGLAttrib": S64, "EGLAttribKHR": S64,
    "EGLTime": U64, "EGLTimeKHR": U64, "EGLTimeNV": U64,
    "EGLuint64NV": U64, "EGLuint64KHR": U64,
    "EGLnsecsANDROID": S64, "EGLsizeiANDROID": S64,
    "EGLNativeFileDescriptorKHR": S32,
    "EGLDisplay": PTR, "EGLConfig": PTR, "EGLContext": PTR, "EGLSurface": PTR,
    "EGLImage": PTR, "EGLImageKHR": PTR, "EGLSync": PTR, "EGLSyncKHR": PTR,
    "EGLSyncNV": PTR, "EGLStreamKHR": PTR, "EGLDeviceEXT": PTR,
    "EGLLabelKHR": PTR, "EGLObjectKHR": PTR, "EGLOutputLayerEXT": PTR,
    "EGLOutputPortEXT": PTR, "EGLClientBuffer": PTR,
    "EGLNativeDisplayType": PTR, "EGLNativePixmapType": PTR,
    "EGLNativeWindowType": PTR,
    "EGLSetBlobFuncANDROID": PTR, "EGLGetBlobFuncANDROID": PTR,
    "EGLDEBUGPROCKHR": PTR,
}

FP_CLASSES = (F32, F64)

# The EGL window-surface creators take the guest's ANativeWindow token.  The
# registry names the parameter `win` (EGLNativeWindowType) or `native_window`
# (the platform variants take `void*`), so the translation is keyed on the
# name rather than the type.
WINDOW_PARAM_NAMES = ("win", "native_window")

# Host post-processing the guest cannot do itself, keyed on entry-point name.
# Each snippet runs on the result `r` right after the driver call, before the
# result is written back to x[0]:
#   * eglGetDisplay(EGL_DEFAULT_DISPLAY) cannot be initialised on a Wayland-only
#     machine (eglInitialize then fails with EGL_NOT_INITIALIZED and every
#     following call fails with 0x3001), yet that is exactly what Android guests
#     ask for.  RemapDefaultDisplay() swaps in an explicit platform display on
#     the window layer's wl_display; see host/platform/gles_host.cpp.
POST_PROCESS = {
    "eglGetDisplay": "r = phx::glhost::RemapDefaultDisplay(r, native_display);",
}

BANNER = """/* Generated by tools/gen_gl_bridge.py from the Khronos registries.
 * DO NOT EDIT -- re-run the generator instead (idempotent):
 *
 *     python3 tools/gen_gl_bridge.py
 *
 *   gl.xml   %s
 *   egl.xml  %s
 */
""" % (GL_XML_URL, EGL_XML_URL)


# ---------------------------------------------------------------------------
# Registry parsing


def text_of(element) -> str:
    return "" if element is None else "".join(element.itertext()).strip()


def norm_ws(value: str) -> str:
    import re
    return re.sub(r"\s+", " ", value).strip()


class Param:
    __slots__ = ("name", "decl", "type", "cls")

    def __init__(self, name: str, decl: str, type_name: str):
        self.name = name
        self.decl = decl
        self.type = type_name
        cls = PTR if "*" in decl else CLASS_OF.get(type_name, PTR)
        self.cls = PTR if cls == VOID else cls

    @property
    def is_fp(self) -> bool:
        return self.cls in FP_CLASSES

    def declaration(self) -> str:
        return f"{self.decl} {self.name}"


class Function:
    __slots__ = ("name", "ret_decl", "ret_type", "ret_cls", "params")

    def __init__(self, name, ret_decl, ret_type, ret_cls, params):
        self.name = name
        self.ret_decl = ret_decl
        self.ret_type = ret_type
        self.ret_cls = ret_cls
        self.params = params

    @property
    def int_params(self):
        return [p for p in self.params if not p.is_fp]

    @property
    def fp_params(self):
        return [p for p in self.params if p.is_fp]

    @property
    def packed(self) -> bool:
        return (len(self.int_params) > MAX_INT_REGS
                or len(self.fp_params) > MAX_FP_REGS)

    @property
    def ret_is_void(self) -> bool:
        return self.ret_cls == VOID

    @property
    def needs_window_translation(self) -> bool:
        return self.name in ("eglCreateWindowSurface",
                             "eglCreatePlatformWindowSurface",
                             "eglCreatePlatformWindowSurfaceEXT")

    @property
    def returns_string(self) -> bool:
        return self.name in ("glGetString", "glGetStringi", "eglQueryString")

    def signature(self) -> str:
        args = ", ".join(p.declaration() for p in self.params) or "void"
        return f"{self.ret_decl} {self.name}({args})".strip()

    def slot_map(self):
        positions = {}
        for n, i in enumerate(i for i, p in enumerate(self.params) if not p.is_fp):
            positions[i] = ("x", n)
        for n, i in enumerate(i for i, p in enumerate(self.params) if p.is_fp):
            positions[i] = ("v", n)
        return positions


def parse_params(command) -> list:
    params = []
    for element in command.findall("param"):
        name = text_of(element.find("name"))
        ptype = text_of(element.find("ptype"))
        decl = norm_ws(text_of(element))
        if name and decl.endswith(name):
            decl = decl[: -len(name)].strip()
        params.append(Param(name, decl, ptype or "void"))
    return params


def parse_registry(path: str, url: str):
    if not os.path.exists(path):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        sys.stderr.write(f"gen_gl_bridge: downloading {url}\n")
        urllib.request.urlretrieve(url, path)
    return ET.parse(path).getroot()


def select_functions(root, features, extension_keys, sort_key=None) -> list:
    by_name = {}
    for command in root.findall("commands/command"):
        name = text_of(command.find("proto").find("name"))
        if name:
            by_name[name] = command

    selected = set()
    for feature in root.findall("feature"):
        if feature.get("name") in features:
            for require in feature.findall("require"):
                for cmd in require.findall("command"):
                    selected.add(cmd.get("name"))
    for extension in root.findall("extensions/extension"):
        keys = (extension.get("supported") or "").split("|")
        if any(k in extension_keys for k in keys):
            for require in extension.findall("require"):
                for cmd in require.findall("command"):
                    selected.add(cmd.get("name"))

    functions = []
    for name in sorted(selected):
        command = by_name.get(name)
        if command is None:
            continue
        proto = command.find("proto")
        ret_type = text_of(proto.find("ptype")) or "void"
        ret_decl = norm_ws(text_of(proto))
        if ret_decl.endswith(name):
            ret_decl = ret_decl[: -len(name)].strip()
        # The registry spells pointer returns two ways: `const GLubyte *glGetString`
        # (a single <ptype> covering the whole declaration) and
        # `const char *<name>eglQueryString</name>` (no <ptype> at all, the base
        # type lives inline in the <proto> text).  Deriving the class from the
        # <ptype> alone therefore classifies every inline-pointer return as
        # `void`, and the generated dispatcher then swallows the result -- the
        # guest reads 0 from eglQueryString / glMapBufferRange / GLES1's
        # glMapBufferOES.  Fall back to the declaration text: a `*` means a
        # pointer return (every pointer return in gl.xml and egl.xml is
        # AAPCS64 "pointer" class regardless of pointee size).
        if ret_type == "void" and "*" in ret_decl:
            ret_type = ret_decl.replace("*", " ").strip()
            ret_cls = PTR
        else:
            ret_cls = CLASS_OF.get(ret_type, PTR if ret_type != "void" else VOID)
        functions.append(Function(name, ret_decl or "void", ret_type, ret_cls,
                                  parse_params(command)))
    functions.sort(key=sort_key or (lambda f: f.name))
    return functions


# ---------------------------------------------------------------------------
# Shared C type header


TYPES_HEADER = """#ifndef PHX_GL_TYPES_H
#define PHX_GL_TYPES_H
/* Self-contained GL / EGL types.
 *
 * No platform header is included on purpose: the very same declarations are
 * compiled for Android arm64 (guest proxy) and for x86_64 Linux (host
 * dispatcher), so the two ends of the bridge cannot disagree about a type.
 * The declarations mirror the Khronos registries (gl.xml / egl.xml `types`
 * section) and the NDK headers, minus the extensions the registries no longer
 * carry. */

#include <stddef.h>
#include <stdint.h>

typedef unsigned int   GLenum;
typedef unsigned char  GLboolean;
typedef unsigned int   GLbitfield;
typedef signed char    GLbyte;
typedef unsigned char  GLubyte;
typedef short          GLshort;
typedef unsigned short GLushort;
typedef int            GLint;
typedef unsigned int   GLuint;
typedef int            GLsizei;
typedef float          GLfloat;
typedef float          GLclampf;
typedef double         GLdouble;
typedef double         GLclampd;
typedef int32_t        GLfixed;
typedef int32_t        GLclampx;
typedef char           GLchar;
typedef intptr_t       GLintptr;
typedef intptr_t       GLsizeiptr;
typedef int64_t        GLint64;
typedef uint64_t       GLuint64;
typedef int64_t        GLint64EXT;
typedef uint64_t       GLuint64EXT;
typedef intptr_t       GLintptrARB;
typedef intptr_t       GLsizeiptrARB;
typedef struct __GLsync *GLsync;
typedef void          *GLeglImageOES;
typedef void          *GLeglClientBufferEXT;
typedef void          (*GLDEBUGPROC)(GLenum source, GLenum type, GLuint id,
                                     GLenum severity, GLsizei length,
                                     const GLchar *message, const void *userParam);
typedef GLDEBUGPROC     GLDEBUGPROCKHR;
typedef void          (*GLDEBUGPROCAMD)(GLuint id, GLenum category,
                                        GLenum severity, GLsizei length,
                                        const GLchar *message, void *userParam);
typedef void          (*GLVULKANPROCNV)(void);

typedef unsigned int   EGLBoolean;
typedef unsigned int   EGLenum;
typedef int32_t        EGLint;
typedef intptr_t       EGLAttrib;
typedef intptr_t       EGLAttribKHR;
typedef uint64_t       EGLTime;
typedef uint64_t       EGLTimeKHR;
typedef uint64_t       EGLTimeNV;
typedef uint64_t       EGLuint64NV;
typedef uint64_t       EGLuint64KHR;
typedef int64_t        EGLnsecsANDROID;
typedef intptr_t       EGLsizeiANDROID;
typedef int            EGLNativeFileDescriptorKHR;
typedef void          *EGLDisplay;
typedef void          *EGLConfig;
typedef void          *EGLContext;
typedef void          *EGLSurface;
typedef void          *EGLImage;
typedef void          *EGLImageKHR;
typedef void          *EGLSync;
typedef void          *EGLSyncKHR;
typedef void          *EGLSyncNV;
typedef void          *EGLStreamKHR;
typedef void          *EGLDeviceEXT;
typedef void          *EGLLabelKHR;
typedef void          *EGLObjectKHR;
typedef void          *EGLOutputLayerEXT;
typedef void          *EGLOutputPortEXT;
typedef void          *EGLClientBuffer;
typedef void          *EGLNativeDisplayType;
typedef void          *EGLNativePixmapType;
typedef void          *EGLNativeWindowType;
typedef void          (*EGLSetBlobFuncANDROID)(const void *key, EGLsizeiANDROID keySize,
                                               const void *value, EGLsizeiANDROID valueSize);
typedef EGLsizeiANDROID (*EGLGetBlobFuncANDROID)(const void *key, EGLsizeiANDROID keySize,
                                                 void *value, EGLsizeiANDROID valueSize);
typedef void          (*__eglMustCastToProperFunctionPointerType)(void);
typedef void          (*EGLDEBUGPROCKHR)(EGLenum error, const char *command,
                                         EGLint messageType, EGLLabelKHR threadLabel,
                                         EGLLabelKHR objectLabel, const char *message);

#ifndef GL_TRUE
#define GL_TRUE 1
#define GL_FALSE 0
#endif

#define PHX_GL_ENTRYPOINT_COUNT %(gl_count)d
#define PHX_EGL_ENTRYPOINT_COUNT %(egl_count)d

/* Guest-side handle for a host window: libandroid hands out
 * PHX_WINDOW_TOKEN_BASE | host_window_id and libEGL hands the value back to
 * the host unchanged (see phx::glhost::TranslateNativeWindow). */
#define PHX_WINDOW_TOKEN_BASE 0x50000000u
#define PHX_WINDOW_TOKEN_ID(token) \\
  ((uint32_t)(token) & ~PHX_WINDOW_TOKEN_BASE)
#define PHX_WINDOW_TOKEN(id) (PHX_WINDOW_TOKEN_BASE | (uint32_t)(id))
"""


def collect_enums(root):
    """Registry <enums>/<enum> -> {name: raw value text}.

    The constants are emitted as #define so the guest and the host agree on the
    numeric values without either platform's GL/EGL headers, and so callers can
    write EGL_NO_DISPLAY instead of a literal 0.  EGL's sentinel values are
    spelled EGL_CAST(T,0) in the registry, so EGL_CAST is emitted too."""
    names = {}
    for enums in root.findall("enums"):
        for enum in enums.findall("enum"):
            name = enum.get("name")
            value = enum.get("value")
            if not name or not value:
                continue
            if value.startswith("EGL_CAST("):
                names.setdefault(name, value)
                continue
            try:
                parsed = int(value, 0)
            except ValueError:
                continue
            if parsed < 0:
                names.setdefault(name, str(parsed))
            elif parsed <= 0xFFFFFFFFFFFFFFFF:
                names.setdefault(name, hex(parsed))
    return names


def render_enum_defines(gl_enums, egl_enums) -> str:
    out = ["\n/* ---- GL/EGL constants (from the registries) ---- */",
           "#ifndef EGL_CAST",
           "#define EGL_CAST(type, value) ((type)(value))",
           "#endif"]
    for name in sorted(gl_enums):
        out.append(f"#ifndef {name}\n#define {name} {gl_enums[name]}\n#endif")
    for name in sorted(egl_enums):
        out.append(f"#ifndef {name}\n#define {name} {egl_enums[name]}\n#endif")
    return "\n".join(out) + "\n"


def render_types_header(gl_funcs, egl_funcs, host: bool, gl_enums=None, egl_enums=None) -> str:
    body = TYPES_HEADER % {"gl_count": len(gl_funcs), "egl_count": len(egl_funcs)}
    parts = [BANNER, body]
    if gl_enums is not None or egl_enums is not None:
        parts.append(render_enum_defines(gl_enums or {}, egl_enums or {}))
    if host:
        parts.append("/* ---- real function pointer types (host only) ---- */")
        for fn in gl_funcs + egl_funcs:
            args = ", ".join(p.declaration() for p in fn.params) or "void"
            parts.append(f"typedef {fn.ret_decl} (*PFN_{fn.name})({args});")
    parts.append("\n#endif /* PHX_GL_TYPES_H */\n")
    return "\n".join(parts)


# ---------------------------------------------------------------------------
# Guest side

GUEST_PRELUDE = """
/* Bit-pattern helpers.  A float argument occupies the low 32 bits of a
 * uint64_t slot, a double all 64. */
__attribute__((unused)) static uint64_t phx_f32_bits(float v) {
  uint32_t bits;
  __builtin_memcpy(&bits, &v, sizeof bits);
  return (uint64_t)bits;
}
__attribute__((unused)) static uint64_t phx_f64_bits(double v) {
  uint64_t bits;
  __builtin_memcpy(&bits, &v, sizeof bits);
  return bits;
}
__attribute__((unused)) static float phx_f32_from_bits(uint64_t bits) {
  uint32_t narrow = (uint32_t)bits;
  float v;
  __builtin_memcpy(&v, &narrow, sizeof v);
  return v;
}
__attribute__((unused)) static double phx_f64_from_bits(uint64_t bits) {
  double v;
  __builtin_memcpy(&v, &bits, sizeof v);
  return v;
}

/* Packed hostcall, used by the entry points whose argument list overflows the
 * ABI register file: x0 = uint64_t[] of argument bit patterns, x1 = count,
 * x17 = entry point name. */
__attribute__((naked, noinline, used))
static uint64_t phx_packed_hostcall(const char *name, const uint64_t *args,
                                    unsigned count) {
  /* A naked function body must be pure asm: a C statement that even reads a
   * parameter is rejected with "non-ASM statement in naked function is not
   * supported".  The moves below therefore do the whole job, and the named
   * parameters only exist to document the ABI (and to satisfy clang, which
   * requires the prototype to name them). */
  __asm__ volatile("mov x17, x0\\n"
                   "mov x0, x1\\n"
                   "mov x1, x2\\n"
                   "svc #3\\n"
                   "ret\\n");
}
"""


def guest_stub(fn: Function) -> str:
    out = [f"/* {fn.signature()} */"]
    params = ", ".join(p.declaration() for p in fn.params) or "void"
    if fn.packed:
        if fn.ret_is_void:
            ret = "void"
        else:
            ret = fn.ret_decl
        out.append(f'__attribute__((visibility("default")))\n{ret} {fn.name}({params})\n{{')
        out.append(f"  uint64_t a[{max(len(fn.params), 1)}];")
        for i, p in enumerate(fn.params):
            if p.cls == F32:
                value = f"phx_f32_bits({p.name})"
            elif p.cls == F64:
                value = f"phx_f64_bits({p.name})"
            else:
                value = f"(uint64_t)(uintptr_t){p.name}"
            out.append(f"  a[{i}] = {value};")
        call = f'phx_packed_hostcall("{fn.name}", a, {len(fn.params)})'
        if fn.ret_is_void:
            out.append(f"  (void){call};")
        elif fn.ret_cls == F32:
            out.append(f"  return phx_f32_from_bits({call});")
        elif fn.ret_cls == F64:
            out.append(f"  return phx_f64_from_bits({call});")
        else:
            out.append(f"  return ({fn.ret_decl})(uintptr_t){call};")
        out.append("}")
    else:
        out.append(f'__attribute__((naked, noinline, used, visibility("default")))\n'
                   f'{fn.ret_decl} {fn.name}({params})\n{{')
        out.append('  __asm__ volatile("adr x17, 1f\\n"')
        out.append('                   "svc #3\\n"')
        out.append('                   "ret\\n"')
        out.append(f'                   "1: .asciz \\"{fn.name}\\"\\n");')
        out.append("}")
    return "\n".join(out) + "\n"


def render_gles_proxy(gl_funcs) -> str:
    parts = [BANNER, """/* Guest-side libGLESv2.so: one arm64 hostcall stub per GL entry point.
 *
 * Each body is exactly
 *
 *     adr x17, 1f        ; x17 -> the entry point name
 *     svc #3             ; host call
 *     ret
 * 1:  .asciz "glFoo"
 *
 * with the caller's x0..x7 / v0..v7 forwarded untouched, so the guest's own
 * AAPCS64 call is the wire format.  `naked` keeps the compiler from emitting a
 * prologue (and from clobbering the argument registers on the way in); the
 * hostcall returns its result in x0 / v0 where the caller expects it.
 *
 * Build:
 *   $NDK/clang --target=aarch64-linux-android29 -fPIC -O2 -shared \\
 *       -o libGLESv2.so gles_proxy.c
 */
#include "gl_types.h"
""", GUEST_PRELUDE]
    parts.append(f"/* ---- {len(gl_funcs)} GL entry points ---- */\n")
    for fn in gl_funcs:
        parts.append(guest_stub(fn))
    return "\n".join(parts)


def forward_struct_decls(funcs) -> str:
    """Every `struct X *` parameter whose X is not one of our own typedefs needs
    a forward declaration, otherwise clang warns that the declaration "will not
    be visible outside of this function" (the registry names platform types such
    as struct wl_display, struct AHardwareBuffer and several vendor structs, and
    we deliberately do not include any platform header)."""
    ours = set()
    for fn in funcs:
        for p in fn.params:
            ours.add(p.type)
    names = []
    for fn in funcs:
        for p in fn.params + [Param("ret", fn.ret_decl, fn.ret_type)]:
            for token in re.findall(r"struct\s+([A-Za-z_][A-Za-z0-9_]*)", p.decl):
                if token not in names:
                    names.append(token)
    if not names:
        return ""
    lines = ["/* Opaque platform structs the registries mention. */"]
    lines += [f"struct {name};" for name in sorted(names)]
    return "\n".join(lines) + "\n"


def render_egl_proxy(egl_funcs, gl_funcs) -> str:
    parts = [BANNER, forward_struct_decls(egl_funcs), """/* Guest-side libEGL.so.
 *
 * Two kinds of code:
 *
 *  1. one arm64 hostcall stub per EGL 1.0..1.5 / EGL-extension entry point,
 *     identical in shape to the GL proxy (see gles_proxy.c);
 *
 *  2. eglGetProcAddress, which must not be a hostcall: the guest is going to
 *     *branch* to the address it returns, so the address has to point at guest
 *     code.  It resolves against the stubs exported by libGLESv2.so through
 *     weak references -- when libGLESv2 is loaded (which it always is, the game
 *     links it) the lookup succeeds, and when it is not the caller gets NULL,
 *     exactly like a driver that does not implement the extension.
 *
 * NATIVE WINDOWS.  Guest libandroid hands out ANativeWindow values as opaque
 * tokens PHX_WINDOW_TOKEN_BASE | host_window_id (phx.window.create returns the
 * id).  The guest never dereferences a token; eglCreateWindowSurface forwards
 * it unchanged and the host turns it back into the real wl_egl_window-backed
 * EGLNativeWindowType in phx::glhost::TranslateNativeWindow().  A value of 0
 * stays 0 (surfaceless) and a real host pointer (host-side callers such as
 * gl_smoke) passes through untouched, so the same library serves both.
 *
 * Build:
 *   $NDK/clang --target=aarch64-linux-android29 -fPIC -O2 -shared \\
 *       -o libEGL.so egl_proxy.c
 */
#include "gl_types.h"
""", GUEST_PRELUDE]

    parts.append("""/* --------------------------------------------------------------------- */
/* eglGetProcAddress                                                     */

/* Stubs exported by libGLESv2.so.  They really have GL signatures; the
 * declaration here only exists so the address can be taken, and it is weak so
 * a process that loaded libEGL without libGLESv2 still links. */
""")
    for fn in gl_funcs:
        parts.append(f'extern void {fn.name}(void) __attribute__((weak));')
    parts.append("""
struct phx_guest_pfn_table { const char *name; void (*fn)(void); };

static const struct phx_guest_pfn_table phx_proc_table[] = {""")
    for fn in gl_funcs:
        parts.append(f'  {{ "{fn.name}", (void (*)(void))&{fn.name} }},')
    parts.append("""};

__attribute__((visibility("default")))
void (*eglGetProcAddress(const char *name))(void) {
  if (!name) return 0;
  for (unsigned i = 0; i < sizeof phx_proc_table / sizeof phx_proc_table[0]; ++i) {
    const char *a = phx_proc_table[i].name;
    const char *b = name;
    while (*a && *a == *b) { ++a; ++b; }
    if (*a == *b && phx_proc_table[i].fn != 0) return phx_proc_table[i].fn;
  }
  return 0;
}
""")
    parts.append(f"/* ---- {len(egl_funcs)} EGL entry points ---- */\n")
    for fn in egl_funcs:
        if fn.name == "eglGetProcAddress":
            continue
        parts.append(guest_stub(fn))
    return "\n".join(parts)


# ---------------------------------------------------------------------------
# Host side

HOST_PRELUDE = """
#include "gl_api_types.h"

#include <dlfcn.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "phx/hostcall.h"
#include "phx/runtime.h"

namespace phx {
namespace glhost {

/* Provided by gles_host.cpp. */
void* EglLibrary();
void* GlesLibrary();
void* LoadEglSymbol(const char* name);
void* LoadGlesSymbol(const char* name);
/* Copies a driver-owned string into the guest scratch buffer and returns the
 * guest address (a host pointer would not be readable by the guest). */
uint64_t CopyToGuestScratch(const char* text);
/* Turns a guest ANativeWindow token (0x50000000|id) into the host's
 * wl_egl_window-backed native window. */
EGLNativeWindowType TranslateNativeWindow(void* token);
/* Post-processes eglGetDisplay's result: a guest asking for
 * EGL_DEFAULT_DISPLAY gets an explicit platform display, because Mesa's
 * default display does not initialise on a Wayland-only host. */
EGLDisplay RemapDefaultDisplay(EGLDisplay raw, void* native_display);
/* PHX_GL_TRACE-gated argument/result trace for the first PHX_GL_TRACE_LIMIT
 * (default 64) calls, one line per call.  Both halves are a single load and
 * branch when the variable is unset. */
void TraceEnter(const char* name, const uint64_t* x);
void TraceLeave(const char* name, uint64_t result, bool has_result);
/* Counts one registered entry point; lets startup report the table size. */
void NoteRegisteredEntryPoint();

namespace {

inline float F32(const Vec128* v) {
  uint32_t bits = static_cast<uint32_t>(v->lo);
  float value;
  std::memcpy(&value, &bits, sizeof value);
  return value;
}
inline double F64(const Vec128* v) {
  uint64_t bits = v->lo;
  double value;
  std::memcpy(&value, &bits, sizeof value);
  return value;
}
inline float F32FromBits(uint64_t bits) {
  uint32_t narrow = static_cast<uint32_t>(bits);
  float value;
  std::memcpy(&value, &narrow, sizeof value);
  return value;
}
inline double F64FromBits(uint64_t bits) {
  double value;
  std::memcpy(&value, &bits, sizeof value);
  return value;
}
/* Return value of a float/double entry point: v0 is the low lane of v[0]. */
inline void StoreF32(uint64_t*, Vec128* v, float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof bits);
  v[0].lo = static_cast<uint64_t>(bits);
  v[0].hi = 0;
}
inline void StoreF64(uint64_t*, Vec128* v, double value) {
  uint64_t bits;
  std::memcpy(&bits, &value, sizeof bits);
  v[0].lo = bits;
  v[0].hi = 0;
}

template <typename Fn>
struct Entry {
  Fn fn = nullptr;
  int state = 0;  // 0 = unresolved, 1 = ok, 2 = missing
};

/* One mutex for the whole table: resolution happens once per entry point, so
 * contention is irrelevant and a single lock keeps the table simple. */
std::mutex& DispatchMutex() {
  static std::mutex* mutex = new std::mutex;
  return *mutex;
}

template <typename Fn>
Fn Resolve(bool egl, const char* name, Entry<Fn>& entry) {
  if (entry.state == 1) return entry.fn;
  if (entry.state == 2) return nullptr;
  std::lock_guard<std::mutex> lock(DispatchMutex());
  if (entry.state == 0) {
    void* symbol = egl ? LoadEglSymbol(name) : LoadGlesSymbol(name);
    if (symbol) {
      entry.fn = reinterpret_cast<Fn>(symbol);
      entry.state = 1;
    } else {
      entry.state = 2;
      std::fprintf(stderr, "[phx] GL bridge: %s not provided by the driver\\n", name);
    }
  }
  return entry.fn;
}

template <typename Fn>
Fn ResolveGles(const char* name, Entry<Fn>& entry) {
  return Resolve(false, name, entry);
}
template <typename Fn>
Fn ResolveEgl(const char* name, Entry<Fn>& entry) {
  return Resolve(true, name, entry);
}

}  // namespace
}  // namespace glhost
}  // namespace phx
"""

CONVERT = {
    U32: "static_cast<{ret}>(static_cast<uint32_t>({src}))",
    S32: "static_cast<{ret}>(static_cast<int32_t>({src}))",
    U16: "static_cast<{ret}>(static_cast<uint16_t>({src}))",
    S16: "static_cast<{ret}>(static_cast<int16_t>({src}))",
    U8: "static_cast<{ret}>(static_cast<uint8_t>({src}))",
    S8: "static_cast<{ret}>(static_cast<int8_t>({src}))",
    U64: "static_cast<{ret}>({src})",
    S64: "static_cast<{ret}>({src})",
    PTR: "reinterpret_cast<{ret}>(static_cast<uintptr_t>({src}))",
    F32: "phx::glhost::F32(&{src})",
    F64: "phx::glhost::F64(&{src})",
}

RET_STORE = {
    U32: "x[0] = static_cast<uint64_t>(static_cast<uint32_t>(r));",
    S32: "x[0] = static_cast<uint64_t>(static_cast<uint32_t>(r));",
    U16: "x[0] = static_cast<uint64_t>(static_cast<uint16_t>(r));",
    S16: "x[0] = static_cast<uint64_t>(static_cast<uint16_t>(r));",
    U8: "x[0] = static_cast<uint64_t>(static_cast<uint8_t>(r));",
    S8: "x[0] = static_cast<uint64_t>(static_cast<uint8_t>(r));",
    U64: "x[0] = static_cast<uint64_t>(r);",
    S64: "x[0] = static_cast<uint64_t>(r);",
    PTR: "x[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(r));",
}


def host_call_expr(fn: Function, param: Param, index: int) -> str:
    if fn.needs_window_translation and param.name in WINDOW_PARAM_NAMES \
            and param.cls == PTR:
        # Guest libandroid issues ANativeWindow values as opaque tokens
        # (0x50000000 | host window id); the host turns them back into a real
        # wl_egl_window-backed EGLNativeWindowType here.  A 0 (surfaceless) or
        # a genuine host pointer passes through unchanged.
        if fn.packed:
            return ("phx::glhost::TranslateNativeWindow("
                    f"reinterpret_cast<void*>(static_cast<uintptr_t>(a[{index}])))")
        kind, reg = fn.slot_map()[index]
        return ("phx::glhost::TranslateNativeWindow("
                f"reinterpret_cast<void*>(static_cast<uintptr_t>({kind}[{reg}])))")
    if fn.packed:
        src = f"a[{index}]"
        if param.cls == F32:
            return f"phx::glhost::F32FromBits({src})"
        if param.cls == F64:
            return f"phx::glhost::F64FromBits({src})"
        return CONVERT[param.cls].format(ret=param.decl, src=src)
    kind, reg = fn.slot_map()[index]
    src = f"{kind}[{reg}]"
    if param.cls in FP_CLASSES:
        return CONVERT[param.cls].format(ret=param.decl, src=src)
    return CONVERT[param.cls].format(ret=param.decl, src=src)


def render_entry(fn: Function, egl: bool) -> str:
    lib = "Egl" if egl else "Gles"
    out = [f"/* {fn.signature()} */",
           f"phx::glhost::Entry<PFN_{fn.name}> entry_{fn.name};",
           f"void H_{fn.name}(uint64_t* x, Vec128* v) {{"]
    if fn.packed:
        out.append("  const uint64_t* a = reinterpret_cast<const uint64_t*>("
                   "static_cast<uintptr_t>(x[0]));")
    # eglGetDisplay's first argument has to survive the call: the remap below
    # decides from it whether the guest asked for EGL_DEFAULT_DISPLAY.
    capture = fn.name in POST_PROCESS
    if capture:
        out.append("  void* native_display = reinterpret_cast<void*>("
                   "static_cast<uintptr_t>(x[0]));")
    out.append(f'  auto fn = phx::glhost::Resolve{lib}("{fn.name}", entry_{fn.name});')
    out.append("  if (!fn) { x[0] = 0; return; }")
    out.append(f'  phx::glhost::TraceEnter("{fn.name}", x);')
    if capture:
        host_call_expr_orig = host_call_expr
        args = ", ".join(
            "native_display" if (i == 0 and p.cls == PTR and not fn.packed)
            else host_call_expr_orig(fn, p, i) for i, p in enumerate(fn.params))
    else:
        args = ", ".join(host_call_expr(fn, p, i) for i, p in enumerate(fn.params))
    call = f"fn({args})"
    if fn.ret_is_void:
        out.append(f"  {call};")
        out.append(f'  phx::glhost::TraceLeave("{fn.name}", 0, false);')
    else:
        out.append(f"  {fn.ret_decl} r = {call};")
        post = POST_PROCESS.get(fn.name)
        if post:
            # Host-side post-processing the guest cannot do itself; see
            # gles_host.h (RemapDefaultDisplay) for why eglGetDisplay needs it.
            out.append("  " + post)
        if fn.returns_string:
            out.append("  x[0] = phx::glhost::CopyToGuestScratch("
                       "reinterpret_cast<const char*>(r));")
        elif fn.ret_cls in (F32, F64):
            store = "StoreF32" if fn.ret_cls == F32 else "StoreF64"
            out.append(f"  phx::glhost::{store}(x, v, r);")
        else:
            out.append("  " + RET_STORE[fn.ret_cls])
        out.append(f'  phx::glhost::TraceLeave("{fn.name}", '
                   f'static_cast<uint64_t>(x[0]), true);')
    out.append("}")
    return "\n".join(out) + "\n"


def render_dispatch(gl_funcs, egl_funcs) -> str:
    parts = [BANNER, """/* Host-side GL/EGL dispatcher: one hostcall per entry point.
 *
 * The hostcall name *is* the entry point name (`glBindBuffer`, `eglSwapBuffers`,
 * ...), so the guest stub carries nothing but the name; see
 * docs/HOSTCALL_ABI.md.  Each entry point gets
 *
 *   1. a lazily resolved function pointer (dlsym on libGLESv2.so.2 or
 *      libEGL.so.1). A name the driver does not export ("missing") is
 *      reported once and then answered with 0 forever, which is what a GLES
 *      driver without the extension does anyway -- the game probes extensions
 *      by address, not by calling them;
 *   2. argument conversion from the register snapshot into typed parameters
 *      (narrowing to the declared width on the way, so a guest that leaves
 *      garbage in the high bits of an `int` argument cannot corrupt the host
 *      call);
 *   3. the return value written back into x0, or into v0 for float/double,
 *      which is where the guest caller reads it.
 *
 * Pointer arguments are forwarded verbatim: guest address == host address
 * (DESIGN.md invariant 1), so a vertex buffer, a pixel buffer or a shader
 * source needs no copying.
 */""", HOST_PRELUDE]

    parts.append("namespace phx {\nnamespace glhost {\n")
    for fn in gl_funcs:
        parts.append(render_entry(fn, egl=False))
    for fn in egl_funcs:
        if fn.name == "eglGetProcAddress":
            continue
        parts.append(render_entry(fn, egl=True))
    parts.append("}  // namespace glhost\n}  // namespace phx\n")

    # registration
    parts.append("""
namespace phx {

void RegisterGeneratedGlHostcalls() {
  /* phx_only: phx.gl.* hostcalls that do not map onto a GL entry point are
   * registered by gles_host.cpp; these are the entry points themselves. */
""")
    for fn in gl_funcs:
        parts.append(f'  RegisterHostFn("{fn.name}", &glhost::H_{fn.name});')
        parts.append('  phx::glhost::NoteRegisteredEntryPoint();')
    for fn in egl_funcs:
        if fn.name == "eglGetProcAddress":
            parts.append('  /* eglGetProcAddress is guest-side: the guest must branch to the\n'
                     '   * address it returns, so it resolves against the guest stubs. */')
            continue
        parts.append(f'  RegisterHostFn("{fn.name}", &glhost::H_{fn.name});')
        parts.append('  phx::glhost::NoteRegisteredEntryPoint();')
    parts.append("}\n\n}  // namespace phx\n")
    return "\n".join(parts)


def render_dispatch_header(gl_funcs, egl_funcs) -> str:
    parts = [BANNER, """#ifndef PHX_GL_DISPATCH_H
#define PHX_GL_DISPATCH_H
/* Host entry point table for the GL/EGL bridge (generated). */

#include "gl_api_types.h"

// Vec128 is the harness's 128-bit vector register (include/phx/runtime.h); this
// header only needs the declaration because every prototype takes a pointer.
namespace phx {
struct Vec128;
}

namespace phx {

/* Registers one hostcall per GL and EGL entry point.  Called by
 * RegisterGlHostFns() in gles_host.cpp, which host/src/hostcall.cpp:80-84
 * reaches through a weak hook; the objects must therefore be linked
 * unconditionally (see PHX_PLATFORM_WHOLE_ARCHIVE in CMakeLists.txt). */
void RegisterGeneratedGlHostcalls();

namespace glhost {"""]
    for fn in gl_funcs:
        parts.append(f"void H_{fn.name}(uint64_t* x, Vec128* v);")
    for fn in egl_funcs:
        if fn.name == "eglGetProcAddress":
            continue
        parts.append(f"void H_{fn.name}(uint64_t* x, Vec128* v);")
    parts.append("""}  // namespace glhost
}  // namespace phx

#endif /* PHX_GL_DISPATCH_H */
""")
    return "\n".join(parts)


def render_symbols_inc(gl_funcs, egl_funcs) -> str:
    parts = [BANNER, """/* X-macro list of every bridged entry point, used to build tables that must
 * stay in sync with the generated dispatcher. */

#ifndef PHX_GL_ENTRY
#error "define PHX_GL_ENTRY(name) before including gl_symbols.inc"
#endif
#ifndef PHX_EGL_ENTRY
#error "define PHX_EGL_ENTRY(name) before including gl_symbols.inc"
#endif
"""]
    for fn in gl_funcs:
        parts.append(f"PHX_GL_ENTRY({fn.name})")
    for fn in egl_funcs:
        if fn.name == "eglGetProcAddress":
            continue
        parts.append(f"PHX_EGL_ENTRY({fn.name})")
    parts.append("")
    return "\n".join(parts)


# ---------------------------------------------------------------------------


def set_repo(path: str) -> None:
    global REPO
    REPO = os.path.abspath(path)


def write_if_different(path: str, content: str, check: bool) -> bool:
    content = content.replace("\r\n", "\n")
    if not content.endswith("\n"):
        content += "\n"
    old = None
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8") as handle:
            old = handle.read()
    if old == content:
        print(f"  unchanged  {os.path.relpath(path, REPO)}")
        return True
    if check:
        print(f"  STALE      {os.path.relpath(path, REPO)}")
        return False
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(content)
    print(f"  wrote      {os.path.relpath(path, REPO)} ({len(content)} bytes)")
    return True


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate the guest<->host GL/EGL bridge from gl.xml + egl.xml.")
    parser.add_argument("--gl-xml", default=os.path.join(CACHE, "gl.xml"))
    parser.add_argument("--egl-xml", default=os.path.join(CACHE, "egl.xml"))
    parser.add_argument("--repo", default=None,
                        help="repository root (default: the parent of tools/)")
    parser.add_argument("--check", action="store_true",
                        help="do not write; exit 1 if a generated file is stale")
    args = parser.parse_args(argv)

    if args.repo:
        set_repo(args.repo)

    gl_root = parse_registry(args.gl_xml, GL_XML_URL)
    egl_root = parse_registry(args.egl_xml, EGL_XML_URL)

    gl_funcs = select_functions(gl_root, GLES_FEATURES, {"gles1", "gles2"})
    egl_funcs = select_functions(egl_root, EGL_FEATURES, {"egl"})

    gl_enums = collect_enums(gl_root)
    egl_enums = collect_enums(egl_root)

    packed = [fn.name for fn in gl_funcs + egl_funcs if fn.packed]
    print(f"gen_gl_bridge: {len(gl_funcs)} GL + {len(egl_funcs)} EGL entry points, "
          f"{len(packed)} packed-form, "
          f"{len([f for f in gl_funcs if f.returns_string])} string-returning, "
          f"{len(gl_enums) + len(egl_enums)} constants")

    guest = os.path.join(REPO, "guest", "proxy", "gl")
    platform = os.path.join(REPO, "host", "platform")

    outputs = [
        (os.path.join(guest, "gl_types.h"),
         render_types_header(gl_funcs, egl_funcs, host=False, gl_enums=gl_enums,
                             egl_enums=egl_enums)),
        (os.path.join(guest, "gles_proxy.c"), render_gles_proxy(gl_funcs)),
        (os.path.join(guest, "egl_proxy.c"), render_egl_proxy(egl_funcs, gl_funcs)),
        (os.path.join(platform, "gl_api_types.h"),
         render_types_header(gl_funcs, egl_funcs, host=True, gl_enums=gl_enums,
                             egl_enums=egl_enums)),
        (os.path.join(platform, "gl_dispatch.h"),
         render_dispatch_header(gl_funcs, egl_funcs)),
        (os.path.join(platform, "gl_symbols.inc"),
         render_symbols_inc(gl_funcs, egl_funcs)),
        (os.path.join(platform, "gl_dispatch.cpp"),
         render_dispatch(gl_funcs, egl_funcs)),
    ]

    ok = True
    for path, content in outputs:
        ok = write_if_different(path, content, args.check) and ok

    if args.check and not ok:
        print("gen_gl_bridge: generated files are stale; re-run without --check")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
