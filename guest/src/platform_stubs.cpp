/*
 * platform_stubs.cpp - the guest-side platform layer the JNI port needs, minus HarmonyOS.
 *
 * The adapter spread these responsibilities over eight translation units that all
 * bound to the HarmonyOS runtime (ArkUI callback threads, OH_Input interception,
 * napi modules, ohaudio, OH_NativeImage, a ptrace-based pthread ABI redirect).
 * None of that exists on Linux, but the JNI layer still calls the same C
 * functions, so this file provides them:
 *
 *   surface.cpp        -> lifecycle + window publication (ReaReadLifecycle,
 *                         ReaWaitLifecycle, ReaUseNativeSurface, ReaShim_GetNativeWindow, ...)
 *   player_platform.cpp-> frame clock, keyboard/dialog collectors, exit request
 *   native_touch.cpp   -> one XComponent fed by the host input queue
 *   video_surface.cpp  -> OH_NativeImage-backed SurfaceTexture
 *   pthread_abi.cpp    -> the bionic<->HarmonyOS pthread redirect: a no-op here,
 *                         because on Linux the guest *is* bionic and the redirect
 *                         has nothing to redirect
 *   fmod_audio_host.cpp, egl_diagnostics.cpp, engine_state.cpp, thread dumps:
 *                         no-ops with the right signatures (the host owns faults,
 *                         and there is no FMOD device to stand up)
 *
 * Window identity is the one design decision worth spelling out.  HarmonyOS
 * handed the adapter an OHNativeWindow*, and that pointer was then smuggled into
 * ANativeWindow* by android_framework_shim.c.  On this port the host issues an
 * opaque window token (phx.window.create returns PHX_WINDOW_TOKEN | id, which is
 * what docs/HOSTCALL_ABI.md specifies for ANativeWindow*), and the EGL proxy
 * translates exactly that token.  So the published "window" is the token, and a
 * parallel OHNativeWindow record is kept in the compat table so that
 * GET_BUFFER_GEOMETRY / ReaCompatWindowGeometry still answer the panel size.
 */
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <pthread.h>
#include <unistd.h>

#include <ace/xcomponent/native_interface_xcomponent.h>
#include <hilog/log.h>
#include <native_image/native_image.h>
#include <native_window/external_window.h>

#include "host_lifecycle.h"
#include "player_platform.h"
#include "video_surface.h"
#include "phx_guest_abi.h"

#define LOGI(fmt, ...) OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransPlatform", fmt, ##__VA_ARGS__)
#define LOGW(fmt, ...) OH_LOG_Print(LOG_APP, LOG_WARN, 0, "TransPlatform", fmt, ##__VA_ARGS__)

/* Declared by guest/compat/oh_compat.cpp, defined there over the window table
 * and the XComponent list.  Repeating the prototypes here keeps this file's
 * dependency on compat explicit. */
extern "C" int32_t ReaShim_GetNativeWindowSize(int32_t *width, int32_t *height);
extern "C" void ReaCompatWindowGeometry(int32_t *width, int32_t *height);
extern "C" OH_NativeXComponent *ReaCompatCreateComponent();
extern "C" void ReaCompatDestroyComponent(OH_NativeXComponent *component);
extern "C" void ReaCompatPumpInput();
extern "C" void ReaCompatPumpFrames(uint64_t nowNs);
extern "C" void ReaCompatPumpAudio();

namespace {

int64_t PlatformNowNs() {
  timespec now{};
  clock_gettime(CLOCK_MONOTONIC, &now);
  return int64_t(now.tv_sec) * 1000000000LL + now.tv_nsec;
}

}  // namespace

/* ==========================================================================
 * Lifecycle (port of surface.cpp)
 * ========================================================================== */

namespace {

std::mutex g_stateMutex, g_windowRefMutex;
std::condition_variable g_stateChanged;
ReaLifecycleSnapshot g_state;

/* The host window token published by ReaPublishHostWindow(); 0 before that. */
uint64_t g_hostToken = 0;
/* Geometry of the host window, kept separately from the compat table because a
 * resize arrives as a host event and must reach the engine without EGL help.
 *
 * These are DEVICE pixels - what the engine must allocate its render target at.
 * The host reports the window in logical units (that is what a compositor
 * configure and its pointer coordinates use), so the host's output scale has to
 * be multiplied in here.  Reporting the logical size to the engine is exactly
 * the bug that leaves a 2.0-scale screen soft: the engine would allocate a
 * logical-sized buffer and the compositor would stretch it.
 *
 * The scale is read once at creation and again on every resize poll, because a
 * user dragging the window to a different output changes it. */
int32_t g_hostWidth = 0, g_hostHeight = 0;
/* The host's output scale, cached.  1 until the host answers. */
int32_t g_hostScale = 1;

/* Ask the host for the output scale.  Returns 1 when the host is unreachable or
 * reports nothing, which is the correct answer for an unscaled display. */
int32_t ReaHostBufferScale(uint64_t token) {
  if (!token) return 1;
  uint64_t scale = phx_hc1(PHX_HC_WINDOW_BUFFER_SCALE, token);
  if (scale == 0 || scale > 4) return 1;
  return int32_t(scale);
}

}  // namespace

