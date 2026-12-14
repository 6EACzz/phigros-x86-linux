// Host side of the GL/EGL bridge: Mesa loading, display selection, scratch
// buffers for driver-returned strings, and the ANativeWindow token mapping.
//
// Why dlopen and not link: this host ships only the versioned runtime objects
// (libEGL.so.1, libGLESv2.so.2) with no unversioned .so symlinks and no
// pkg-config metadata, and a Mesa dependency would make the static library
// unusable for a headless (audio/input only) build.  dlopen(soname) also lets
// the same library run under --headless with no compositor at all.
//
// What lives here vs. the generated dispatcher:
//   * gl_dispatch.cpp (generated from gl.xml/egl.xml) owns one hostcall per GL
//     and EGL entry point and does the argument marshalling;
//   * this file owns everything that needs host knowledge -- which EGL platform
//     to use, how a guest ANativeWindow token becomes a wl_egl_window, and the
//     small scratch arena that lets a guest read strings the driver owns.
#include "gles_host.h"

#include <dlfcn.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "config.h"
#include "phx/hostcall.h"
#include "phx/runtime.h"

#include "gl_dispatch.h"
#include "window.h"

namespace phx {
namespace glhost {
namespace {

void* g_egl_lib = nullptr;
void* g_gles_lib = nullptr;
PFN_eglGetProcAddress g_get_proc_address = nullptr;
std::once_flag g_init_once;
bool g_init_ok = false;

BridgeStats g_stats;

// Filled by the generated table through NoteRegisteredEntryPoint().
uint64_t g_registered_entries = 0;

// Every string the driver returns goes through this buffer.  One buffer per
// thread, inside the guest arena so the guest can read it, reused across calls:
// GL strings are immutable per context and the guest copies them immediately
// (Unity's GLES wrapper does a strdup).  The size is far beyond any GL string.
constexpr uint64_t kScratchBytes = 16 * 1024;

// Platform enums the EGL headers do not spell (EGL_KHR_platform_wayland /
// EGL_MESA_platform_surfaceless).  gl_smoke.cpp uses the same literals.
constexpr EGLenum kEglPlatformWaylandKhr = 0x31d8;
constexpr EGLenum kEglPlatformSurfacelessMesa = 0x31dd;
thread_local uint64_t t_scratch_addr = 0;
thread_local uint64_t t_scratch_size = 0;

const char* EnvOr(const char* name, const char* fallback) {
  const char* value = std::getenv(name);
  return (value && *value) ? value : fallback;
}

// Maps a driver string into the guest arena.  Two cases:
//   * the guest arena is initialised (normal: the guest is running) -> copy into
//     the thread's scratch page so the guest can read it;
//   * the caller is host code (smoke test, host callers of H_glGetString) and
//     gave us a real host pointer -> hand it back unchanged, because copying a
//     host pointer into "guest" memory there would be a lie.
uint64_t CopyString(const char* text) {
  if (!text) return 0;
  AddressSpace& space = AddressSpace::Get();
  if (space.ArenaBase() == 0) {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(text));
  }
  if (t_scratch_addr == 0) {
    int64_t addr = space.Mmap(0, kScratchBytes, 3 /*RW*/, 0x22 /*MAP_PRIVATE|MAP_ANONYMOUS*/,
                              nullptr, 0);
    if (addr < 0) {
      static bool warned = false;
      if (!warned) {
        warned = true;
        std::fprintf(stderr, "[phx] gl: cannot map GL string scratch (%lld)\n",
                     static_cast<long long>(addr));
      }
      return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(text));
    }
    t_scratch_addr = static_cast<uint64_t>(addr);
    t_scratch_size = kScratchBytes;
  }
  size_t length = std::strlen(text);
  if (length + 1 > t_scratch_size) length = static_cast<size_t>(t_scratch_size - 1);
  std::memcpy(reinterpret_cast<void*>(t_scratch_addr), text, length);
  reinterpret_cast<char*>(t_scratch_addr)[length] = '\0';
  return t_scratch_addr;
}

// ---- host-support hostcalls -------------------------------------------------

// phx.gl.scratch (u32 bytes) -> u64 addr
// Lets the guest read driver strings without the host having to guess the
// arena layout.  Optional: CopyString allocates on demand.
void HostScratch(uint64_t* x, Vec128*) {
  uint64_t want = x[0] ? x[0] : kScratchBytes;
  int64_t addr = AddressSpace::Get().Mmap(0, want, 3, 0x22, nullptr, 0);
  if (addr < 0) {
    x[0] = 0;
    return;
  }
  x[0] = static_cast<uint64_t>(addr);
}

// phx.gl.stats (void* out_BridgeStats) -> 0
// Diagnostics for the smoke test and for --verbose runs.
void HostStats(uint64_t* x, Vec128*) {
  auto* out = reinterpret_cast<BridgeStats*>(static_cast<uintptr_t>(x[0]));
  if (out) *out = Stats();
  x[0] = 0;
}

// phx.gl.probe (const char* name) -> u64 address
// Extension probing from the guest without going through eglGetProcAddress:
// returns 1 when the host has the entry point (the guest stub address is what
// the guest really branches to, so the value is a boolean, not a pointer).
void HostProbe(uint64_t* x, Vec128*) {
  const char* name = reinterpret_cast<const char*>(static_cast<uintptr_t>(x[0]));
  if (!name) {
    x[0] = 0;
    return;
  }
  Initialize();
  x[0] = LoadGlesSymbol(name) ? 1 : 0;
}

}  // namespace

