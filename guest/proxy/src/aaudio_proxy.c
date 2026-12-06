// libaaudio.so -- guest-side AAudio replacement.
//
// The guest is a real Android arm64 userland (bionic linker + libc); the audio
// device belongs to the host and is reached through the phx.aaudio.* hostcalls
// declared in guest/compat/include/phx_guest_abi.h and implemented in
// host/platform/audio_alsa.cpp against the contract in host/platform/audio.h.
//
// This translation unit exports the 88 symbols the vendor libaaudio.so exports
// (guest/proxy/gen/exports/libaaudio_exports.txt).  The streaming API --
// builder -> openStream -> write/read -> control -> close -- is implemented for
// real on top of those hostcalls; every other symbol is an honest stub with the
// exact signature <aaudio/AAudio.h> declares, so the ABI matches the NDK even
// where the behaviour does not exist.
//
// Two build notes:
//
//  * AAudio.h marks the api>29 entry points __INTRODUCED_IN(), which makes them
//    hard "is unavailable: introduced in Android N" errors at
//    -D__ANDROID_API__=29.  This library *is* the platform implementation, so
//    it compiles as vendor code: android/versioning.h downgrades
//    __BIONIC_AVAILABILITY to nothing under __ANDROID_VENDOR__, which is the
//    documented escape hatch for exactly this case.  The define must precede
//    the include.
//
//  * Logging goes through phx_proxy_log() (phx.log.write hostcall), never
//    liblog: this .so replaces libaaudio.so and must not link the libraries it
//    stands in for.  Everything is silent unless PHX_PROXY_LOG is set.
#ifndef __ANDROID_VENDOR__
#define __ANDROID_VENDOR__ 1
#endif

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <aaudio/AAudio.h>

#include "phx_proxy_common.h"

// No AAudioTesting.h ships in NDK r27c (the aaudio/ directory only has
// AAudio.h), and nothing we export comes from it, so the optional include
// from the task description is intentionally absent.  Some AAudio builds spell
// the clock constant locally; AAudio.h only accepts the default clock or
// CLOCK_MONOTONIC, and our host timestamps are in the CLOCK_MONOTONIC base.
#ifndef AAUDIO_CLOCK_MONOTONIC
#define AAUDIO_CLOCK_MONOTONIC CLOCK_MONOTONIC
#endif

// ---------------------------------------------------------------------------
// Host ABI mirrors.
//
// host/platform/audio.h is C++ and describes the host, so the two out-params
// of phx.aaudio.info / phx.aaudio.timestamp are mirrored here byte for byte.
// The host pins their sizes with static_assert (64 and 16 bytes); the asserts
// below pin the same thing on the guest side so a layout drift is a build
// error rather than garbled accessors.
// ---------------------------------------------------------------------------

typedef struct ProxyAudioStreamInfo {
  int32_t sample_rate;
  int32_t channels;
  int32_t format;
  int32_t frames_per_burst;
  int32_t buffer_frames;
  int32_t buffer_capacity;
  int32_t state;
  int32_t xruns;
  int64_t frames_written;
  int64_t frames_read;
  int32_t device_id;
  int32_t reserved0;  // host sink kind (ALSA / null / file); not exposed
  int32_t reserved1;
  int32_t reserved2;
} ProxyAudioStreamInfo;
_Static_assert(sizeof(ProxyAudioStreamInfo) == 64, "host AudioStreamInfo is 64 bytes");

typedef struct ProxyAudioTimestamp {
  int64_t timestamp_ns;  // CLOCK_MONOTONIC
  int64_t frames;        // frames presented at timestamp_ns
} ProxyAudioTimestamp;
_Static_assert(sizeof(ProxyAudioTimestamp) == 16, "host AaudioTimestamp is 16 bytes");

// host/platform/audio.h enums, copied so the proxy does not invent numbers.
// AudioFormat deliberately equals aaudio_format_t, the other two have no
// AAudio counterpart.
enum {
  kHostFormatInvalid = 0,
  kHostFormatPcmI16 = 1,
  kHostFormatPcmFloat = 2,
  kHostFormatPcmI24Packed = 3,
  kHostFormatPcmI32 = 4,
};

enum {
  kHostCtrlStart = 1,           // AudioControl::kCtrlStart
  kHostCtrlPause = 2,           // AudioControl::kCtrlPause
  kHostCtrlStop = 3,            // AudioControl::kCtrlStop
  kHostCtrlFlush = 4,           // AudioControl::kCtrlFlush
  kHostCtrlSetBurst = 5,        // AudioControl::kCtrlSetBurst
  kHostCtrlSetBufferSize = 6,   // AudioControl::kCtrlSetBufferSize
  kHostCtrlSetWriteTimeout = 7, // AudioControl::kCtrlSetWriteTimeout
};

enum {
  kHostStateStarted = 1,  // AudioState::kStateStarted
  kHostStatePaused = 2,   // AudioState::kStatePaused
  kHostStateStopped = 3,  // AudioState::kStateStopped (never reported by the host)
};

// Defaults for parameters the caller left AAUDIO_UNSPECIFIED.  The host needs
// concrete numbers (host/platform/audio.cpp rejects rate<1000, channels<1 and
// an invalid format with -EINVAL) and AAudio promises the device picks, so the
// proxy picks the device-independent values Android itself falls back to.
enum {
  kDefaultSampleRate = 48000,
  kDefaultChannelCount = 2,
  // 16-bit is the one format every ALSA "default" device accepts, and the host
  // does no format conversion between guest and device, so it is the safest
  // "device picks" answer.
  kDefaultFormat = AAUDIO_FORMAT_PCM_I16,
  // Polling cadence for waitForStateChange (the host transitions inside the
  // control call, so in practice one poll is always enough).
  kStatePollIntervalNs = 500000,  // 0.5 ms
};

// Ceiling on waitForStateChange's wait, so an absurd timeout (a caller passing
// INT64_MAX) cannot park a thread forever.  A separate constant because an
// enumerator of 1e10 does not fit in int and would make the whole anonymous
// enum unsigned.
static const int64_t kStatePollMaxWaitNs = 10LL * 1000LL * 1000LL * 1000LL;

// MMap policy values.  Neither NDK r27c AAudio.h nor the vendor export list
// carries the aaudio_policy_t enum (the four process-level accessors are not
// declared by the header at all), so the AOSP numbering is spelled out here for
// the stateful implementations at the bottom of this file.
enum {
  kPolicyUnspecified = 0,  // AAUDIO_POLICY_UNSPECIFIED
  kPolicyNever = 1,        // AAUDIO_POLICY_NEVER
  kPolicyAuto = 2,         // AAUDIO_POLICY_AUTO
  kPolicyAlways = 3,       // AAUDIO_POLICY_ALWAYS
};

// ---------------------------------------------------------------------------
// The opaque objects.
//
// AAudio.h only forward-declares struct AAudioStreamStruct and struct
// AAudioStreamBuilderStruct, so both are defined here.  Callers never see the
// layout: they only ever hold the pointers AAudio hands out.
// ---------------------------------------------------------------------------