ReaNativeSurface::ReaNativeSurface(void *value, int32_t w, int32_t h)
    : window(value), width(w), height(h) {
  // On HarmonyOS this took a NativeObject reference on the OHNativeWindow.
  // Here `window` is the host token, which the host owns for the life of the
  // window, so the reference is bookkeeping only.
  std::lock_guard<std::mutex> lock(g_windowRefMutex);
  (void)window;
}

ReaNativeSurface::~ReaNativeSurface() {
  std::lock_guard<std::mutex> lock(g_windowRefMutex);
  (void)window;
}

ReaLifecycleSnapshot ReaReadLifecycle() {
  std::lock_guard<std::mutex> lock(g_stateMutex);
  return g_state;
}

void ReaWaitLifecycle(uint64_t serial, int timeoutMs) {
  std::unique_lock<std::mutex> lock(g_stateMutex);
  g_stateChanged.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                          [&] { return g_state.serial != serial; });
}

void ReaSetAppForeground(bool foreground) {
  {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (g_state.foreground == foreground) return;
    g_state.foreground = foreground;
    ++g_state.serial;
    // Preserve the edge when background and foreground arrive between frames.
    if (!foreground) ++g_state.pauseEpoch;
    LOGI("ABILITY foreground=%d epoch=%llu", foreground ? 1 : 0,
         (unsigned long long)g_state.pauseEpoch);
  }
  g_stateChanged.notify_all();
}

void ReaSetAppFocus(bool focused) {
  {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (g_state.focused == focused) return;
    g_state.focused = focused;
    ++g_state.serial;
    LOGI("WINDOW focus=%d", focused ? 1 : 0);
  }
  g_stateChanged.notify_all();
}

extern "C" bool ReaNativeSurfaceAvailable() { return bool(ReaReadLifecycle().surface); }

extern "C" void *ReaShim_GetNativeWindow() {
  auto snapshot = ReaReadLifecycle();
  return snapshot.surface ? snapshot.surface->window : nullptr;
}

/* ReaShim_GetNativeWindowSize lives in guest/compat/oh_compat.cpp: it answers
 * from the compat window table, so the fake Display and the real window can
 * never disagree. */

/* Converts pump coordinates (device pixels, i.e. surface * buffer scale) into the
 * coordinate space Unity's MotionEvent expects.
 *
 * Measured, not assumed: with a 2560x1440 buffer at scale 2 (logical 1276x692) a
 * tap injected at device (1230,644) opened the settings gear, and (1230/1276,
 * 644/692) = (0.964, 0.931) is exactly the gear's normalised position.  The same
 * tap at device (2460,1288) -- the correct fraction of the surface -- did nothing,
 * because Unity's input space is LOGICAL: a target at normalised p is only
 * reachable by clicking at p/scale, so everything past the midpoint was dead.
 * That is the "only the top-left region responds" report.
 *
 * The ratio below is a safety net that is 1.0 in practice (both sides are device
 * pixels); the 1/scale factor is the part that matters.  At scale 1 both factors
 * are 1.0, so a non-HiDPI run is bit-for-bit unchanged. */
extern "C" void ReaGetTouchBufferScale(float *x, float *y) {
  *x = *y = 1;
  auto snapshot = ReaReadLifecycle();
  if (!snapshot.surface || snapshot.surface->width <= 0 || snapshot.surface->height <= 0) return;
  int32_t width = 0, height = 0;
  if (ReaShim_GetNativeWindowSize(&width, &height) && width > 0 && height > 0) {
    *x = float(width) / snapshot.surface->width;
    *y = float(height) / snapshot.surface->height;
  }
  const float hostScale = g_hostScale > 0 ? float(g_hostScale) : 1.0f;
  *x /= hostScale;
  *y /= hostScale;
}

extern "C" int ReaGetRenderWindowSize(int32_t *width, int32_t *height) {
  auto snapshot = ReaReadLifecycle();
  if (width) *width = snapshot.surface ? snapshot.surface->width : 1920;
  if (height) *height = snapshot.surface ? snapshot.surface->height : 1080;
  return snapshot.surface ? 1 : 0;
}

