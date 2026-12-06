// AMediaExtractor / AMediaCodec -- the demux / decode half of libmediandk.
//
// These two entry points exist here for one concrete reason: libunity.so has
// *strong* undefined references to every one of them (verified with
//   llvm-readelf -sW --dyn-syms runtime/sysroot/system/lib64/libunity.so
// -- 13 AMediaCodec_* and 12 AMediaExtractor_* names, binding GLOBAL, not WEAK).
// The bionic linker resolves a library's undefined symbols at dlopen() time, so
// without these definitions `dlopen("libunity.so")` fails with
//
//   dlopen failed: cannot locate symbol "AMediaExtractor_seekTo"
//   referenced by "/system/lib64/libunity.so"
//
// which is exactly what libmain's NativeLoader.load then reports through
// JNIEnv::FatalError as "Unable to load library ... [dlopen failed: ...]".
// In other words: no media playback happens during Unity start-up, but the
// symbols must still exist or the engine loader never returns.
//
// The implementations are therefore honest stubs, matching the NDK contract at
// the level a caller can observe without a real demuxer:
//   * AMediaExtractor_new() returns a live object (so `delete` and the
//     null-checks are consistent and a caller that always deletes does not
//     leak), but every data-source call reports AMEDIA_ERROR_UNSUPPORTED.
//   * AMediaCodec_createDecoderByType() also returns a live object; configure/
//     start report success because they have nothing to do, and dequeue
//     reports AMEDIACODEC_INFO_TRY_AGAIN_LATER forever, which is the "no data
//     yet" answer a real codec gives before its first frame. A caller that
//     polls will therefore spin until its own timeout rather than crash -- the
//     video player path fails visibly instead of taking the process down.
//
// Everything here is C with no libc++ dependency, per guest/proxy/README.md.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include "phx_proxy_common.h"

typedef int32_t media_status_t;

#define AMEDIA_OK 0
#define AMEDIA_ERROR_UNSUPPORTED (-10002)
#define AMEDIA_ERROR_INVALID_OBJECT (-10003)
#define AMEDIA_ERROR_INVALID_PARAMETER (-10004)

#define AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED (-2)
#define AMEDIACODEC_INFO_TRY_AGAIN_LATER (-1)

// Android's AMediaCodecBufferInfo layout: offset,size (int32), presentationTimeUs
// (int64 at offset 8), flags (uint32).  Padded to 24 bytes by the trailing flags.
typedef struct {
  int32_t offset;
  int32_t size;
  int64_t presentationTimeUs;
  uint32_t flags;
} AMediaCodecBufferInfo;

typedef struct AMediaExtractor AMediaExtractor;
typedef struct AMediaCodec AMediaCodec;
typedef struct AMediaFormat AMediaFormat;  // owned by mediandk_format.c

struct AMediaExtractor {
  int fd;
  int32_t tracks;
  int64_t duration_us;
  int32_t selected_track;
};

struct AMediaCodec {
  char *mime;
  int started;
  AMediaFormat *output_format;
};

/* ------------------------------------------------------------------ extractor */

AMediaExtractor *AMediaExtractor_new(void) {
  AMediaExtractor *ex = (AMediaExtractor *)calloc(1, sizeof(*ex));
  if (ex) {
    ex->fd = -1;
    ex->selected_track = -1;
  }
  return ex;
}

media_status_t AMediaExtractor_delete(AMediaExtractor *ex) {
  if (!ex) return AMEDIA_ERROR_INVALID_OBJECT;
  if (ex->fd >= 0) close(ex->fd);
  free(ex);
  return AMEDIA_OK;
}

media_status_t AMediaExtractor_setDataSourceFd(AMediaExtractor *ex, int fd, int64_t offset,
                                               int64_t length) {
  (void)offset;
  (void)length;
  if (!ex) return AMEDIA_ERROR_INVALID_OBJECT;
  ex->fd = fd;
  ex->tracks = 0;
  // The fd belongs to the caller's open file: the guest VFS can hand one out,
  // but there is no demuxer behind it, so the extractor reports "no tracks"
  // and the caller's track loop runs zero times.
  phx_proxy_log("mediandk: AMediaExtractor_setDataSourceFd(fd=%d) -> no tracks (stub)", fd);
  return AMEDIA_ERROR_UNSUPPORTED;
}