// ---------------------------------------------------------------------------

bool Initialize() {
  std::call_once(g_init_once, [] {
    // Mesa's Wayland platform needs the same wl_display the window uses; the
    // compositor connection itself is created by the window layer, so nothing
    // is opened here except the libraries.
    // PHX_EGL_LIB / PHX_GLES_LIB override the soname, for ANGLE
    // (libEGL_angle.so) or a driver under test.
    const char* egl_name = EnvOr("PHX_EGL_LIB", "libEGL.so.1");
    g_egl_lib = dlopen(egl_name, RTLD_NOW | RTLD_LOCAL);
    if (!g_egl_lib && std::strcmp(egl_name, "libEGL.so.1") == 0) {
      g_egl_lib = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    }
    if (g_egl_lib) {
      g_get_proc_address = reinterpret_cast<PFN_eglGetProcAddress>(
          dlsym(g_egl_lib, "eglGetProcAddress"));
    }
    const char* gles_name = EnvOr("PHX_GLES_LIB", "libGLESv2.so.2");
    g_gles_lib = dlopen(gles_name, RTLD_NOW | RTLD_LOCAL);
    if (!g_gles_lib && std::strcmp(gles_name, "libGLESv2.so.2") == 0) {
      g_gles_lib = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
    }
    g_init_ok = g_egl_lib != nullptr;
    if (!g_init_ok) {
      std::fprintf(stderr,
                   "[phx] gl: libEGL.so.1 unavailable (%s); GL hostcalls will be inert\n",
                   dlerror() ? dlerror() : "unknown");
      return;
    }
    if (!g_gles_lib) {
      std::fprintf(stderr, "[phx] gl: libGLESv2.so.2 unavailable; GL hostcalls will be inert\n");
    }
  });
  return g_init_ok;
}

bool Initialized() { return g_init_ok; }

void* EglLibrary() { return g_egl_lib; }
void* GlesLibrary() { return g_gles_lib; }

void* LoadEglSymbol(const char* name) {
  if (!name) return nullptr;
  Initialize();
  g_stats.calls++;
  if (g_get_proc_address) {
    // eglGetProcAddress is authoritative for extension functions, and Mesa
    // answers it for core entry points too.
    void* symbol = reinterpret_cast<void*>(g_get_proc_address(name));
    if (symbol) return symbol;
  }
  if (g_egl_lib) {
    if (void* symbol = dlsym(g_egl_lib, name)) return symbol;
  }
  if (void* symbol = dlsym(RTLD_DEFAULT, name)) return symbol;
  g_stats.misses++;
  return nullptr;
}