typedef struct AAudioStreamStruct {
  // Host handle.  0 / negative means "no live host stream" (after release or
  // after a failed open); every accessor checks it before touching the host.
  int64_t handle;

  pthread_mutex_t lock;  // guards everything below; touched from the callback thread
  int32_t state;         // aaudio_stream_state_t, the app-visible state
  // AAudio hands back a stream in STREAM_STATE_OPEN and only starts rendering on
  // requestStart(), but Stream::Open() in host/platform/audio_alsa.cpp leaves the
  // device running from the instant it is opened.  Until the app asks for a
  // start we therefore ignore the host's started state and report OPEN, which is
  // what waitForStateChange() callers and the callback contract expect.
  bool start_requested;

  // Requested / negotiated parameters.  Accessors prefer the values the host
  // reports through phx.aaudio.info and fall back to these.
  int32_t sample_rate;
  int32_t channel_count;
  int32_t format;
  int32_t device_id;
  int32_t direction;
  int32_t sharing_mode;
  int32_t performance_mode;
  int32_t usage;
  int32_t content_type;
  int32_t input_preset;
  int32_t session_id;
  int32_t allowed_capture_policy;
  aaudio_channel_mask_t channel_mask;
  int32_t samples_per_frame;
  int32_t frames_per_data_callback;  // 0 = let the proxy choose
  int32_t requested_capacity;        // buffer_capacity requested from the host

  // Live values mirrored from phx.aaudio.info.
  int32_t frames_per_burst;
  int32_t buffer_size;
  int32_t buffer_capacity;
  int64_t frames_written;
  int64_t frames_read;
  int32_t xruns;

  // Misc builder state that has no host counterpart.
  bool privacy_sensitive;
  bool content_spatialized;
  int32_t spatialization_behavior;

  // Data callback machinery.  The host write is blocking, so the pull model
  // AAudio promises is emulated with one thread per stream that asks the app
  // for frames and forwards them to phx.aaudio.write.
  AAudioStream_dataCallback data_callback;
  void *data_callback_userdata;
  AAudioStream_errorCallback error_callback;
  void *error_callback_userdata;
  pthread_t callback_thread;
  bool callback_thread_started;
  bool callback_quit;
  void *callback_buffer;
  int32_t callback_frames;
} AAudioStream;

typedef struct AAudioStreamBuilderStruct {
  int32_t sample_rate;
  int32_t channel_count;
  aaudio_channel_mask_t channel_mask;
  int32_t format;
  int32_t direction;
  int32_t sharing_mode;
  int32_t performance_mode;
  int32_t device_id;
  int32_t buffer_capacity;
  int32_t usage;
  int32_t content_type;
  int32_t input_preset;
  int32_t session_id;
  int32_t allowed_capture_policy;
  int32_t samples_per_frame;
  int32_t frames_per_data_callback;
  bool privacy_sensitive;
  bool content_spatialized;
  int32_t spatialization_behavior;
  char *package_name;
  char *attribution_tag;
  AAudioStream_dataCallback data_callback;
  void *data_callback_userdata;
  AAudioStream_errorCallback error_callback;
  void *error_callback_userdata;
} AAudioStreamBuilder;

// ---------------------------------------------------------------------------
// Small helpers shared by the API entry points.
// ---------------------------------------------------------------------------

// Bytes per frame for an aaudio_format_t, 0 when the format is unusable.  Must
// agree with FormatBytesPerSample() in host/platform/audio_alsa.cpp, which
// rejects a zero answer with -EINVAL.
static int32_t proxy_frame_bytes(int32_t format) {
  switch (format) {
    case AAUDIO_FORMAT_PCM_I16:
      return 2;
    case AAUDIO_FORMAT_PCM_I24_PACKED:
      return 3;
    case AAUDIO_FORMAT_PCM_I32:
    case AAUDIO_FORMAT_PCM_FLOAT:
      return 4;
    default:
      return 0;
  }
}

// The host answers errors as negative errno in the result register.  This is
// the mapping the proxies owe the guest: report the closest AAudio error, never
// a positive "looks fine".
static aaudio_result_t proxy_map_errno(int64_t rc) {
  switch ((int32_t)(-rc)) {
    case 0:
      return AAUDIO_OK;
    case ENOSYS:
      return AAUDIO_ERROR_UNIMPLEMENTED;
    case EINVAL:
      return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    case ENOMEM:
      return AAUDIO_ERROR_NO_MEMORY;
    case EBUSY:
      return AAUDIO_ERROR_INVALID_STATE;
    case ETIMEDOUT:
      return AAUDIO_ERROR_TIMEOUT;
    case EAGAIN:
      return AAUDIO_ERROR_WOULD_BLOCK;
    case EBADF:
      return AAUDIO_ERROR_INVALID_HANDLE;
    case ENODEV:
      return AAUDIO_ERROR_DISCONNECTED;
    case ENOENT:
      return AAUDIO_ERROR_NO_SERVICE;
    case EPIPE:
      return AAUDIO_ERROR_DISCONNECTED;
    default:
      return AAUDIO_ERROR_INTERNAL;
  }
}

// Host state number -> AAudio stream state.
static aaudio_stream_state_t proxy_state_from_host(int32_t host_state) {
  switch (host_state) {
    case kHostStateStarted:
      return AAUDIO_STREAM_STATE_STARTED;
    case kHostStatePaused:
      return AAUDIO_STREAM_STATE_PAUSED;
    case kHostStateStopped:
      return AAUDIO_STREAM_STATE_STOPPED;
    default:
      return AAUDIO_STREAM_STATE_UNKNOWN;
  }
}

// Default channel mask for a channel count, used when the caller left the mask
// unspecified.  AAudio treats the mask as informational unless it is set.
static aaudio_channel_mask_t proxy_default_channel_mask(int32_t channels) {
  switch (channels) {
    case 1:
      return AAUDIO_CHANNEL_FRONT_CENTER;
    case 2:
      return (aaudio_channel_mask_t)(AAUDIO_CHANNEL_FRONT_LEFT | AAUDIO_CHANNEL_FRONT_RIGHT);
    default:
      return AAUDIO_CHANNEL_INVALID;  // no invented layout for >2 channels
  }
}

// Channel count derived from a channel mask (popcount), 0 when the mask carries
// no usable layout.
static int32_t proxy_channels_from_mask(aaudio_channel_mask_t mask) {
  if (mask == (aaudio_channel_mask_t)AAUDIO_CHANNEL_INVALID || mask == 0) return 0;
  int32_t count = 0;
  for (uint32_t bits = (uint32_t)mask; bits; bits &= bits - 1u) ++count;
  return count;
}

// phx.aaudio.info into *out; maps host failures.
static aaudio_result_t proxy_stream_info(AAudioStream *stream, ProxyAudioStreamInfo *out) {
  if (!stream) return AAUDIO_ERROR_NULL;
  if (stream->handle <= 0) return AAUDIO_ERROR_INVALID_HANDLE;
  ProxyAudioStreamInfo info;
  memset(&info, 0, sizeof(info));
  const int64_t rc = (int64_t)phx_hc2(PHX_HC_AAUDIO_INFO, (uint64_t)stream->handle,
                                      (uint64_t)(uintptr_t)&info);
  if (rc < 0) return proxy_map_errno(rc);
  if (out) *out = info;
  return AAUDIO_OK;
}

// Fold the host view of the stream into our cache.  Everything the host knows
// (rate, channels, format, burst, buffer, xruns, frame counters, device, state)
// becomes authoritative; the builder-only fields are left alone.
static void proxy_stream_adopt(AAudioStream *stream, const ProxyAudioStreamInfo *info) {
  pthread_mutex_lock(&stream->lock);
  if (info->sample_rate > 0) stream->sample_rate = info->sample_rate;
  if (info->channels > 0) stream->channel_count = info->channels;
  if (info->format > 0) stream->format = info->format;
  stream->frames_per_burst = info->frames_per_burst;
  stream->buffer_size = info->buffer_frames;
  stream->buffer_capacity = info->buffer_capacity;
  stream->frames_written = info->frames_written;
  stream->frames_read = info->frames_read;
  stream->xruns = info->xruns;
  stream->device_id = info->device_id;
  const aaudio_stream_state_t host_state = proxy_state_from_host(info->state);
  // The host has no distinct "stopped" state: AudioControl::kCtrlStop is
  // implemented as PauseLocked in host/platform/audio_alsa.cpp, so a stopped
  // stream reads back as kStatePaused.  Once the app asked for STOPPED (or the
  // stream is flushed/closed) the proxy keeps that answer instead of degrading
  // it to PAUSED -- otherwise waitForStateChange(PAUSED -> STOPPED) would time
  // out for every caller.
  if (host_state != AAUDIO_STREAM_STATE_UNKNOWN && stream->start_requested &&
      stream->state != AAUDIO_STREAM_STATE_STOPPED &&
      stream->state != AAUDIO_STREAM_STATE_CLOSED &&
      stream->state != AAUDIO_STREAM_STATE_FLUSHED) {
    stream->state = host_state;
  }
  pthread_mutex_unlock(&stream->lock);
}