media_status_t AMediaExtractor_setDataSource(AMediaExtractor *ex, const char *path) {
  if (!ex) return AMEDIA_ERROR_INVALID_OBJECT;
  phx_proxy_log("mediandk: AMediaExtractor_setDataSource(%s) -> unsupported (stub)",
                path ? path : "(null)");
  ex->tracks = 0;
  return AMEDIA_ERROR_UNSUPPORTED;
}

media_status_t AMediaExtractor_setDataSourceCustom(AMediaExtractor *ex, void *source) {
  (void)source;
  if (!ex) return AMEDIA_ERROR_INVALID_OBJECT;
  phx_proxy_log("mediandk: AMediaExtractor_setDataSourceCustom -> unsupported (stub)");
  ex->tracks = 0;
  return AMEDIA_ERROR_UNSUPPORTED;
}

size_t AMediaExtractor_getTrackCount(AMediaExtractor *ex) {
  return ex ? (size_t)ex->tracks : 0;
}

AMediaFormat *AMediaExtractor_getTrackFormat(AMediaExtractor *ex, size_t index) {
  (void)ex;
  (void)index;
  return NULL;
}

media_status_t AMediaExtractor_selectTrack(AMediaExtractor *ex, size_t index) {
  if (!ex) return AMEDIA_ERROR_INVALID_OBJECT;
  ex->selected_track = (int32_t)index;
  return AMEDIA_ERROR_UNSUPPORTED;
}

media_status_t AMediaExtractor_unselectTrack(AMediaExtractor *ex, size_t index) {
  (void)index;
  if (!ex) return AMEDIA_ERROR_INVALID_OBJECT;
  ex->selected_track = -1;
  return AMEDIA_ERROR_UNSUPPORTED;
}

ssize_t AMediaExtractor_readSampleData(AMediaExtractor *ex, uint8_t *buffer, size_t capacity) {
  (void)buffer;
  (void)capacity;
  if (!ex) return AMEDIA_ERROR_INVALID_OBJECT;
  return -1;  // end of stream
}

int AMediaExtractor_getSampleTrackIndex(AMediaExtractor *ex) {
  return ex ? ex->selected_track : -1;
}

int64_t AMediaExtractor_getSampleTime(AMediaExtractor *ex) {
  (void)ex;
  return -1;
}

int64_t AMediaExtractor_getSampleSize(AMediaExtractor *ex) {
  (void)ex;
  return -1;
}

uint32_t AMediaExtractor_getSampleFlags(AMediaExtractor *ex) {
  (void)ex;
  return 0;
}

bool AMediaExtractor_advance(AMediaExtractor *ex) {
  (void)ex;
  return false;  // no more samples
}

media_status_t AMediaExtractor_seekTo(AMediaExtractor *ex, int64_t time_us, int mode) {
  (void)time_us;
  (void)mode;
  if (!ex) return AMEDIA_ERROR_INVALID_OBJECT;
  return AMEDIA_ERROR_UNSUPPORTED;
}

AMediaFormat *AMediaExtractor_getFileFormat(AMediaExtractor *ex) {
  (void)ex;
  return NULL;
}

/* ---------------------------------------------------------------------- codec */

AMediaCodec *AMediaCodec_createDecoderByType(const char *mime_type) {
  AMediaCodec *codec = (AMediaCodec *)calloc(1, sizeof(*codec));
  if (!codec) return NULL;
  codec->mime = mime_type ? strdup(mime_type) : NULL;
  phx_proxy_log("mediandk: AMediaCodec_createDecoderByType(%s) -> stub codec",
                mime_type ? mime_type : "(null)");
  return codec;
}

AMediaCodec *AMediaCodec_createEncoderByType(const char *mime_type) {
  return AMediaCodec_createDecoderByType(mime_type);
}

