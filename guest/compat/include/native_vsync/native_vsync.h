// HarmonyOS <native_vsync/native_vsync.h> -> guest compat.
//
// Nothing in the current adapter tree calls this (the display pacing goes
// through the XComponent frame callback and `phx.clock.vsync_ns`), but the
// header has to exist and link so a future frame pacer can include it.  The
// implementation in guest/compat/oh_compat.cpp drives a thread that ticks at
// `phx.window.hz` when the host has that hostcall, and at 60 Hz otherwise.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OH_NativeVSync OH_NativeVSync;

typedef void (*OH_NativeVSync_FrameCallback)(long long timestamp, void *data);

int32_t OH_NativeVSync_Create(const char *name, unsigned int length, OH_NativeVSync **vSync);
int32_t OH_NativeVSync_Destroy(OH_NativeVSync *vSync);
int32_t OH_NativeVSync_RequestFrame(OH_NativeVSync *vSync, OH_NativeVSync_FrameCallback callback, void *data);
int32_t OH_NativeVSync_GetPeriod(OH_NativeVSync *vSync, long long *period);

#ifdef __cplusplus
}  // extern "C"
#endif
