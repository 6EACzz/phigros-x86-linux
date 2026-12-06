// Port of ha-adapter/entry/src/main/cpp/android_media.cpp.
//
// The adapter implemented the whole Media NDK surface (source/demuxer/format/
// buffer/video decoder/audio codec) on top of HarmonyOS OH_AV*. On this host
// there is no media backend at all:
//   * guest/compat/include has no multimedia/player_framework tree, and the
//     rule for this port is that no OHOS SDK header may be pulled in;
//   * the staged runtime sysroot (runtime/sysroot/system/lib64/libberberis_
//     proxy_libmediandk.so) exports only a handful of AMedia* entry points, so a
//     real demuxer could not run anyway;
//   * nothing in guest/src/jni_emu_port.cpp references a single AMedia* / AImage*
//     symbol (verified by grep), so this translation unit is not link-critical —
//     it exists so the engine's media code paths resolve and fail loudly instead
//     of aborting on an unresolved symbol.
//
// Therefore: every exported name and signature of the adapter is preserved, but
// the media/decoder half is a logged stub. The one part kept real is the format
// store, because a caller legitimately builds an AMediaFormat, queries it back
// and only then decides that it cannot decode anything; returning false from
// every setter would make even that harmless path indistinguishable from a bug.
#include <hilog/log.h>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <cstddef>
#include <cstdio>
#include <cstdarg>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <string>
#include <map>
#include <vector>
#include <atomic>
#include <algorithm>
#include <cmath>

#define MEDIA_LOG(...) OH_LOG_Print(LOG_APP, LOG_INFO, 0, "ReaMediaShim", __VA_ARGS__)

using media_status_t = int32_t;
constexpr int OK = 0, ERROR = -10000, INVALID = -10001, UNSUPPORTED = -10002;

namespace {

// The adapter had to translate Android key names to OH_MD_KEY_*, because the
// OH_AVFormat store used its own constant strings. This store is keyed by the
// Android name directly, so the mapping would be the identity; it is kept as a
// single documented no-op so a future backend can put the translation back
// without touching the call sites.
const char *Key(const char *k) { return k ? k : ""; }

struct Variant {
  enum Kind { NONE, INT, DOUBLE, STRING, BUFFER } kind = NONE;
  int64_t i = 0;
  double d = 0;
  std::string s;
  std::vector<uint8_t> b;
};

std::atomic<unsigned> g_formatReads{0};

}  // namespace

struct AMediaFormat {
  std::map<std::string, Variant> values;
};

struct AMediaDataSource {
  ssize_t (*readAt)(void *, int64_t, void *, size_t) = nullptr;
  int64_t (*getSize)(void *) = nullptr;
  void (*close)(void *) = nullptr;
  void *user = nullptr;
  std::string uri;  // AMediaDataSource_newUri
};

struct AMediaExtractor {
  int fd = -1;
  int32_t tracks = 0;
  int64_t duration = -1;
  AMediaDataSource callbacks{};
  bool custom = false;
};

// Android's layout is offset,size,time,flags (different from OH_AVCodecBufferAttr).
struct AMediaCodecBufferInfo {
  int32_t offset, size;
  int64_t presentationTimeUs;
  uint32_t flags;
};
static_assert(offsetof(AMediaCodecBufferInfo, presentationTimeUs) == 8, "Android ABI");

struct AMediaCodec {
  std::string mime;
  bool video = false;
  bool started = false;
  AMediaFormat *outputFormat = nullptr;
};