extern "C" void ReaUseNativeSurface(void *window) {
  if (!window) return;
  int32_t width = 0, height = 0;
  if (!ReaShim_GetNativeWindowSize(&width, &height) || width <= 0 || height <= 0) {
    width = 1920;
    height = 1080;
  }
  {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (g_state.surface && g_state.surface->window == window && g_state.surface->width == width &&
        g_state.surface->height == height)
      return;
    bool replacement = !g_state.surface || g_state.surface->window != window;
    g_state.surface = std::make_shared<ReaNativeSurface>(window, width, height);
    if (replacement) ++g_state.surfaceEpoch;
    ++g_state.serial;
    LOGI("SURFACE publish=%p size=%dx%d epoch=%llu", window, width, height,
         (unsigned long long)g_state.surfaceEpoch);
  }
  g_stateChanged.notify_all();
}

extern "C" void ReaClearNativeSurface(void *expectedWindow) {
  {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (!g_state.surface || (expectedWindow && g_state.surface->window != expectedWindow)) return;
    LOGI("SURFACE withdraw=%p", g_state.surface->window);
    g_state.surface.reset();
    ++g_state.serial;
    ++g_state.pauseEpoch;
  }
  g_stateChanged.notify_all();
}

extern "C" int32_t ReaSetSurfaceId(const char *text) {
  if (!text) return 0;
  uint64_t id = strtoull(text, nullptr, 10);
  if (!id) return 0;
  OHNativeWindow *window = nullptr;
  if (OH_NativeWindow_CreateNativeWindowFromSurfaceId(id, &window) != 0 || !window) return 0;
  ReaUseNativeSurface(window);
  {
    std::lock_guard<std::mutex> lock(g_windowRefMutex);
    OH_NativeWindow_DestroyNativeWindow(window);
  }
  return ReaNativeSurfaceAvailable() ? 1 : 0;
}

extern "C" void ReaClearSurfaceId(const char *text) {
  if (!text) return;
  uint64_t id = strtoull(text, nullptr, 10);
  if (!id) return;
  auto snapshot = ReaReadLifecycle();
  if (!snapshot.surface) return;
  uint64_t currentId = 0;
  if (OH_NativeWindow_GetSurfaceId(static_cast<OHNativeWindow *>(snapshot.surface->window), &currentId) == 0 &&
      currentId == id)
    ReaClearNativeSurface(snapshot.surface->window);
}

/* --------------------------------------------------------------------------
 * Host window creation: the one piece surface.cpp did not have, because ArkUI
 * created the surface for it.
 * -------------------------------------------------------------------------- */

extern "C" void *ReaPublishHostWindow(int32_t width, int32_t height, const char *title) {
  if (g_hostToken) return reinterpret_cast<void *>(uintptr_t(g_hostToken));
  if (width <= 0) width = 1280;
  if (height <= 0) height = 720;
  uint64_t token = phx_hc3(PHX_HC_WINDOW_CREATE, uint64_t(uint32_t(width)), uint64_t(uint32_t(height)),
                           uint64_t(uintptr_t(title ? title : "Phigros")));
  if (!token) {
    LOGW("phx.window.create failed; the engine will boot without a surface");
    return nullptr;
  }
  /* The guest asked for a LOGICAL size (what a phone screen reports).  Multiply
   * in the host's output scale before anything else reads it, so the very first
   * render target is already at device resolution: Unity reads the surface size
   * once at startup, and creating a 1x target then resizing shows as a flash. */
  int32_t scale = ReaHostBufferScale(token);
  {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_hostToken = token;
    g_hostScale = scale;
    g_hostWidth = int32_t(width) * scale;
    g_hostHeight = int32_t(height) * scale;
  }
  phx_hc2(PHX_HC_WINDOW_SHOW, token, 1);

  /*
   * Mirror the window into the compat table so geometry queries keep working:
   * the table is keyed by surface id, and the host token doubles as one.  The
   * record is deliberately never destroyed - it lives exactly as long as the
   * window, and every geometry read after this point is consistent.
   *
   * The geometry recorded here is in DEVICE pixels, which is what a real
   * ANativeWindow reports, so getWidth()/getHeight() answer with the render
   * target size rather than the logical window size.
   */
  OHNativeWindow *record = nullptr;
  if (OH_NativeWindow_CreateNativeWindowFromSurfaceId(token, &record) == 0 && record) {
    OH_NativeWindow_NativeWindowHandleOpt(record, SET_BUFFER_GEOMETRY, int32_t(width) * scale,
                                          int32_t(height) * scale);
    OH_NativeWindow_NativeWindowHandleOpt(record, SET_FORMAT, 1 /* WINDOW_FORMAT_RGBA_8888 */);
  } else {
    LOGW("compat window record unavailable for token=0x%llx", (unsigned long long)token);
  }
  LOGI("WINDOW create token=0x%llx size=%dx%d scale=%d buffer=%dx%d title=%s",
       (unsigned long long)token, width, height, scale, int32_t(width) * scale,
       int32_t(height) * scale, title ? title : "");
  /*
   * Publish the token as the current surface.  ReaShim_GetNativeWindow() answers
   * from the lifecycle snapshot, not from g_hostToken, so without this the engine
   * is handed a NULL window: ReaUnityProbe then skips nativeRecreateGfxState and
   * no GL context is ever created ("OHNativeWindow published: 0x0").
   */
  ReaUseNativeSurface(reinterpret_cast<void *>(uintptr_t(token)));
  return reinterpret_cast<void *>(uintptr_t(token));
}

