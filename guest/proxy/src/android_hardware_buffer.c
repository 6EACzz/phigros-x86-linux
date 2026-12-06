// AHardwareBuffer -- gralloc buffers for the guest.
//
// There is no gralloc in this port: the guest has no /dev/kgsl-3d0, no ion, no
// dma-buf allocator, and the host's window system is Wayland, whose buffers are
// wl_shm/GBM objects the guest never sees.  So allocation honestly fails with
// -ENOMEM (the same error a device returns when the buffer queue is exhausted),
// and every accessor on a null buffer returns a failure rather than dereferencing.
//
// This is not a "for now" stub in the sense of being wrong -- it is the correct
// answer for this platform, and callers are written to cope: Unity's EGL path uses
// EGLImages for external textures, and AHardwareBuffer is only reachable from the
// Android-side Java graphics code that this port does not run.  The functions are
// exported because libunity.so imports them (see tools/game_symbol_manifest.txt:
// AHardwareBuffer_acquire/describe/release), and an unresolved import would stop
// the library from loading at all.
//
// One thing is deliberately NOT a plain failure: AHardwareBuffer_isSupported() has
// to answer a value the caller can act on.  Returning 1 for a description that we
// then refuse to allocate would be a lie; answering 0 makes a caller skip the
// gralloc path entirely, which is what we want.

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <android/hardware_buffer.h>
#include <android/hardware_buffer_jni.h>

#include "phx_proxy_common.h"

// AHardwareBuffer_getNativeHandle is newer than the API-29 NDK header (which only
// declares getId); the prototype here follows the vendor library.
int AHardwareBuffer_getNativeHandle(const AHardwareBuffer *buffer);

int AHardwareBuffer_allocate(const AHardwareBuffer_Desc *desc, AHardwareBuffer **outBuffer) {
  if (outBuffer) *outBuffer = NULL;
  if (!desc || !outBuffer) return -EINVAL;
  // Every gralloc buffer in this port would have to be host memory the guest could
  // map; there is no such allocator, so say exactly that once (the message is
  // gated on PHX_PROXY_LOG so a game that probes at startup stays quiet).
  phx_proxy_log("libandroid: AHardwareBuffer_allocate(%ux%u fmt 0x%x) refused: no gralloc",
                desc->width, desc->height, desc->format);
  return -ENOMEM;
}

void AHardwareBuffer_acquire(AHardwareBuffer *buffer) {
  // Refcounting exists only for buffers we allocated, and we allocate none.
  (void)buffer;
}

void AHardwareBuffer_release(AHardwareBuffer *buffer) { (void)buffer; }

void AHardwareBuffer_describe(const AHardwareBuffer *buffer, AHardwareBuffer_Desc *outDesc) {
  if (!outDesc) return;
  memset(outDesc, 0, sizeof(*outDesc));
  (void)buffer;
}

int AHardwareBuffer_isSupported(const AHardwareBuffer_Desc *desc) {
  // 0 == "this usage/format combination is not supported".  A caller that gets 0
  // takes its software or EGLImage path instead of the gralloc one.
  (void)desc;
  return 0;
}

int AHardwareBuffer_lock(AHardwareBuffer *buffer, uint64_t usage, int32_t fence,
                         const ARect *rect, void **outVirtualAddress) {
  (void)buffer;
  (void)usage;
  (void)fence;
  (void)rect;
  if (outVirtualAddress) *outVirtualAddress = NULL;
  return -EINVAL;
}

int AHardwareBuffer_lockAndGetInfo(AHardwareBuffer *buffer, uint64_t usage, int32_t fence,
                                   const ARect *rect, void **outVirtualAddress,
                                   int32_t *outBytesPerPixel, int32_t *outBytesPerStride) {
  (void)buffer;
  (void)usage;
  (void)fence;
  (void)rect;
  if (outVirtualAddress) *outVirtualAddress = NULL;
  if (outBytesPerPixel) *outBytesPerPixel = 0;
  if (outBytesPerStride) *outBytesPerStride = 0;
  return -EINVAL;
}

int AHardwareBuffer_lockPlanes(AHardwareBuffer *buffer, uint64_t usage, int32_t fence,
                               const ARect *rect, AHardwareBuffer_Planes *outPlanes) {
  (void)buffer;
  (void)usage;
  (void)fence;
  (void)rect;
  if (outPlanes) memset(outPlanes, 0, sizeof(*outPlanes));
  return -EINVAL;
}

int AHardwareBuffer_unlock(AHardwareBuffer *buffer, int32_t *fence) {
  (void)buffer;
  if (fence) *fence = -1;
  return -EINVAL;
}

int AHardwareBuffer_sendHandleToUnixSocket(const AHardwareBuffer *buffer, int socketFd) {
  (void)buffer;
  (void)socketFd;
  return -EINVAL;
}

int AHardwareBuffer_recvHandleFromUnixSocket(int socketFd, AHardwareBuffer **outBuffer) {
  (void)socketFd;
  if (outBuffer) *outBuffer = NULL;
  return -EINVAL;
}

int AHardwareBuffer_getId(const AHardwareBuffer *buffer, uint64_t *outId) {
  (void)buffer;
  if (outId) *outId = 0;
  return -EINVAL;
}

int AHardwareBuffer_getNativeHandle(const AHardwareBuffer *buffer) {
  (void)buffer;
  // -1 is the "no handle" value a binder caller checks for before wrapping it.
  return -1;
}

// The JNI conveniences (android/hardware_buffer_jni.h) hand the same object back
// and forth; with no Java hardware buffers they are the identity on NULL.
AHardwareBuffer *AHardwareBuffer_fromHardwareBuffer(JNIEnv *env, jobject hardwareBufferObj) {
  (void)env;
  (void)hardwareBufferObj;
  return NULL;
}

jobject AHardwareBuffer_toHardwareBuffer(JNIEnv *env, AHardwareBuffer *hardwareBuffer) {
  (void)env;
  (void)hardwareBuffer;
  return NULL;
}