void* LoadGlesSymbol(const char* name) {
  if (!name) return nullptr;
  Initialize();
  g_stats.calls++;
  // libGLESv2 exports the core entry points; eglGetProcAddress covers whatever
  // the driver only exposes as an extension (glTexStorage2D, glBlitFramebuffer
  // and friends live in libGLESv2 on Mesa but not in every driver).
  if (g_gles_lib) {
    if (void* symbol = dlsym(g_gles_lib, name)) return symbol;
  }
  if (g_get_proc_address) {
    void* symbol = reinterpret_cast<void*>(g_get_proc_address(name));
    if (symbol) return symbol;
  }
  if (void* symbol = dlsym(RTLD_DEFAULT, name)) return symbol;
  g_stats.misses++;
  return nullptr;
}

uint64_t CopyToGuestScratch(const char* text) { return CopyString(text); }

void* WaylandDisplayForEgl() { return platform::CurrentWaylandDisplay(); }

EGLDisplay RemapDefaultDisplay(EGLDisplay raw, void* native_display) {
  // Only the guest's `eglGetDisplay(EGL_DEFAULT_DISPLAY)` needs this.  A real
  // native display handle, or a host caller that already resolved a platform
  // display itself, is passed through untouched.
  if (native_display != nullptr || !raw) return raw;

  using GetPlatformDisplayFn = EGLDisplay (*)(EGLenum, void*, const EGLint*);
  auto get_platform_display = reinterpret_cast<GetPlatformDisplayFn>(
      LoadEglSymbol("eglGetPlatformDisplayEXT"));
  if (!get_platform_display) return raw;

  // Preferred: the same wl_display the window layer connected to, so the
  // surface created from a guest window token is a first-class Wayland
  // surface on the connection the frame callbacks arrive on.
  if (void* wayland_display = WaylandDisplayForEgl()) {
    if (EGLDisplay platform = get_platform_display(kEglPlatformWaylandKhr,
                                                   wayland_display, nullptr)) {
      g_stats.display_remaps++;
      return platform;
    }
  }
  // No compositor (or no Wayland platform in the driver): surfaceless keeps
  // offscreen rendering working instead of failing the whole bootstrap.
  if (EGLDisplay surfaceless = get_platform_display(kEglPlatformSurfacelessMesa,
                                                    EGL_DEFAULT_DISPLAY, nullptr)) {
    g_stats.display_remaps++;
    return surfaceless;
  }
  return raw;
}

uint64_t GuestScratchSize() { return kScratchBytes; }

BridgeStats Stats() {
  BridgeStats out = g_stats;
  return out;
}

EGLNativeWindowType TranslateNativeWindow(void* token) {
  uintptr_t raw = reinterpret_cast<uintptr_t>(token);
  if (raw == 0) return nullptr;
  // Only values in the token range are translated.  A real host pointer (a host
  // caller such as gl_smoke, or a future direct path) passes through, and an
  // unknown token fails here rather than being handed to Mesa as a bogus
  // wl_egl_window.
  if ((raw & 0xffffffff00000000ull) != 0) return token;
  if ((raw & ~static_cast<uintptr_t>(0xff)) != platform::HostWindow::kTokenBase) {
    return token;
  }
  platform::HostWindow* window = platform::WindowFromToken(raw);
  if (!window) {
    std::fprintf(stderr, "[phx] gl: eglCreateWindowSurface with unknown window token 0x%llx\n",
                 static_cast<unsigned long long>(raw));
    return nullptr;
  }
  window->Show();
  return static_cast<EGLNativeWindowType>(window->NativeHandle());
}

namespace {

// PHX_GL_TRACE plumbing.  Two calls per entry point (enter/leave) so a failed
// argument and the value that came back are on separate lines and cannot be
// confused with each other.  When the variable is unset both are one
// predictable branch on a cached flag.
struct TraceState {
  bool enabled = false;
  long limit = 64;
  long count = 0;
};

TraceState& Trace() {
  static TraceState state = [] {
    TraceState init;
    const char* enabled = std::getenv("PHX_GL_TRACE");
    init.enabled = enabled && *enabled && *enabled != '0';
    const char* limit = std::getenv("PHX_GL_TRACE_LIMIT");
    if (limit && *limit) {
      long parsed = std::strtol(limit, nullptr, 10);
      if (parsed >= 0) init.limit = parsed;
    }
    return init;
  }();
  return state;
}

bool TraceActive() {
  TraceState& state = Trace();
  return state.enabled && state.count < state.limit;
}

}  // namespace