extern "C" uint64_t ReaHostWindowToken() { return g_hostToken; }

/* Poll the host for a resize; called once per frame from the Unity host loop. */
extern "C" void ReaPlatformPollWindow() {
  if (!g_hostToken) return;
  if (phx_hc1("phx.window.closed", g_hostToken) == 1) {
    ReaRequestPlayerExit("window closed");
    return;
  }
  uint64_t packed = phx_hc1(PHX_HC_WINDOW_SIZE, g_hostToken);
  /* The host reports LOGICAL units.  Re-read the scale as well: dragging the
   * window to another output can change it, and a buffer sized with a stale
   * scale is either stretched or cropped until the next resize. */
  uint32_t logical_w = uint32_t(packed >> 32), logical_h = uint32_t(packed & 0xffffffffu);
  if (!logical_w || !logical_h) return;
  int32_t scale = ReaHostBufferScale(g_hostToken);
  uint32_t width = logical_w * uint32_t(scale), height = logical_h * uint32_t(scale);
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (int32_t(width) != g_hostWidth || int32_t(height) != g_hostHeight) {
      g_hostWidth = int32_t(width);
      g_hostHeight = int32_t(height);
      g_hostScale = scale;
      changed = true;
    }
  }
  if (!changed) return;
  LOGI("WINDOW resize logical=%ux%u scale=%d buffer=%ux%u", logical_w, logical_h, scale, width,
       height);
  OHNativeWindow *record = nullptr;
  if (OH_NativeWindow_CreateNativeWindowFromSurfaceId(g_hostToken, &record) == 0 && record) {
    OH_NativeWindow_NativeWindowHandleOpt(record, SET_BUFFER_GEOMETRY, int32_t(width), int32_t(height));
    OH_NativeWindow_DestroyNativeWindow(record);
  }
  /* Republishing bumps surfaceEpoch, which is what makes UnityHostBody call
   * nativeSendSurfaceChangedEvent on its own thread. */
  ReaUseNativeSurface(reinterpret_cast<void *>(uintptr_t(g_hostToken)));
}

/* ==========================================================================
 * Frame clock, keyboard/dialog collectors, exit request (player_platform.cpp)
 * ========================================================================== */

namespace {

std::mutex g_keyboardMutex;
ReaKeyboardState g_keyboard;
std::vector<ReaKeyboardEvent> g_keyboardEvents;
std::atomic<int64_t> g_lastFrameNs{0}, g_framePeriodNs{16666667};
std::atomic<double> g_refreshHz{60};
std::atomic<bool> g_exitRequested{false};
std::mutex g_dialogMutex;
ReaDialogState g_dialog;
std::vector<ReaDialogResult> g_dialogResults;

}  // namespace

#include <execinfo.h>
#include <dlfcn.h>
void ReaRequestPlayerExit(const char *reason) {
  if (!g_exitRequested.exchange(true)) {
    LOGI("PLAYER_EXIT_REQUEST source=%s", reason ? reason : "");
    void *bt[12];
    int n = backtrace(bt, 12);
    for (int i = 0; i < n; ++i) {
      Dl_info info{};
      if (dladdr(bt[i], &info) && info.dli_fname) {
        LOGI("  bt[%d] %s+0x%lx", i, info.dli_fname, (unsigned long)((char*)bt[i] - (char*)info.dli_fbase));
      } else {
        LOGI("  bt[%d] %p", i, bt[i]);
      }
    }
  }
}

void ReaShowNativeDialog(const ReaDialogState &state) {
  std::lock_guard<std::mutex> lock(g_dialogMutex);
  uint32_t revision = g_dialog.revision + 1, session = g_dialog.session + 1;
  g_dialog = state;
  g_dialog.revision = revision;
  g_dialog.session = session;
  g_dialog.visible = true;
  LOGI("NATIVE_DIALOG_SHOW kind=%d session=%u", g_dialog.kind, session);
}

void ReaDismissNativeDialog() {
  std::lock_guard<std::mutex> lock(g_dialogMutex);
  g_dialog.visible = false;
  ++g_dialog.revision;
}

std::vector<ReaDialogResult> ReaTakeDialogResults() {
  std::lock_guard<std::mutex> lock(g_dialogMutex);
  std::vector<ReaDialogResult> out;
  out.swap(g_dialogResults);
  return out;
}

