// HarmonyOS platform NDK -> Linux guest implementation.
//
// Every function declared by guest/compat/include/{hilog,native_window,napi,
// ohaudio,native_image,native_vsync,ace} lands here.  Three rules shape it:
//
//   1. Nothing may call into the HarmonyOS runtime.  Whatever needs a platform
//      service goes out through a `phx.*` hostcall (see phx_guest_abi.h), and
//      when the host has not registered that hostcall yet the call degrades to
//      a documented local stub instead of failing the guest.
//   2. Handles are guest-side table entries, never host pointers.  This is the
//      same rule docs/HOSTCALL_ABI.md states for ANativeWindow*: the guest owns
//      the token space and the host only ever sees ids.
//   3. Anything that has to be driven periodically (touch, vsync) is serviced
//      from a single pump the guest calls on its own thread, not from a thread
//      this file spawns.  A thread created here would issue svc #3 from a
//      thread whose GuestThread the host may not have bound.
//
// Deliberate stubs (see the report): ARKUI/JS (napi), the video decoder, and
// window buffer dequeue.  The first two are unreachable in this port, the third
// waits for the platform agent's swapchain.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "ace/xcomponent/native_interface_xcomponent.h"
#include "hilog/log.h"
#include "napi/native_api.h"
#include "native_image/native_image.h"
#include "native_vsync/native_vsync.h"
#include "native_window/external_window.h"
#include "ohaudio/native_audiostreambuilder.h"
#include "phx_guest_abi.h"

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------

namespace {

// HarmonyOS writes either "%{public}s" or "%{private}s".  Neither is a printf
// conversion, so both markers are removed and the plain conversion is kept;
// the privacy distinction is meaningless once the line goes to the host log.
size_t StripPrivacyImpl(const char* in, char* out, size_t capacity, int* truncated) {
  size_t written = 0;
  if (truncated) *truncated = 0;
  if (!in || !out || capacity == 0) return 0;
  for (const char* p = in; *p;) {
    if (p[0] == '%' && p[1] == '{') {
      const char* close = strchr(p + 2, '}');
      if (close && (size_t)(close - (p + 2)) <= 8) {
        // Drop the privacy annotation but keep the '%': "%{public}zu" has to
        // become "%zu", not "zu", or the line stops being a format string and
        // every argument after it prints as literal text.
        if (written + 1 >= capacity) {
          if (truncated) *truncated = 1;
          break;
        }
        out[written++] = '%';
        p = close + 1;
        continue;
      }
    }
    if (written + 1 >= capacity) {
      if (truncated) *truncated = 1;
      break;
    }
    out[written++] = *p++;
  }
  out[written] = '\0';
  return written;
}

const char* LevelName(LogLevel level) {
  switch (level) {
    case LOG_DEBUG: return "D";
    case LOG_INFO: return "I";
    case LOG_WARN: return "W";
    case LOG_ERROR: return "E";
    default: return "F";
  }
}

// One log line maximum.  Longer lines are truncated: the adapter logs are
// diagnostic and a runaway line must not turn into an allocation storm.
constexpr size_t kLogLineMax = 4096;

// Host logging goes through `phx.log.write`, which appends the newline itself.

// ---------------------------------------------------------------------------
// Log level
// ---------------------------------------------------------------------------
//
// The host is the single source of truth: the overlay menu changes it, and a
// restart must not be required for the change to take effect (the whole reason
// to switch it off is that a wedged or slow session needs relief *now*).
//
// The level is re-read at most once every kLevelRefreshFrames frames rather than
// on every log call.  A hostcall per log line would cost more than the log line
// it is trying to save, and 60 frames is far below the latency a human can
// perceive when toggling a menu row.

// Declared here, defined just below, so OH_LOG_VPrint can gate on it.
bool ReaGuestLogEnabled(LogLevel level);

namespace {

// LogLevel's numeric values are part of the host contract (0=error, 1=warn,
// 2=info, 3=debug).  OHOS's own enum is the *opposite* ordering -- see
// guest/compat/include/hilog/log.h: LOG_DEBUG=3, LOG_INFO=4, LOG_WARN=5,
// LOG_ERROR=6, LOG_FATAL=7 -- so a higher OHOS value is a *more* severe line.
// That inversion is the one thing this function must not get wrong, which is
// why it is spelled out rather than left implicit.
int g_guestLogLevel = 2;   // kInfo: the historical default
std::atomic<uint32_t> g_levelFrame{0};

constexpr uint32_t kLevelRefreshFrames = 60;

// Host threshold (0=error .. 3=debug) -> the LEAST severe OHOS level still
// allowed through.  A line is emitted when its severity is >= this value.
int ThresholdToOhos(int threshold) {
  switch (threshold) {
    case 0:  return LOG_ERROR;   // errors and worse only
    case 1:  return LOG_WARN;    // + warnings
    case 2:  return LOG_INFO;    // + info (default)
    default: return LOG_DEBUG;   // + debug: everything
  }
}

}  // namespace

// True when a line of this level should be emitted.  Called on the hot path, so
// the steady state is one atomic increment plus one compare.
bool ReaGuestLogEnabled(LogLevel level) {
#if defined(__aarch64__)
  const uint32_t frame = g_levelFrame.fetch_add(1, std::memory_order_relaxed);
  if (frame % kLevelRefreshFrames == 0) {
    const uint64_t host = phx_hc0(PHX_HC_LOG_LEVEL);
    g_guestLogLevel = host > 3 ? 3 : static_cast<int>(host);
  }
#endif
  // OHOS orders levels by INCREASING severity (DEBUG=3 < INFO=4 < WARN=5 <
  // ERROR=6 < FATAL=7), so the threshold is a floor, not a ceiling: emit when
  // the line is at least as severe as the floor.
  //
  // The opposite comparison is easy to write and looks right, so to be explicit:
  // `level <= floor` would suppress only FATAL at log_level=0 and let every
  // info line through.  That is exactly what the first version did -- it passed
  // review and then showed up as "the gate does nothing" (825 vs 823 I/ lines).
  return static_cast<int>(level) >= ThresholdToOhos(g_guestLogLevel);
}
//
// The return value cannot tell success from failure: HostLogWrite sets x0=0 and
// an unregistered name leaves x0 holding the argument we passed (non-zero), but
// both also look like an ordinary value.  The build target is the reliable
// discriminator, so the branch is compile-time: in the guest the host owns the
// log (duplicating it to stderr would print every line twice), and off-target
// -- the host unit tests -- stderr is the only place to write.
void EmitLine(const char* line) {
#if defined(__aarch64__)
  phx_hc1(PHX_HC_LOG_WRITE, (uint64_t)(uintptr_t)line);
#else
  fputs(line, stderr);
  fputc('\n', stderr);
#endif
}

}  // namespace

size_t OH_LOG_StripPrivacy(const char* in, char* out, size_t capacity, int* truncated) {
  return StripPrivacyImpl(in, out, capacity, truncated);
}

int OH_LOG_VPrint(LogType type, LogLevel level, const unsigned int domain, const char* tag, const char* fmt, va_list ap) {
  (void)type;
  // Drop suppressed lines before any formatting work.  Formatting first and
  // discarding afterwards would still pay the vsnprintf and the hostcall
  // crossing, which is exactly the cost the level switch exists to avoid.
  if (!ReaGuestLogEnabled(level)) return 0;

  char plain[kLogLineMax];
  int truncatedPlain = 0;
  StripPrivacyImpl(fmt, plain, sizeof(plain), &truncatedPlain);

  char body[kLogLineMax];
  int n = vsnprintf(body, sizeof(body), plain, ap);
  if (n < 0) return 0;
  if ((size_t)n >= sizeof(body)) n = (int)sizeof(body) - 1;

  // "I/TransAsset(0000): message" mirrors hilog's own layout closely enough that
  // existing greps in the adapter's tooling still match on tag and level.
  char line[kLogLineMax];
  int total = snprintf(line, sizeof(line), "%s/%s(%04x): %s", LevelName(level), tag ? tag : "phx",
                       domain & 0xffffu, body);
  if (total < 0) return 0;
  if ((size_t)total >= sizeof(line)) total = (int)sizeof(line) - 1;
  if (truncatedPlain) {
    // Mark a truncated format so a reader does not mistake it for a whole line.
    line[total++] = '~';
    line[total] = '\0';
  }
  EmitLine(line);
  return total;
}

