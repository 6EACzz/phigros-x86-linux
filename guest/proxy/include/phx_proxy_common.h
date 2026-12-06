// Shared helpers for the guest-side proxy libraries (guest/proxy/src).
//
// Every hostcall in this directory goes through phx_guest_abi.h -- the names are
// spelled there once and never hand-rolled here (see the header comment of
// guest/compat/include/phx_guest_abi.h).
//
// The proxies are deliberately tiny C translation units: they are loaded by the
// bionic linker inside the guest, they must not pull in libc++ and they must not
// link the real platform libraries they replace.
#pragma once

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "phx_guest_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

// Host window handles handed to the guest are opaque tokens: the low 32 bits are
// the host window id, the 0x50000000 base marks the value as a token at all.
// This matches host/platform/window.h (HostWindow::kTokenBase) and
// host/platform/gl_api_types.h (PHX_WINDOW_TOKEN_BASE) so platform-gl's
// TranslateNativeWindow() can turn it back into a real window.
#define PHX_PROXY_WINDOW_TOKEN_BASE 0x50000000u
#define PHX_PROXY_WINDOW_TOKEN(id) ((void *)(uintptr_t)(PHX_PROXY_WINDOW_TOKEN_BASE | (uint32_t)(id)))
#define PHX_PROXY_WINDOW_ID(token) ((uint32_t)(uintptr_t)(token) & ~PHX_PROXY_WINDOW_TOKEN_BASE)

// Fallback surface size when neither the host window calls nor the platform
// layer can answer.  Unity asks for the surface size before the first frame, so
// a zero answer makes it divide by zero; 1280x720 is the smallest sane guess and
// every caller is expected to override it through ANativeWindow_setBuffersGeometry.
#define PHX_PROXY_DEFAULT_WIDTH 1280
#define PHX_PROXY_DEFAULT_HEIGHT 720

static inline int phx_proxy_log_enabled(void) {
  static int cached = -1;
  if (cached < 0) {
    char value[8];
    int64_t n = phx_hc_getenv("PHX_PROXY_LOG", value, sizeof(value));
    cached = (n > 0 && value[0] && value[0] != '0') ? 1 : 0;
  }
  return cached;
}

// Proxy logging goes straight to the host log through the inline hostcall; the
// proxies must not call liblog (they *are* the libraries liblog would live in,
// and linking it would be circular anyway).
static inline void phx_proxy_vlog(const char *fmt, va_list ap) {
  char buf[1024];
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  if (n < 0) return;
  if ((size_t)n >= sizeof(buf)) buf[sizeof(buf) - 1] = '\0';
  phx_hc1(PHX_HC_LOG_WRITE, (uint64_t)(uintptr_t)buf);
}

static inline void phx_proxy_log(const char *fmt, ...) {
  if (!phx_proxy_log_enabled()) return;
  va_list ap;
  va_start(ap, fmt);
  phx_proxy_vlog(fmt, ap);
  va_end(ap);
}

// Log exactly once per call site, for the "this stub was reached" messages that
// would otherwise fill the log at 60 Hz.
static inline void phx_proxy_log_once(const char *msg) {
  phx_proxy_log("%s", msg);
}

#ifdef __cplusplus
}
#endif
