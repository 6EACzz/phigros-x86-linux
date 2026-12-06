// ANativeWindow -- the guest half of the window ABI.
//
// A window here is an opaque *token*, never a pointer into the host: the low 32
// bits hold the host window id and the 0x50000000 base marks the value as a token
// at all.  The convention is shared with the host (host/platform/window.h,
// HostWindow::kTokenBase; host/platform/gl_api_types.h, PHX_WINDOW_TOKEN_BASE) and
// with platform-gl, whose eglCreateWindowSurface forwards the token unchanged and
// whose host-side TranslateNativeWindow() turns it back into the real
// wl_egl_window-backed EGLNativeWindowType.  Anything that is not a token (0, or a
// pointer the host installed) passes through untouched.
//
// Window size and geometry come from phx.window.* hostcalls, so a resized host
// window reaches Unity without the guest having to poll.  If the host has not
// registered those calls (they are optional -- see guest/compat/include/
// phx_guest_abi.h, "window extension"), the proxies fall back to the geometry the
// caller set through ANativeWindow_setBuffersGeometry and, failing that, to
// 1280x720: Unity divides by the surface size when it creates the swapchain, so
// answering zero is not an option.
//
// ANativeWindow_fromSurface() has to ask the fake JNI layer which host window a
// Java Surface refers to.  That layer is guest/src/jni_emu_port.cpp, a different
// translation unit, and it may not exist in every build, so the hook is a *weak*
// external: if nothing defines phx_android_window_from_surface(), the reference
// links to null and fromSurface returns the token for id 0 instead of failing.

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jni.h>

#include <android/native_window.h>

#include "phx_proxy_common.h"

// Bridge into the fake JNI layer (guest/src/jni_emu_port.cpp):
//   int64_t phx_android_window_from_surface(void* surface) -> host window id, or
//   a negative value when the Surface does not correspond to a host window.
// Weak on purpose: see the file comment.
extern int64_t phx_android_window_from_surface(void *surface) __attribute__((weak));
// The reverse direction, used by ANativeWindow_toSurface.  Also weak.
extern void *phx_android_window_to_surface(void *token) __attribute__((weak));

// Per-token geometry set by the guest.  A window token can be handed out by the
// host at any time, so the table is a small fixed-size cache rather than a
// per-object allocation: ANativeWindow has no constructor to hook.
#define PHX_WINDOW_CACHE_SLOTS 16

struct window_geometry {
  void *token;
  uint32_t width;
  uint32_t height;
  uint32_t format;
};

static struct window_geometry gWindows[PHX_WINDOW_CACHE_SLOTS];
static pthread_mutex_t gWindowLock = PTHREAD_MUTEX_INITIALIZER;
static int gWindowCacheNext;

static struct window_geometry *window_slot(void *token, int create) {
  if (!token) return NULL;
  pthread_mutex_lock(&gWindowLock);
  struct window_geometry *free_slot = NULL;
  for (int i = 0; i < PHX_WINDOW_CACHE_SLOTS; ++i) {
    if (gWindows[i].token == token) {
      pthread_mutex_unlock(&gWindowLock);
      return &gWindows[i];
    }
    if (!free_slot && !gWindows[i].token) free_slot = &gWindows[i];
  }
  if (!create) {
    pthread_mutex_unlock(&gWindowLock);
    return NULL;
  }
  if (!free_slot) {
    // Evict round-robin; a game uses one or two windows, so a real eviction is a
    // sign that someone is leaking tokens.
    free_slot = &gWindows[gWindowCacheNext];
    gWindowCacheNext = (gWindowCacheNext + 1) % PHX_WINDOW_CACHE_SLOTS;
    phx_proxy_log("libandroid: window cache full, evicting token %p", free_slot->token);
  }
  free_slot->token = token;
  free_slot->width = 0;
  free_slot->height = 0;
  free_slot->format = 0;
  pthread_mutex_unlock(&gWindowLock);
  return free_slot;
}

// Asks the host for the current size of a window.  Returns 0 when the host does
// not implement the call (or the window is not a host window), in which case the
// caller falls back to the cached geometry.
static int host_window_size(void *token, uint32_t *width, uint32_t *height) {
  if (!token) return 0;
  const uint64_t packed = phx_hc1(PHX_HC_WINDOW_GEOMETRY, (uint64_t)(uintptr_t)token);
  if (packed == 0) {
    // Older hosts answer 0 for "unknown"; try the documented size call before
    // giving up, because a host that only implements the base ABI has phx.window.size.
    const uint64_t legacy = phx_hc1(PHX_HC_WINDOW_SIZE, (uint64_t)(uintptr_t)token);
    if (legacy == 0) return 0;
    *width = phx_unpack_w(legacy);
    *height = phx_unpack_h(legacy);
    return (*width && *height) ? 1 : 0;
  }
  *width = phx_unpack_w(packed);
  *height = phx_unpack_h(packed);
  return (*width && *height) ? 1 : 0;
}