int OH_LOG_Print(LogType type, LogLevel level, unsigned int domain, const char* tag, const char* fmt, ...) {
  if (!fmt) return 0;
  va_list ap;
  va_start(ap, fmt);
  int result = OH_LOG_VPrint(type, level, domain, tag, fmt, ap);
  va_end(ap);
  return result;
}

// ---------------------------------------------------------------------------
// Window (OHNativeWindow)
// ---------------------------------------------------------------------------
//
// The handle table lives in guest memory and is keyed by surface id, because
// that is the only identity the platform layer has: on HarmonyOS ArkTS hands
// over a decimal surface id, and the same id comes back through
// OH_NativeWindow_GetSurfaceId.  Reference counting matches the HarmonyOS
// object semantics the adapter relies on (surface.cpp takes a reference in
// ReaUseNativeSurface and drops it when the lifecycle ends).

struct OHNativeWindow {
  uint64_t surfaceId = 0;
  int64_t hostHandle = 0;  // phx.window.* handle, 0 when the host had none
  int32_t width = 0, height = 0;
  int32_t format = 0;
  uint64_t usage = 0;
  int32_t stride = 0;
  int32_t swapInterval = 1;
  int32_t refs = 1;
  std::mutex mutex;
};

namespace {

std::mutex g_windowMutex;

std::map<uint64_t, OHNativeWindow*>& Windows() {
  static std::map<uint64_t, OHNativeWindow*>* table = new std::map<uint64_t, OHNativeWindow*>();
  return *table;
}

OHNativeWindow* LookupWindow(OHNativeWindow* window) {
  if (!window) return nullptr;
  std::lock_guard<std::mutex> lock(g_windowMutex);
  auto& table = Windows();
  auto it = table.find(window->surfaceId);
  if (it == table.end() || it->second != window) return nullptr;
  return window;
}

void DestroyWindowImpl(OHNativeWindow* window) {
  if (!window) return;
  if (window->hostHandle) phx_hc1(PHX_HC_WINDOW_DESTROY, (uint64_t)window->hostHandle);
  delete window;
}

}  // namespace

extern "C" int32_t OH_NativeWindow_CreateNativeWindowFromSurfaceId(uint64_t surfaceId, OHNativeWindow** window) {
  if (!window) return -1;
  *window = nullptr;
  std::lock_guard<std::mutex> lock(g_windowMutex);
  auto& table = Windows();
  auto it = table.find(surfaceId);
  if (it != table.end()) {
    it->second->refs++;
    *window = it->second;
    return 0;
  }
  auto* created = new OHNativeWindow();
  created->surfaceId = surfaceId;
  // The host may already know this surface (it created the window and handed
  // the id to the platform layer).  When it does not, the handle stays 0 and
  // geometry falls back to whatever SET_BUFFER_GEOMETRY told us.
  created->hostHandle = (int64_t)phx_hc1(PHX_HC_WINDOW_ACQUIRE_SURFACE, surfaceId);
  if (created->hostHandle > 0) {
    uint64_t geometry = phx_hc1(PHX_HC_WINDOW_GEOMETRY, (uint64_t)created->hostHandle);
    created->width = (int32_t)phx_unpack_w(geometry);
    created->height = (int32_t)phx_unpack_h(geometry);
  }
  table[surfaceId] = created;
  *window = created;
  return 0;
}

extern "C" int32_t OH_NativeWindow_DestroyNativeWindow(OHNativeWindow* window) {
  if (!window) return -1;
  std::lock_guard<std::mutex> lock(g_windowMutex);
  auto& table = Windows();
  auto it = table.find(window->surfaceId);
  if (it != table.end() && it->second == window) {
    if (--window->refs <= 0) {
      table.erase(it);
      DestroyWindowImpl(window);
    }
  }
  return 0;
}

extern "C" int32_t OH_NativeWindow_GetSurfaceId(OHNativeWindow* window, uint64_t* surfaceId) {
  if (!surfaceId || !LookupWindow(window)) return -1;
  *surfaceId = window->surfaceId;
  return 0;
}

extern "C" int32_t OH_NativeWindow_NativeObjectReference(void* obj) {
  auto* window = static_cast<OHNativeWindow*>(obj);
  if (!LookupWindow(window)) return -1;
  std::lock_guard<std::mutex> lock(g_windowMutex);
  window->refs++;
  return 0;
}

extern "C" int32_t OH_NativeWindow_NativeObjectUnreference(void* obj) {
  auto* window = static_cast<OHNativeWindow*>(obj);
  if (!LookupWindow(window)) return -1;
  std::lock_guard<std::mutex> lock(g_windowMutex);
  if (--window->refs > 0) return 0;
  auto& table = Windows();
  table.erase(window->surfaceId);
  DestroyWindowImpl(window);
  return 0;
}

extern "C" int32_t OH_NativeWindow_GetNativeObjectMagic(void* obj) {
  (void)obj;
  return 0xE5A5A5A5;
}

extern "C" int32_t OH_NativeWindow_NativeWindowHandleOpt(OHNativeWindow* window, int code, ...) {
  if (!LookupWindow(window)) return -1;
  // HarmonyOS' GET_BUFFER_GEOMETRY takes (height*, width*) -- height first.
  // surface.cpp and pthread_abi.cpp both pass (&height, &width), so this order
  // is load-bearing.
  va_list ap;
  va_start(ap, code);
  int32_t result = 0;
  switch (code) {
    case GET_BUFFER_GEOMETRY: {
      int32_t* height = va_arg(ap, int32_t*);
      int32_t* width = va_arg(ap, int32_t*);
      if (!height || !width) {
        result = -1;
        break;
      }
      std::lock_guard<std::mutex> lock(g_windowMutex);
      if (window->hostHandle > 0) {
        uint64_t geometry = phx_hc1(PHX_HC_WINDOW_GEOMETRY, (uint64_t)window->hostHandle);
        if (phx_unpack_w(geometry) && phx_unpack_h(geometry)) {
          // The host reports LOGICAL units.  Buffer geometry is device pixels, so
          // multiply in the output scale: without this a geometry re-query would
          // silently undo the HiDPI sizing and hand the engine a logical-sized
          // render target again, which the compositor then stretches.
          int32_t scale = 1;
          uint64_t host_scale = phx_hc1(PHX_HC_WINDOW_BUFFER_SCALE, (uint64_t)window->hostHandle);
          if (host_scale >= 1 && host_scale <= 4) scale = (int32_t)host_scale;
          window->width = (int32_t)phx_unpack_w(geometry) * scale;
          window->height = (int32_t)phx_unpack_h(geometry) * scale;
        }
      }
      *height = window->height;
      *width = window->width;
      break;
    }
    case SET_BUFFER_GEOMETRY: {
      int32_t width = va_arg(ap, int32_t);
      int32_t height = va_arg(ap, int32_t);
      std::lock_guard<std::mutex> lock(g_windowMutex);
      window->width = width;
      window->height = height;
      if (window->hostHandle > 0) {
        // The host's window size is LOGICAL, but callers pass buffer geometry in
        // DEVICE pixels (that is what a real ANativeWindow takes).  Divide the
        // scale back out before forwarding, otherwise a HiDPI window would be
        // asked to resize to device pixels and the host would then allocate a
        // buffer of device*scale - a runaway that doubles the window each time.
        int32_t scale = 1;
        uint64_t host_scale = phx_hc1(PHX_HC_WINDOW_BUFFER_SCALE, (uint64_t)window->hostHandle);
        if (host_scale >= 1 && host_scale <= 4) scale = (int32_t)host_scale;
        const int32_t logical_w = width > 0 ? width / scale : width;
        const int32_t logical_h = height > 0 ? height / scale : height;
        phx_hc3(PHX_HC_WINDOW_SET_GEOMETRY, (uint64_t)window->hostHandle,
                (uint64_t)(uint32_t)logical_w, (uint64_t)(uint32_t)logical_h);
      }
      break;
    }
    case GET_FORMAT:
      *va_arg(ap, int32_t*) = window->format;
      break;
    case SET_FORMAT:
      window->format = va_arg(ap, int32_t);
      break;
    case GET_USAGE:
      *va_arg(ap, uint64_t*) = window->usage;
      break;
    case SET_USAGE:
      window->usage = va_arg(ap, uint64_t);
      break;
    case GET_STRIDE:
      *va_arg(ap, int32_t*) = window->stride ? window->stride : window->width;
      break;
    case SET_STRIDE:
      window->stride = va_arg(ap, int32_t);
      break;
    case GET_SWAP_INTERVAL:
      *va_arg(ap, int32_t*) = window->swapInterval;
      break;
    case SET_SWAP_INTERVAL:
      window->swapInterval = va_arg(ap, int32_t);
      break;
    default:
      // SET/GET for the remaining ops have no guest-side meaning yet.
      result = -1;
      break;
  }
  va_end(ap);
  return result;
}

