// HarmonyOS <native_window/external_window.h> -> Linux/x86_64 guest compat.
//
// The adapter treats OHNativeWindow* as the thing Unity's EGL/ANativeWindow
// path renders into.  It only ever uses six calls on it:
//
//     OH_NativeWindow_CreateNativeWindowFromSurfaceId(id, &window)
//     OH_NativeWindow_DestroyNativeWindow(window)
//     OH_NativeWindow_GetSurfaceId(window, &id)
//     OH_NativeWindow_NativeObjectReference / OH_NativeWindow_NativeObjectUnreference
//     OH_NativeWindow_NativeWindowHandleOpt(window, GET_BUFFER_GEOMETRY, &h, &w)
//     OH_NativeWindow_NativeWindowHandleOpt(window, SET_BUFFER_GEOMETRY, w, h)
//
// Note the argument order of GET_BUFFER_GEOMETRY on HarmonyOS: height first,
// then width (see surface.cpp and pthread_abi.cpp in the adapter, which both
// pass (&height, &width)).  The implementation in guest/compat/oh_compat.cpp
// keeps that order.
//
// The guest handle is opaque: it is an index into a guest-side table, never a
// host pointer, which is the same rule docs/HOSTCALL_ABI.md states for
// ANativeWindow* ("opaque tokens issued by the guest-side proxy").
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OHNativeWindow OHNativeWindow;      // defined in oh_compat.cpp
typedef struct OHNativeWindowBuffer OHNativeWindowBuffer;

typedef struct {
  int32_t x, y;
  int32_t w, h;
} Region;

typedef struct {
  int32_t fd;
  int32_t width, height;
  int32_t stride;
  int32_t format;
  uint64_t usage;
  void *virAddr;
  uint32_t size;
} BufferHandle;

// Values match HarmonyOS' NativeWindowOperation enum; SET comes first, so
// SET_BUFFER_GEOMETRY == 0 and GET_BUFFER_GEOMETRY == 1.
typedef enum {
  SET_BUFFER_GEOMETRY = 0,
  GET_BUFFER_GEOMETRY = 1,
  GET_FORMAT = 2,
  SET_FORMAT = 3,
  GET_USAGE = 4,
  SET_USAGE = 5,
  SET_STRIDE = 6,
  GET_STRIDE = 7,
  SET_SWAP_INTERVAL = 8,
  GET_SWAP_INTERVAL = 9,
  SET_TIMEOUT = 10,
  GET_TIMEOUT = 11,
  SET_COLOR_GAMUT = 12,
  GET_COLOR_GAMUT = 13,
  SET_TRANSFORM = 14,
  GET_TRANSFORM = 15,
  SET_UI_TIMESTAMP = 16,
  GET_BUFFERQUEUE_SIZE = 17,
} NativeWindowOperation;

// Buffer binding, the only creation path the adapter uses: a platform surface
// id (on HarmonyOS a decimal string coming from ArkTS) becomes a window handle.
int32_t OH_NativeWindow_CreateNativeWindowFromSurfaceId(uint64_t surfaceId, OHNativeWindow **window);
// Drops the caller's reference.  The handle itself stays alive while some other
// reference exists, exactly like the HarmonyOS object does.
int32_t OH_NativeWindow_DestroyNativeWindow(OHNativeWindow *window);
int32_t OH_NativeWindow_GetSurfaceId(OHNativeWindow *window, uint64_t *surfaceId);

int32_t OH_NativeWindow_NativeObjectReference(void *obj);
int32_t OH_NativeWindow_NativeObjectUnreference(void *obj);
int32_t OH_NativeWindow_GetNativeObjectMagic(void *obj);

// Variadic, like the HarmonyOS original: ints for SET_*, pointers for GET_*.
int32_t OH_NativeWindow_NativeWindowHandleOpt(OHNativeWindow *window, int code, ...);

int32_t OH_NativeWindow_NativeWindowSetScalingMode(OHNativeWindow *window, uint32_t sequence, int32_t mode);
int32_t OH_NativeWindow_NativeWindowSetMetaData(OHNativeWindow *window, uint32_t sequence, int32_t size,
                                                const void *metaData);
int32_t OH_NativeWindow_NativeWindowSetMetaDataSet(OHNativeWindow *window, uint32_t sequence, uint32_t tag,
                                                   int32_t size, const void *metaData);
int32_t OH_NativeWindow_NativeWindowSetTunnelHandle(OHNativeWindow *window, const void *handle);
int32_t OH_NativeWindow_NativeWindowSetBufferHold(OHNativeWindow *window);
int32_t OH_NativeWindow_SetBufferHold(OHNativeWindow *window);

// Buffer queue calls the shim does not drive yet; declared so adapter code that
// mentions them still compiles, and implemented as "no buffers available".
int32_t OH_NativeWindow_NativeWindowRequestBuffer(OHNativeWindow *window, OHNativeWindowBuffer **buffer, int *fenceFd);
int32_t OH_NativeWindow_NativeWindowFlushBuffer(OHNativeWindow *window, OHNativeWindowBuffer *buffer, int fenceFd,
                                                Region region);
int32_t OH_NativeWindow_NativeWindowAbortBuffer(OHNativeWindow *window, OHNativeWindowBuffer *buffer);

#ifdef __cplusplus
}  // extern "C"
#endif