void TraceEnter(const char* name, const uint64_t* x) {
  if (!TraceActive()) return;
  TraceState& state = Trace();
  ++state.count;
  std::fprintf(stderr, "[phx-gl] #%ld %-32s a0=0x%llx a1=0x%llx a2=0x%llx "
                       "a3=0x%llx a4=0x%llx a5=0x%llx\n",
               state.count, name,
               static_cast<unsigned long long>(x[0]),
               static_cast<unsigned long long>(x[1]),
               static_cast<unsigned long long>(x[2]),
               static_cast<unsigned long long>(x[3]),
               static_cast<unsigned long long>(x[4]),
               static_cast<unsigned long long>(x[5]));
  std::fflush(stderr);
}

void TraceLeave(const char* name, uint64_t result, bool has_result) {
  TraceState& state = Trace();
  if (!state.enabled || state.count > state.limit) return;
  if (has_result) {
    std::fprintf(stderr, "[phx-gl]      %-32s => 0x%llx\n", name,
                 static_cast<unsigned long long>(result));
  } else {
    std::fprintf(stderr, "[phx-gl]      %-32s (void)\n", name);
  }
  std::fflush(stderr);
}

void NoteRegisteredEntryPoint() { ++g_registered_entries; }

uint64_t RegisteredEntryPoints() { return g_registered_entries; }

void RegisterGlSupportHostcalls() {
  RegisterHostFn("phx.gl.scratch", HostScratch);
  RegisterHostFn("phx.gl.stats", HostStats);
  RegisterHostFn("phx.gl.probe", HostProbe);
}

namespace {

struct FlipTarget {
  GLuint fbo = 0;
  GLuint rbo = 0;
  int width = 0;
  int height = 0;
  GLenum fmt = 0x8058;  // GL_RGBA8
};

struct FlipProcs {
  bool ready = false;
  EGLContext (*eglGetCurrentContext)() = nullptr;
  EGLSurface (*eglGetCurrentSurface)(EGLint) = nullptr;
  EGLBoolean (*eglQuerySurface)(EGLDisplay, EGLSurface, EGLint, EGLint*) = nullptr;