extern "C" {

/* ---------------------------------------------------------------- format keys */
const char *AMEDIAFORMAT_KEY_MIME = "mime", *AMEDIAFORMAT_KEY_WIDTH = "width",
           *AMEDIAFORMAT_KEY_HEIGHT = "height";
const char *AMEDIAFORMAT_KEY_STRIDE = "stride", *AMEDIAFORMAT_KEY_SLICE_HEIGHT = "slice-height",
           *AMEDIAFORMAT_KEY_COLOR_FORMAT = "color-format";
const char *AMEDIAFORMAT_KEY_COLOR_RANGE = "color-range", *AMEDIAFORMAT_KEY_COLOR_STANDARD = "color-standard",
           *AMEDIAFORMAT_KEY_DURATION = "durationUs";
const char *AMEDIAFORMAT_KEY_FRAME_RATE = "frame-rate", *AMEDIAFORMAT_KEY_SAMPLE_RATE = "sample-rate",
           *AMEDIAFORMAT_KEY_CHANNEL_COUNT = "channel-count";
const char *AMEDIAFORMAT_KEY_LANGUAGE = "language", *AMEDIAFORMAT_KEY_ROTATION = "rotation-degrees",
           *AMEDIAFORMAT_KEY_ENCODER_DELAY = "encoder-delay";

/* ------------------------------------------------------------------- format */
AMediaFormat *AMediaFormat_new() { return new AMediaFormat; }

void AMediaFormat_delete(AMediaFormat *f) { delete f; }

bool AMediaFormat_getInt32(AMediaFormat *f, const char *k, int32_t *out) {
  if (!f || !out) return false;
  auto it = f->values.find(Key(k));
  if (it == f->values.end()) return false;
  const Variant &v = it->second;
  int32_t value = 0;
  if (v.kind == Variant::INT)
    value = int32_t(v.i);
  else if (v.kind == Variant::DOUBLE) {
    if (!std::isfinite(v.d) || v.d < 0 || v.d > 1000) return false;
    value = int32_t(std::lround(v.d));
  } else {
    return false;
  }
  if (++g_formatReads <= 80) MEDIA_LOG("MEDIA_FORMAT_INT key=%{public}s value=%{public}d", Key(k), value);
  *out = value;
  return true;
}

bool AMediaFormat_getInt64(AMediaFormat *f, const char *k, int64_t *out) {
  if (!f || !out) return false;
  auto it = f->values.find(Key(k));
  if (it == f->values.end()) return false;
  if (it->second.kind == Variant::DOUBLE) {
    *out = int64_t(it->second.d);
    return true;
  }
  if (it->second.kind != Variant::INT) return false;
  *out = it->second.i;
  return true;
}

bool AMediaFormat_getFloat(AMediaFormat *f, const char *k, float *out) {
  if (!f || !out) return false;
  auto it = f->values.find(Key(k));
  if (it == f->values.end()) return false;
  if (it->second.kind == Variant::DOUBLE) {
    *out = float(it->second.d);
    return true;
  }
  if (it->second.kind != Variant::INT) return false;
  *out = float(it->second.i);
  return true;
}

bool AMediaFormat_getString(AMediaFormat *f, const char *k, const char **out) {
  bool found = false;
  if (f && out) {
    auto it = f->values.find(Key(k));
    if (it != f->values.end() && it->second.kind == Variant::STRING) {
      *out = it->second.s.c_str();
      found = true;
    }
  }
  MEDIA_LOG("MEDIA_FORMAT_STRING key=%{public}s found=%{public}d", k ? k : "null", found ? 1 : 0);
  return found;
}

bool AMediaFormat_getBuffer(AMediaFormat *f, const char *k, void **out, size_t *size) {
  if (!f || !out || !size) return false;
  auto it = f->values.find(Key(k));
  if (it == f->values.end() || it->second.kind != Variant::BUFFER) return false;
  *out = const_cast<uint8_t *>(it->second.b.data());
  *size = it->second.b.size();
  return true;
}

void AMediaFormat_setInt32(AMediaFormat *f, const char *k, int32_t v) {
  if (!f) return;
  Variant &slot = f->values[Key(k)];
  slot = Variant{};
  slot.kind = Variant::INT;
  slot.i = v;
}

void AMediaFormat_setInt64(AMediaFormat *f, const char *k, int64_t v) { AMediaFormat_setInt32(f, k, int32_t(v)); }

void AMediaFormat_setFloat(AMediaFormat *f, const char *k, float v) {
  if (!f) return;
  Variant &slot = f->values[Key(k)];
  slot = Variant{};
  slot.kind = Variant::DOUBLE;
  slot.d = v;
}

void AMediaFormat_setString(AMediaFormat *f, const char *k, const char *v) {
  if (!f || !v) return;
  Variant &slot = f->values[Key(k)];
  slot = Variant{};
  slot.kind = Variant::STRING;
  slot.s = v;
}

void AMediaFormat_setBuffer(AMediaFormat *f, const char *k, const void *v, size_t n) {
  if (!f || !v) return;
  Variant &slot = f->values[Key(k)];
  slot = Variant{};
  slot.kind = Variant::BUFFER;
  slot.b.assign(static_cast<const uint8_t *>(v), static_cast<const uint8_t *>(v) + n);
}

/* ----------------------------------------------------------- data source */
AMediaDataSource *AMediaDataSource_new() { return new AMediaDataSource; }

AMediaDataSource *AMediaDataSource_newUri(const char *uri) {
  auto *s = new AMediaDataSource;
  if (uri) s->uri = uri;
  return s;
}

void AMediaDataSource_delete(AMediaDataSource *s) { delete s; }

void AMediaDataSource_setReadAt(AMediaDataSource *s, ssize_t (*f)(void *, int64_t, void *, size_t)) {
  if (s) s->readAt = f;
}

void AMediaDataSource_setGetSize(AMediaDataSource *s, int64_t (*f)(void *)) {
  if (s) s->getSize = f;
}

void AMediaDataSource_setGetAvailableSize(AMediaDataSource *s, int64_t (*f)(void *)) {
  if (s && !s->getSize) s->getSize = f;
}

void AMediaDataSource_setClose(AMediaDataSource *s, void (*f)(void *)) {
  if (s) s->close = f;
}

void AMediaDataSource_setUserdata(AMediaDataSource *s, void *user) {
  if (s) s->user = user;
}

void AMediaDataSource_close(AMediaDataSource *s) {
  if (!s) return;
  if (s->close) s->close(s->user);
}

/* --------------------------------------------------------------- extractor */
AMediaExtractor *AMediaExtractor_new() { return new AMediaExtractor; }

void AMediaExtractor_delete(AMediaExtractor *e) {
  if (!e) return;
  if (e->fd >= 0) close(e->fd);
  if (e->custom && e->callbacks.close) e->callbacks.close(e->callbacks.user);
  delete e;
}

media_status_t AMediaExtractor_setDataSourceFd(AMediaExtractor *e, int fd, int64_t offset, int64_t length) {
  if (!e || fd < 0 || offset < 0 || length <= 0) return INVALID;
  // Keep the argument validation of the adapter so a caller's own misuse is
  // still reported as INVALID rather than silently accepted.
  MEDIA_LOG("MEDIA_SOURCE_UNAVAILABLE fd=%{public}d offset=%{public}lld length=%{public}lld "
            "reason=no_media_backend",
            fd, (long long)offset, (long long)length);
  return INVALID;
}

media_status_t AMediaExtractor_setDataSource(AMediaExtractor *e, const char *path) {
  if (!e || !path) return INVALID;
  const char *shown = path;
  if (!strncmp(path, "http://", 7) || !strncmp(path, "https://", 8)) {
    MEDIA_LOG("MEDIA_SOURCE_UNAVAILABLE uri=%{public}s reason=no_network_media_backend", shown);
    return INVALID;
  }
  if (!strncmp(path, "file://", 7)) shown = path + 7;
  struct stat st{};
  if (stat(shown, &st) != 0) {
    MEDIA_LOG("MEDIA_SOURCE_OPEN_FAILED path=%{public}s errno=%{public}d", shown, errno);
    return ERROR;
  }
  MEDIA_LOG("MEDIA_SOURCE_UNAVAILABLE path=%{public}s size=%{public}lld reason=no_media_backend", shown,
            (long long)st.st_size);
  return INVALID;
}

media_status_t AMediaExtractor_setDataSourceCustom(AMediaExtractor *e, AMediaDataSource *s) {
  if (!e || !s || !s->readAt || !s->getSize) return INVALID;
  MEDIA_LOG("MEDIA_SOURCE_UNAVAILABLE custom_source reason=no_media_backend");
  return INVALID;
}

size_t AMediaExtractor_getTrackCount(AMediaExtractor *e) { return e ? size_t(e->tracks) : 0; }

AMediaFormat *AMediaExtractor_getTrackFormat(AMediaExtractor *e, size_t index) {
  if (!e || index >= size_t(e->tracks)) return nullptr;
  MEDIA_LOG("MEDIA_TRACK_INFO index=%{public}llu duration_us=%{public}lld fps=%{public}.3f "
            "note=no_media_backend",
            (unsigned long long)index, (long long)e->duration, 0.0);
  return nullptr;
}

media_status_t AMediaExtractor_selectTrack(AMediaExtractor *e, size_t index) {
  if (!e || index >= size_t(e->tracks)) return INVALID;
  return INVALID;
}

media_status_t AMediaExtractor_unselectTrack(AMediaExtractor *e, size_t index) {
  (void)e;
  (void)index;
  return INVALID;
}

ssize_t AMediaExtractor_readSampleData(AMediaExtractor *e, uint8_t *buffer, size_t capacity) {
  (void)e;
  (void)buffer;
  (void)capacity;
  return -1;
}

int AMediaExtractor_getSampleTrackIndex(AMediaExtractor *e) {
  (void)e;
  return -1;
}

int64_t AMediaExtractor_getSampleTime(AMediaExtractor *e) {
  (void)e;
  return -1;
}

uint32_t AMediaExtractor_getSampleFlags(AMediaExtractor *e) {
  (void)e;
  return 0;
}

bool AMediaExtractor_advance(AMediaExtractor *e) {
  (void)e;
  return false;
}

media_status_t AMediaExtractor_seekTo(AMediaExtractor *e, int64_t timeUs, int mode) {
  if (!e || timeUs < 0 || mode < 0 || mode > 2) return INVALID;
  return INVALID;
}

ssize_t AMediaExtractor_getSampleSize(AMediaExtractor *e) {
  (void)e;
  return -1;
}

int64_t AMediaExtractor_getCachedDuration(AMediaExtractor *e) {
  (void)e;
  return -1;
}

media_status_t AMediaExtractor_getSampleFormat(AMediaExtractor *e, AMediaFormat *fmt) {
  (void)e;
  (void)fmt;
  return INVALID;
}

/* ----------------------------------------------------------------- codec */
AMediaCodec *AMediaCodec_createDecoderByType(const char *mime) {
  if (!mime) return nullptr;
  // The adapter called OH_VideoDecoder_CreateByMime / OH_AudioCodec_CreateByMime
  // here. Creating a fake codec object would be worse than refusing: a caller
  // that gets an object back will happily configure, queue and wait on it.
  MEDIA_LOG("MEDIA_CODEC_CREATE_FAILED mime=%{public}s reason=no_media_backend", mime);
  return nullptr;
}

AMediaCodec *AMediaCodec_createEncoderByType(const char *) { return nullptr; }

media_status_t AMediaCodec_configure(AMediaCodec *c, const AMediaFormat *format, void *surface, void *crypto,
                                     uint32_t flags) {
  if (!c || !format) return INVALID;
  if (crypto || flags) return UNSUPPORTED;
  MEDIA_LOG("MEDIA_CODEC_CONFIGURE video=%{public}d surface=%{public}d result=%{public}d", c->video ? 1 : 0,
            surface ? 1 : 0, INVALID);
  return INVALID;
}

media_status_t AMediaCodec_start(AMediaCodec *c) {
  if (!c) return INVALID;
  c->started = true;
  return INVALID;
}

media_status_t AMediaCodec_stop(AMediaCodec *c) {
  if (!c) return INVALID;
  c->started = false;
  return OK;
}

media_status_t AMediaCodec_delete(AMediaCodec *c) {
  if (!c) return INVALID;
  AMediaFormat_delete(c->outputFormat);
  delete c;
  return OK;
}

media_status_t AMediaCodec_flush(AMediaCodec *c) { return c ? OK : INVALID; }

ssize_t AMediaCodec_dequeueInputBuffer(AMediaCodec *c, int64_t timeout) {
  (void)timeout;
  if (!c) return ERROR;
  MEDIA_LOG("MEDIA_INPUT_QUERY_ERROR video=%{public}d result=%{public}d", c->video ? 1 : 0, INVALID);
  return ERROR;
}

uint8_t *AMediaCodec_getInputBuffer(AMediaCodec *c, size_t index, size_t *size) {
  (void)index;
  if (size) *size = 0;
  (void)c;
  return nullptr;
}

media_status_t AMediaCodec_queueInputBuffer(AMediaCodec *c, size_t index, off_t offset, size_t size, uint64_t time,
                                            uint32_t flags) {
  (void)index;
  (void)offset;
  (void)size;
  (void)time;
  (void)flags;
  (void)c;
  return INVALID;
}

ssize_t AMediaCodec_dequeueOutputBuffer(AMediaCodec *c, AMediaCodecBufferInfo *info, int64_t timeout) {
  (void)timeout;
  if (!c || !info) return ERROR;
  MEDIA_LOG("MEDIA_OUTPUT_QUERY_ERROR video=%{public}d result=%{public}d", c->video ? 1 : 0, INVALID);
  return ERROR;
}

uint8_t *AMediaCodec_getOutputBuffer(AMediaCodec *c, size_t index, size_t *size) {
  (void)index;
  if (size) *size = 0;
  (void)c;
  return nullptr;
}

AMediaFormat *AMediaCodec_getOutputFormat(AMediaCodec *c) {
  if (!c) return nullptr;
  MEDIA_LOG("MEDIA_OUTPUT_FORMAT video=%{public}d channels=%{public}d rate=%{public}d width=%{public}d "
            "height=%{public}d note=no_media_backend",
            c->video ? 1 : 0, 0, 0, 0, 0);
  return c->outputFormat ? c->outputFormat : (c->outputFormat = AMediaFormat_new());
}

media_status_t AMediaCodec_releaseOutputBuffer(AMediaCodec *c, size_t index, bool render) {
  (void)index;
  (void)render;
  (void)c;
  return INVALID;
}

media_status_t AMediaCodec_releaseOutputBufferAtTime(AMediaCodec *c, size_t index, int64_t timestamp) {
  (void)index;
  (void)timestamp;
  (void)c;
  return INVALID;
}

media_status_t AMediaCodec_setOutputSurface(AMediaCodec *c, void *surface) {
  (void)surface;
  (void)c;
  return INVALID;
}

/* ------------------------------------------------- ImageReader / AImage */
// Kept exactly as the adapter had it: creation fails explicitly so GLES keeps
// using its SurfaceTexture path instead of waiting on a reader that will never
// deliver a buffer. If someone later adds a Vulkan/GBM import, this is the seam.
int AImageReader_newWithUsage(int32_t, int32_t, int32_t, uint64_t, int32_t, void **reader) {
  if (reader) *reader = nullptr;
  return UNSUPPORTED;
}

int AImageReader_new(int32_t width, int32_t height, int32_t format, int32_t maxImages, void **reader) {
  return AImageReader_newWithUsage(width, height, format, 0, maxImages, reader);
}

void AImageReader_delete(void *) {}

int AImageReader_getWindow(void *, void **w) {
  if (w) *w = nullptr;
  return UNSUPPORTED;
}

int AImageReader_setImageListener(void *, void *) { return UNSUPPORTED; }

int AImageReader_setBufferRemovedListener(void *, void *) { return UNSUPPORTED; }

int AImageReader_acquireLatestImage(void *, void **image) {
  if (image) *image = nullptr;
  return UNSUPPORTED;
}

int AImageReader_acquireNextImage(void *, void **image) {
  if (image) *image = nullptr;
  return UNSUPPORTED;
}

int AImageReader_getWidth(const void *, int32_t *w) {
  if (w) *w = 0;
  return UNSUPPORTED;
}

int AImageReader_getHeight(const void *, int32_t *h) {
  if (h) *h = 0;
  return UNSUPPORTED;
}

int AImageReader_getFormat(const void *, int32_t *f) {
  if (f) *f = 0;
  return UNSUPPORTED;
}

int AImageReader_getMaxImages(const void *, int32_t *m) {
  if (m) *m = 0;
  return UNSUPPORTED;
}

void AImage_delete(void *) {}

void AImage_deleteAsync(void *, int) {}

int AImage_getHardwareBuffer(const void *, void **b) {
  if (b) *b = nullptr;
  return UNSUPPORTED;
}

int AImage_getTimestamp(const void *, int64_t *t) {
  if (t) *t = 0;
  return UNSUPPORTED;
}

int AImage_getWidth(const void *, int32_t *w) {
  if (w) *w = 0;
  return UNSUPPORTED;
}

int AImage_getHeight(const void *, int32_t *h) {
  if (h) *h = 0;
  return UNSUPPORTED;
}

int AImage_getFormat(const void *, int32_t *f) {
  if (f) *f = 0;
  return UNSUPPORTED;
}

int AImage_getNumberOfPlanes(const void *, int32_t *count) {
  if (count) *count = 0;
  return UNSUPPORTED;
}

int AImage_getPlaneData(const void *, int, uint8_t **data, int *) {
  if (data) *data = nullptr;
  return UNSUPPORTED;
}

int AImage_getPlaneRowStride(const void *, int, int32_t *stride) {
  if (stride) *stride = 0;
  return UNSUPPORTED;
}

}  // extern "C"