static aaudio_result_t proxy_stream_refresh(AAudioStream *stream) {
  ProxyAudioStreamInfo info;
  const aaudio_result_t rc = proxy_stream_info(stream, &info);
  if (rc == AAUDIO_OK) proxy_stream_adopt(stream, &info);
  return rc;
}

static aaudio_stream_state_t proxy_stream_state(AAudioStream *stream) {
  pthread_mutex_lock(&stream->lock);
  const aaudio_stream_state_t state = (aaudio_stream_state_t)stream->state;
  pthread_mutex_unlock(&stream->lock);
  return state;
}

static void proxy_stream_set_state(AAudioStream *stream, aaudio_stream_state_t state) {
  pthread_mutex_lock(&stream->lock);
  stream->state = (int32_t)state;
  pthread_mutex_unlock(&stream->lock);
}

static void proxy_sleep_ns(int64_t ns) {
  struct timespec ts;
  ts.tv_sec = (time_t)(ns / 1000000000LL);
  ts.tv_nsec = (long)(ns % 1000000000LL);
  nanosleep(&ts, NULL);
}

// --- data callback thread --------------------------------------------------
//
// AAudio's callback model is push-from-the-device; the host's phx.aaudio.write
// is a blocking push-from-the-guest.  One thread per stream bridges the two:
// while the stream is STARTED it asks the app for one burst of frames and hands
// them to the host, which blocks until the device consumed them and therefore
// paces the loop at the device rate (no extra timing in here).
//
// The callback itself is invoked with our mutex released -- AAudio documents
// the callback as real-time code that must not take locks.
static void *proxy_callback_thread_main(void *arg) {
  AAudioStream *stream = (AAudioStream *)arg;
  const int32_t frames = stream->callback_frames;

  for (;;) {
    pthread_mutex_lock(&stream->lock);
    const bool quit = stream->callback_quit;
    const bool running = stream->state == AAUDIO_STREAM_STATE_STARTED;
    const int64_t handle = stream->handle;
    pthread_mutex_unlock(&stream->lock);
    if (quit || handle <= 0) break;
    if (!running) {
      // Paused/stopped/flushed: idle without burning CPU; the host device is
      // paused too, so there is nothing to feed.
      proxy_sleep_ns(1000000);
      continue;
    }

    const int32_t result =
        stream->data_callback(stream, stream->data_callback_userdata, stream->callback_buffer, frames);
    if (result == AAUDIO_CALLBACK_RESULT_STOP) break;

    const int64_t written = (int64_t)phx_hc3(PHX_HC_AAUDIO_WRITE, (uint64_t)handle,
                                             (uint64_t)(uintptr_t)stream->callback_buffer,
                                             (uint64_t)(int64_t)frames);
    if (written < 0) {
      // The device went away (or the sink failed).  Tell the app through its
      // error callback instead of spinning on a dead handle.
      if (stream->error_callback) {
        stream->error_callback(stream, stream->error_callback_userdata, proxy_map_errno(written));
      }
      proxy_stream_set_state(stream, AAUDIO_STREAM_STATE_DISCONNECTED);
      break;
    }
  }
  return NULL;
}

// Stops and joins the callback thread.  Safe to call when it never started.
static void proxy_callback_thread_stop(AAudioStream *stream) {
  if (!stream->callback_thread_started) return;
  pthread_mutex_lock(&stream->lock);
  stream->callback_quit = true;
  pthread_mutex_unlock(&stream->lock);
  pthread_join(stream->callback_thread, NULL);
  stream->callback_thread_started = false;
}

// ---------------------------------------------------------------------------
// StreamBuilder.
// ---------------------------------------------------------------------------

aaudio_result_t AAudio_createStreamBuilder(AAudioStreamBuilder **builder) {
  if (!builder) return AAUDIO_ERROR_NULL;
  *builder = NULL;
  AAudioStreamBuilder *b = (AAudioStreamBuilder *)calloc(1, sizeof(AAudioStreamBuilder));
  if (!b) return AAUDIO_ERROR_NO_MEMORY;
  // Defaults from AAudio.h: output direction, shared mode, no performance hint,
  // "let the device decide" for the format parameters, media usage, music
  // content, and a freshly allocated session.
  b->sample_rate = AAUDIO_UNSPECIFIED;
  b->channel_count = AAUDIO_UNSPECIFIED;
  b->channel_mask = (aaudio_channel_mask_t)AAUDIO_CHANNEL_INVALID;
  b->format = AAUDIO_FORMAT_UNSPECIFIED;
  b->direction = AAUDIO_DIRECTION_OUTPUT;
  b->sharing_mode = AAUDIO_SHARING_MODE_SHARED;
  b->performance_mode = AAUDIO_PERFORMANCE_MODE_NONE;
  b->device_id = AAUDIO_UNSPECIFIED;
  b->buffer_capacity = AAUDIO_UNSPECIFIED;
  b->usage = AAUDIO_USAGE_MEDIA;
  b->content_type = AAUDIO_CONTENT_TYPE_MUSIC;
  b->input_preset = AAUDIO_INPUT_PRESET_GENERIC;
  b->session_id = AAUDIO_SESSION_ID_NONE;
  b->allowed_capture_policy = AAUDIO_ALLOW_CAPTURE_BY_ALL;
  b->samples_per_frame = 1;
  b->frames_per_data_callback = AAUDIO_UNSPECIFIED;
  b->privacy_sensitive = false;
  b->content_spatialized = false;
  b->spatialization_behavior = AAUDIO_SPATIALIZATION_BEHAVIOR_AUTO;
  *builder = b;
  return AAUDIO_OK;
}

aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder *builder) {
  if (!builder) return AAUDIO_ERROR_NULL;
  free(builder->package_name);
  free(builder->attribution_tag);
  free(builder);
  return AAUDIO_OK;
}

// Plain stores: AAudio setters have no failure path.
void AAudioStreamBuilder_setSampleRate(AAudioStreamBuilder *builder, int32_t sampleRate) {
  if (builder) builder->sample_rate = sampleRate;
}

void AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder *builder, int32_t channelCount) {
  if (!builder) return;
  // AAudio.h: when both the channel count and the channel mask are set, the one
  // set last wins.  Clearing the other one is how "last wins" is kept.
  builder->channel_count = channelCount;
  if (channelCount > 0) builder->channel_mask = (aaudio_channel_mask_t)AAUDIO_CHANNEL_INVALID;
}

void AAudioStreamBuilder_setChannelMask(AAudioStreamBuilder *builder, aaudio_channel_mask_t channelMask) {
  if (!builder) return;
  builder->channel_mask = channelMask;
  if (channelMask != (aaudio_channel_mask_t)AAUDIO_CHANNEL_INVALID && channelMask != 0) {
    builder->channel_count = AAUDIO_UNSPECIFIED;  // the mask now decides
  }
}

void AAudioStreamBuilder_setFormat(AAudioStreamBuilder *builder, aaudio_format_t format) {
  if (builder) builder->format = format;
}

void AAudioStreamBuilder_setDirection(AAudioStreamBuilder *builder, aaudio_direction_t direction) {
  if (builder) builder->direction = direction;
}

void AAudioStreamBuilder_setSharingMode(AAudioStreamBuilder *builder, aaudio_sharing_mode_t sharingMode) {
  // The host maps EXCLUSIVE and SHARED onto the same ALSA device (see the
  // audio.h comment); the value is only reported back by getSharingMode().
  if (builder) builder->sharing_mode = sharingMode;
}

void AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder *builder, aaudio_performance_mode_t mode) {
  if (builder) builder->performance_mode = mode;
}

void AAudioStreamBuilder_setDeviceId(AAudioStreamBuilder *builder, int32_t deviceId) {
  if (builder) builder->device_id = deviceId;
}

void AAudioStreamBuilder_setBufferCapacityInFrames(AAudioStreamBuilder *builder, int32_t numFrames) {
  if (builder) builder->buffer_capacity = numFrames;
}

void AAudioStreamBuilder_setUsage(AAudioStreamBuilder *builder, aaudio_usage_t usage) {
  if (builder) builder->usage = usage;
}

void AAudioStreamBuilder_setContentType(AAudioStreamBuilder *builder, aaudio_content_type_t contentType) {
  if (builder) builder->content_type = contentType;
}

void AAudioStreamBuilder_setInputPreset(AAudioStreamBuilder *builder, aaudio_input_preset_t inputPreset) {
  if (builder) builder->input_preset = inputPreset;
}

void AAudioStreamBuilder_setSessionId(AAudioStreamBuilder *builder, aaudio_session_id_t sessionId) {
  if (builder) builder->session_id = sessionId;
}

void AAudioStreamBuilder_setAllowedCapturePolicy(AAudioStreamBuilder *builder,
                                                 aaudio_allowed_capture_policy_t policy) {
  if (builder) builder->allowed_capture_policy = policy;
}

void AAudioStreamBuilder_setSamplesPerFrame(AAudioStreamBuilder *builder, int32_t samplesPerFrame) {
  if (builder) builder->samples_per_frame = samplesPerFrame;
}

void AAudioStreamBuilder_setFramesPerDataCallback(AAudioStreamBuilder *builder, int32_t numFrames) {
  if (builder) builder->frames_per_data_callback = numFrames;
}

void AAudioStreamBuilder_setPrivacySensitive(AAudioStreamBuilder *builder, bool privacySensitive) {
  if (builder) builder->privacy_sensitive = privacySensitive;
}

void AAudioStreamBuilder_setIsContentSpatialized(AAudioStreamBuilder *builder, bool isSpatialized) {
  if (builder) builder->content_spatialized = isSpatialized;
}

void AAudioStreamBuilder_setSpatializationBehavior(AAudioStreamBuilder *builder,
                                                   aaudio_spatialization_behavior_t behavior) {
  if (builder) builder->spatialization_behavior = behavior;
}

void AAudioStreamBuilder_setDataCallback(AAudioStreamBuilder *builder,
                                         AAudioStream_dataCallback callback, void *userData) {
  if (!builder) return;
  builder->data_callback = callback;
  builder->data_callback_userdata = userData;
}

void AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder *builder,
                                          AAudioStream_errorCallback callback, void *userData) {
  if (!builder) return;
  builder->error_callback = callback;
  builder->error_callback_userdata = userData;
}

// The package name and attribution tag are opaque to the host (it has no
// per-package audio policy), but AAudio callers can read them back through
// nothing, so they are only retained for diagnostics.  Copied, because the
// caller's string lifetime ends at the call.
static void proxy_store_string(char **slot, const char *value) {
  free(*slot);
  *slot = NULL;
  if (!value) return;
  const size_t len = strlen(value);
  char *copy = (char *)malloc(len + 1);
  if (!copy) return;
  memcpy(copy, value, len + 1);
  *slot = copy;
}

void AAudioStreamBuilder_setPackageName(AAudioStreamBuilder *builder, const char *packageName) {
  if (builder) proxy_store_string(&builder->package_name, packageName);
}

void AAudioStreamBuilder_setAttributionTag(AAudioStreamBuilder *builder, const char *attributionTag) {
  if (builder) proxy_store_string(&builder->attribution_tag, attributionTag);
}

aaudio_result_t AAudioStreamBuilder_openStream(AAudioStreamBuilder *builder, AAudioStream **stream) {
  if (!stream) return AAUDIO_ERROR_NULL;
  *stream = NULL;
  if (!builder) return AAUDIO_ERROR_NULL;

  // Resolve the "device decides" cases into concrete numbers: the host needs
  // them (rate>=1000, 1..8 channels, a known format) or it answers -EINVAL.
  int32_t rate = builder->sample_rate;
  if (rate <= 0) rate = kDefaultSampleRate;
  if (rate < 1000 || rate > 768000) {
    // Same bounds as Stream::Open() in host/platform/audio_alsa.cpp, but with
    // AAudio's dedicated error instead of the host's generic -EINVAL.
    return AAUDIO_ERROR_INVALID_RATE;
  }

  int32_t channels = builder->channel_count;
  if (channels <= 0) channels = proxy_channels_from_mask(builder->channel_mask);
  if (channels <= 0) channels = kDefaultChannelCount;
  if (channels > 8) {
    // host/platform/audio_alsa.cpp: channels<1||>8 -> -EINVAL.  Report it
    // locally rather than letting the host produce a generic -EINVAL.
    return AAUDIO_ERROR_OUT_OF_RANGE;
  }

  int32_t format = builder->format;
  if (format == AAUDIO_FORMAT_UNSPECIFIED || format == AAUDIO_FORMAT_INVALID) format = kDefaultFormat;
  if (proxy_frame_bytes(format) == 0) return AAUDIO_ERROR_INVALID_FORMAT;

  // device_id: AAUDIO_UNSPECIFIED (0) means the default device, which is what
  // the host does with 0 as well.  ASYSTEM/AINPUT device ids are honoured the
  // same way they are on Android: the host resolves them itself.
  const int32_t device_id = builder->device_id;

  // capacity_frames travels in the slot host/platform/audio.h calls
  // `capacity_frames` and HAaudioOpen calls `burst`: the host treats it as the
  // period/burst size and doubles it for media/game usage, so it is a hint, not
  // a guarantee.  getBufferCapacityInFrames() reports what the host settled on.
  int32_t capacity = builder->buffer_capacity;
  if (capacity < 0) capacity = 0;

  const int64_t handle = (int64_t)phx_hc8(PHX_HC_AAUDIO_OPEN, (uint64_t)(int64_t)rate,
                                          (uint64_t)(int64_t)channels, (uint64_t)(int64_t)format,
                                          (uint64_t)(int64_t)device_id,
                                          (uint64_t)(int64_t)builder->direction,
                                          (uint64_t)(int64_t)builder->sharing_mode,
                                          (uint64_t)(int64_t)builder->performance_mode,
                                          (uint64_t)(int64_t)capacity);
  if (handle <= 0) {
    // A handle of exactly 0 is what phx_hc8 returns when the host has not
    // registered phx.aaudio.open at all (see the phx_guest_abi.h comment), so it
    // means "this host has no audio", not success.  Negative values are errno.
    const aaudio_result_t rc = handle == 0 ? AAUDIO_ERROR_UNAVAILABLE : proxy_map_errno(handle);
    // Input streams land here today: HAaudioOpen answers -ENOSYS because the
    // host has no capture source, which surfaces as AAUDIO_ERROR_UNIMPLEMENTED.
    phx_proxy_log("aaudio: open(dir=%d rate=%d ch=%d fmt=%d) failed: rc=%lld -> %d\n",
                  (int)builder->direction, (int)rate, (int)channels, (int)format,
                  (long long)handle, (int)rc);
    return rc;
  }

  AAudioStream *s = (AAudioStream *)calloc(1, sizeof(AAudioStream));
  if (!s) {
    (void)phx_hc1(PHX_HC_AAUDIO_CLOSE, (uint64_t)handle);
    return AAUDIO_ERROR_NO_MEMORY;
  }
  pthread_mutex_init(&s->lock, NULL);
  s->handle = handle;
  s->state = AAUDIO_STREAM_STATE_OPEN;  // AAudio: open, not started (see the field comment)
  s->start_requested = false;
  s->sample_rate = rate;
  s->channel_count = channels;
  s->format = format;
  s->device_id = device_id;
  s->direction = builder->direction;
  s->sharing_mode = builder->sharing_mode;
  s->performance_mode = builder->performance_mode;
  s->usage = builder->usage;
  s->content_type = builder->content_type;
  s->input_preset = builder->input_preset;
  s->session_id = builder->session_id;
  s->allowed_capture_policy = builder->allowed_capture_policy;
  s->channel_mask = builder->channel_mask;
  s->samples_per_frame = builder->samples_per_frame > 0 ? builder->samples_per_frame : 1;
  s->frames_per_data_callback = builder->frames_per_data_callback;
  s->requested_capacity = capacity;
  s->privacy_sensitive = builder->privacy_sensitive;
  s->content_spatialized = builder->content_spatialized;
  s->spatialization_behavior = builder->spatialization_behavior;
  s->data_callback = builder->data_callback;
  s->data_callback_userdata = builder->data_callback_userdata;
  s->error_callback = builder->error_callback;
  s->error_callback_userdata = builder->error_callback_userdata;

  // Ask the host what it actually negotiated (rate, burst, buffer, state).
  (void)proxy_stream_refresh(s);

  if (s->data_callback) {
    // One burst per callback, unless the caller pinned a size.
    int32_t frames = s->frames_per_data_callback;
    if (frames <= 0) frames = s->frames_per_burst > 0 ? s->frames_per_burst : 256;
    const int32_t frame_bytes = proxy_frame_bytes(s->format);
    s->callback_frames = frames;
    s->callback_buffer = malloc((size_t)frames * (size_t)frame_bytes);
    if (!s->callback_buffer) {
      proxy_callback_thread_stop(s);
      (void)phx_hc1(PHX_HC_AAUDIO_CLOSE, (uint64_t)handle);
      pthread_mutex_destroy(&s->lock);
      free(s);
      return AAUDIO_ERROR_NO_MEMORY;
    }
    if (pthread_create(&s->callback_thread, NULL, proxy_callback_thread_main, s) != 0) {
      free(s->callback_buffer);
      s->callback_buffer = NULL;
      (void)phx_hc1(PHX_HC_AAUDIO_CLOSE, (uint64_t)handle);
      pthread_mutex_destroy(&s->lock);
      free(s);
      return AAUDIO_ERROR_INTERNAL;
    }
    s->callback_thread_started = true;
  }

  *stream = s;
  return AAUDIO_OK;
}