  void (*glGetIntegerv)(GLenum, GLint*) = nullptr;
  void (*glGetBooleanv)(GLenum, GLboolean*) = nullptr;
  GLboolean (*glIsEnabled)(GLenum) = nullptr;
  void (*glEnable)(GLenum) = nullptr;
  void (*glDisable)(GLenum) = nullptr;
  void (*glColorMask)(GLboolean, GLboolean, GLboolean, GLboolean) = nullptr;
  void (*glGenFramebuffers)(GLsizei, GLuint*) = nullptr;
  void (*glDeleteFramebuffers)(GLsizei, const GLuint*) = nullptr;
  void (*glBindFramebuffer)(GLenum, GLuint) = nullptr;
  GLenum (*glCheckFramebufferStatus)(GLenum) = nullptr;
  void (*glGenRenderbuffers)(GLsizei, GLuint*) = nullptr;
  void (*glDeleteRenderbuffers)(GLsizei, const GLuint*) = nullptr;
  void (*glBindRenderbuffer)(GLenum, GLuint) = nullptr;
  void (*glRenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei) = nullptr;
  void (*glFramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint) = nullptr;
  void (*glBlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint,
                            GLbitfield, GLenum) = nullptr;
  void (*glReadBuffer)(GLenum) = nullptr;
  void (*glGetFramebufferAttachmentParameteriv)(GLenum, GLenum, GLenum, GLint*) = nullptr;
};

FlipProcs& GetFlipProcs() {
  static std::once_flag once;
  static FlipProcs p;
  std::call_once(once, [] {
    p.eglGetCurrentContext = reinterpret_cast<EGLContext (*)()>(
        LoadEglSymbol("eglGetCurrentContext"));
    p.eglGetCurrentSurface = reinterpret_cast<EGLSurface (*)(EGLint)>(
        LoadEglSymbol("eglGetCurrentSurface"));
    p.eglQuerySurface = reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint, EGLint*)>(
        LoadEglSymbol("eglQuerySurface"));

    p.glGetIntegerv = reinterpret_cast<void (*)(GLenum, GLint*)>(LoadGlesSymbol("glGetIntegerv"));
    p.glGetBooleanv = reinterpret_cast<void (*)(GLenum, GLboolean*)>(LoadGlesSymbol("glGetBooleanv"));
    p.glIsEnabled = reinterpret_cast<GLboolean (*)(GLenum)>(LoadGlesSymbol("glIsEnabled"));
    p.glEnable = reinterpret_cast<void (*)(GLenum)>(LoadGlesSymbol("glEnable"));
    p.glDisable = reinterpret_cast<void (*)(GLenum)>(LoadGlesSymbol("glDisable"));
    p.glColorMask = reinterpret_cast<void (*)(GLboolean, GLboolean, GLboolean, GLboolean)>(
        LoadGlesSymbol("glColorMask"));
    p.glGenFramebuffers = reinterpret_cast<void (*)(GLsizei, GLuint*)>(
        LoadGlesSymbol("glGenFramebuffers"));
    p.glDeleteFramebuffers = reinterpret_cast<void (*)(GLsizei, const GLuint*)>(
        LoadGlesSymbol("glDeleteFramebuffers"));
    p.glBindFramebuffer = reinterpret_cast<void (*)(GLenum, GLuint)>(
        LoadGlesSymbol("glBindFramebuffer"));
    p.glCheckFramebufferStatus = reinterpret_cast<GLenum (*)(GLenum)>(
        LoadGlesSymbol("glCheckFramebufferStatus"));
    p.glGenRenderbuffers = reinterpret_cast<void (*)(GLsizei, GLuint*)>(
        LoadGlesSymbol("glGenRenderbuffers"));
    p.glDeleteRenderbuffers = reinterpret_cast<void (*)(GLsizei, const GLuint*)>(
        LoadGlesSymbol("glDeleteRenderbuffers"));
    p.glBindRenderbuffer = reinterpret_cast<void (*)(GLenum, GLuint)>(
        LoadGlesSymbol("glBindRenderbuffer"));
    p.glRenderbufferStorage = reinterpret_cast<void (*)(GLenum, GLenum, GLsizei, GLsizei)>(
        LoadGlesSymbol("glRenderbufferStorage"));
    p.glFramebufferRenderbuffer = reinterpret_cast<void (*)(GLenum, GLenum, GLenum, GLuint)>(
        LoadGlesSymbol("glFramebufferRenderbuffer"));
    p.glBlitFramebuffer = reinterpret_cast<void (*)(GLint, GLint, GLint, GLint, GLint, GLint,
                                                    GLint, GLint, GLbitfield, GLenum)>(
        LoadGlesSymbol("glBlitFramebuffer"));
    p.glReadBuffer = reinterpret_cast<void (*)(GLenum)>(LoadGlesSymbol("glReadBuffer"));
    p.glGetFramebufferAttachmentParameteriv = reinterpret_cast<void (*)(GLenum, GLenum, GLenum, GLint*)>(
        LoadGlesSymbol("glGetFramebufferAttachmentParameteriv"));

    p.ready = p.eglGetCurrentContext && p.eglGetCurrentSurface && p.eglQuerySurface &&
              p.glGetIntegerv && p.glGetBooleanv && p.glIsEnabled && p.glEnable &&
              p.glDisable && p.glColorMask && p.glGenFramebuffers && p.glDeleteFramebuffers &&
              p.glBindFramebuffer && p.glCheckFramebufferStatus && p.glGenRenderbuffers &&
              p.glDeleteRenderbuffers && p.glBindRenderbuffer && p.glRenderbufferStorage &&
              p.glFramebufferRenderbuffer && p.glBlitFramebuffer;
  });
  return p;
}

std::mutex g_flip_mu;
std::unordered_map<EGLContext, FlipTarget> g_flip_targets;

}  // namespace