extern "C" int32_t OH_NativeWindow_NativeWindowSetScalingMode(OHNativeWindow* window, uint32_t sequence, int32_t mode) {
  (void)window;
  (void)sequence;
  (void)mode;
  return LookupWindow(window) ? 0 : -1;
}

extern "C" int32_t OH_NativeWindow_NativeWindowSetMetaData(OHNativeWindow* window, uint32_t sequence, int32_t size,
                                                           const void* metaData) {
  (void)window;
  (void)sequence;
  (void)size;
  (void)metaData;
  return LookupWindow(window) ? 0 : -1;
}

extern "C" int32_t OH_NativeWindow_NativeWindowSetMetaDataSet(OHNativeWindow* window, uint32_t sequence, uint32_t tag,
                                                              int32_t size, const void* metaData) {
  (void)window;
  (void)sequence;
  (void)tag;
  (void)size;
  (void)metaData;
  return LookupWindow(window) ? 0 : -1;
}

extern "C" int32_t OH_NativeWindow_NativeWindowSetTunnelHandle(OHNativeWindow* window, const void* handle) {
  (void)window;
  (void)handle;
  return LookupWindow(window) ? 0 : -1;
}

extern "C" int32_t OH_NativeWindow_NativeWindowSetBufferHold(OHNativeWindow* window) {
  return LookupWindow(window) ? 0 : -1;
}

extern "C" int32_t OH_NativeWindow_SetBufferHold(OHNativeWindow* window) {
  return LookupWindow(window) ? 0 : -1;
}

// Buffer dequeue is the platform agent's swapchain: until phx.window.swap is
// married to an EGL surface in the guest proxy, no buffer can be handed out.
extern "C" int32_t OH_NativeWindow_NativeWindowRequestBuffer(OHNativeWindow* window, OHNativeWindowBuffer** buffer,
                                                             int* fenceFd) {
  (void)window;
  if (buffer) *buffer = nullptr;
  if (fenceFd) *fenceFd = -1;
  return -1;
}

extern "C" int32_t OH_NativeWindow_NativeWindowFlushBuffer(OHNativeWindow* window, OHNativeWindowBuffer* buffer,
                                                           int fenceFd, Region region) {
  (void)window;
  (void)buffer;
  (void)fenceFd;
  (void)region;
  return -1;
}

extern "C" int32_t OH_NativeWindow_NativeWindowAbortBuffer(OHNativeWindow* window, OHNativeWindowBuffer* buffer) {
  (void)window;
  (void)buffer;
  return -1;
}

// Guest-side helper: the XComponent's size, from the window table.  Zero when
// no window has been created yet, so callers can fall back to their own
// default.  Used by the platform bootstrap, by guest/src, and by
// ReaShim_GetNativeWindowSize below.
extern "C" void ReaCompatWindowGeometry(int32_t* width, int32_t* height) {
  std::lock_guard<std::mutex> lock(g_windowMutex);
  auto& table = Windows();
  if (table.empty()) {
    if (width) *width = 0;
    if (height) *height = 0;
    return;
  }
  auto* window = table.begin()->second;
  if (width) *width = window->width;
  if (height) *height = window->height;
}

// ---------------------------------------------------------------------------
// XComponent + touch
// ---------------------------------------------------------------------------

struct OH_NativeXComponent {
  std::mutex mutex;
  OH_NativeXComponent_Callback callback{};
  bool hasCallback = false;
  void (*frameCallback)(OH_NativeXComponent*, uint64_t, uint64_t) = nullptr;
  OH_NativeXComponent_ExpectedRateRange rateRange{30, 60, 60};
  // Snapshot handed to GetTouchEvent during the DispatchTouchEvent call; the
  // adapter reads only the frame-end state from here.
  OH_NativeXComponent_TouchEvent snapshot{};
  OH_NativeXComponent_HistoricalPoint history[16];
  int32_t historyCount = 0;
  uint64_t nextFrameNs = 0;
};

namespace {

std::mutex g_componentMutex;

std::vector<OH_NativeXComponent*>& Components() {
  static std::vector<OH_NativeXComponent*>* list = new std::vector<OH_NativeXComponent*>();
  return *list;
}

// Pointer id -> last known position/state, so a Move or Up event which only
// carries the changed pointer still produces a complete frame set.  The adapter
// expects `touchPoints` to hold every pressed pointer (native_touch.cpp:88).
struct TrackedPoint {
  float x = 0, y = 0;
  bool pressed = false;
};

void DispatchTouchFrame(OH_NativeXComponent* component, OH_NativeXComponent_TouchEventType type, int32_t changedId,
                        float changedX, float changedY, int64_t stampNs, std::map<int32_t, TrackedPoint>* tracked) {
  OH_NativeXComponent_TouchEvent event{};
  event.type = type;
  event.id = changedId;
  event.x = changedX;
  event.y = changedY;
  event.timeStamp = stampNs;
  uint32_t count = 0;
  for (const auto& item : *tracked) {
    if (count >= OH_NATIVE_XCOMPONENT_MAX_TOUCH_POINTS_NUMBER) break;
    const TrackedPoint& point = item.second;
    if (!point.pressed && item.first != changedId) continue;
    OH_NativeXComponent_TouchPoint& slot = event.touchPoints[count++];
    slot.id = item.first;
    slot.x = point.x;
    slot.y = point.y;
    slot.screenX = point.x;
    slot.screenY = point.y;
    slot.isPressed = point.pressed || item.first == changedId;
    slot.type = type;
    slot.timeStamp = stampNs;
  }
  event.numPoints = count;

  // Snapshot the callback under the lock, then invoke it with no lock held: the
  // adapter's DispatchTouchEvent re-enters OH_NativeXComponent_GetTouchEvent,
  // which takes the same mutex.
  OH_NativeXComponent_Callback callback{};
  bool dispatch = false;
  {
    std::lock_guard<std::mutex> lock(component->mutex);
    component->snapshot = event;
    component->historyCount = 0;
    if (component->hasCallback && component->callback.DispatchTouchEvent) {
      callback = component->callback;
      dispatch = true;
    }
  }
  if (dispatch) callback.DispatchTouchEvent(component, nullptr);
}

}  // namespace