media_status_t AMediaCodec_delete(AMediaCodec *codec) {
  if (!codec) return AMEDIA_ERROR_INVALID_OBJECT;
  free(codec->mime);
  // output_format is owned by the caller once handed out by getOutputFormat.
  free(codec);
  return AMEDIA_OK;
}

media_status_t AMediaCodec_configure(AMediaCodec *codec, const AMediaFormat *format,
                                     void *surface, void *crypto, uint32_t flags) {
  (void)format;
  (void)surface;
  (void)crypto;
  (void)flags;
  if (!codec) return AMEDIA_ERROR_INVALID_OBJECT;
  return AMEDIA_OK;  // accepted and ignored: nothing decodes
}

media_status_t AMediaCodec_setOutputSurface(AMediaCodec *codec, void *surface) {
  (void)surface;
  if (!codec) return AMEDIA_ERROR_INVALID_OBJECT;
  return AMEDIA_ERROR_UNSUPPORTED;
}

media_status_t AMediaCodec_start(AMediaCodec *codec) {
  if (!codec) return AMEDIA_ERROR_INVALID_OBJECT;
  codec->started = 1;
  return AMEDIA_OK;
}

media_status_t AMediaCodec_stop(AMediaCodec *codec) {
  if (!codec) return AMEDIA_ERROR_INVALID_OBJECT;
  codec->started = 0;
  return AMEDIA_OK;
}

media_status_t AMediaCodec_flush(AMediaCodec *codec) {
  if (!codec) return AMEDIA_ERROR_INVALID_OBJECT;
  return AMEDIA_OK;
}

uint8_t *AMediaCodec_getInputBuffer(AMediaCodec *codec, size_t idx, size_t *out_size) {
  (void)idx;
  if (out_size) *out_size = 0;
  if (!codec) return NULL;
  return NULL;
}

uint8_t *AMediaCodec_getOutputBuffer(AMediaCodec *codec, size_t idx, size_t *out_size) {
  (void)idx;
  if (out_size) *out_size = 0;
  if (!codec) return NULL;
  return NULL;
}

ssize_t AMediaCodec_dequeueInputBuffer(AMediaCodec *codec, int64_t timeout_us) {
  (void)timeout_us;
  if (!codec) return AMEDIA_ERROR_INVALID_OBJECT;
  return AMEDIACODEC_INFO_TRY_AGAIN_LATER;
}

media_status_t AMediaCodec_queueInputBuffer(AMediaCodec *codec, size_t idx, off_t offset,
                                            size_t size, uint64_t time, uint32_t flags) {
  (void)idx;
  (void)offset;
  (void)size;
  (void)time;
  (void)flags;
  if (!codec) return AMEDIA_ERROR_INVALID_OBJECT;
  return AMEDIA_ERROR_UNSUPPORTED;
}

ssize_t AMediaCodec_dequeueOutputBuffer(AMediaCodec *codec, AMediaCodecBufferInfo *info,
                                        int64_t timeout_us) {
  (void)timeout_us;
  if (info) memset(info, 0, sizeof(*info));
  if (!codec) return AMEDIA_ERROR_INVALID_OBJECT;
  return AMEDIACODEC_INFO_TRY_AGAIN_LATER;
}

AMediaFormat *AMediaCodec_getOutputFormat(AMediaCodec *codec) {
  if (!codec) return NULL;
  // A real codec only produces this after INFO_OUTPUT_FORMAT_CHANGED; returning
  // NULL says "not yet", which every caller in libunity already handles.
  return NULL;
}

media_status_t AMediaCodec_releaseOutputBuffer(AMediaCodec *codec, size_t idx, bool render) {
  (void)idx;
  (void)render;
  if (!codec) return AMEDIA_ERROR_INVALID_OBJECT;
  return AMEDIA_OK;
}

media_status_t AMediaCodec_releaseOutputBufferAtTime(AMediaCodec *codec, size_t idx,
                                                     int64_t timestamp_ns) {
  (void)idx;
  (void)timestamp_ns;
  if (!codec) return AMEDIA_ERROR_INVALID_OBJECT;
  return AMEDIA_OK;
}