// ---------------------------------------------------------------------------
// Stream lifetime.
// ---------------------------------------------------------------------------

aaudio_result_t AAudioStream_close(AAudioStream *stream) {
  if (!stream) return AAUDIO_ERROR_NULL;
  proxy_callback_thread_stop(stream);
  free(stream->callback_buffer);
  stream->callback_buffer = NULL;
  if (stream->handle > 0) {
    (void)phx_hc1(PHX_HC_AAUDIO_CLOSE, (uint64_t)stream->handle);
    stream->handle = 0;
  }
  pthread_mutex_destroy(&stream->lock);
  free(stream);
  return AAUDIO_OK;
}

aaudio_result_t AAudioStream_release(AAudioStream *stream) {
  if (!stream) return AAUDIO_ERROR_NULL;
  // AAudio: release frees the device but keeps the object alive so that
  // close() can still be called and the accessors keep answering.
  proxy_callback_thread_stop(stream);
  free(stream->callback_buffer);
  stream->callback_buffer = NULL;
  if (stream->handle > 0) {
    (void)phx_hc1(PHX_HC_AAUDIO_CLOSE, (uint64_t)stream->handle);
    stream->handle = 0;
  }
  // AAudio.h says a released stream is in STATE_CLOSING while it drains; this
  // proxy has nothing left to drain (the host device is gone), so CLOSED is the
  // truthful report and makes getState()/waitForStateChange() agree.
  proxy_stream_set_state(stream, AAUDIO_STREAM_STATE_CLOSED);
  return AAUDIO_OK;
}

// ---------------------------------------------------------------------------
// Stream control.
// ---------------------------------------------------------------------------

// Shared body for requestStart/requestPause/requestStop: one AudioControl
// round-trip, then the cached state.
static aaudio_result_t proxy_control(AAudioStream *stream, int32_t host_ctrl, int32_t value,
                                     aaudio_stream_state_t new_state) {
  if (!stream) return AAUDIO_ERROR_NULL;
  if (stream->handle <= 0) return AAUDIO_ERROR_INVALID_HANDLE;
  const int64_t rc = (int64_t)phx_hc3(PHX_HC_AAUDIO_CONTROL, (uint64_t)stream->handle,
                                      (uint64_t)(int64_t)host_ctrl, (uint64_t)(int64_t)value);
  if (rc < 0) return proxy_map_errno(rc);
  if (new_state != AAUDIO_STREAM_STATE_UNKNOWN) proxy_stream_set_state(stream, new_state);
  return AAUDIO_OK;
}

aaudio_result_t AAudioStream_requestStart(AAudioStream *stream) {
  if (!stream) return AAUDIO_ERROR_NULL;
  // From here on the host state is allowed to drive ours, and the data callback
  // thread (when one exists) starts feeding the device.
  pthread_mutex_lock(&stream->lock);
  stream->start_requested = true;
  pthread_mutex_unlock(&stream->lock);
  return proxy_control(stream, kHostCtrlStart, 1, AAUDIO_STREAM_STATE_STARTED);
}

aaudio_result_t AAudioStream_requestPause(AAudioStream *stream) {
  return proxy_control(stream, kHostCtrlPause, 1, AAUDIO_STREAM_STATE_PAUSED);
}

aaudio_result_t AAudioStream_requestStop(AAudioStream *stream) {
  // Note: the host implements kCtrlStop as PauseLocked, so the device ends up
  // paused either way.  We still send STOP because that is what the call is,
  // and we record STOPPED so waitForStateChange() can observe the transition.
  return proxy_control(stream, kHostCtrlStop, 1, AAUDIO_STREAM_STATE_STOPPED);
}

aaudio_result_t AAudioStream_requestFlush(AAudioStream *stream) {
  if (!stream) return AAUDIO_ERROR_NULL;
  if (stream->handle <= 0) return AAUDIO_ERROR_INVALID_HANDLE;
  aaudio_result_t rc = proxy_control(stream, kHostCtrlFlush, 1, AAUDIO_STREAM_STATE_UNKNOWN);
  if (rc != AAUDIO_OK) return rc;
  // The host's flush only drops what is queued (pcm_drop); AAudio promises that
  // flushing also stops rendering and lands in FLUSHED.  Pause the device so
  // the observable behaviour matches, then report FLUSHED.
  rc = proxy_control(stream, kHostCtrlPause, 1, AAUDIO_STREAM_STATE_FLUSHED);
  return rc;
}