// --- native window surface plumbing ----------------------------------------

ANativeWindow *ANativeWindow_fromSurface(JNIEnv *env, jobject surface) {
  (void)env;
  int64_t id = -1;
  if (phx_android_window_from_surface) {
    id = phx_android_window_from_surface((void *)surface);
  } else {
    phx_proxy_log("libandroid: ANativeWindow_fromSurface without a JNI bridge; "
                  "returning the default window token");
  }
  if (id < 0) id = 0;
  void *token = PHX_PROXY_WINDOW_TOKEN(id);
  window_slot(token, 1);
  return (ANativeWindow *)token;
}

jobject ANativeWindow_toSurface(JNIEnv *env, ANativeWindow *window) {
  (void)env;
  if (!phx_android_window_to_surface) {
    phx_proxy_log("libandroid: ANativeWindow_toSurface without a JNI bridge");
    return NULL;
  }
  return (jobject)phx_android_window_to_surface((void *)window);
}

void ANativeWindow_acquire(ANativeWindow *window) {
  // Tokens are not reference counted on the host: the window lives as long as the
  // host's WindowManager keeps it, and a second EGL surface on the same native
  // window is legitimate.  Recording the acquire keeps the cache entry alive so a
  // later getWidth still answers the size the caller set.
  window_slot((void *)window, 1);
}

void ANativeWindow_release(ANativeWindow *window) {
  (void)window;
  // Deliberately empty: releasing must not destroy a window the host still owns,
  // and dropping the cached geometry would make a later query fall back to 720p.
}

int ANativeWindow_getWidth(ANativeWindow *window) {
  uint32_t w = 0, h = 0;
  if (host_window_size((void *)window, &w, &h)) { if (getenv("PHX_ANW_DEBUG")) fprintf(stderr, "[anw] getWidth=%u\n", w); return (int)w; }
  struct window_geometry *g = window_slot((void *)window, 0);
  if (g && g->width) return (int)g->width;
  return PHX_PROXY_DEFAULT_WIDTH;
}

int ANativeWindow_getHeight(ANativeWindow *window) {
  uint32_t w = 0, h = 0;
  if (host_window_size((void *)window, &w, &h)) { if (getenv("PHX_ANW_DEBUG")) fprintf(stderr, "[anw] getHeight=%u\n", h); return (int)h; }
  struct window_geometry *g = window_slot((void *)window, 0);
  if (g && g->height) return (int)g->height;
  return PHX_PROXY_DEFAULT_HEIGHT;
}

int ANativeWindow_getFormat(ANativeWindow *window) {
  struct window_geometry *g = window_slot((void *)window, 0);
  // 1 == WINDOW_FORMAT_RGBA_8888.  Unity's EGL path ignores this and asks EGL
  // instead, but libgfxstream-style consumers read it.
  return (g && g->format) ? (int)g->format : 1;
}

int ANativeWindow_setBuffersGeometry(ANativeWindow *window, int32_t width, int32_t height,
                                     int32_t format) {
  if (!window) return -EINVAL;
  struct window_geometry *g = window_slot((void *)window, 1);
  if (!g) return -ENOMEM;
  if (width > 0) g->width = (uint32_t)width;
  if (height > 0) g->height = (uint32_t)height;
  if (format != 0) g->format = (uint32_t)format;
  // Tell the host too, so a resize from the guest reaches the real window even
  // when the host is the one that owns the surface size.
  if (g->width && g->height) {
    phx_hc3(PHX_HC_WINDOW_SET_GEOMETRY, (uint64_t)(uintptr_t)window, g->width, g->height);
  }
  return 0;
}

// lock/unlockAndPost is the software-rendering path (eglSwapBuffers is not
// involved).  There is no host-side buffer producer, so a lock cannot be
// satisfied; returning WOULD_BLOCK is what the framework does when the buffer
// queue is empty, and it makes callers fall back instead of acting on garbage.
int ANativeWindow_lock(ANativeWindow *window, ANativeWindow_Buffer *out_buffer, ARect *in_dirty_rect) {
  (void)in_dirty_rect;
  if (out_buffer) memset(out_buffer, 0, sizeof(*out_buffer));
  (void)window;
  return -EAGAIN;
}

int ANativeWindow_unlockAndPost(ANativeWindow *window) {
  (void)window;
  return -EINVAL;
}