void ReaShowKeyboard(const ReaKeyboardState &state) {
  std::lock_guard<std::mutex> lock(g_keyboardMutex);
  uint32_t revision = g_keyboard.revision + 1, session = g_keyboard.session + 1;
  g_keyboard = state;
  g_keyboard.visible = true;
  g_keyboard.revision = revision;
  g_keyboard.session = session;
  g_keyboardEvents.push_back({session, 3, 0, 0, {}});
  LOGI("IME_SHOW session=%u type=%d secure=%d", session, state.type, state.secure ? 1 : 0);
}

void ReaChangeKeyboard(const char *text, int limit, int start, int length) {
  std::lock_guard<std::mutex> lock(g_keyboardMutex);
  if (text) g_keyboard.text = text;
  if (limit >= 0) g_keyboard.limit = limit;
  if (start >= 0) {
    g_keyboard.start = start;
    g_keyboard.length = length;
  }
  ++g_keyboard.revision;
}

void ReaHideKeyboard() {
  std::lock_guard<std::mutex> lock(g_keyboardMutex);
  g_keyboard.visible = false;
  ++g_keyboard.revision;
}

std::vector<ReaKeyboardEvent> ReaTakeKeyboardEvents() {
  std::lock_guard<std::mutex> lock(g_keyboardMutex);
  std::vector<ReaKeyboardEvent> out;
  out.swap(g_keyboardEvents);
  return out;
}

extern "C" void ReaDisplayFrame(uint64_t timestamp, uint64_t target) {
  (void)target;
  int64_t before = g_lastFrameNs.exchange(int64_t(timestamp));
  int64_t delta = int64_t(timestamp) - before;
  if (before > 0 && delta > 4000000 && delta < 50000000) {
    // Real callback cadence, not a fabricated 120Hz device capability.
    int64_t period = g_framePeriodNs.load();
    if (std::llabs(delta - period) < period / 5) g_framePeriodNs.store((period * 7 + delta) / 8);
  }
}

extern "C" double ReaDisplayRefreshRate() { return g_refreshHz.load(); }

extern "C" int64_t ReaNextFrameDelayNs(int64_t minimum) {
  int64_t period = g_framePeriodNs.load(), now = PlatformNowNs();
  int64_t last = g_lastFrameNs.load(), wanted = now + std::max<int64_t>(minimum, 0);
  if (last <= 0 || last > now + period || now - last > period * 8)
    return std::max(minimum, period);
  int64_t next = last + ((std::max<int64_t>(wanted - last, 0) / period) + 1) * period;
  return std::max<int64_t>(next - now, 1);
}

extern "C" void ReaPlatformSetRefreshRate(double hz) {
  if (!std::isfinite(hz) || hz < 24 || hz > 240) return;
  g_refreshHz.store(hz);
  g_framePeriodNs.store(int64_t(1e9 / hz));
  /* phx_guest_abi.h has no macro for this one, but the host registers it. */
  phx_hc1("phx.clock.set_refresh_hz", uint64_t(hz + 0.5));
}

/* ==========================================================================
 * Per-iteration pump
 *
 * guest/compat/oh_compat.cpp deliberately owns no threads (an svc#3 from a
 * compat-created thread would arrive on an unbound GuestThread), so exactly one
 * guest thread drives everything: this is called from the Unity host loop, which
 * already runs once per frame.
 * ========================================================================== */

extern "C" void ReaPlatformPumpOnce() {
  ReaPlatformPollWindow();
  ReaCompatPumpInput();
  ReaCompatPumpFrames(uint64_t(PlatformNowNs()));
  ReaCompatPumpAudio();
}

extern "C" bool ReaPlatformExitRequested() { return g_exitRequested.load(); }

/* ==========================================================================
 * Touch: one XComponent, fed by the host input queue (native_touch.cpp)
 * ========================================================================== */

extern "C" void ReaQueueTouch(int, int, double, double, double);
extern "C" void ReaQueueTouchSnapshot(int, int, double, double, const int *, const double *, const double *,
                                      int, double);