aaudio_result_t AAudioStream_waitForStateChange(AAudioStream *stream, aaudio_stream_state_t inputState,
                                                aaudio_stream_state_t *nextState, int64_t timeoutNanoseconds) {
  if (!stream || !nextState) return AAUDIO_ERROR_NULL;
  if (timeoutNanoseconds < 0) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
  *nextState = AAUDIO_STREAM_STATE_UNKNOWN;
  if (stream->handle <= 0 && proxy_stream_state(stream) == AAUDIO_STREAM_STATE_CLOSED) {
    // A released stream can never change again: report the terminal state once,
    // then time out on the following call, exactly as AAudio does.
    *nextState = AAUDIO_STREAM_STATE_CLOSED;
    return inputState == AAUDIO_STREAM_STATE_CLOSED ? AAUDIO_ERROR_TIMEOUT : AAUDIO_OK;
  }

  // The host applies every control synchronously (Stream::Control in
  // host/platform/audio_alsa.cpp does the device transition before returning),
  // so a state change is almost always visible on the very first poll.  Polling
  // keeps this free of cross-thread signalling: the only writer is the callback
  // thread, and getState() re-reads the host anyway.
  //
  // timeoutNanoseconds bounds the wait, as AAudio specifies; the extra ceiling
  // only stops an absurd timeout (INT64_MAX from a confused caller) from
  // parking a thread indefinitely.
  const int64_t limit_ns =
      timeoutNanoseconds > kStatePollMaxWaitNs ? kStatePollMaxWaitNs : timeoutNanoseconds;
  int64_t waited = 0;
  for (;;) {
    // waitForStateChange() is the documented place to poll, so this is where the
    // host is re-read (and a vanished stream turns into DISCONNECTED).
    const aaudio_result_t refresh = proxy_stream_refresh(stream);
    if (refresh == AAUDIO_ERROR_DISCONNECTED || refresh == AAUDIO_ERROR_INVALID_HANDLE) {
      proxy_stream_set_state(stream, AAUDIO_STREAM_STATE_DISCONNECTED);
    }
    const aaudio_stream_state_t current = AAudioStream_getState(stream);
    if (current != inputState && current != AAUDIO_STREAM_STATE_UNKNOWN) {
      *nextState = current;
      return AAUDIO_OK;
    }
    if (waited >= limit_ns) {
      *nextState = current;
      return AAUDIO_ERROR_TIMEOUT;
    }
    proxy_sleep_ns(kStatePollIntervalNs);
    waited += kStatePollIntervalNs;
  }
}

aaudio_result_t AAudioStream_setBufferSizeInFrames(AAudioStream *stream, int32_t numFrames) {
  if (!stream) return AAUDIO_ERROR_NULL;
  if (stream->handle <= 0) return AAUDIO_ERROR_INVALID_HANDLE;
  if (numFrames <= 0) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
  const int64_t rc = (int64_t)phx_hc3(PHX_HC_AAUDIO_CONTROL, (uint64_t)stream->handle,
                                      (uint64_t)(int64_t)kHostCtrlSetBufferSize,
                                      (uint64_t)(int64_t)numFrames);
  if (rc < 0) return proxy_map_errno(rc);
  // AAudio returns the size that was actually set, which is the host's answer
  // after re-reading the stream, not the request.
  (void)proxy_stream_refresh(stream);
  return (aaudio_result_t)stream->buffer_size;
}

// ---------------------------------------------------------------------------
// Streaming I/O.
// ---------------------------------------------------------------------------

aaudio_result_t AAudioStream_write(AAudioStream *stream, const void *buffer, int32_t numFrames,
                                   int64_t timeoutNanoseconds) {
  if (!stream || !buffer) return AAUDIO_ERROR_NULL;
  if (numFrames < 0 || timeoutNanoseconds < 0) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
  if (stream->handle <= 0) return AAUDIO_ERROR_INVALID_HANDLE;
  if (numFrames == 0) return 0;
  // AAudio forbids write() on the stream that is feeding a data callback: the
  // callback owns the device position.  Enforce it, because our callback thread
  // and the caller would otherwise interleave into the same host stream.
  pthread_mutex_lock(&stream->lock);
  const bool callback_owns_stream = stream->callback_thread_started;
  pthread_mutex_unlock(&stream->lock);
  if (callback_owns_stream) return AAUDIO_ERROR_INVALID_STATE;

  // phx.aaudio.write takes (handle, data, frames) only: HAaudioWrite forwards
  // timeout_ms = 0, i.e. it always blocks until the device has room, so
  // timeoutNanoseconds cannot be honoured.  A zero timeout therefore still
  // blocks.
  const int64_t written = (int64_t)phx_hc3(PHX_HC_AAUDIO_WRITE, (uint64_t)stream->handle,
                                           (uint64_t)(uintptr_t)buffer, (uint64_t)(int64_t)numFrames);
  if (written < 0) return proxy_map_errno(written);
  return (aaudio_result_t)written;
}

aaudio_result_t AAudioStream_read(AAudioStream *stream, void *buffer, int32_t numFrames,
                                  int64_t timeoutNanoseconds) {
  if (!stream || !buffer) return AAUDIO_ERROR_NULL;
  if (numFrames < 0 || timeoutNanoseconds < 0) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
  if (stream->handle <= 0) return AAUDIO_ERROR_INVALID_HANDLE;
  if (numFrames == 0) return 0;
  pthread_mutex_lock(&stream->lock);
  const bool callback_owns_stream = stream->callback_thread_started;
  pthread_mutex_unlock(&stream->lock);
  if (callback_owns_stream) return AAUDIO_ERROR_INVALID_STATE;
  const int64_t got = (int64_t)phx_hc3(PHX_HC_AAUDIO_READ, (uint64_t)stream->handle,
                                       (uint64_t)(uintptr_t)buffer, (uint64_t)(int64_t)numFrames);
  if (got < 0) {
    // HAaudioRead is a constant -ENOSYS today (no capture source in the host),
    // which maps to AAUDIO_ERROR_UNIMPLEMENTED.  Input streams do not exist
    // yet, so this is the honest answer rather than silence.
    if (-got == ENOSYS) {
      phx_proxy_log_once("aaudio: read() unavailable (host has no capture source)\n");
    }
    return proxy_map_errno(got);
  }
  return (aaudio_result_t)got;
}

// ---------------------------------------------------------------------------
// Stream accessors.
//
// Everything the host knows is read back on demand; the builder-only fields
// come from our copy.  A dead handle yields the "no answer" value for the type
// rather than a fabricated one.
//
// Field reads are deliberately lock-free.  AAudio documents the data callback as
// real-time code that must not take mutexes, and it is allowed to call these
// accessors, so taking stream->lock here would risk blocking the audio path for
// a value that is a single aligned int32/int64 -- which aarch64 stores and loads
// atomically.  The only writer besides openStream() is the callback thread, and
// it publishes nothing here that an accessor would need to see in order.
// ---------------------------------------------------------------------------

// The state is cached: the host only ever changes it from inside one of our own
// calls (every AudioControl reaches it synchronously) or when a write fails,
// and both paths update the cache right here.  Serving it from the cache keeps
// getState() free of hostcalls, which matters because a data callback is allowed
// to call it and must not block on the host stream.
aaudio_stream_state_t AAudioStream_getState(AAudioStream *stream) {
  return stream ? proxy_stream_state(stream) : AAUDIO_STREAM_STATE_UNKNOWN;
}

// These five are fixed once openStream() has negotiated them, so they answer
// from the cache (filled at open and never changed by the host) and cost no
// hostcall.  That matters because AAudio lets a data callback call the get*
// accessors, and an accessor that round-trips to the host would block on the
// host stream lock while our own write is in flight.
int32_t AAudioStream_getSampleRate(AAudioStream *stream) {
  return stream ? stream->sample_rate : AAUDIO_UNSPECIFIED;
}

int32_t AAudioStream_getChannelCount(AAudioStream *stream) {
  return stream ? stream->channel_count : AAUDIO_UNSPECIFIED;
}

aaudio_format_t AAudioStream_getFormat(AAudioStream *stream) {
  return stream ? (aaudio_format_t)stream->format : AAUDIO_FORMAT_INVALID;
}

int32_t AAudioStream_getBufferCapacityInFrames(AAudioStream *stream) {
  return stream ? stream->buffer_capacity : 0;
}

int32_t AAudioStream_getFramesPerBurst(AAudioStream *stream) {
  return stream ? stream->frames_per_burst : 0;
}

// The rest can change while the stream runs, so they re-read the host.
int32_t AAudioStream_getBufferSizeInFrames(AAudioStream *stream) {
  if (!stream) return 0;
  (void)proxy_stream_refresh(stream);
  return stream->buffer_size;
}

int64_t AAudioStream_getFramesRead(AAudioStream *stream) {
  if (!stream) return 0;
  (void)proxy_stream_refresh(stream);
  return stream->frames_read;
}