void FlipBackbufferBeforeSwap(EGLDisplay dpy, EGLSurface surf) {
  if (phx::ActiveFlipMode() != phx::FlipMode::kRotate180) return;
  if (!dpy || !surf) return;

  const FlipProcs& p = GetFlipProcs();
  if (!p.ready) return;

  EGLContext ctx = p.eglGetCurrentContext();
  if (!ctx) return;
  constexpr EGLint kEglDraw = 0x3059;
  constexpr EGLint kEglWidth = 0x3057;
  constexpr EGLint kEglHeight = 0x3056;
  if (p.eglGetCurrentSurface(kEglDraw) != surf) return;

  EGLint w = 0, h = 0;
  if (!p.eglQuerySurface(dpy, surf, kEglWidth, &w) ||
      !p.eglQuerySurface(dpy, surf, kEglHeight, &h) || w <= 0 || h <= 0) {
    return;
  }

  constexpr GLenum kGlMajorVersion = 0x821B;
  GLint gl_major = 0;
  p.glGetIntegerv(kGlMajorVersion, &gl_major);
  if (gl_major < 3) return;

  constexpr GLenum kGlFramebuffer = 0x8D40;
  constexpr GLenum kGlReadFramebuffer = 0x8CA8;
  constexpr GLenum kGlDrawFramebuffer = 0x8CA9;
  constexpr GLenum kGlReadFramebufferBinding = 0x8CAA;
  constexpr GLenum kGlDrawFramebufferBinding = 0x8CA6;
  constexpr GLenum kGlRenderbuffer = 0x8D41;
  constexpr GLenum kGlRenderbufferBinding = 0x8CA7;
  constexpr GLenum kGlColorAttachment0 = 0x8CE0;
  constexpr GLenum kGlFramebufferComplete = 0x8CD5;
  constexpr GLenum kGlScissorTest = 0x0C11;
  constexpr GLenum kGlColorWritemask = 0x0C23;
  constexpr GLenum kGlColorBufferBit = 0x00004000;
  constexpr GLenum kGlNearest = 0x2600;
  constexpr GLenum kGlBack = 0x0405;
  constexpr GLenum kGlReadBuffer = 0x0C02;
  constexpr GLenum kGlRgba8 = 0x8058;
  constexpr GLenum kGlSrgb8Alpha8 = 0x8C43;
  constexpr GLenum kGlFramebufferAttachmentColorEncoding = 0x8210;
  constexpr GLenum kGlSrgb = 0x8C40;

  GLint prev_read_fbo = 0, prev_draw_fbo = 0, prev_rbo = 0, prev_read_buf = kGlBack;
  p.glGetIntegerv(kGlReadFramebufferBinding, &prev_read_fbo);
  p.glGetIntegerv(kGlDrawFramebufferBinding, &prev_draw_fbo);
  p.glGetIntegerv(kGlRenderbufferBinding, &prev_rbo);
  const GLboolean scissor_was = p.glIsEnabled(kGlScissorTest);
  GLboolean cmask[4] = {1, 1, 1, 1};
  p.glGetBooleanv(kGlColorWritemask, cmask);

  FlipTarget target;
  {
    std::lock_guard<std::mutex> lock(g_flip_mu);
    target = g_flip_targets[ctx];
  }

  if (target.fbo == 0 || target.rbo == 0 || target.width != w || target.height != h) {
    GLenum want_fmt = kGlRgba8;
    if (p.glGetFramebufferAttachmentParameteriv) {
      p.glBindFramebuffer(kGlReadFramebuffer, 0);
      GLint enc = 0;
      p.glGetFramebufferAttachmentParameteriv(kGlReadFramebuffer, kGlBack,
                                              kGlFramebufferAttachmentColorEncoding, &enc);
      if (enc == static_cast<GLint>(kGlSrgb)) want_fmt = kGlSrgb8Alpha8;
    }
    if (target.fbo == 0) p.glGenFramebuffers(1, &target.fbo);
    if (target.rbo == 0) p.glGenRenderbuffers(1, &target.rbo);
    p.glBindRenderbuffer(kGlRenderbuffer, target.rbo);
    p.glRenderbufferStorage(kGlRenderbuffer, want_fmt, w, h);
    p.glBindFramebuffer(kGlDrawFramebuffer, target.fbo);
    p.glFramebufferRenderbuffer(kGlDrawFramebuffer, kGlColorAttachment0, kGlRenderbuffer,
                                target.rbo);
    if (p.glCheckFramebufferStatus(kGlFramebuffer) != kGlFramebufferComplete &&
        want_fmt != kGlRgba8) {
      want_fmt = kGlRgba8;
      p.glRenderbufferStorage(kGlRenderbuffer, want_fmt, w, h);
      p.glFramebufferRenderbuffer(kGlDrawFramebuffer, kGlColorAttachment0, kGlRenderbuffer,
                                  target.rbo);
    }
    if (p.glCheckFramebufferStatus(kGlFramebuffer) != kGlFramebufferComplete) {
      p.glBindFramebuffer(kGlReadFramebuffer, static_cast<GLuint>(prev_read_fbo));
      p.glBindFramebuffer(kGlDrawFramebuffer, static_cast<GLuint>(prev_draw_fbo));
      p.glBindRenderbuffer(kGlRenderbuffer, static_cast<GLuint>(prev_rbo));
      return;
    }
    target.width = w;
    target.height = h;
    target.fmt = want_fmt;
    std::lock_guard<std::mutex> lock(g_flip_mu);
    g_flip_targets[ctx] = target;
  }

  if (scissor_was) p.glDisable(kGlScissorTest);
  p.glColorMask(1, 1, 1, 1);

  p.glBindFramebuffer(kGlReadFramebuffer, 0);
  if (p.glReadBuffer) {
    p.glGetIntegerv(kGlReadBuffer, &prev_read_buf);
    p.glReadBuffer(kGlBack);
  }
  p.glBindFramebuffer(kGlDrawFramebuffer, target.fbo);
  p.glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, kGlColorBufferBit, kGlNearest);

  p.glBindFramebuffer(kGlReadFramebuffer, target.fbo);
  if (p.glReadBuffer) p.glReadBuffer(kGlColorAttachment0);
  p.glBindFramebuffer(kGlDrawFramebuffer, 0);
  p.glBlitFramebuffer(0, 0, w, h, w, h, 0, 0, kGlColorBufferBit, kGlNearest);

  p.glBindFramebuffer(kGlReadFramebuffer, static_cast<GLuint>(prev_read_fbo));
  if (p.glReadBuffer && prev_read_fbo == 0) {
    p.glReadBuffer(static_cast<GLenum>(prev_read_buf));
  }
  p.glBindFramebuffer(kGlDrawFramebuffer, static_cast<GLuint>(prev_draw_fbo));
  p.glBindRenderbuffer(kGlRenderbuffer, static_cast<GLuint>(prev_rbo));
  if (scissor_was) p.glEnable(kGlScissorTest);
  p.glColorMask(cmask[0], cmask[1], cmask[2], cmask[3]);
}