namespace {

std::atomic<bool> g_nativeTouch{false};
std::atomic<int32_t> g_expectedHz{144};
OH_NativeXComponent *g_component = nullptr;
uint64_t g_touchFrames = 0;

void DisplayFrame(OH_NativeXComponent *, uint64_t timestamp, uint64_t target) {
  ReaDisplayFrame(timestamp, target);
}

void SurfaceCreated(OH_NativeXComponent *component, void *window) {
  g_nativeTouch.store(true);
  ReaUseNativeSurface(window);
  const int32_t hz = g_expectedHz.load();
  OH_NativeXComponent_ExpectedRateRange range{30, hz, hz};
  int rate = OH_NativeXComponent_SetExpectedFrameRateRange(component, &range);
  int callback = OH_NativeXComponent_RegisterOnFrameCallback(component, DisplayFrame);
  LOGI("DISPLAY_RATE_REQUEST expected=%d result=%d callback=%d", hz, rate, callback);
}

void SurfaceChanged(OH_NativeXComponent *, void *window) { ReaUseNativeSurface(window); }

void SurfaceDestroyed(OH_NativeXComponent *component, void *) {
  OH_NativeXComponent_UnregisterOnFrameCallback(component);
  g_nativeTouch.store(false);
  ReaQueueTouch(3, 0, 0, 0, 0);
  ReaClearNativeSurface(ReaShim_GetNativeWindow());
}

void DispatchTouch(OH_NativeXComponent *component, void *window) {
  OH_NativeXComponent_TouchEvent event{};
  if (OH_NativeXComponent_GetTouchEvent(component, window, &event) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
    static int failLogs = 0;
    if (failLogs < 4) { ++failLogs; LOGW("TOUCHDIAG GetTouchEvent FAILED"); }
    return;
  }
  if (event.type < OH_NATIVEXCOMPONENT_DOWN || event.type > OH_NATIVEXCOMPONENT_CANCEL) {
    static int rangeLogs = 0;
    if (rangeLogs < 4) { ++rangeLogs; LOGW("TOUCHDIAG type out of range=%d", (int)event.type); }
    return;
  }
  {
    static int okLogs = 0;
    if (okLogs < 24) {
      ++okLogs;
      LOGI("TOUCHDIAG DispatchTouch type=%d id=%d x=%.1f y=%.1f numPoints=%u ts=%lld",
           (int)event.type, (int)event.id, (double)event.x, (double)event.y,
           (unsigned)event.numPoints, (long long)event.timeStamp);
    }
  }

  uint32_t total = event.numPoints;
  if (total > OH_NATIVE_XCOMPONENT_MAX_TOUCH_POINTS_NUMBER)
    total = OH_NATIVE_XCOMPONENT_MAX_TOUCH_POINTS_NUMBER;
  // isPressed is only trusted when the platform actually fills it: treating a
  // blank flag as "every finger up" would lift everything each frame.
  bool anyPressed = false;
  for (uint32_t i = 0; i < total; ++i)
    if (event.touchPoints[i].isPressed) {
      anyPressed = true;
      break;
    }
  int ids[OH_NATIVE_XCOMPONENT_MAX_TOUCH_POINTS_NUMBER];
  double xs[OH_NATIVE_XCOMPONENT_MAX_TOUCH_POINTS_NUMBER], ys[OH_NATIVE_XCOMPONENT_MAX_TOUCH_POINTS_NUMBER];
  int count = 0;
  for (uint32_t i = 0; i < total; ++i) {
    const OH_NativeXComponent_TouchPoint &point = event.touchPoints[i];
    if (anyPressed && !point.isPressed) continue;
    if (point.id < 0) continue;
    ids[count] = point.id;
    xs[count] = point.x;
    ys[count] = point.y;
    ++count;
  }
  ++g_touchFrames;

  /*
   * A finger that goes down and up inside one frame only survives as a
   * historical point; replaying its Down/Up is what turns such a tap into a
   * real MotionEvent pair.  Moves are not replayed - the snapshot below already
   * positions every held pointer.
   */
  if (event.type != OH_NATIVEXCOMPONENT_CANCEL) {
    int32_t historyCount = 0;
    OH_NativeXComponent_HistoricalPoint *history = nullptr;
    if (OH_NativeXComponent_GetHistoricalPoints(component, window, &historyCount, &history) ==
            OH_NATIVEXCOMPONENT_RESULT_SUCCESS &&
        history && historyCount > 0) {
      if (historyCount > 64) historyCount = 64;
      const int64_t frameStamp = (int64_t)event.timeStamp;
      for (int32_t i = 0; i < historyCount; ++i) {
        const OH_NativeXComponent_HistoricalPoint &point = history[i];
        if (point.id < 0) continue;
        if (frameStamp > 0 && point.timeStamp > 0 && frameStamp - point.timeStamp > 50000000LL) continue;
        if (point.type == OH_NATIVEXCOMPONENT_DOWN)
          ReaQueueTouch(0, point.id, point.x, point.y, (double)point.timeStamp);
        else if (point.type == OH_NATIVEXCOMPONENT_UP)
          ReaQueueTouch(1, point.id, point.x, point.y, (double)point.timeStamp);
      }
    }
  }
  ReaQueueTouchSnapshot((int)event.type, event.id, event.x, event.y, ids, xs, ys, count,
                        (double)event.timeStamp);
  {
    static int qLogs = 0;
    if (qLogs < 24) {
      ++qLogs;
      LOGI("TOUCHDIAG queued snapshot type=%d changedId=%d count=%d nativeTouch=%d frames=%llu",
           (int)event.type, (int)event.id, count, (int)g_nativeTouch.load(),
           (unsigned long long)g_touchFrames);
    }
  }
}

OH_NativeXComponent_Callback g_callbacks{SurfaceCreated, SurfaceChanged, SurfaceDestroyed, DispatchTouch};

}  // namespace