int64_t AAudioStream_getFramesWritten(AAudioStream *stream) {
  if (!stream) return 0;
  (void)proxy_stream_refresh(stream);
  return stream->frames_written;
}

int32_t AAudioStream_getXRunCount(AAudioStream *stream) {
  if (!stream) return 0;
  (void)proxy_stream_refresh(stream);
  return stream->xruns;
}

int32_t AAudioStream_getDeviceId(AAudioStream *stream) {
  // The device is fixed at open (the host picks it during Stream::Open).
  return stream ? stream->device_id : AAUDIO_UNSPECIFIED;
}

aaudio_direction_t AAudioStream_getDirection(AAudioStream *stream) {
  return stream ? (aaudio_direction_t)stream->direction : (aaudio_direction_t)AAUDIO_UNSPECIFIED;
}

aaudio_sharing_mode_t AAudioStream_getSharingMode(AAudioStream *stream) {
  return stream ? (aaudio_sharing_mode_t)stream->sharing_mode : (aaudio_sharing_mode_t)AAUDIO_UNSPECIFIED;
}

aaudio_performance_mode_t AAudioStream_getPerformanceMode(AAudioStream *stream) {
  return stream ? (aaudio_performance_mode_t)stream->performance_mode
                : (aaudio_performance_mode_t)AAUDIO_UNSPECIFIED;
}

aaudio_usage_t AAudioStream_getUsage(AAudioStream *stream) {
  return stream ? (aaudio_usage_t)stream->usage : (aaudio_usage_t)AAUDIO_UNSPECIFIED;
}

aaudio_content_type_t AAudioStream_getContentType(AAudioStream *stream) {
  return stream ? (aaudio_content_type_t)stream->content_type
                : (aaudio_content_type_t)AAUDIO_UNSPECIFIED;
}

aaudio_input_preset_t AAudioStream_getInputPreset(AAudioStream *stream) {
  return stream ? (aaudio_input_preset_t)stream->input_preset
                : (aaudio_input_preset_t)AAUDIO_UNSPECIFIED;
}

aaudio_session_id_t AAudioStream_getSessionId(AAudioStream *stream) {
  if (!stream) return AAUDIO_SESSION_ID_NONE;
  if (stream->session_id == AAUDIO_SESSION_ID_ALLOCATE) {
    // The host has no session concept; a unique id is derived from the handle so
    // "allocate" still yields something an app can compare for equality.
    return (aaudio_session_id_t)(int32_t)(stream->handle & 0x7fffffff);
  }
  return (aaudio_session_id_t)stream->session_id;
}

aaudio_allowed_capture_policy_t AAudioStream_getAllowedCapturePolicy(AAudioStream *stream) {
  return stream ? (aaudio_allowed_capture_policy_t)stream->allowed_capture_policy
                : (aaudio_allowed_capture_policy_t)AAUDIO_ALLOW_CAPTURE_BY_ALL;
}

aaudio_spatialization_behavior_t AAudioStream_getSpatializationBehavior(AAudioStream *stream) {
  return stream ? (aaudio_spatialization_behavior_t)stream->spatialization_behavior
                : (aaudio_spatialization_behavior_t)AAUDIO_SPATIALIZATION_BEHAVIOR_AUTO;
}

bool AAudioStream_isContentSpatialized(AAudioStream *stream) {
  return stream ? stream->content_spatialized : false;
}

bool AAudioStream_isPrivacySensitive(AAudioStream *stream) {
  return stream ? stream->privacy_sensitive : false;
}

int32_t AAudioStream_getSamplesPerFrame(AAudioStream *stream) {
  return stream ? (stream->samples_per_frame > 0 ? stream->samples_per_frame : 1) : 1;
}

int32_t AAudioStream_getFramesPerDataCallback(AAudioStream *stream) {
  if (!stream) return AAUDIO_UNSPECIFIED;
  if (stream->frames_per_data_callback > 0) return stream->frames_per_data_callback;
  return stream->callback_frames > 0 ? stream->callback_frames : AAUDIO_UNSPECIFIED;
}

aaudio_channel_mask_t AAudioStream_getChannelMask(AAudioStream *stream) {
  if (!stream) return AAUDIO_CHANNEL_INVALID;
  if (stream->channel_mask != (aaudio_channel_mask_t)AAUDIO_CHANNEL_INVALID && stream->channel_mask != 0) {
    return stream->channel_mask;
  }
  return proxy_default_channel_mask(stream->channel_count);
}

// The host opens the device at exactly the requested rate/format/channels (no
// resampling), so the stream parameters *are* the hardware parameters.  These
// report the host's view rather than a stub -1, which is what they would say.
int32_t AAudioStream_getHardwareSampleRate(AAudioStream *stream) {
  return stream ? stream->sample_rate : AAUDIO_UNSPECIFIED;
}

int32_t AAudioStream_getHardwareChannelCount(AAudioStream *stream) {
  return stream ? stream->channel_count : AAUDIO_UNSPECIFIED;
}

aaudio_format_t AAudioStream_getHardwareFormat(AAudioStream *stream) {
  // The ALSA sink is configured with exactly the format we asked for and does no
  // conversion, so the hardware format is the stream format.
  return stream ? (aaudio_format_t)stream->format : AAUDIO_FORMAT_INVALID;
}

aaudio_result_t AAudioStream_getTimestamp(AAudioStream *stream, clockid_t clockid, int64_t *framePosition,
                                          int64_t *timeNanoseconds) {
  if (!stream || !framePosition || !timeNanoseconds) return AAUDIO_ERROR_NULL;
  if (stream->handle <= 0) return AAUDIO_ERROR_INVALID_HANDLE;
  // AAudio accepts the default clock, CLOCK_MONOTONIC or CLOCK_BOOTTIME.  The
  // host's phx.aaudio.timestamp is sampled in the CLOCK_MONOTONIC base (audio.h
  // says so explicitly), so any other clock is rejected rather than mislabelled;
  // CLOCK_BOOTTIME is accepted and answered in the monotonic base, which is the
  // same value except across a host suspend.
  if ((int32_t)clockid != AAUDIO_UNSPECIFIED && clockid != (clockid_t)AAUDIO_CLOCK_MONOTONIC &&
      clockid != (clockid_t)CLOCK_BOOTTIME) {
    return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
  }
  ProxyAudioTimestamp ts;
  memset(&ts, 0, sizeof(ts));
  const int64_t rc = (int64_t)phx_hc2(PHX_HC_AAUDIO_TIMESTAMP, (uint64_t)stream->handle,
                                      (uint64_t)(uintptr_t)&ts);
  if (rc < 0) return proxy_map_errno(rc);
  // The host either returns the ALSA hardware htimestamp or, for the null/file
  // sinks, its own write position tagged with the sample time.  Both are
  // "frames presented at a monotonic instant", which is exactly the AAudio
  // contract, so the values pass through unchanged.
  *framePosition = ts.frames;
  *timeNanoseconds = ts.timestamp_ns;
  return AAUDIO_OK;
}

// ---------------------------------------------------------------------------
// Text conversion.  Only these two exist in NDK r27c's AAudio.h (and only these
// two are in the vendor export list); the other AAudio_convert*ToText helpers
// AOSP has are not part of this ABI.
// ---------------------------------------------------------------------------

