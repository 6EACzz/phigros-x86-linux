// Host side of the GL/EGL bridge: the Mesa libraries, loaded at runtime.
//
// Everything the generated dispatcher (host/platform/gl_dispatch.cpp) needs is
// declared here.  The same file is used by the window layer, which needs EGL to
// create the context, and by the smoke test.
//
// Design notes
// ------------
// * libEGL.so.1 and libGLESv2.so.2 are opened with dlopen(soname), not linked:
//   this host only has the versioned runtime objects and no dev packages, and a
//   dlopen'd Mesa keeps the static library free of an EGL dependency, so a
//   headless build (audio/input only) still links.
// * Symbol lookup goes through eglGetProcAddress first and dlsym(RTLD_DEFAULT)
//   second.  Mesa exports GLES entry points from libGLESv2.so.2 and extension
//   functions from libEGL_mesa.so.0 via eglGetProcAddress, so dlsym on the
//   library handle alone is not enough (glTexStorage2D lives in neither).
// * Identity mapping means buffers and strings can be passed through verbatim;
//   only driver-owned *returned* strings need copying into guest memory.
#pragma once

#include <cstdint>

#include "gl_api_types.h"

namespace phx {
namespace glhost {

// Loads libEGL.so.1 / libGLESv2.so.2 (idempotent, thread safe).  Returns false
// when Mesa is not installed; every other entry point then degrades to "no
// driver" instead of crashing.
bool Initialize();
bool Initialized();

// Raw handles, for the window layer and diagnostics.
void* EglLibrary();
void* GlesLibrary();

// Symbol lookup: tries eglGetProcAddress(), then dlsym() on the matching
// library handle and on RTLD_DEFAULT.  Returns nullptr for names the driver
// does not implement, which the dispatcher reports once and then answers with
// 0 (that is what a GLES driver without the extension does anyway).
void* LoadEglSymbol(const char* name);
void* LoadGlesSymbol(const char* name);

// The guest cannot read a host pointer, so strings the driver returns
// (glGetString, glGetStringi, eglQueryString) are copied into a per-thread
// staging buffer inside the guest address space.  The buffer is 16 KB, which
// is far more than any GL string, and lives in the guest arena.
uint64_t CopyToGuestScratch(const char* text);
uint64_t GuestScratchSize();

// ---- hand-written EGL bootstrap -------------------------------------------
//
// These wrap the parts of EGL that need host-side knowledge: display
// selection (Wayland surface vs surfaceless), context creation with the
// attribute list the guest asked for, and surface creation from a guest
// ANativeWindow token.  They are implemented in gles_host.cpp and registered
// as `phx.egl.*` hostcalls; the generated `egl*` hostcalls do the plain
// pass-through work.

// Guest ANativeWindow token (0x50000000 | host window id) -> host native
// window.  Values outside the token range are returned unchanged, so a host
// caller can pass a real pointer and the guest can pass 0 for surfaceless.
EGLNativeWindowType TranslateNativeWindow(void* token);

// The wl_display* the window layer connected to, or nullptr when no
// compositor is available.  eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, ...)
// needs exactly this handle; the window layer owns it because it is the same
// connection the frame callbacks come back on.
void* WaylandDisplayForEgl();

// Post-processing for the generated eglGetDisplay hostcall.
//
// Android apps (and this port's guest) ask for `eglGetDisplay(EGL_DEFAULT_DISPLAY)`,
// which Mesa answers with a "default" EGLDisplay that it cannot initialise on a
// Wayland-only machine: eglInitialize fails with EGL_NOT_INITIALIZED (0x3001)
// and every following call fails with it.  The supported spelling is an
// explicit platform display:
//   eglGetPlatformDisplayEXT(EGL_PLATFORM_WAYLAND_KHR, wl_display, nullptr)
// or, with no compositor, EGL_PLATFORM_SURFACELESS_MESA.  This function swaps
// the plain result for that platform display when -- and only when -- the
// guest asked for EGL_DEFAULT_DISPLAY; any other native display, and every host
// caller (gl_smoke passes a real handle), keeps the unmodified result.
EGLDisplay RemapDefaultDisplay(EGLDisplay raw, void* native_display);

// Trace hooks for the generated dispatcher: with PHX_GL_TRACE=1 in the
// environment, the first PHX_GL_TRACE_LIMIT calls (default 64) print one line
// for their arguments and one for their result.  Both hooks are a single load
// and branch when the variable is unset, so the steady state pays nothing.
void TraceEnter(const char* name, const uint64_t* x);
void TraceLeave(const char* name, uint64_t result, bool has_result);

// Registration bookkeeping for the generated table.  The generated
// RegisterGeneratedGlHostcalls() calls NoteRegisteredEntryPoint() once per
// RegisterHostFn() so a startup count can prove the EGL half of the table made
// it in (the registry silently overwrites duplicates, so a short table is
// otherwise invisible).
void NoteRegisteredEntryPoint();
uint64_t RegisteredEntryPoints();

// Diagnostics for the smoke test and the bridge self-test.
struct BridgeStats {
  uint64_t calls = 0;      // hostcalls dispatched
  uint64_t misses = 0;     // names the driver did not provide
  uint64_t packed_calls = 0;
  uint64_t display_remaps = 0;  // eglGetDisplay(EGL_DEFAULT_DISPLAY) fixed up
};
BridgeStats Stats();

// Registers the `phx.gl.*` / `phx.egl.*` hostcalls that do not correspond to a
// GL entry point (scratch buffer registration, extension probes, diagnostics).
// The generated gl_dispatch.cpp registers one hostcall per entry point; this
// adds the handful that only exist in this port.
void RegisterGlSupportHostcalls();

// Rotates the default framebuffer (FBO 0) by 180 degrees in GLES right before
// eglSwapBuffers when FlipMode::kRotate180 is active, avoiding Wayland surface
// buffer_transform slow-paths on desktop compositors.
void FlipBackbufferBeforeSwap(EGLDisplay dpy, EGLSurface surf);
void CleanupFlipContext(EGLContext ctx);

}  // namespace glhost
}  // namespace phx