extern "C" bool ReaNativeTouchAvailable() { return g_nativeTouch.load(); }

extern "C" int ReaRequestFrameRate(int hz) {
  if (hz < 24 || hz > 240) return -1;
  g_expectedHz.store(hz);
  if (!g_nativeTouch.load() || !g_component) {
    LOGI("DISPLAY_RATE_REQUEST expected=%d deferred=1", hz);
    return -2;
  }
  OH_NativeXComponent_ExpectedRateRange range{30, hz, hz};
  int result = OH_NativeXComponent_SetExpectedFrameRateRange(g_component, &range);
  LOGI("DISPLAY_RATE_REQUEST expected=%d result=%d live=1", hz, result);
  return result;
}

/*
 * Creates the XComponent and binds the callbacks.  Replaces native_touch.cpp's
 * ReaBindNativeTouch, which obtained the component from an ArkTS napi exports
 * object; here the component is ours and the host input queue feeds it.
 */
extern "C" void ReaPlatformStartInput() {
  if (g_component) return;
  int32_t width = 0, height = 0;
  if (!ReaShim_GetNativeWindowSize(&width, &height)) {
    width = 1280;
    height = 720;
  }
  g_component = ReaCompatCreateComponent();
  if (!g_component) {
    LOGW("XComponent creation failed; touch input unavailable");
    return;
  }
  int result = OH_NativeXComponent_RegisterCallback(g_component, &g_callbacks);
  LOGI("NATIVE_TOUCH_BIND result=%d", result);
  if (result == OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
    void *window = ReaShim_GetNativeWindow();
    if (window) SurfaceCreated(g_component, window);
  }
}

/* ==========================================================================
 * Video SurfaceTexture (port of video_surface.cpp)
 * ========================================================================== */

namespace {

struct VideoTexture {
  OH_NativeImage *image = nullptr;
  OHNativeWindow *window = nullptr;
  void (*notify)(void *) = nullptr;
  void *context = nullptr;
  std::atomic<bool> released{false};
  std::atomic<uint64_t> available{0};
  std::mutex mutex;
};

void FrameAvailable(void *raw) {
  auto *state = static_cast<VideoTexture *>(raw);
  if (!state || state->released.load()) return;
  auto n = ++state->available;
  if (n <= 2 || n % 300 == 0) LOGI("MEDIA_TEXTURE_FRAME count=%llu", (unsigned long long)n);
  if (state->notify) state->notify(state->context);
}

}  // namespace

extern "C" void *ReaVideoTextureCreate(uint32_t texture, void (*notify)(void *), void *context) {
  auto *state = new VideoTexture;
  state->notify = notify;
  state->context = context;
  state->image = OH_NativeImage_Create(texture, 0x8d65);  // GL_TEXTURE_EXTERNAL_OES
  if (!state->image) {
    delete state;
    return nullptr;
  }
  state->window = OH_NativeImage_AcquireNativeWindow(state->image);
  if (!state->window) {
    OH_NativeImage_Destroy(&state->image);
    delete state;
    return nullptr;
  }
  OH_NativeImage_SetDropBufferMode(state->image, true);
  OH_OnFrameAvailableListener listener{state, FrameAvailable};
  int listenerResult = OH_NativeImage_SetOnFrameAvailableListener(state->image, listener);
  LOGI("MEDIA_TEXTURE_LISTENER result=%d texture=%u", listenerResult, texture);
  return state;
}

extern "C" void ReaVideoTextureDestroy(void *raw) {
  auto *state = static_cast<VideoTexture *>(raw);
  if (!state || state->released.exchange(true)) return;
  std::lock_guard<std::mutex> lock(state->mutex);
  OH_NativeImage_UnsetOnFrameAvailableListener(state->image);
  OH_NativeImage_Destroy(&state->image);
  if (state->window) OH_NativeWindow_DestroyNativeWindow(state->window);
  state->window = nullptr;
  // A small tombstone stays valid for any already-dispatched Java listener.
}

extern "C" void *ReaVideoTextureWindow(void *raw) {
  auto *state = static_cast<VideoTexture *>(raw);
  return state && !state->released.load() ? state->window : nullptr;
}

extern "C" int ReaVideoTextureUpdate(void *raw) {
  auto *state = static_cast<VideoTexture *>(raw);
  if (!state || state->released.load()) return -1;
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->image ? OH_NativeImage_UpdateSurfaceImage(state->image) : -1;
}