const char *AAudio_convertResultToText(aaudio_result_t returnCode) {
  switch (returnCode) {
    case AAUDIO_OK:
      return "AAUDIO_OK";
    case AAUDIO_ERROR_BASE:
      return "AAUDIO_ERROR_BASE";
    case AAUDIO_ERROR_DISCONNECTED:
      return "AAUDIO_ERROR_DISCONNECTED";
    case AAUDIO_ERROR_ILLEGAL_ARGUMENT:
      return "AAUDIO_ERROR_ILLEGAL_ARGUMENT";
    case AAUDIO_ERROR_INTERNAL:
      return "AAUDIO_ERROR_INTERNAL";
    case AAUDIO_ERROR_INVALID_STATE:
      return "AAUDIO_ERROR_INVALID_STATE";
    case AAUDIO_ERROR_INVALID_HANDLE:
      return "AAUDIO_ERROR_INVALID_HANDLE";
    case AAUDIO_ERROR_UNIMPLEMENTED:
      return "AAUDIO_ERROR_UNIMPLEMENTED";
    case AAUDIO_ERROR_UNAVAILABLE:
      return "AAUDIO_ERROR_UNAVAILABLE";
    case AAUDIO_ERROR_NO_FREE_HANDLES:
      return "AAUDIO_ERROR_NO_FREE_HANDLES";
    case AAUDIO_ERROR_NO_MEMORY:
      return "AAUDIO_ERROR_NO_MEMORY";
    case AAUDIO_ERROR_NULL:
      return "AAUDIO_ERROR_NULL";
    case AAUDIO_ERROR_TIMEOUT:
      return "AAUDIO_ERROR_TIMEOUT";
    case AAUDIO_ERROR_WOULD_BLOCK:
      return "AAUDIO_ERROR_WOULD_BLOCK";
    case AAUDIO_ERROR_INVALID_FORMAT:
      return "AAUDIO_ERROR_INVALID_FORMAT";
    case AAUDIO_ERROR_OUT_OF_RANGE:
      return "AAUDIO_ERROR_OUT_OF_RANGE";
    case AAUDIO_ERROR_NO_SERVICE:
      return "AAUDIO_ERROR_NO_SERVICE";
    case AAUDIO_ERROR_INVALID_RATE:
      return "AAUDIO_ERROR_INVALID_RATE";
    default:
      return "AAUDIO_ERROR_UNKNOWN";
  }
}

const char *AAudio_convertStreamStateToText(aaudio_stream_state_t state) {
  switch (state) {
    case AAUDIO_STREAM_STATE_UNINITIALIZED:
      return "AAUDIO_STREAM_STATE_UNINITIALIZED";
    case AAUDIO_STREAM_STATE_UNKNOWN:
      return "AAUDIO_STREAM_STATE_UNKNOWN";
    case AAUDIO_STREAM_STATE_OPEN:
      return "AAUDIO_STREAM_STATE_OPEN";
    case AAUDIO_STREAM_STATE_STARTING:
      return "AAUDIO_STREAM_STATE_STARTING";
    case AAUDIO_STREAM_STATE_STARTED:
      return "AAUDIO_STREAM_STATE_STARTED";
    case AAUDIO_STREAM_STATE_PAUSING:
      return "AAUDIO_STREAM_STATE_PAUSING";
    case AAUDIO_STREAM_STATE_PAUSED:
      return "AAUDIO_STREAM_STATE_PAUSED";
    case AAUDIO_STREAM_STATE_FLUSHING:
      return "AAUDIO_STREAM_STATE_FLUSHING";
    case AAUDIO_STREAM_STATE_FLUSHED:
      return "AAUDIO_STREAM_STATE_FLUSHED";
    case AAUDIO_STREAM_STATE_STOPPING:
      return "AAUDIO_STREAM_STATE_STOPPING";
    case AAUDIO_STREAM_STATE_STOPPED:
      return "AAUDIO_STREAM_STATE_STOPPED";
    case AAUDIO_STREAM_STATE_CLOSING:
      return "AAUDIO_STREAM_STATE_CLOSING";
    case AAUDIO_STREAM_STATE_CLOSED:
      return "AAUDIO_STREAM_STATE_CLOSED";
    case AAUDIO_STREAM_STATE_DISCONNECTED:
      return "AAUDIO_STREAM_STATE_DISCONNECTED";
    default:
      return "AAUDIO_STREAM_STATE_UNKNOWN";
  }
}

// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Signature not in the NDK header.
//
// NDK r27c's <aaudio/AAudio.h> does not declare these 21 names at all, yet the
// vendor libaaudio.so exports them (they are OEM/AOSP-extension entry points).
// Their exact parameter lists therefore cannot be taken from a public header,
// so they are exported as zero-argument stubs: on AAPCS64 an unexpected extra
// argument is simply ignored by the callee, so a caller passing them cannot
// corrupt anything, and each returns the "not supported" value for its type.
// The proxy never calls any of them, and the streaming API above does not
// depend on them.
//
// Exception: the four process-level MMap policy accessors have a stateful
// contract (a policy the app sets and reads back) that does not need any
// unknown parameter types, so they are implemented for real.
// ---------------------------------------------------------------------------

// --- process-level MMap policy (stateful, no stream involved) --------------
static pthread_mutex_t g_mmap_policy_lock = PTHREAD_MUTEX_INITIALIZER;
static int32_t g_mmap_policy = kPolicyNever;  // AAudio defaults to no MMap

int32_t AAudio_setMMapPolicy(int32_t policy) {
  // AOSP accepts UNSPECIFIED/NEVER/AUTO/ALWAYS; anything else is rejected.
  if (policy != kPolicyUnspecified && policy != kPolicyNever && policy != kPolicyAuto &&
      policy != kPolicyAlways) {
    return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
  }
  pthread_mutex_lock(&g_mmap_policy_lock);
  g_mmap_policy = policy;
  pthread_mutex_unlock(&g_mmap_policy_lock);
  return AAUDIO_OK;
}

int32_t AAudio_getMMapPolicy(void) {
  pthread_mutex_lock(&g_mmap_policy_lock);
  const int32_t policy = g_mmap_policy;
  pthread_mutex_unlock(&g_mmap_policy_lock);
  return policy;
}

int32_t AAudio_getPlatformMMapPolicy(void) {
  // What the platform would use if the app had not overridden it.  This host
  // never uses AAudio's MMap transport -- it goes straight to ALSA -- so
  // reporting the app-facing policy is the truthful answer.
  return AAudio_getMMapPolicy();
}

int32_t AAudio_getPlatformMMapExclusivePolicy(void) {
  // EXCLUSIVE MMap is not available on the host at all.
  return kPolicyNever;
}

// --- flush-from-frame support ---------------------------------------------
int32_t AAudio_getFlushFromFrameSupport(void) {
  // AAudioStream_flushFromFrame is a stub below, so report "no support".
  return 0;
}

// --- stream-builder extensions --------------------------------------------
int32_t AAudioStreamBuilder_addTag(void) { return -1; }
int32_t AAudioStreamBuilder_clearTags(void) { return -1; }
int32_t AAudioStreamBuilder_setPartialDataCallback(void) { return -1; }
int32_t AAudioStreamBuilder_setPresentationEndCallback(void) { return -1; }
int32_t AAudioStreamBuilder_setRoutingChangedCallback(void) { return -1; }

// --- stream extensions ----------------------------------------------------
int32_t AAudioStream_destroyTags(void) { return -1; }
int32_t AAudioStream_flushFromFrame(void) { return -1; }
int32_t AAudioStream_getDeviceIds(void) { return -1; }
int32_t AAudioStream_getOffloadDelay(void) { return 0; }    // no offload path
int32_t AAudioStream_getOffloadPadding(void) { return 0; }  // no offload path
int32_t AAudioStream_getPlaybackParameters(void) { return -1; }
int32_t AAudioStream_isMMapUsed(void) { return 0; }  // host uses ALSA, not MMap
int32_t AAudioStream_obtainTags(void) { return -1; }
int32_t AAudioStream_setOffloadDelayPadding(void) { return AAUDIO_ERROR_UNIMPLEMENTED; }
int32_t AAudioStream_setOffloadEndOfStream(void) { return AAUDIO_ERROR_UNIMPLEMENTED; }
int32_t AAudioStream_setPlaybackParameters(void) { return AAUDIO_ERROR_UNIMPLEMENTED; }