extern "C" int32_t OH_NativeXComponent_RegisterCallback(OH_NativeXComponent* component,
                                                        OH_NativeXComponent_Callback* callback) {
  if (!component || !callback) return OH_NATIVEXCOMPONENT_RESULT_BAD_PARAMETER;
  std::lock_guard<std::mutex> lock(component->mutex);
  component->callback = *callback;
  component->hasCallback = true;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_UnregisterCallback(OH_NativeXComponent* component,
                                                          OH_NativeXComponent_Callback* callback) {
  (void)callback;
  if (!component) return OH_NATIVEXCOMPONENT_RESULT_BAD_PARAMETER;
  std::lock_guard<std::mutex> lock(component->mutex);
  component->hasCallback = false;
  memset(&component->callback, 0, sizeof(component->callback));
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_RegisterOnFrameCallback(
    OH_NativeXComponent* component, void (*callback)(OH_NativeXComponent*, uint64_t, uint64_t)) {
  if (!component) return OH_NATIVEXCOMPONENT_RESULT_BAD_PARAMETER;
  std::lock_guard<std::mutex> lock(component->mutex);
  component->frameCallback = callback;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_UnregisterOnFrameCallback(OH_NativeXComponent* component) {
  if (!component) return OH_NATIVEXCOMPONENT_RESULT_BAD_PARAMETER;
  std::lock_guard<std::mutex> lock(component->mutex);
  component->frameCallback = nullptr;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_SetExpectedFrameRateRange(OH_NativeXComponent* component,
                                                                 OH_NativeXComponent_ExpectedRateRange* range) {
  if (!component || !range) return OH_NATIVEXCOMPONENT_RESULT_BAD_PARAMETER;
  std::lock_guard<std::mutex> lock(component->mutex);
  component->rateRange = *range;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_GetXComponentId(OH_NativeXComponent* component, char* id, uint64_t* size) {
  if (!component || !id || !size || *size < 8) return OH_NATIVEXCOMPONENT_RESULT_BAD_PARAMETER;
  snprintf(id, (size_t)*size, "phx");
  *size = 3;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_GetXComponentSize(OH_NativeXComponent* component, const void* window,
                                                         uint64_t* width, uint64_t* height) {
  (void)window;
  if (!component || !width || !height) return OH_NATIVEXCOMPONENT_RESULT_BAD_PARAMETER;
  int32_t w = 0, h = 0;
  ReaCompatWindowGeometry(&w, &h);
  *width = (uint64_t)w;
  *height = (uint64_t)h;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_GetXComponentOffset(OH_NativeXComponent* component, const void* window,
                                                           double* x, double* y) {
  (void)component;
  (void)window;
  if (x) *x = 0;
  if (y) *y = 0;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_GetTouchEvent(OH_NativeXComponent* component, const void* window,
                                                     OH_NativeXComponent_TouchEvent* touchEvent) {
  (void)window;
  if (!component || !touchEvent) return OH_NATIVEXCOMPONENT_RESULT_BAD_PARAMETER;
  std::lock_guard<std::mutex> lock(component->mutex);
  *touchEvent = component->snapshot;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_GetTouchPointToolType(OH_NativeXComponent* component, uint32_t pointIndex,
                                                             OH_NativeXComponent_TouchPointToolType* toolType) {
  (void)component;
  (void)pointIndex;
  if (toolType) *toolType = OH_NATIVEXCOMPONENT_TOOL_TYPE_FINGER;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_GetTouchPointTiltX(OH_NativeXComponent* component, uint32_t pointIndex,
                                                          float* tiltX) {
  (void)component;
  (void)pointIndex;
  if (tiltX) *tiltX = 0;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_GetTouchPointTiltY(OH_NativeXComponent* component, uint32_t pointIndex,
                                                          float* tiltY) {
  (void)component;
  (void)pointIndex;
  if (tiltY) *tiltY = 0;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_GetHistoricalPoints(OH_NativeXComponent* component, const void* window,
                                                           int32_t* size,
                                                           OH_NativeXComponent_HistoricalPoint** historicalPoints) {
  (void)window;
  if (!component || !size || !historicalPoints) return OH_NATIVEXCOMPONENT_RESULT_BAD_PARAMETER;
  std::lock_guard<std::mutex> lock(component->mutex);
  *size = component->historyCount;
  *historicalPoints = component->historyCount ? component->history : nullptr;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_GetMouseEvent(OH_NativeXComponent* component, const void* window,
                                                     OH_NativeXComponent_MouseEvent* mouseEvent) {
  (void)component;
  (void)window;
  (void)mouseEvent;
  return OH_NATIVEXCOMPONENT_RESULT_FAILED;
}

extern "C" int32_t OH_NativeXComponent_RegisterMouseEventCallback(
    OH_NativeXComponent* component, void (*callback)(OH_NativeXComponent*, void*)) {
  (void)component;
  (void)callback;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_RegisterFocusEventCallback(
    OH_NativeXComponent* component, void (*callback)(OH_NativeXComponent*, void*)) {
  (void)component;
  (void)callback;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

extern "C" int32_t OH_NativeXComponent_RegisterKeyEventCallback(
    OH_NativeXComponent* component, void (*callback)(OH_NativeXComponent*, void*)) {
  (void)component;
  (void)callback;
  return OH_NATIVEXCOMPONENT_RESULT_SUCCESS;
}

// ---------------------------------------------------------------------------
// The pump
// ---------------------------------------------------------------------------
//
// Called once per frame from the guest's own thread (guest/src after the frame
// counter advances, or the platform bootstrap).  It does two jobs:
//
//   * drains `phx.input.poll` into touch frames for every registered
//     XComponent callback, keeping the pressed set across events so a Move or
//     Up produces the full frame set the adapter's reconciliation expects;
//   * fires the XComponent frame callback at the requested rate, so the
//     adapter's pacer (ReaDisplayFrame) keeps seeing vsync timestamps even when
//     the host's swap does not drive them.
//
// Everything here is single-threaded by design; see the file header.

namespace {

std::mutex g_pumpMutex;
std::map<int32_t, TrackedPoint> g_tracked;
int64_t g_lastTouchNs = 0;

}  // namespace

extern "C" void ReaCompatPumpInput() {
  // Latency probe (PHX_TOUCH_LATENCY=1).  The host stamps every event with
  // CLOCK_MONOTONIC on arrival, so "now minus that stamp" at the moment the
  // event is handed to Unity is the real input->game latency: queue wait plus
  // the gap to the next pump.  Reported as a distribution rather than a single
  // number, because the interesting question is the tail.
  //
  // PlatformNowNs() lives in an anonymous namespace in platform_stubs.cpp, so it
  // is not visible here; this file reads the same clock directly instead.  Both
  // are CLOCK_MONOTONIC, which is what makes the host stamp and this reading
  // directly comparable.
  static const bool traceLatency = [] {
    const char* v = getenv("PHX_TOUCH_LATENCY");
    return v && *v && strcmp(v, "0") != 0;
  }();
  int64_t pumpNowNs = 0;
  if (traceLatency) {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    pumpNowNs = int64_t(now.tv_sec) * 1000000000LL + now.tv_nsec;
  }

  std::vector<OH_NativeXComponent*> components;
  {
    std::lock_guard<std::mutex> lock(g_componentMutex);
    components = Components();
  }
  if (components.empty()) {
    static int emptyLogs = 0;
    if (emptyLogs < 4) {
      ++emptyLogs;
      OH_LOG_Print(LOG_APP, LOG_WARN, 0, "TransTouch", "PUMP components=0 (touch path dead)");
    }
    return;
  }

  PhxInputEvent events[32];
  int count = (int)phx_hc3(PHX_HC_INPUT_POLL, (uint64_t)(uintptr_t)events, sizeof(events), 0);
  if (count < 0) count = 0;
  if (count > (int)(sizeof(events) / sizeof(events[0]))) count = (int)(sizeof(events) / sizeof(events[0]));

  int32_t winW = 0, winH = 0;
  ReaCompatWindowGeometry(&winW, &winH);
  const float scaleX = winW > 0 ? static_cast<float>(winW) : 1.0f;
  const float scaleY = winH > 0 ? static_cast<float>(winH) : 1.0f;

  if (count > 0) {
    static int pollLogs = 0;
    if (pollLogs < 24) {
      ++pollLogs;
      OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransTouch",
                   "PUMP count=%d comps=%zu win=%dx%d scale=%.1fx%.1f first act=%d x=%.4f y=%.4f id=%d",
                   count, components.size(), winW, winH, scaleX, scaleY, (int)events[0].action,
                   (double)events[0].x, (double)events[0].y, (int)events[0].pointer_id);
    }
    if (traceLatency) {
      // Only DOWN events are sampled: a drag produces hundreds of MOVEs whose
      // latency says nothing about when the player's press was seen.
      for (int i = 0; i < count; ++i) {
        if (events[i].action != PHX_INPUT_DOWN || events[i].time_ns <= 0) continue;
        static int64_t samples[512];
        static int sampleCount = 0;
        const double ms = (double)(pumpNowNs - events[i].time_ns) / 1e6;
        if (ms < 0 || ms > 1000.0) continue;
        if (sampleCount < (int)(sizeof(samples) / sizeof(samples[0]))) {
          samples[sampleCount++] = (int64_t)(ms * 1000.0);
        }
        if (sampleCount > 0 && (sampleCount % 16 == 0 || sampleCount == 1)) {
          // Insertion sort once, then report mean / p50 / p95 / max.
          for (int a = 1; a < sampleCount; ++a) {
            int64_t key = samples[a];
            int b = a - 1;
            while (b >= 0 && samples[b] > key) { samples[b + 1] = samples[b]; --b; }
            samples[b + 1] = key;
          }
          double sum = 0;
          for (int a = 0; a < sampleCount; ++a) sum += (double)samples[a] / 1000.0;
          OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransTouch",
                       "TOUCH_LATENCY n=%d mean=%.2fms p50=%.2fms p95=%.2fms max=%.2fms",
                       sampleCount, sum / sampleCount,
                       (double)samples[sampleCount / 2] / 1000.0,
                       (double)samples[(sampleCount * 95) / 100] / 1000.0,
                       (double)samples[sampleCount - 1] / 1000.0);
        }
      }
    }
  }

  std::lock_guard<std::mutex> pump(g_pumpMutex);
  for (int i = 0; i < count; ++i) {
    const PhxInputEvent& ev = events[i];
    const float px = ev.x * scaleX;
    const float py = ev.y * scaleY;
    TrackedPoint& point = g_tracked[ev.pointer_id];
    point.x = px;
    point.y = py;
    OH_NativeXComponent_TouchEventType type = OH_NATIVEXCOMPONENT_MOVE;
    switch (ev.action) {
      case PHX_INPUT_DOWN: point.pressed = true; type = OH_NATIVEXCOMPONENT_DOWN; break;
      case PHX_INPUT_UP: point.pressed = false; type = OH_NATIVEXCOMPONENT_UP; break;
      case PHX_INPUT_CANCEL:
        point.pressed = false;
        type = OH_NATIVEXCOMPONENT_CANCEL;
        break;
      default: break;
    }
    if (ev.time_ns > 0) g_lastTouchNs = ev.time_ns;
    for (auto* component : components)
      DispatchTouchFrame(component, type, ev.pointer_id, px, py, ev.time_ns, &g_tracked);
    if (ev.action == PHX_INPUT_UP || ev.action == PHX_INPUT_CANCEL) g_tracked.erase(ev.pointer_id);
  }
}

extern "C" void ReaCompatPumpFrames(uint64_t nowNs) {
  std::vector<OH_NativeXComponent*> components;
  {
    std::lock_guard<std::mutex> lock(g_componentMutex);
    components = Components();
  }
  for (auto* component : components) {
    void (*callback)(OH_NativeXComponent*, uint64_t, uint64_t) = nullptr;
    uint64_t due = 0;
    {
      std::lock_guard<std::mutex> lock(component->mutex);
      callback = component->frameCallback;
      if (!callback) continue;
      if (!component->nextFrameNs) {
        component->nextFrameNs = nowNs;
      }
      if (component->nextFrameNs > nowNs) continue;
      int hz = component->rateRange.expected > 0 ? component->rateRange.expected : 60;
      if (hz < 24) hz = 24;
      if (hz > 240) hz = 240;
      due = component->nextFrameNs;
      component->nextFrameNs = due + (uint64_t)(1000000000ull / (uint64_t)hz);
      if (component->nextFrameNs <= nowNs) component->nextFrameNs = nowNs + (uint64_t)(1000000000ull / (uint64_t)hz);
    }
    callback(component, nowNs, due + (uint64_t)(1000000000ull / 60));
  }
}

extern "C" OH_NativeXComponent* ReaCompatCreateComponent() {
  auto* component = new OH_NativeXComponent();
  std::lock_guard<std::mutex> lock(g_componentMutex);
  Components().push_back(component);
  return component;
}

extern "C" void ReaCompatDestroyComponent(OH_NativeXComponent* component) {
  if (!component) return;
  std::lock_guard<std::mutex> lock(g_componentMutex);
  auto& list = Components();
  for (size_t i = 0; i < list.size(); ++i) {
    if (list[i] == component) {
      list.erase(list.begin() + (long)i);
      break;
    }
  }
  delete component;
}

// ---------------------------------------------------------------------------
// napi stubs
// ---------------------------------------------------------------------------
//
// There is no JS engine in this port: ArkTS hands nothing to the guest, so
// every entry point fails cleanly and the adapter's guards
// (`if (napi_... != napi_ok) return;`) take the "not available" path.  The two
// exceptions are has_named_property (reports "absent" so the ArkTS export probe
// exits at once) and the async-work/queue calls, which never get that far.

extern "C" void napi_module_register(napi_module* mod) {
  (void)mod;
}

extern "C" napi_status napi_get_module_property(napi_env env, const char* utf8name, napi_value* result) {
  (void)env;
  (void)utf8name;
  if (result) *result = nullptr;
  return napi_generic_failure;
}

extern "C" napi_status napi_set_module_export(napi_env env, napi_value exports, napi_value value,
                                               const char* utf8name) {
  (void)env;
  (void)exports;
  (void)value;
  (void)utf8name;
  return napi_generic_failure;
}

#define PHX_NAPI_STUB_FAIL(name, ...)                       \
  extern "C" napi_status name(__VA_ARGS__) {                \
    return napi_generic_failure;                            \
  }

extern "C" napi_status napi_has_named_property(napi_env env, napi_value object, const char* utf8name, bool* result) {
  (void)env;
  (void)object;
  (void)utf8name;
  if (result) *result = false;
  return napi_ok;
}

extern "C" napi_status napi_get_array_length(napi_env env, napi_value value, uint32_t* result) {
  (void)env;
  (void)value;
  if (result) *result = 0;
  return napi_ok;
}

extern "C" napi_status napi_create_object(napi_env env, napi_value* result) {
  (void)env;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_create_array(napi_env env, napi_value* result) {
  (void)env;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_create_array_with_length(napi_env env, size_t length, napi_value* result) {
  (void)env;
  (void)length;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_create_string_utf8(napi_env env, const char* str, size_t length, napi_value* result) {
  (void)env;
  (void)str;
  (void)length;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_create_double(napi_env env, double value, napi_value* result) {
  (void)env;
  (void)value;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_create_int32(napi_env env, int32_t value, napi_value* result) {
  (void)env;
  (void)value;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_create_uint32(napi_env env, uint32_t value, napi_value* result) {
  (void)env;
  (void)value;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_create_int64(napi_env env, int64_t value, napi_value* result) {
  (void)env;
  (void)value;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_get_named_property(napi_env env, napi_value object, const char* utf8name,
                                               napi_value* result) {
  (void)env;
  (void)object;
  (void)utf8name;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_set_named_property(napi_env env, napi_value object, const char* utf8name,
                                               napi_value value) {
  (void)env;
  (void)object;
  (void)utf8name;
  (void)value;
  return napi_generic_failure;
}
extern "C" napi_status napi_get_element(napi_env env, napi_value object, uint32_t index, napi_value* result) {
  (void)env;
  (void)object;
  (void)index;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_set_element(napi_env env, napi_value object, uint32_t index, napi_value value) {
  (void)env;
  (void)object;
  (void)index;
  (void)value;
  return napi_generic_failure;
}
extern "C" napi_status napi_define_properties(napi_env env, napi_value object, size_t property_count,
                                              const napi_property_descriptor* properties) {
  (void)env;
  (void)object;
  (void)property_count;
  (void)properties;
  return napi_generic_failure;
}
extern "C" napi_status napi_unwrap(napi_env env, napi_value js_object, void** result) {
  (void)env;
  (void)js_object;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_wrap(napi_env env, napi_value js_object, void* native_object, void* finalize_hint,
                                 void* finalize_cb, napi_ref* result) {
  (void)env;
  (void)js_object;
  (void)native_object;
  (void)finalize_hint;
  (void)finalize_cb;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_get_value_bool(napi_env env, napi_value value, bool* result) {
  (void)env;
  (void)value;
  if (result) *result = false;
  return napi_generic_failure;
}
extern "C" napi_status napi_get_value_double(napi_env env, napi_value value, double* result) {
  (void)env;
  (void)value;
  if (result) *result = 0;
  return napi_generic_failure;
}
extern "C" napi_status napi_get_value_int32(napi_env env, napi_value value, int32_t* result) {
  (void)env;
  (void)value;
  if (result) *result = 0;
  return napi_generic_failure;
}
extern "C" napi_status napi_get_value_uint32(napi_env env, napi_value value, uint32_t* result) {
  (void)env;
  (void)value;
  if (result) *result = 0;
  return napi_generic_failure;
}
extern "C" napi_status napi_get_value_int64(napi_env env, napi_value value, int64_t* result) {
  (void)env;
  (void)value;
  if (result) *result = 0;
  return napi_generic_failure;
}
extern "C" napi_status napi_get_value_string_utf8(napi_env env, napi_value value, char* buf, size_t bufsize,
                                                  size_t* result) {
  (void)env;
  (void)value;
  if (buf && bufsize) buf[0] = '\0';
  if (result) *result = 0;
  return napi_generic_failure;
}
extern "C" napi_status napi_get_boolean(napi_env env, bool value, napi_value* result) {
  (void)env;
  (void)value;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_get_null(napi_env env, napi_value* result) {
  (void)env;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_get_undefined(napi_env env, napi_value* result) {
  (void)env;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_typeof(napi_env env, napi_value value, napi_valuetype* result) {
  (void)env;
  (void)value;
  if (result) *result = napi_undefined_val;
  return napi_generic_failure;
}
extern "C" napi_status napi_get_typedarray_info(napi_env env, napi_value typedarray, napi_typedarray_type* type,
                                                size_t* length, void** data, napi_value* arraybuffer,
                                                size_t* byte_offset) {
  (void)env;
  (void)typedarray;
  if (type) *type = napi_uint8_array;
  if (length) *length = 0;
  if (data) *data = nullptr;
  if (arraybuffer) *arraybuffer = nullptr;
  if (byte_offset) *byte_offset = 0;
  return napi_generic_failure;
}
extern "C" napi_status napi_create_async_work(napi_env env, napi_value async_resource, napi_value async_resource_name,
                                              napi_async_execute_callback execute,
                                              napi_async_complete_callback complete, void* data,
                                              napi_async_work* result) {
  (void)env;
  (void)async_resource;
  (void)async_resource_name;
  (void)execute;
  (void)complete;
  (void)data;
  if (result) *result = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_delete_async_work(napi_env env, napi_async_work work) {
  (void)env;
  (void)work;
  return napi_generic_failure;
}
extern "C" napi_status napi_queue_async_work(napi_env env, napi_async_work work) {
  (void)env;
  (void)work;
  return napi_generic_failure;
}
extern "C" napi_status napi_cancel_async_work(napi_env env, napi_async_work work) {
  (void)env;
  (void)work;
  return napi_generic_failure;
}
extern "C" napi_status napi_create_promise(napi_env env, napi_deferred* deferred, napi_value* promise) {
  (void)env;
  if (deferred) *deferred = nullptr;
  if (promise) *promise = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_resolve_deferred(napi_env env, napi_deferred deferred, napi_value resolution) {
  (void)env;
  (void)deferred;
  (void)resolution;
  return napi_generic_failure;
}
extern "C" napi_status napi_reject_deferred(napi_env env, napi_deferred deferred, napi_value rejection) {
  (void)env;
  (void)deferred;
  (void)rejection;
  return napi_generic_failure;
}
extern "C" napi_status napi_get_cb_info(napi_env env, napi_callback_info cbinfo, size_t* argc, napi_value* argv,
                                        napi_value* this_arg, void** data) {
  (void)env;
  (void)cbinfo;
  if (argc) *argc = 0;
  (void)argv;
  if (this_arg) *this_arg = nullptr;
  if (data) *data = nullptr;
  return napi_generic_failure;
}
extern "C" napi_status napi_call_function(napi_env env, napi_value recv, napi_value func, size_t argc,
                                          const napi_value* argv, napi_value* result) {
  (void)env;
  (void)recv;
  (void)func;
  (void)argc;
  (void)argv;
  if (result) *result = nullptr;
  return napi_generic_failure;
}

// ---------------------------------------------------------------------------
// NativeImage
// ---------------------------------------------------------------------------
//
// A NativeImage is a producer-side window: the decoder would fill buffers and
// call the frame listener.  There is no decoder in the guest yet, so the image
// owns a window handle (so AcquireNativeWindow and geometry work) and the frame
// listener is stored for whoever starts producing.

struct OH_NativeImage {
  uint32_t textureId = 0;
  uint32_t textureTarget = 0;
  OHNativeWindow* window = nullptr;
  OH_OnFrameAvailableListener listener{};
  bool hasListener = false;
  bool dropBufferMode = false;
  int32_t width = 0, height = 0;
  std::mutex mutex;
};

extern "C" OH_NativeImage* OH_NativeImage_Create(uint32_t textureId, uint32_t textureTarget) {
  auto* image = new OH_NativeImage();
  image->textureId = textureId;
  image->textureTarget = textureTarget;
  // Each image gets its own synthetic surface id in a range that cannot collide
  // with the ids the platform layer distributes (which start at 1).
  static std::atomic<uint64_t> nextId{0x4D45000000000000ull};
  OHNativeWindow* window = nullptr;
  if (OH_NativeWindow_CreateNativeWindowFromSurfaceId(nextId++, &window) != 0 || !window) {
    delete image;
    return nullptr;
  }
  image->window = window;
  return image;
}

extern "C" int32_t OH_NativeImage_Destroy(OH_NativeImage** image) {
  if (!image || !*image) return -1;
  OH_NativeImage* target = *image;
  if (target->window) {
    OH_NativeWindow_DestroyNativeWindow(target->window);
    target->window = nullptr;
  }
  delete target;
  *image = nullptr;
  return 0;
}

extern "C" OHNativeWindow* OH_NativeImage_AcquireNativeWindow(OH_NativeImage* image) {
  if (!image) return nullptr;
  OH_NativeWindow_NativeObjectReference(image->window);
  return image->window;
}

extern "C" int32_t OH_NativeImage_ReleaseNativeWindow(OH_NativeImage* image, OHNativeWindow* window) {
  if (!image || !window) return -1;
  OH_NativeWindow_NativeObjectUnreference(window);
  return 0;
}

extern "C" int32_t OH_NativeImage_AttachContext(OH_NativeImage* image, uint32_t textureId) {
  if (!image) return -1;
  image->textureId = textureId;
  return 0;
}

extern "C" int32_t OH_NativeImage_DetachContext(OH_NativeImage* image) {
  if (!image) return -1;
  image->textureId = 0;
  return 0;
}

extern "C" int32_t OH_NativeImage_UpdateSurfaceImage(OH_NativeImage* image) {
  if (!image) return -1;
  // Without a producer there is no buffer to latch; report "no buffer" so the
  // caller keeps its last frame instead of rendering garbage.
  return OH_NATIVE_IMAGE_UPDATE_NO_BUFFER_AVAILABLE;
}

extern "C" int64_t OH_NativeImage_GetTimestamp(OH_NativeImage* image) {
  (void)image;
  return (int64_t)phx_hc0(PHX_HC_CLOCK_NOW_NS);
}

extern "C" int32_t OH_NativeImage_GetTransformMatrix(OH_NativeImage* image, float matrix[16]) {
  return OH_NativeImage_GetTransformMatrixV2(image, matrix);
}

extern "C" int32_t OH_NativeImage_GetTransformMatrixV2(OH_NativeImage* image, float matrix[16]) {
  if (!image || !matrix) return -1;
  static const float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  memcpy(matrix, kIdentity, sizeof(kIdentity));
  return 0;
}

extern "C" int32_t OH_NativeImage_GetSurfaceId(OH_NativeImage* image, uint64_t* surfaceId) {
  if (!image) return -1;
  return OH_NativeWindow_GetSurfaceId(image->window, surfaceId);
}

extern "C" int32_t OH_NativeImage_SetDropBufferMode(OH_NativeImage* image, bool isDropBufferMode) {
  if (!image) return -1;
  image->dropBufferMode = isDropBufferMode;
  return 0;
}

extern "C" int32_t OH_NativeImage_SetOnFrameAvailableListener(OH_NativeImage* image,
                                                              OH_OnFrameAvailableListener listener) {
  if (!image) return -1;
  std::lock_guard<std::mutex> lock(image->mutex);
  image->listener = listener;
  image->hasListener = listener.onFrameAvailable != nullptr;
  return 0;
}

extern "C" int32_t OH_NativeImage_UnsetOnFrameAvailableListener(OH_NativeImage* image) {
  if (!image) return -1;
  std::lock_guard<std::mutex> lock(image->mutex);
  image->hasListener = false;
  memset(&image->listener, 0, sizeof(image->listener));
  return 0;
}

extern "C" int32_t OH_NativeImage_GetBufferWidth(OH_NativeImage* image, int32_t* width) {
  if (!image || !width) return -1;
  *width = image->width;
  return 0;
}

extern "C" int32_t OH_NativeImage_GetBufferHeight(OH_NativeImage* image, int32_t* height) {
  if (!image || !height) return -1;
  *height = image->height;
  return 0;
}

// Producer hook: the decoder calls this once a buffer has been rendered into
// the image's window.  Firing the listener is what makes Unity's video texture
// advance.
extern "C" void ReaCompatImageNotifyFrame(void* raw, int32_t width, int32_t height) {
  auto* image = static_cast<OH_NativeImage*>(raw);
  if (!image) return;
  image->width = width;
  image->height = height;
  std::lock_guard<std::mutex> lock(image->mutex);
  if (image->hasListener && image->listener.onFrameAvailable) image->listener.onFrameAvailable(image->listener.context);
}

// ---------------------------------------------------------------------------
// Audio
// ---------------------------------------------------------------------------
//
// HarmonyOS' renderer is a platform-side pull thread that calls OnWriteData
// whenever it needs more PCM.  This port has no platform thread to borrow and
// must not create one: a thread created here would issue `svc #3` from a guest
// thread whose GuestThread the host has to bind (see the file header, rule 3).
// So the renderer is a *pull object*: Start() allocates a burst buffer, and the
// guest's pump (ReaCompatPumpAudio, called next to ReaCompatPumpFrames) asks
// OnWriteData for one burst at a time and ships it with `phx.audio.write`,
// which blocks on the host until the device has room.  That blocking write is
// what paces the guest; no clock is involved.
//
// Audio never appears in the guest at all: the renderer starts in kRunning so a
// guest that never calls Start still gets its OnWriteData pumped (the adapter's
// fmod path assumes the platform starts writing immediately).  If
// `phx.audio.open` fails -- no ALSA device, no null plugin, host without the
// audio group -- the renderer degrades to a discard sink that calls OnWriteData
// on the same cadence without a device, which keeps game logic and timing
// identical while producing silence.

enum AudioRendererState {
  kAudioStateCreated = 0,
  kAudioStateRunning = 1,
  kAudioStatePaused = 2,
  kAudioStateStopped = 3,
  kAudioStateReleased = 4,
};

// Mapping from HarmonyOS enums to the host's audio.h codes (host/platform/
// audio.h:143-154).  The two numbering schemes differ -- AUDIOSTREAM_USAGE_GAME
// is 10 while kUsageGame is 2 -- so this table is mandatory, not cosmetic.
int32_t HostSampleFormat(OH_AudioStream_SampleFormat format) {
  switch (format) {
    case AUDIOSTREAM_SAMPLE_S16LE: return 1;  // kFormatPcmI16
    case AUDIOSTREAM_SAMPLE_S32LE: return 4;  // kFormatPcmI32
    case AUDIOSTREAM_SAMPLE_F32LE: return 2;  // kFormatPcmFloat
    case AUDIOSTREAM_SAMPLE_S24LE: return 3;  // kFormatPcmI24Packed
    default: return 1;
  }
}

int32_t HostUsage(OH_AudioStream_Usage usage) {
  switch (usage) {
    case AUDIOSTREAM_USAGE_GAME: return 2;  // kUsageGame
    case AUDIOSTREAM_USAGE_MUSIC:
    case AUDIOSTREAM_USAGE_MOVIE:
    case AUDIOSTREAM_USAGE_AUDIOBOOK: return 1;  // kUsageMedia
    case AUDIOSTREAM_USAGE_VOICE_COMMUNICATION:
    case AUDIOSTREAM_USAGE_VOICE_ASSISTANT: return 3;  // kUsageVoice
    default: return 4;                                // kUsageNotification
  }
}

int32_t BytesPerSample(OH_AudioStream_SampleFormat format) {
  switch (format) {
    case AUDIOSTREAM_SAMPLE_U8: return 1;
    case AUDIOSTREAM_SAMPLE_S16LE: return 2;
    case AUDIOSTREAM_SAMPLE_S24LE: return 3;
    default: return 4;
  }
}

struct OH_AudioStreamBuilder {
  OH_AudioStream_Type type = AUDIOSTREAM_TYPE_RENDERER;
  int32_t samplingRate = 48000;
  int32_t channelCount = 2;
  OH_AudioStream_SampleFormat sampleFormat = AUDIOSTREAM_SAMPLE_S16LE;
  OH_AudioStream_EncodingType encodingType = AUDIOSTREAM_ENCODING_TYPE_RAW;
  OH_AudioStream_LatencyMode latencyMode = AUDIOSTREAM_LATENCY_MODE_FAST;
  OH_AudioStream_Usage usage = AUDIOSTREAM_USAGE_GAME;
  OH_AudioStream_SourceType sourceType = AUDIOSTREAM_SOURCE_TYPE_INVALID;
  int32_t frameSize = 0;
  OH_AudioRenderer_Callbacks rendererCallbacks{};
  void* rendererUser = nullptr;
  OH_AudioCapturer_Callbacks capturerCallbacks{};
  void* capturerUser = nullptr;
};

struct OH_AudioRenderer {
  std::mutex mutex;
  int32_t state = kAudioStateCreated;
  int32_t samplingRate = 48000;
  int32_t channelCount = 2;
  OH_AudioStream_SampleFormat sampleFormat = AUDIOSTREAM_SAMPLE_S16LE;
  OH_AudioStream_LatencyMode latencyMode = AUDIOSTREAM_LATENCY_MODE_FAST;
  OH_AudioStream_Usage usage = AUDIOSTREAM_USAGE_GAME;
  int32_t frameSize = 192;
  OH_AudioRenderer_Callbacks callbacks{};
  void* userData = nullptr;
  int64_t hostHandle = 0;      // phx.audio.open result, 0 when there is no device
  int64_t framePosition = 0;   // frames handed to the device since Start
  int64_t writtenBytes = 0;
};

struct OH_AudioCapturer {
  int32_t state = kAudioStateCreated;
};

namespace {

std::mutex g_rendererMutex;

std::vector<OH_AudioRenderer*>& Renderers() {
  static std::vector<OH_AudioRenderer*>* list = new std::vector<OH_AudioRenderer*>();
  return *list;
}

}  // namespace

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_Create(OH_AudioStreamBuilder** builder,
                                                             OH_AudioStream_Type type) {
  if (!builder) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  auto* created = new (std::nothrow) OH_AudioStreamBuilder();
  if (!created) return AUDIOSTREAM_ERROR_SYSTEM;
  created->type = type;
  *builder = created;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_Destroy(OH_AudioStreamBuilder* builder) {
  if (!builder) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  delete builder;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_SetSamplingRate(OH_AudioStreamBuilder* builder, int32_t rate) {
  if (!builder || rate <= 0) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  builder->samplingRate = rate;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_SetChannelCount(OH_AudioStreamBuilder* builder,
                                                                      int32_t channelCount) {
  if (!builder || channelCount <= 0) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  builder->channelCount = channelCount;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_SetSampleFormat(OH_AudioStreamBuilder* builder,
                                                                      OH_AudioStream_SampleFormat format) {
  if (!builder) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  builder->sampleFormat = format;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_SetEncodingType(OH_AudioStreamBuilder* builder,
                                                                       OH_AudioStream_EncodingType encodingType) {
  if (!builder) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  builder->encodingType = encodingType;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_SetLatencyMode(OH_AudioStreamBuilder* builder,
                                                                     OH_AudioStream_LatencyMode latencyMode) {
  if (!builder) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  builder->latencyMode = latencyMode;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_SetRendererInfo(OH_AudioStreamBuilder* builder,
                                                                      OH_AudioStream_Usage usage) {
  if (!builder) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  builder->usage = usage;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_SetCapturerInfo(OH_AudioStreamBuilder* builder,
                                                                      OH_AudioStream_SourceType source) {
  if (!builder) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  builder->sourceType = source;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_SetFrameSizeInCallback(OH_AudioStreamBuilder* builder,
                                                                              int32_t frameSize) {
  if (!builder || frameSize < 0) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  builder->frameSize = frameSize;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_SetRendererCallback(OH_AudioStreamBuilder* builder,
                                                                           OH_AudioRenderer_Callbacks callbacks,
                                                                           void* userData) {
  if (!builder) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  builder->rendererCallbacks = callbacks;
  builder->rendererUser = userData;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_SetCapturerCallback(OH_AudioStreamBuilder* builder,
                                                                           OH_AudioCapturer_Callbacks callbacks,
                                                                           void* userData) {
  if (!builder) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  builder->capturerCallbacks = callbacks;
  builder->capturerUser = userData;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_SetRendererOutputDeviceChangeCallback(
    OH_AudioStreamBuilder* builder, OH_AudioRenderer_OutputDeviceChangeCallback callback, void* userData) {
  (void)userData;
  if (!builder) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  // The host picks the device once at open time (audio.h:48-56); there is no
  // device-change event to forward yet.
  (void)callback;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_GenerateRenderer(OH_AudioStreamBuilder* builder,
                                                                        OH_AudioRenderer** renderer) {
  if (!builder || !renderer) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  auto* created = new (std::nothrow) OH_AudioRenderer();
  if (!created) return AUDIOSTREAM_ERROR_SYSTEM;
  created->samplingRate = builder->samplingRate;
  created->channelCount = builder->channelCount;
  created->sampleFormat = builder->sampleFormat;
  created->latencyMode = builder->latencyMode;
  created->usage = builder->usage;
  created->frameSize = builder->frameSize > 0 ? builder->frameSize : 0;
  created->callbacks = builder->rendererCallbacks;
  created->userData = builder->rendererUser;

  // Open the device eagerly so a headless run reports the failure once, at
  // setup, rather than on every pump.
  uint64_t handle = phx_hc5(PHX_HC_AUDIO_OPEN, (uint64_t)created->samplingRate, (uint64_t)created->channelCount,
                            (uint64_t)HostSampleFormat(created->sampleFormat),
                            (uint64_t)(created->frameSize > 0 ? created->frameSize : 256),
                            (uint64_t)HostUsage(created->usage));
  created->hostHandle = (int64_t)handle;
  {
    std::lock_guard<std::mutex> lock(g_rendererMutex);
    Renderers().push_back(created);
  }
  *renderer = created;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioStreamBuilder_GenerateCapturer(OH_AudioStreamBuilder* builder,
                                                                        OH_AudioCapturer** capturer) {
  (void)builder;
  if (!capturer) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  // No capture path exists in this port; the adapter only records Android's
  // RECORD_AUDIO intent, which has no listener.
  *capturer = nullptr;
  return AUDIOSTREAM_ERROR_INVALID_PARAM;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_Start(OH_AudioRenderer* renderer) {
  if (!renderer) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  std::lock_guard<std::mutex> lock(renderer->mutex);
  if (renderer->state == kAudioStateReleased) return AUDIOSTREAM_ERROR_ILLEGAL_STATE;
  renderer->state = kAudioStateRunning;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_Pause(OH_AudioRenderer* renderer) {
  if (!renderer) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  int64_t handle = 0;
  {
    std::lock_guard<std::mutex> lock(renderer->mutex);
    if (renderer->state == kAudioStateReleased) return AUDIOSTREAM_ERROR_ILLEGAL_STATE;
    renderer->state = kAudioStatePaused;
    handle = renderer->hostHandle;
  }
  if (handle > 0) phx_hc1(PHX_HC_AUDIO_PAUSE, (uint64_t)handle);
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_Stop(OH_AudioRenderer* renderer) {
  if (!renderer) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  int64_t handle = 0;
  {
    std::lock_guard<std::mutex> lock(renderer->mutex);
    if (renderer->state == kAudioStateReleased) return AUDIOSTREAM_ERROR_ILLEGAL_STATE;
    renderer->state = kAudioStateStopped;
    handle = renderer->hostHandle;
  }
  if (handle > 0) phx_hc1(PHX_HC_AUDIO_PAUSE, (uint64_t)handle);
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_Flush(OH_AudioRenderer* renderer) {
  if (!renderer) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  // The host has no flush: a partially written period cannot be retracted.
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_Release(OH_AudioRenderer* renderer) {
  if (!renderer) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  int64_t handle = 0;
  {
    std::lock_guard<std::mutex> lock(renderer->mutex);
    renderer->state = kAudioStateReleased;
    handle = renderer->hostHandle;
    renderer->hostHandle = 0;
  }
  if (handle > 0) phx_hc1(PHX_HC_AUDIO_CLOSE, (uint64_t)handle);
  {
    std::lock_guard<std::mutex> lock(g_rendererMutex);
    auto& list = Renderers();
    for (size_t i = 0; i < list.size(); ++i) {
      if (list[i] == renderer) {
        list.erase(list.begin() + (long)i);
        break;
      }
    }
  }
  delete renderer;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_GetCurrentState(OH_AudioRenderer* renderer, int32_t* state) {
  if (!renderer || !state) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  std::lock_guard<std::mutex> lock(renderer->mutex);
  *state = renderer->state;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_GetSamplingRate(OH_AudioRenderer* renderer, int32_t* rate) {
  if (!renderer || !rate) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  *rate = renderer->samplingRate;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_GetChannelCount(OH_AudioRenderer* renderer, int32_t* channelCount) {
  if (!renderer || !channelCount) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  *channelCount = renderer->channelCount;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_GetSampleFormat(OH_AudioRenderer* renderer,
                                                                  OH_AudioStream_SampleFormat* format) {
  if (!renderer || !format) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  *format = renderer->sampleFormat;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_GetLatencyMode(OH_AudioRenderer* renderer,
                                                                 OH_AudioStream_LatencyMode* mode) {
  if (!renderer || !mode) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  *mode = renderer->latencyMode;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_GetRendererInfo(OH_AudioRenderer* renderer,
                                                                 OH_AudioStream_Usage* usage) {
  if (!renderer || !usage) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  *usage = renderer->usage;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_GetFrameSizeInCallback(OH_AudioRenderer* renderer,
                                                                         int32_t* frameSize) {
  if (!renderer || !frameSize) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  *frameSize = renderer->frameSize;
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_GetTimestamp(OH_AudioRenderer* renderer, int64_t* framePosition,
                                                               int64_t* timestamp) {
  if (!renderer || !framePosition || !timestamp) return AUDIOSTREAM_ERROR_INVALID_PARAM;
  {
    std::lock_guard<std::mutex> lock(renderer->mutex);
    *framePosition = renderer->framePosition;
  }
  *timestamp = (int64_t)phx_hc0(PHX_HC_CLOCK_NOW_NS);
  return AUDIOSTREAM_SUCCESS;
}

extern "C" OH_AudioStream_Result OH_AudioRenderer_GetAudioTimestampInfo(OH_AudioRenderer* renderer,
                                                                       int64_t* framePosition, int64_t* timestamp) {
  return OH_AudioRenderer_GetTimestamp(renderer, framePosition, timestamp);
}

// ---------------------------------------------------------------------------
// The audio pump
// ---------------------------------------------------------------------------
//
// Fills one burst per registered renderer per call.  Deliberately one burst,
// not "catch up to the clock": `phx.audio.write` blocks until the device has
// room, so the pump's own cost is the pacing and a catch-up loop would only
// fight the device.  A guest that calls this at its frame rate therefore
// reaches an equilibrium of roughly (frame rate x burst) frames per second,
// which is what the adapter's fmod callback expects.

extern "C" void ReaCompatPumpAudio() {
  std::vector<OH_AudioRenderer*> renderers;
  {
    std::lock_guard<std::mutex> lock(g_rendererMutex);
    renderers = Renderers();
  }
  std::vector<int16_t> discard;
  for (auto* renderer : renderers) {
    OH_AudioRenderer_Callbacks callbacks{};
    void* userData = nullptr;
    int32_t channels = 2, frameSize = 256, hostHandle = 0;
    OH_AudioStream_SampleFormat format = AUDIOSTREAM_SAMPLE_S16LE;
    {
      std::lock_guard<std::mutex> lock(renderer->mutex);
      if (renderer->state != kAudioStateRunning) continue;
      callbacks = renderer->callbacks;
      userData = renderer->userData;
      channels = renderer->channelCount;
      frameSize = renderer->frameSize > 0 ? renderer->frameSize : 256;
      format = renderer->sampleFormat;
      hostHandle = (int32_t)renderer->hostHandle;
    }
    const size_t bytes = (size_t)frameSize * (size_t)channels * (size_t)BytesPerSample(format);
    if (bytes == 0 || bytes > (16u << 20)) continue;
    discard.resize(bytes / sizeof(int16_t));
    memset(discard.data(), 0, bytes);
    void* buffer = discard.data();
    if (callbacks.OH_AudioRenderer_OnWriteData)
      callbacks.OH_AudioRenderer_OnWriteData(renderer, userData, buffer, (int32_t)bytes);

    if (hostHandle > 0) {
      // 0 timeout = block until the period is complete (audio.h:70-74).
      phx_hc4(PHX_HC_AUDIO_WRITE, (uint64_t)(int64_t)hostHandle, (uint64_t)(uintptr_t)buffer, (uint64_t)frameSize,
              0);
    }
    {
      std::lock_guard<std::mutex> lock(renderer->mutex);
      renderer->framePosition += frameSize;
      renderer->writtenBytes += (int64_t)bytes;
    }
  }
}

// ---------------------------------------------------------------------------
// Guest-internal shims the JNI layer expects (guest/src/jni_emu_port.cpp).
//
// ReaShim_GetNativeWindowSize is declared there and used for Display/Surface
// metrics, but was never defined: the HarmonyOS build got the panel size from
// the XComponent instead.  Here it reads the same table the XComponent does, so
// the fake Android Display/Surface and the real window never disagree.
// ---------------------------------------------------------------------------

extern "C" int32_t ReaShim_GetNativeWindowSize(int32_t* width, int32_t* height) {
  int32_t w = 0, h = 0;
  ReaCompatWindowGeometry(&w, &h);
  if (w <= 0 || h <= 0) return 0;
  if (width) *width = w;
  if (height) *height = h;
  return 1;
}