extern "C" int ReaVideoTextureTransform(void *raw, float *matrix) {
  auto *state = static_cast<VideoTexture *>(raw);
  if (!state || state->released.load() || !matrix) return -1;
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->image ? OH_NativeImage_GetTransformMatrixV2(state->image, matrix) : -1;
}

extern "C" int64_t ReaVideoTextureTimestamp(void *raw) {
  auto *state = static_cast<VideoTexture *>(raw);
  if (!state || state->released.load()) return 0;
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->image ? OH_NativeImage_GetTimestamp(state->image) : 0;
}

extern "C" int ReaVideoTextureAttach(void *raw, uint32_t texture) {
  auto *state = static_cast<VideoTexture *>(raw);
  if (!state || state->released.load()) return -1;
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->image ? OH_NativeImage_AttachContext(state->image, texture) : -1;
}

extern "C" int ReaVideoTextureDetach(void *raw) {
  auto *state = static_cast<VideoTexture *>(raw);
  if (!state || state->released.load()) return -1;
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->image ? OH_NativeImage_DetachContext(state->image) : -1;
}

extern "C" int ReaVideoTextureSize(void *raw, int width, int height) {
  auto *state = static_cast<VideoTexture *>(raw);
  if (!state || state->released.load() || width <= 0 || height <= 0) return -1;
  return OH_NativeWindow_NativeWindowHandleOpt(state->window, SET_BUFFER_GEOMETRY, width, height);
}

/* ==========================================================================
 * HarmonyOS-only subsystems: signatures kept, behaviour is a no-op
 * ========================================================================== */

/*
 * pthread_abi.cpp redirected bionic's pthread entry points onto HarmonyOS'
 * libc and patched the GOT of every loaded library to do it.  On this port the
 * guest runs on real bionic and links the same libc the engine was built
 * against, so there is nothing to redirect: ReaPatchPthreadGOT reports "nothing
 * to patch" and the il2cpp init/lookup trampolines stay unhooked, which makes
 * the engine bind its own symbols directly.
 */
extern "C" int ReaPatchPthreadGOT(void *unityBase) {
  (void)unityBase;
  LOGI("PTHREAD_ABI no redirect needed (guest runs on bionic)");
  return 0;
}

/* FH-4: HarmonyOS dumped its own thread ABI table; the host owns faults now. */
extern "C" void ReaDumpThreadAbi() {}

/* ReaFmodStart/ReaFmodStop/ReaFmodRunning now live in
 * guest/src/platform/fmod_audio_host.cpp: FMODAudioDevice's pull model is
 * rendered into phx.audio.* hostcalls instead of being stubbed out here.
 * build_guest.sh compiles that file from guest/src/platform automatically. */

/* ==========================================================================
 * EGL state diagnostics
 *
 * The adapter version (support/egl_diagnostics.cpp) calls eglGetCurrentDisplay
 * and friends directly, which would make libEGL.so a DT_NEEDED entry of the
 * guest binary.  The guest's EGL is a proxy library that another agent builds
 * and that is installed into the sysroot at run time, so binding it statically
 * is wrong here: this resolves the entry points lazily, once, and reports
 * whatever the proxy currently has bound.  Defining the symbol here also keeps
 * egl_diagnostics.o out of the link (an archive member is only pulled when the
 * symbol is still undefined), so no egl* import can sneak in through it.
 * ========================================================================== */
extern "C" void ReaLogEglState(const char *stage) {
  using GetDisplayFn = void *(*)();
  using GetContextFn = void *(*)();
  using GetSurfaceFn = void *(*)(unsigned int);
  static GetDisplayFn getDisplay = nullptr;
  static GetContextFn getContext = nullptr;
  static GetSurfaceFn getSurface = nullptr;
  static bool probed = false;
  if (!probed) {
    probed = true;
    void *egl = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    if (!egl) egl = dlopen(nullptr, RTLD_NOW | RTLD_LOCAL); /* already loaded */
    if (egl) {
      getDisplay = reinterpret_cast<GetDisplayFn>(dlsym(egl, "eglGetCurrentDisplay"));
      getContext = reinterpret_cast<GetContextFn>(dlsym(egl, "eglGetCurrentContext"));
      getSurface = reinterpret_cast<GetSurfaceFn>(dlsym(egl, "eglGetCurrentSurface"));
    }
  }
  /* EGL_DRAW = 0x3059, EGL_READ = 0x305A */
  LOGI("EGL_STATE %s display=%p context=%p draw=%p read=%p", stage ? stage : "?",
       getDisplay ? getDisplay() : nullptr, getContext ? getContext() : nullptr,
       getSurface ? getSurface(0x3059) : nullptr, getSurface ? getSurface(0x305A) : nullptr);
}