void CleanupFlipContext(EGLContext ctx) {
  if (!ctx) return;
  FlipTarget target;
  {
    std::lock_guard<std::mutex> lock(g_flip_mu);
    auto it = g_flip_targets.find(ctx);
    if (it == g_flip_targets.end()) return;
    target = it->second;
    g_flip_targets.erase(it);
  }
  const FlipProcs& p = GetFlipProcs();
  if (p.ready && p.eglGetCurrentContext() == ctx) {
    if (target.fbo) p.glDeleteFramebuffers(1, &target.fbo);
    if (target.rbo) p.glDeleteRenderbuffers(1, &target.rbo);
  }
}

}  // namespace glhost

// The registration hook host/src/hostcall.cpp:80-84 looks for.  It registers
// the 1248 generated entry points plus the handful of support hostcalls above.
// Both halves live in this translation unit's link set on purpose: the whole
// archive is linked (see PHX_PLATFORM_WHOLE_ARCHIVE in CMakeLists.txt), so the
// weak reference resolves and nothing is dropped.
void RegisterGlHostFns() {
  glhost::Initialize();
  phx::RegisterGeneratedGlHostcalls();
  glhost::RegisterGlSupportHostcalls();
  if (const char* trace = std::getenv("PHX_GL_TRACE"); trace && *trace && *trace != '0') {
    // The registry is a plain map, so a name registered twice silently keeps
    // the last handler; the count is the only way to see the table is whole.
    std::fprintf(stderr, "[phx-gl] registered %llu GL/EGL entry points\n",
                 static_cast<unsigned long long>(glhost::RegisteredEntryPoints()));
  }
}

}  // namespace phx
