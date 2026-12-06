// HarmonyOS <native_image/native_image.h> -> Linux/x86_64 guest compat.
//
// video_surface.cpp drives one external-OES texture from the platform's video
// decoder through this API:
//
//     OH_NativeImage *image = OH_NativeImage_Create(texture, 0x8d65 /*GL_TEXTURE_EXTERNAL_OES*/);
//     OHNativeWindow *window = OH_NativeImage_AcquireNativeWindow(image);
//     OH_NativeImage_SetDropBufferMode(image, true);
//     OH_OnFrameAvailableListener listener{s, FrameAvailable};   // passed BY VALUE
//     OH_NativeImage_SetOnFrameAvailableListener(image, listener);
//     OH_NativeImage_UpdateSurfaceImage(image);
//     OH_NativeImage_GetTransformMatrixV2(image, matrix);
//     OH_NativeImage_GetTimestamp(image);
//     OH_NativeImage_AttachContext(image, texture); / DetachContext(image)
//     OH_NativeImage_Destroy(&image);
//
// The listener is a two-word struct passed by value, so its layout must match:
// a context pointer followed by the callback.  Keep this in sync with
// video_surface.cpp:25 (`OH_OnFrameAvailableListener listener{s,FrameAvailable};`).
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "native_window/external_window.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OH_NativeImage OH_NativeImage;

typedef struct OH_OnFrameAvailableListener {
  void *context;
  void (*onFrameAvailable)(void *context);
} OH_OnFrameAvailableListener;

typedef enum {
  OH_NATIVE_IMAGE_UPDATE_SUCCESS = 0,
  OH_NATIVE_IMAGE_UPDATE_INVALID_PARAM = 1,
  OH_NATIVE_IMAGE_UPDATE_NO_BUFFER_AVAILABLE = 2,
} OH_NativeImage_UpdateResult;

OH_NativeImage *OH_NativeImage_Create(uint32_t textureId, uint32_t textureTarget);
int32_t OH_NativeImage_Destroy(OH_NativeImage **image);
OHNativeWindow *OH_NativeImage_AcquireNativeWindow(OH_NativeImage *image);
int32_t OH_NativeImage_ReleaseNativeWindow(OH_NativeImage *image, OHNativeWindow *window);
int32_t OH_NativeImage_AttachContext(OH_NativeImage *image, uint32_t textureId);
int32_t OH_NativeImage_DetachContext(OH_NativeImage *image);
int32_t OH_NativeImage_UpdateSurfaceImage(OH_NativeImage *image);
int64_t OH_NativeImage_GetTimestamp(OH_NativeImage *image);
int32_t OH_NativeImage_GetTransformMatrix(OH_NativeImage *image, float matrix[16]);
int32_t OH_NativeImage_GetTransformMatrixV2(OH_NativeImage *image, float matrix[16]);
int32_t OH_NativeImage_GetSurfaceId(OH_NativeImage *image, uint64_t *surfaceId);
int32_t OH_NativeImage_SetDropBufferMode(OH_NativeImage *image, bool isDropBufferMode);
int32_t OH_NativeImage_SetOnFrameAvailableListener(OH_NativeImage *image, OH_OnFrameAvailableListener listener);
int32_t OH_NativeImage_UnsetOnFrameAvailableListener(OH_NativeImage *image);
int32_t OH_NativeImage_GetBufferWidth(OH_NativeImage *image, int32_t *width);
int32_t OH_NativeImage_GetBufferHeight(OH_NativeImage *image, int32_t *height);

#ifdef __cplusplus
}  // extern "C"
#endif
