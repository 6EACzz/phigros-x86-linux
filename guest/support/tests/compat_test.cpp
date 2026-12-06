// Host-side test for the HarmonyOS compat layer (guest/compat/oh_compat.cpp).
//
// Everything exercised here is pure guest-side bookkeeping: hilog's privacy
// markers, the OHNativeWindow table and its argument order, and the geometry
// fallback that guest/src/jni_emu_port.cpp relies on.  The hostcall stubs in
// phx_guest_abi.h return 0 off aarch64, which is exactly the "host has not
// registered phx.window.*" case the code has to survive.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "hilog/log.h"
#include "native_window/external_window.h"

extern "C" int32_t ReaShim_GetNativeWindowSize(int32_t *width, int32_t *height);
extern "C" void ReaCompatWindowGeometry(int32_t *width, int32_t *height);

namespace {

int failed = 0;
int checks = 0;

void Check(const char *what, bool ok) {
  ++checks;
  if (!ok) {
    ++failed;
    std::printf("FAIL %s\n", what);
  } else {
    std::printf("ok   %s\n", what);
  }
}

void CheckEq(const char *what, long long got, long long want) {
  ++checks;
  if (got != want) {
    ++failed;
    std::printf("FAIL %s (got %lld, want %lld)\n", what, got, want);
  } else {
    std::printf("ok   %s (%lld)\n", what, got);
  }
}

/* Strips HarmonyOS' "%{public}"/"%{private}" markers out of a format string. */
std::string Strip(const char *in) {
  char out[512];
  int truncated = 0;
  size_t n = OH_LOG_StripPrivacy(in, out, sizeof(out), &truncated);
  (void)n;
  return std::string(out);
}

}  // namespace

int main() {
  /* ---- hilog ------------------------------------------------------------ */
  Check("public marker is removed",
        Strip("entries=%{public}zu") == "entries=%zu");
  Check("private marker is removed",
        Strip("id=%{private}d name=%{public}s") == "id=%d name=%s");
  Check("plain conversions survive",
        Strip("a=%d b=%s c=%02x") == "a=%d b=%s c=%02x");
  Check("literal percent survives", Strip("100%% done") == "100%% done");
  Check("no marker is a no-op", Strip("SplashScene ready") == "SplashScene ready");
  Check("unterminated marker is copied verbatim",
        Strip("tail=%{public") == "tail=%{public");

  /* OH_LOG_Print must not crash on either dialect, and must report a length. */
  const int printed = OH_LOG_Print(LOG_APP, LOG_INFO, 0x0000, "CompatTest",
                                   "compat_test marker=%{public}s n=%{public}d",
                                   "value", 42);
  Check("OH_LOG_Print formats and reports bytes", printed > 0);

  /* ---- OHNativeWindow --------------------------------------------------- */
  OHNativeWindow *window = nullptr;
  CheckEq("CreateNativeWindowFromSurfaceId(7)", OH_NativeWindow_CreateNativeWindowFromSurfaceId(7, &window),
          0);
  Check("window handle is not null", window != nullptr);

  uint64_t surface = 0;
  CheckEq("GetSurfaceId", OH_NativeWindow_GetSurfaceId(window, &surface), 0);
  CheckEq("GetSurfaceId returns the id it was created with", (long long)surface, 7);

  /* SET_BUFFER_GEOMETRY takes (width, height)... */
  CheckEq("HandleOpt(SET_BUFFER_GEOMETRY)",
          OH_NativeWindow_NativeWindowHandleOpt(window, SET_BUFFER_GEOMETRY, 1920, 1080), 0);

  /* ...GET_BUFFER_GEOMETRY takes (height*, width*).  surface.cpp and
   * pthread_abi.cpp both call it that way, so a swapped implementation would
   * silently hand the engine transposed dimensions. */
  int32_t height = 0;
  int32_t width = 0;
  CheckEq("HandleOpt(GET_BUFFER_GEOMETRY)",
          OH_NativeWindow_NativeWindowHandleOpt(window, GET_BUFFER_GEOMETRY, &height, &width), 0);
  CheckEq("GET_BUFFER_GEOMETRY fills height first", height, 1080);
  CheckEq("GET_BUFFER_GEOMETRY fills width second", width, 1920);

  /* The same size, as jni_emu_port.cpp asks for it (Display/Surface metrics). */
  int32_t shimWidth = 0;
  int32_t shimHeight = 0;
  CheckEq("ReaShim_GetNativeWindowSize reports success",
          ReaShim_GetNativeWindowSize(&shimWidth, &shimHeight), 1);
  CheckEq("ReaShim_GetNativeWindowSize width", shimWidth, 1920);
  CheckEq("ReaShim_GetNativeWindowSize height", shimHeight, 1080);

  /* The reported geometry is stable: it comes from the first window in the
   * table (the main surface), not from whichever window was touched last, so a
   * video surface cannot transpose the panel size. */
  OHNativeWindow *second = nullptr;
  OH_NativeWindow_CreateNativeWindowFromSurfaceId(8, &second);
  OH_NativeWindow_NativeWindowHandleOpt(second, SET_BUFFER_GEOMETRY, 800, 600);
  int32_t w2 = 0;
  int32_t h2 = 0;
  ReaCompatWindowGeometry(&w2, &h2);
  CheckEq("ReaCompatWindowGeometry ignores later windows (width)", w2, 1920);
  CheckEq("ReaCompatWindowGeometry ignores later windows (height)", h2, 1080);

  /* Reference counting: the table entry survives until the last unreference. */
  CheckEq("NativeObjectReference", OH_NativeWindow_NativeObjectReference(window), 0);
  CheckEq("DestroyNativeWindow leaves a referenced window alive",
          OH_NativeWindow_DestroyNativeWindow(window), 0);
  CheckEq("the referenced window still reports its id", OH_NativeWindow_GetSurfaceId(window, &surface), 0);
  CheckEq("NativeObjectUnreference", OH_NativeWindow_NativeObjectUnreference(window), 0);
  CheckEq("a released window is rejected", OH_NativeWindow_GetSurfaceId(window, &surface), -1);

  Check("GetNativeObjectMagic is the HarmonyOS constant",
        OH_NativeWindow_GetNativeObjectMagic(second) == (int32_t)0xE5A5A5A5);
  OH_NativeWindow_DestroyNativeWindow(second);

  /* Failure modes the adapter can hit. */
  CheckEq("null out-parameter is refused", OH_NativeWindow_CreateNativeWindowFromSurfaceId(9, nullptr), -1);
  CheckEq("null window is refused for GetSurfaceId", OH_NativeWindow_GetSurfaceId(nullptr, &surface), -1);
  CheckEq("null window is refused for HandleOpt",
          OH_NativeWindow_NativeWindowHandleOpt(nullptr, GET_BUFFER_GEOMETRY, &height, &width), -1);

  std::printf("\n%d checks, %d failed\n", checks, failed);
  return failed == 0 ? 0 : 1;
}
