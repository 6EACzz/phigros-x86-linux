// libOpenSLES.so -- the guest side of the Android OpenSL ES audio API.
//
// The port keeps the guest's own bionic and Unity's own ARM64 code; what it does
// not keep is platform audio.  The host owns the sound card and exposes it
// through eight hostcalls (host/platform/audio.h, "phx.sl.*"):
//
//   phx.sl.engine_create(rate, channels, format)                  -> engine handle
//   phx.sl.engine_destroy(engine)                                 -> 0
//   phx.sl.player_create(engine, rate, channels, format, burst)   -> player handle
//   phx.sl.player_enqueue(player, const void *data, int32 bytes)  -> 0   (synchronous)
//   phx.sl.player_play_state(player, 1|2|3)                       -> 0
//   phx.sl.player_position_ms(player, int32_t *out)               -> 0
//   phx.sl.player_clear(player)                                   -> 0
//   phx.sl.player_destroy(player)                                 -> 0
//
// A negative return is a negated errno.  The one property that shapes this file
// is that player_enqueue is SYNCHRONOUS: the host copies the bytes into its ALSA
// ring buffer before the hostcall returns.  That is exactly the behaviour of
// Android's own AudioTrack write, so the buffer queue here can be a real buffer
// queue: the application hands over a pointer, the bytes reach the device during
// Enqueue, and the completion callback fires as soon as that write returns -- see
// "Drive loop" below for why that is done with a guard rather than naively.
//
// What is real: the engine object, output mix objects, and the Android simple
// buffer queue player (SL_IID_PLAY, SL_IID_ANDROIDSIMPLEBUFFERQUEUE /
// SL_IID_BUFFERQUEUE, SL_IID_VOLUME with software gain, SL_IID_ANDROIDCONFIGURATION
// as stored values).  Everything else -- 3D, effects, equalizer, bass boost,
// virtualizer, the audio recorder, prefetch/seek -- is an honest
// SL_RESULT_FEATURE_UNSUPPORTED stub: the host has no DSP graph to attach them
// to, and pretending otherwise would give the game silently wrong audio.  The 53
// SL_IID_* objects are exported either way, because the game compares interface
// IDs by value and links against them.

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <SLES/OpenSLES_AndroidConfiguration.h>

#include "phx_proxy_common.h"

// The 53 exported interface-ID objects.  Generated from AOSP's
// frameworks/wilhelm table by gen/gen_opensles_iids.py -- see that script for
// where each GUID comes from and why the values matter.  The path is spelled
// relative to this directory because build_proxies.sh does not put gen/out on
// the include path (src/android_proxy.c reaches android_stubs.inc the same way).
#include "../gen/out/opensles_iids.inc"

// ---------------------------------------------------------------------------
// Object layout
// ---------------------------------------------------------------------------
//
// Every OpenSL ES handle is a `const struct SLXxxItf_ *const *`: a pointer to a
// table of function pointers whose first entry receives the handle itself as
// `self`.  An object therefore starts with an interface whose `table` member is
// that function-pointer array, and `owner(self)` walks back to the object.

typedef struct SlObject SlObject;

typedef struct {
  const void *table;
  SlObject *owner;
} SlInterface;

// One entry of the buffer queue: the application's pointer and length.  The
// application promises the memory stays valid until the callback fires, which is
// the OpenSL ES contract for a buffer queue, so nothing is copied here.
typedef struct {
  const void *data;
  SLuint32 bytes;
} SlBuffer;

struct SlObject {
  SlInterface object;
  SlInterface engine;
  SlInterface play;
  SlInterface queue;
  SlInterface volume;
  SlInterface config;

  SLuint32 kind;       // SL_OBJECTID_*
  SLuint32 state;      // SL_OBJECT_STATE_*
  SLuint32 playState;  // SL_PLAYSTATE_*

  // PCM description of the player, immutable once created.  sampleRate is in Hz;
  // OpenSL ES quotes milliHertz and the host wants Hz.
  SLuint32 sampleRate;
  SLuint32 channels;
  SLuint32 containerBytes;
  SLuint32 hostFormat;      // host AudioFormat (1 = PcmI16 and friends)
  SLuint32 hostFrameBytes;  // channels * containerBytes
  SLuint32 queueCapacity;

  int64_t engineHandle;
  int64_t playerHandle;

  SlBuffer *ring;
  SLuint32 head;
  SLuint32 count;       // buffers queued but not yet handed to the host
  SLuint32 completed;   // monotonic buffer counter, the queue's "index"
  SLuint32 generation;  // bumped by Clear so an in-flight write is not popped

  // Set while this thread is inside the drive loop, so a callback that enqueues
  // again only queues instead of recursing.
  int driving;
  int destroyRequested;

  SLmillibel level;  // software volume, applied while converting
  SLboolean mute;
  SLuint32 streamType;
  SLuint32 performance;

  slAndroidSimpleBufferQueueCallback callback;
  void *callbackContext;

  pthread_mutex_t lock;
};

static SlObject *owner(const void *self) {
  return ((const SlInterface *)self)->owner;
}

// Interface IDs are compared by value: the game passes the address of its own
// copy of the 16-byte GUID, never ours.
static int iid_equal(SLInterfaceID a, SLInterfaceID b) {
  return a && b && memcmp(a, b, sizeof(*a)) == 0;
}

static SLresult unsupported(void) { return SL_RESULT_FEATURE_UNSUPPORTED; }

// ---------------------------------------------------------------------------
// Software volume
// ---------------------------------------------------------------------------
//
// SL_IID_VOLUME is expressed in millibels and the host player has no gain stage,
// so the level is folded into the samples on their way to the hostcall:
//
//     gain = 10^(level / 2000)
//
// (a millibel is 1/100 dB, so level/100 dB, and 20*log10(gain) = dB).  This file
// cannot call libm -- the NDK driver does not link it for this target and the
// library is built with -Wl,--no-undefined -- so the power is evaluated here:
// 10^x = 2^(x*log2 10), a Taylor series for the fractional part and exact
// halvings for the integer part.  Anything below -120 dB is treated as silence,
// because denormals are useless for audio and would only cost CPU.

static float volume_gain(SLmillibel level) {
  // y in [-54.5, 0] for level in [SL_MILLIBEL_MIN, 0].
  float y = (float)level * (3.32192809488736235f / 2000.0f);
  if (y <= -60.0f) return 0.0f;
  if (y > 0.0f) y = 0.0f;  // louder than 0 dB is not representable here
  int exponent = (int)y;
  if ((float)exponent > y) --exponent;          // floor
  const float fraction = y - (float)exponent;   // [0, 1)

  // 2^f = sum (f*ln2)^k / k!, seven terms: |error| < 2e-8 over [0, 1).
  float p = 0.00015403530f;
  p = 0.00133335581f + fraction * p;
  p = 0.00961812911f + fraction * p;
  p = 0.05550410866f + fraction * p;
  p = 0.24022650696f + fraction * p;
  p = 0.69314718056f + fraction * p;
  p = 1.0f + fraction * p;

  for (; exponent < 0; ++exponent) p *= 0.5f;
  return p;
}

// ---------------------------------------------------------------------------
// Sample conversion (gain + the layout the host expects)
// ---------------------------------------------------------------------------
//
// The host AudioFormat enum has no 8-bit entry and no "24 in a 32-bit slot", so
// the container size decides the layout and unsupported widths are refused at
// CreateAudioPlayer rather than silently re-encoded.  When the gain is exactly 1
// the application's bytes go through with no copy at all.

static SLresult enqueue_bytes(int64_t handle, const void *data, SLuint32 bytes) {
  const int64_t rc = (int64_t)phx_hc3(PHX_HC_SL_PLAYER_ENQUEUE, (uint64_t)handle,
                                      (uint64_t)(uintptr_t)data, (uint64_t)bytes);
  return rc < 0 ? SL_RESULT_RESOURCE_ERROR : SL_RESULT_SUCCESS;
}

static void scale_pcm16(uint8_t *dst, const uint8_t *src, SLuint32 samples, float gain) {
  int16_t *out = (int16_t *)dst;
  for (SLuint32 i = 0; i < samples; ++i) {
    int16_t v;
    memcpy(&v, src + (size_t)i * 2, sizeof(v));
    float s = (float)v * gain;
    if (s > 32767.0f) s = 32767.0f;
    if (s < -32768.0f) s = -32768.0f;
    out[i] = (int16_t)(s < 0.0f ? s - 0.5f : s + 0.5f);
  }
}

static void scale_pcm24(uint8_t *dst, const uint8_t *src, SLuint32 samples, float gain) {
  for (SLuint32 i = 0; i < samples; ++i) {
    const uint8_t *in = src + (size_t)i * 3;
    // 24-bit packed little endian, sign-extended into an int32.
    const int32_t v = (int32_t)(((uint32_t)in[0] << 8) | ((uint32_t)in[1] << 16) |
                                ((uint32_t)in[2] << 24)) >> 8;
    float s = (float)v * gain;
    if (s > 8388607.0f) s = 8388607.0f;
    if (s < -8388608.0f) s = -8388608.0f;
    const int32_t r = (int32_t)(s < 0.0f ? s - 0.5f : s + 0.5f);
    uint8_t *out = dst + (size_t)i * 3;
    out[0] = (uint8_t)(r & 0xFF);
    out[1] = (uint8_t)((r >> 8) & 0xFF);
    out[2] = (uint8_t)((r >> 16) & 0xFF);
  }
}

static void scale_pcm32(uint8_t *dst, const uint8_t *src, SLuint32 samples, float gain) {
  int32_t *out = (int32_t *)dst;
  for (SLuint32 i = 0; i < samples; ++i) {
    int32_t v;
    memcpy(&v, src + (size_t)i * 4, sizeof(v));
    double s = (double)v * (double)gain;
    if (s > 2147483647.0) s = 2147483647.0;
    if (s < -2147483648.0) s = -2147483648.0;
    out[i] = (int32_t)(s < 0.0 ? s - 0.5 : s + 0.5);
  }
}

static void scale_float(uint8_t *dst, const uint8_t *src, SLuint32 samples, float gain) {
  float *out = (float *)dst;
  for (SLuint32 i = 0; i < samples; ++i) {
    float v;
    memcpy(&v, src + (size_t)i * 4, sizeof(v));
    float s = v * gain;
    if (s > 1.0f) s = 1.0f;
    if (s < -1.0f) s = -1.0f;
    out[i] = s;
  }
}

// Enqueue `bytes` of `data` applying `gain`, in slices that fit a 4 KiB stack
// buffer.  Returns the first error the host reported.
static SLresult enqueue_gained(SlObject *o, int64_t handle, const void *data, SLuint32 bytes,
                               float gain) {
  if (gain >= 0.999999f) return enqueue_bytes(handle, data, bytes);

  _Alignas(8) uint8_t chunk[4096];
  const SLuint32 frameBytes = o->hostFrameBytes;
  SLuint32 chunkFrames = (SLuint32)(sizeof(chunk) / frameBytes);
  if (chunkFrames == 0) chunkFrames = 1;

  const uint8_t *src = data;
  for (SLuint32 done = 0; done < bytes;) {
    SLuint32 frames = (bytes - done) / frameBytes;
    if (frames > chunkFrames) frames = chunkFrames;
    const SLuint32 samples = frames * o->channels;
    const SLuint32 chunkBytes = frames * frameBytes;

    if (gain <= 0.0f) {
      memset(chunk, 0, chunkBytes);
    } else if (o->hostFormat == 2) {
      scale_float(chunk, src + done, samples, gain);
    } else if (o->containerBytes == 2) {
      scale_pcm16(chunk, src + done, samples, gain);
    } else if (o->containerBytes == 3) {
      scale_pcm24(chunk, src + done, samples, gain);
    } else {
      scale_pcm32(chunk, src + done, samples, gain);
    }

    const SLresult result = enqueue_bytes(handle, chunk, chunkBytes);
    if (result != SL_RESULT_SUCCESS) return result;
    done += chunkBytes;
  }
  return SL_RESULT_SUCCESS;
}

// ---------------------------------------------------------------------------
// Drive loop
// ---------------------------------------------------------------------------
//
// A buffer queue is consumed in order.  For each buffer the drive loop hands the
// bytes to the host -- which blocks for as long as the ALSA ring is full, the
// same as an AudioTrack write -- pops it, and then calls the application's
// completion callback.
//
// The loop exists because the callback usually enqueues the next buffer.  If
// Enqueue simply played the buffer inline and then called back, that pattern
// would recurse once per buffer and grow the stack without bound.  Instead the
// buffer being played sets `driving`, and a nested Enqueue from inside the
// callback only records its pointer; the outermost loop then plays it.  That is
// also what the platform does: re-enqueued buffers are played by the device, not
// by the callback that queued them.

// Tear down without touching the lock: the caller has already left it.
static void object_teardown(SlObject *o) {
  // The host releases the ALSA stream in player_destroy, so the player has to go
  // before the engine handle it was created from.
  if (o->playerHandle > 0) phx_hc1(PHX_HC_SL_PLAYER_DESTROY, (uint64_t)o->playerHandle);
  if (o->engineHandle > 0) phx_hc1(PHX_HC_SL_ENGINE_DESTROY, (uint64_t)o->engineHandle);
  o->playerHandle = 0;
  o->engineHandle = 0;
  pthread_mutex_destroy(&o->lock);
  free(o->ring);
  free(o);
}

// Play queued buffers until the queue is empty or playback stops.  Never called
// with the lock held.  Called from Enqueue and from SetPlayState(PLAYING), which
// is the usual shape: a game fills the queue while stopped, then starts.
// How many buffers one drive() invocation may hand to the host before it
// returns to its caller.  The completion callback normally re-queues the next
// buffer, so without a bound the loop below never ends: it would walk the whole
// stream on whatever thread called Enqueue -- in Phigros that is the Unity
// render thread, which then never returns from nativeRender.  A real device
// paces the loop by blocking in the write; a sink that accepts bytes as fast as
// they arrive (WAV file, null device) does not, so the loop must be bounded
// here.  One buffer per call is what the platform does too: the callback fires
// from the audio device's thread, never from Enqueue.
#define PHX_SL_MAX_BUFFERS_PER_DRIVE 1

static void drive(SlObject *o) {
  pthread_mutex_lock(&o->lock);
  if (o->driving || o->destroyRequested || o->playerHandle <= 0 ||
      o->playState != SL_PLAYSTATE_PLAYING || o->count == 0) {
    pthread_mutex_unlock(&o->lock);
    return;
  }
  o->driving = 1;
  pthread_mutex_unlock(&o->lock);

  int handed_to_host = 0;
  for (;;) {
    pthread_mutex_lock(&o->lock);
    if (o->destroyRequested) {
      pthread_mutex_unlock(&o->lock);
      // Destroy() was called while this buffer was playing; the object is ours
      // to free, because Destroy could not free it under our feet.
      o->driving = 0;
      object_teardown(o);
      return;
    }
    if (o->count == 0 || o->playState != SL_PLAYSTATE_PLAYING || o->playerHandle <= 0) {
      o->driving = 0;
      pthread_mutex_unlock(&o->lock);
      return;
    }
    const SlBuffer buffer = o->ring[o->head];
    const int64_t handle = o->playerHandle;
    const SLuint32 generation = o->generation;
    const float gain = o->mute ? 0.0f : volume_gain(o->level);
    pthread_mutex_unlock(&o->lock);

    // The host call below blocks; it must not hold the lock, or a game changing
    // play state from its main thread would stall behind the audio thread.
    const SLresult result = enqueue_gained(o, handle, buffer.data, buffer.bytes, gain);

    pthread_mutex_lock(&o->lock);
    if (o->generation != generation) {
      // Clear() ran while the host was copying this buffer; the queue was reset
      // and the head now belongs to a different buffer.
      o->driving = 0;
      pthread_mutex_unlock(&o->lock);
      return;
    }
    if (o->count > 0) {
      o->head = (o->head + 1) % o->queueCapacity;
      --o->count;
      if (result == SL_RESULT_SUCCESS) ++o->completed;
    }
    const slAndroidSimpleBufferQueueCallback callback = o->callback;
    void *const context = o->callbackContext;
    pthread_mutex_unlock(&o->lock);

    if (result == SL_RESULT_RESOURCE_ERROR)
      phx_proxy_log("OpenSL ES: host refused an audio buffer, dropping it");
    // Outside the lock: the callback is application code and will call back into
    // this library (at the very least Enqueue, and possibly SetPlayState).
    if (callback) callback((SLAndroidSimpleBufferQueueItf)&o->queue, context);

    // Bounded: see PHX_SL_MAX_BUFFERS_PER_DRIVE.  Whatever the callback queued
    // stays in the ring and is played by the next Enqueue / SetPlayState call.
    if (++handed_to_host >= PHX_SL_MAX_BUFFERS_PER_DRIVE) {
      pthread_mutex_lock(&o->lock);
      o->driving = 0;
      pthread_mutex_unlock(&o->lock);
      return;
    }
  }
}

// ---------------------------------------------------------------------------
// SLObjectItf
// ---------------------------------------------------------------------------

static SLresult object_interface(SLObjectItf self, const SLInterfaceID iid, void *result) {
  if (!result) return SL_RESULT_PARAMETER_INVALID;
  SlObject *o = owner(self);
  void *itf = 0;

  if (iid_equal(iid, SL_IID_OBJECT)) itf = &o->object;
  if (o->kind == SL_OBJECTID_ENGINE && iid_equal(iid, SL_IID_ENGINE)) itf = &o->engine;
  if (o->kind == SL_OBJECTID_AUDIOPLAYER) {
    if (iid_equal(iid, SL_IID_PLAY)) itf = &o->play;
    if (iid_equal(iid, SL_IID_ANDROIDSIMPLEBUFFERQUEUE) || iid_equal(iid, SL_IID_BUFFERQUEUE))
      itf = &o->queue;
    if (iid_equal(iid, SL_IID_VOLUME)) itf = &o->volume;
    if (iid_equal(iid, SL_IID_ANDROIDCONFIGURATION)) itf = &o->config;
  }

  *(void **)result = itf;
  // Not having the interface is not an error in itself -- the caller tests the
  // returned pointer -- but reporting the supported ones as supported is what
  // lets a game probe with required = FALSE.
  return itf ? SL_RESULT_SUCCESS : SL_RESULT_FEATURE_UNSUPPORTED;
}

static SLresult object_realize(SLObjectItf self, SLboolean async) {
  SlObject *o = owner(self);
  if (async) return SL_RESULT_FEATURE_UNSUPPORTED;

  pthread_mutex_lock(&o->lock);
  if (o->state == SL_OBJECT_STATE_REALIZED) {
    pthread_mutex_unlock(&o->lock);
    return SL_RESULT_PRECONDITIONS_VIOLATED;
  }
  const SLuint32 kind = o->kind;
  const SLuint32 rate = o->sampleRate;
  const SLuint32 channels = o->channels;
  const SLuint32 format = o->hostFormat;
  pthread_mutex_unlock(&o->lock);

  if (kind == SL_OBJECTID_AUDIOPLAYER) {
    // The host models one ALSA stream per player; the engine only carries the
    // defaults for players created without an explicit format, so it is created
    // here, right before the player that uses it, and destroyed with it.
    const int64_t engine = (int64_t)phx_hc3(PHX_HC_SL_ENGINE_CREATE, (uint64_t)rate,
                                            (uint64_t)channels, (uint64_t)format);
    if (engine <= 0) {
      phx_proxy_log("OpenSL ES: phx.sl.engine_create(%u Hz, %u ch, fmt %u) failed: %lld", rate,
                    channels, format, (long long)engine);
      return SL_RESULT_RESOURCE_ERROR;
    }
    // Burst 0 lets the host pick its own ALSA period: the guest cannot see the
    // device's capabilities from here, and the host applies the same default on
    // its AAudio path.
    const int64_t player = (int64_t)phx_hc5(PHX_HC_SL_PLAYER_CREATE, (uint64_t)engine,
                                            (uint64_t)rate, (uint64_t)channels, (uint64_t)format,
                                            0);
    if (player <= 0) {
      phx_proxy_log("OpenSL ES: phx.sl.player_create(%u Hz, %u ch, fmt %u) failed: %lld", rate,
                    channels, format, (long long)player);
      phx_hc1(PHX_HC_SL_ENGINE_DESTROY, (uint64_t)engine);
      return SL_RESULT_RESOURCE_ERROR;
    }

    pthread_mutex_lock(&o->lock);
    o->engineHandle = engine;
    o->playerHandle = player;
    o->state = SL_OBJECT_STATE_REALIZED;
    pthread_mutex_unlock(&o->lock);
    phx_proxy_log("OpenSL ES: player %lld at %u Hz, %u ch, host format %u", (long long)player, rate,
                  channels, format);
    return SL_RESULT_SUCCESS;
  }

  pthread_mutex_lock(&o->lock);
  o->state = SL_OBJECT_STATE_REALIZED;
  pthread_mutex_unlock(&o->lock);
  return SL_RESULT_SUCCESS;
}

static SLresult object_state(SLObjectItf self, SLuint32 *state) {
  if (!state) return SL_RESULT_PARAMETER_INVALID;
  SlObject *o = owner(self);
  pthread_mutex_lock(&o->lock);
  *state = o->state;
  pthread_mutex_unlock(&o->lock);
  return SL_RESULT_SUCCESS;
}

static void object_destroy(SLObjectItf self) {
  SlObject *o = owner(self);

  pthread_mutex_lock(&o->lock);
  const int playing = o->driving;
  o->destroyRequested = 1;
  pthread_mutex_unlock(&o->lock);

  // Called from the application's buffer-queue callback (or from another thread
  // during playback): the drive loop is still using this object, so it finishes
  // the teardown when the callback returns.  Freeing here would pull the object
  // out from under the loop.
  if (playing) return;
  object_teardown(o);
}

// ---------------------------------------------------------------------------
// SLPlayItf
// ---------------------------------------------------------------------------

static SLresult play_set(SLPlayItf self, SLuint32 state) {
  SlObject *o = owner(self);
  if (state < SL_PLAYSTATE_STOPPED || state > SL_PLAYSTATE_PLAYING)
    return SL_RESULT_PARAMETER_INVALID;

  pthread_mutex_lock(&o->lock);
  const int64_t handle = o->playerHandle;
  const SLuint32 realized = o->state == SL_OBJECT_STATE_REALIZED;
  pthread_mutex_unlock(&o->lock);
  if (!realized || handle <= 0) return SL_RESULT_PRECONDITIONS_VIOLATED;

  const int64_t rc =
      (int64_t)phx_hc2(PHX_HC_SL_PLAYER_PLAY_STATE, (uint64_t)handle, (uint64_t)state);
  if (rc < 0) {
    phx_proxy_log("OpenSL ES: play_state(%lld, %u) failed: %lld", (long long)handle, state,
                  (long long)rc);
    return SL_RESULT_RESOURCE_ERROR;
  }

  pthread_mutex_lock(&o->lock);
  o->playState = state;
  pthread_mutex_unlock(&o->lock);

  // Buffers queued while stopped start playing now, which is how a game that
  // primes the queue before pressing play expects this to work.
  if (state == SL_PLAYSTATE_PLAYING) drive(o);
  return SL_RESULT_SUCCESS;
}

static SLresult play_state(SLPlayItf self, SLuint32 *value) {
  if (!value) return SL_RESULT_PARAMETER_INVALID;
  SlObject *o = owner(self);
  pthread_mutex_lock(&o->lock);
  *value = o->playState;
  pthread_mutex_unlock(&o->lock);
  return SL_RESULT_SUCCESS;
}

static SLresult play_position(SLPlayItf self, SLmillisecond *value) {
  if (!value) return SL_RESULT_PARAMETER_INVALID;
  SlObject *o = owner(self);
  pthread_mutex_lock(&o->lock);
  const int64_t handle = o->playerHandle;
  pthread_mutex_unlock(&o->lock);
  if (handle <= 0) {
    *value = 0;
    return SL_RESULT_PRECONDITIONS_VIOLATED;
  }
  // The host reports its write position in milliseconds through the out pointer
  // it is given.
  int32_t ms = 0;
  const int64_t rc = (int64_t)phx_hc2(PHX_HC_SL_PLAYER_POSITION_MS, (uint64_t)handle,
                                      (uint64_t)(uintptr_t)&ms);
  if (rc < 0) return SL_RESULT_RESOURCE_ERROR;
  *value = ms > 0 ? (SLmillisecond)ms : 0;
  return SL_RESULT_SUCCESS;
}

static SLresult play_duration(SLPlayItf self, SLmillisecond *value) {
  (void)self;
  if (!value) return SL_RESULT_PARAMETER_INVALID;
  // A buffer queue is a stream of unknown length, which is what SL_TIME_UNKNOWN
  // means -- the answer the platform implementation gives for a queue too.
  *value = SL_TIME_UNKNOWN;
  return SL_RESULT_SUCCESS;
}

// ---------------------------------------------------------------------------
// SLAndroidSimpleBufferQueueItf
// ---------------------------------------------------------------------------

static SLresult queue_enqueue(SLAndroidSimpleBufferQueueItf self, const void *data,
                              SLuint32 bytes) {
  SlObject *o = owner(self);
  // A buffer that is not a whole number of frames would be refused by the host
  // anyway; catching it here keeps the queue's accounting honest.
  if (!data || !bytes || o->hostFrameBytes == 0 || (bytes % o->hostFrameBytes) != 0)
    return SL_RESULT_PARAMETER_INVALID;

  pthread_mutex_lock(&o->lock);
  if (o->state != SL_OBJECT_STATE_REALIZED) {
    pthread_mutex_unlock(&o->lock);
    return SL_RESULT_PRECONDITIONS_VIOLATED;
  }
  if (o->count >= o->queueCapacity) {
    pthread_mutex_unlock(&o->lock);
    return SL_RESULT_BUFFER_INSUFFICIENT;
  }
  o->ring[(o->head + o->count) % o->queueCapacity] = (SlBuffer){data, bytes};
  ++o->count;
  pthread_mutex_unlock(&o->lock);

  // If this call came from inside the completion callback, `driving` is already
  // set and drive() returns at once: the outer loop plays this buffer.
  drive(o);
  return SL_RESULT_SUCCESS;
}

static SLresult queue_clear(SLAndroidSimpleBufferQueueItf self) {
  SlObject *o = owner(self);
  pthread_mutex_lock(&o->lock);
  o->head = 0;
  o->count = 0;
  ++o->generation;
  const int64_t handle = o->playerHandle;
  pthread_mutex_unlock(&o->lock);
  if (handle > 0) phx_hc1(PHX_HC_SL_PLAYER_CLEAR, (uint64_t)handle);
  return SL_RESULT_SUCCESS;
}

static SLresult queue_state(SLAndroidSimpleBufferQueueItf self,
                            SLAndroidSimpleBufferQueueState *state) {
  if (!state) return SL_RESULT_PARAMETER_INVALID;
  SlObject *o = owner(self);
  pthread_mutex_lock(&o->lock);
  state->count = o->count;
  state->index = o->completed;
  pthread_mutex_unlock(&o->lock);
  return SL_RESULT_SUCCESS;
}

static SLresult queue_callback(SLAndroidSimpleBufferQueueItf self,
                               slAndroidSimpleBufferQueueCallback callback, void *context) {
  SlObject *o = owner(self);
  pthread_mutex_lock(&o->lock);
  o->callback = callback;
  o->callbackContext = context;
  pthread_mutex_unlock(&o->lock);
  return SL_RESULT_SUCCESS;
}

// ---------------------------------------------------------------------------
// SLVolumeItf (software gain, see volume_gain)
// ---------------------------------------------------------------------------

static SLresult volume_set(SLVolumeItf self, SLmillibel level) {
  if (level > 0) return SL_RESULT_PARAMETER_INVALID;  // 0 mB is the maximum
  SlObject *o = owner(self);
  pthread_mutex_lock(&o->lock);
  o->level = level;
  pthread_mutex_unlock(&o->lock);
  return SL_RESULT_SUCCESS;
}

static SLresult volume_get(SLVolumeItf self, SLmillibel *value) {
  if (!value) return SL_RESULT_PARAMETER_INVALID;
  SlObject *o = owner(self);
  pthread_mutex_lock(&o->lock);
  *value = o->level;
  pthread_mutex_unlock(&o->lock);
  return SL_RESULT_SUCCESS;
}

static SLresult volume_max(SLVolumeItf self, SLmillibel *value) {
  (void)self;
  if (!value) return SL_RESULT_PARAMETER_INVALID;
  *value = 0;
  return SL_RESULT_SUCCESS;
}

static SLresult mute_set(SLVolumeItf self, SLboolean value) {
  SlObject *o = owner(self);
  pthread_mutex_lock(&o->lock);
  o->mute = value ? SL_BOOLEAN_TRUE : SL_BOOLEAN_FALSE;
  pthread_mutex_unlock(&o->lock);
  return SL_RESULT_SUCCESS;
}

static SLresult mute_get(SLVolumeItf self, SLboolean *value) {
  if (!value) return SL_RESULT_PARAMETER_INVALID;
  SlObject *o = owner(self);
  pthread_mutex_lock(&o->lock);
  *value = o->mute;
  pthread_mutex_unlock(&o->lock);
  return SL_RESULT_SUCCESS;
}

// ---------------------------------------------------------------------------
// SLAndroidConfigurationItf
// ---------------------------------------------------------------------------
//
// The host opens its stream with a fixed game usage and has no notion of stream
// types or performance modes, so these are stored and read back -- which is what
// a game that queries them expects -- and otherwise ignored.

static SLuint32 *configuration(SlObject *o, const SLchar *key) {
  if (!key) return 0;
  if (strcmp((const char *)key, (const char *)SL_ANDROID_KEY_STREAM_TYPE) == 0)
    return &o->streamType;
  if (strcmp((const char *)key, (const char *)SL_ANDROID_KEY_PERFORMANCE_MODE) == 0)
    return &o->performance;
  return 0;
}

static SLresult config_set(SLAndroidConfigurationItf self, const SLchar *key, const void *value,
                           SLuint32 size) {
  SlObject *o = owner(self);
  SLuint32 *slot = configuration(o, key);
  if (!slot) return SL_RESULT_FEATURE_UNSUPPORTED;
  if (!value || size != sizeof(SLuint32)) return SL_RESULT_PARAMETER_INVALID;
  pthread_mutex_lock(&o->lock);
  if (o->state != SL_OBJECT_STATE_UNREALIZED) {
    pthread_mutex_unlock(&o->lock);
    return SL_RESULT_PRECONDITIONS_VIOLATED;
  }
  memcpy(slot, value, sizeof(SLuint32));
  pthread_mutex_unlock(&o->lock);
  return SL_RESULT_SUCCESS;
}

static SLresult config_get(SLAndroidConfigurationItf self, const SLchar *key, SLuint32 *size,
                           void *value) {
  if (!size) return SL_RESULT_PARAMETER_INVALID;
  SlObject *o = owner(self);
  const SLuint32 *slot = configuration(o, key);
  if (!slot) return SL_RESULT_FEATURE_UNSUPPORTED;
  const SLuint32 capacity = *size;
  *size = sizeof(SLuint32);
  if (!value) return SL_RESULT_SUCCESS;
  if (capacity < sizeof(SLuint32)) return SL_RESULT_BUFFER_INSUFFICIENT;
  pthread_mutex_lock(&o->lock);
  memcpy(value, slot, sizeof(SLuint32));
  pthread_mutex_unlock(&o->lock);
  return SL_RESULT_SUCCESS;
}

// ---------------------------------------------------------------------------
// Engine-created objects
// ---------------------------------------------------------------------------

// Interfaces the object was asked to guarantee: if a required one is missing the
// object is not created at all, which is what lets a game probe for a feature by
// asking for it with required = FALSE.
static SLresult check_interfaces(SlObject *o, SLuint32 count, const SLInterfaceID *ids,
                                 const SLboolean *required) {
  if (count == 0) return SL_RESULT_SUCCESS;
  if (!ids || !required) return SL_RESULT_PARAMETER_INVALID;
  for (SLuint32 i = 0; i < count; ++i) {
    if (!required[i]) continue;
    void *itf = 0;
    if (object_interface((SLObjectItf)&o->object, ids[i], &itf) != SL_RESULT_SUCCESS)
      return SL_RESULT_FEATURE_UNSUPPORTED;
  }
  return SL_RESULT_SUCCESS;
}

static SlObject *create_object(SLuint32 kind);

static SLresult new_simple_object(SLuint32 kind, SLObjectItf *out, SLuint32 count,
                                  const SLInterfaceID *ids, const SLboolean *required) {
  *out = 0;
  SlObject *o = create_object(kind);
  if (!o) return SL_RESULT_MEMORY_FAILURE;
  const SLresult result = check_interfaces(o, count, ids, required);
  if (result != SL_RESULT_SUCCESS) {
    object_teardown(o);
    return result;
  }
  *out = (SLObjectItf)&o->object;
  return SL_RESULT_SUCCESS;
}

static SLresult engine_mix(SLEngineItf self, SLObjectItf *out, SLuint32 count,
                           const SLInterfaceID *ids, const SLboolean *required) {
  (void)self;
  if (!out) return SL_RESULT_PARAMETER_INVALID;
  return new_simple_object(SL_OBJECTID_OUTPUTMIX, out, count, ids, required);
}

static SLresult engine_listener(SLEngineItf self, SLObjectItf *out, SLuint32 count,
                                const SLInterfaceID *ids, const SLboolean *required) {
  (void)self;
  if (!out) return SL_RESULT_PARAMETER_INVALID;
  return new_simple_object(SL_OBJECTID_LISTENER, out, count, ids, required);
}

static SLresult engine_recorder(SLEngineItf self, SLObjectItf *out, SLDataSource *source,
                                SLDataSink *sink, SLuint32 count, const SLInterfaceID *ids,
                                const SLboolean *required) {
  (void)self;
  (void)source;
  (void)sink;
  (void)count;
  (void)ids;
  (void)required;
  if (!out) return SL_RESULT_PARAMETER_INVALID;
  *out = 0;
  // The host has no capture path at all: phx.sl.* is playback only.
  phx_proxy_log("OpenSL ES: CreateAudioRecorder is not supported (playback-only host)");
  return SL_RESULT_FEATURE_UNSUPPORTED;
}

static SLresult engine_query_count(SLEngineItf self, SLuint32 objectID, SLuint32 *count) {
  (void)self;
  (void)objectID;
  if (!count) return SL_RESULT_PARAMETER_INVALID;
  // No optional interfaces are advertised per object type; the ones the players
  // do have are the mandatory ones.
  *count = 0;
  return SL_RESULT_SUCCESS;
}

// Map a PCM description onto the host's AudioFormat.  The container size is the
// in-memory stride of one sample, so it -- not bitsPerSample -- decides how the
// application's bytes have to be read, and therefore how the host must read them
// too: a 24-in-32 request cannot be served by a host format that assumes packed
// 3-byte samples.
static int host_format_for(const SLDataFormat_PCM *pcm, SLuint32 representation) {
  if (representation == SL_ANDROID_PCM_REPRESENTATION_FLOAT && pcm->containerSize == 32) return 2;
  switch (pcm->containerSize) {
    case 16: return 1;  // PcmI16
    case 24: return 3;  // PcmI24Packed
    case 32: return 4;  // PcmI32
    default: return 0;  // Invalid
  }
}

static SLresult engine_player(SLEngineItf self, SLObjectItf *out, SLDataSource *source,
                              SLDataSink *sink, SLuint32 count, const SLInterfaceID *ids,
                              const SLboolean *required) {
  (void)self;
  if (!out || !source || !source->pLocator || !source->pFormat || !sink || !sink->pLocator)
    return SL_RESULT_PARAMETER_INVALID;
  *out = 0;

  const SLDataLocator_AndroidSimpleBufferQueue *locator = source->pLocator;
  const SLDataFormat_PCM *pcm = source->pFormat;
  if ((locator->locatorType != SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE &&
       locator->locatorType != SL_DATALOCATOR_BUFFERQUEUE) ||
      (pcm->formatType != SL_DATAFORMAT_PCM && pcm->formatType != SL_ANDROID_DATAFORMAT_PCM_EX) ||
      *(const SLuint32 *)sink->pLocator != SL_DATALOCATOR_OUTPUTMIX)
    return SL_RESULT_CONTENT_UNSUPPORTED;

  if (locator->numBuffers == 0 || locator->numBuffers > 1024 || pcm->numChannels == 0 ||
      pcm->numChannels > 8 || pcm->samplesPerSec == 0 ||
      pcm->endianness != SL_BYTEORDER_LITTLEENDIAN)
    return SL_RESULT_PARAMETER_INVALID;

  const SLuint32 representation =
      pcm->formatType == SL_ANDROID_DATAFORMAT_PCM_EX
          ? ((const SLAndroidDataFormat_PCM_EX *)pcm)->representation
          : SL_ANDROID_PCM_REPRESENTATION_SIGNED_INT;
  const int hostFormat = host_format_for(pcm, representation);
  if (!hostFormat) {
    // 8-bit and 20-bit samples have no host format; converting them would change
    // the bytes the application believes it enqueued, so refuse instead.
    phx_proxy_log("OpenSL ES: a %u-bit container is not representable by the host",
                  pcm->containerSize);
    return SL_RESULT_CONTENT_UNSUPPORTED;
  }
  // OpenSL ES quotes the rate in milliHertz.
  const SLuint32 rate = pcm->samplesPerSec / 1000;
  if (!rate) return SL_RESULT_PARAMETER_INVALID;

  SlObject *o = create_object(SL_OBJECTID_AUDIOPLAYER);
  if (!o) return SL_RESULT_MEMORY_FAILURE;
  o->sampleRate = rate;
  o->channels = pcm->numChannels;
  o->containerBytes = pcm->containerSize / 8;
  o->hostFormat = (SLuint32)hostFormat;
  o->hostFrameBytes = o->channels * o->containerBytes;
  o->queueCapacity = locator->numBuffers;
  o->ring = calloc(o->queueCapacity, sizeof(SlBuffer));
  if (!o->ring) {
    object_teardown(o);
    return SL_RESULT_MEMORY_FAILURE;
  }

  const SLresult result = check_interfaces(o, count, ids, required);
  if (result != SL_RESULT_SUCCESS) {
    object_teardown(o);
    return result;
  }
  *out = (SLObjectItf)&o->object;
  return SL_RESULT_SUCCESS;
}

// ---------------------------------------------------------------------------
// Function tables
// ---------------------------------------------------------------------------
//
// Filled once: every slot answers "not supported" first, then the interfaces this
// library actually implements are assigned over the top.  The casts are fine on
// AAPCS64 for every overridden slot that ignores its result, and the build passes
// -Wno-cast-function-type.

static struct SLObjectItf_ objectTable;
static struct SLEngineItf_ engineTable;
static struct SLPlayItf_ playTable;
static struct SLAndroidSimpleBufferQueueItf_ queueTable;
static struct SLVolumeItf_ volumeTable;
static struct SLAndroidConfigurationItf_ configTable;

static pthread_once_t tablesOnce = PTHREAD_ONCE_INIT;

static void fill_table(void *table, size_t bytes) {
  void **slots = table;
  for (size_t i = 0; i < bytes / sizeof(void *); ++i) slots[i] = (void *)unsupported;
}

static void initialize_tables(void) {
  fill_table(&objectTable, sizeof(objectTable));
  fill_table(&engineTable, sizeof(engineTable));
  fill_table(&playTable, sizeof(playTable));
  fill_table(&queueTable, sizeof(queueTable));
  fill_table(&volumeTable, sizeof(volumeTable));
  fill_table(&configTable, sizeof(configTable));

  objectTable.Realize = object_realize;
  objectTable.GetState = object_state;
  objectTable.GetInterface = object_interface;
  objectTable.Destroy = object_destroy;

  engineTable.CreateAudioPlayer = engine_player;
  engineTable.CreateAudioRecorder = engine_recorder;
  engineTable.CreateOutputMix = engine_mix;
  engineTable.CreateListener = engine_listener;
  engineTable.QueryNumSupportedInterfaces = engine_query_count;

  playTable.SetPlayState = play_set;
  playTable.GetPlayState = play_state;
  playTable.GetDuration = play_duration;
  playTable.GetPosition = play_position;

  queueTable.Enqueue = queue_enqueue;
  queueTable.Clear = queue_clear;
  queueTable.GetState = queue_state;
  queueTable.RegisterCallback = queue_callback;

  volumeTable.SetVolumeLevel = volume_set;
  volumeTable.GetVolumeLevel = volume_get;
  volumeTable.GetMaxVolumeLevel = volume_max;
  volumeTable.SetMute = mute_set;
  volumeTable.GetMute = mute_get;

  configTable.SetConfiguration = config_set;
  configTable.GetConfiguration = config_get;
}

static SlObject *create_object(SLuint32 kind) {
  pthread_once(&tablesOnce, initialize_tables);
  SlObject *o = calloc(1, sizeof(*o));
  if (!o) return 0;
  pthread_mutex_init(&o->lock, 0);
  o->kind = kind;
  o->state = SL_OBJECT_STATE_UNREALIZED;
  o->playState = SL_PLAYSTATE_STOPPED;
  o->streamType = SL_ANDROID_STREAM_MEDIA;
  o->performance = SL_ANDROID_PERFORMANCE_NONE;
  o->object = (SlInterface){&objectTable, o};
  o->engine = (SlInterface){&engineTable, o};
  o->play = (SlInterface){&playTable, o};
  o->queue = (SlInterface){&queueTable, o};
  o->volume = (SlInterface){&volumeTable, o};
  o->config = (SlInterface){&configTable, o};
  return o;
}

// ---------------------------------------------------------------------------
// Exported entry points
// ---------------------------------------------------------------------------
//
// slCreateEngine and the two slQuery* functions are marked deprecated in the NDK
// header at API 30; the guest still imports them (three of the vendor library's
// 56 exports), so the definitions must not inherit the attribute.

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

SLresult slCreateEngine(SLObjectItf *engine, SLuint32 optionCount, const SLEngineOption *options,
                        SLuint32 count, const SLInterfaceID *ids, const SLboolean *required) {
  (void)optionCount;
  (void)options;
  if (!engine) return SL_RESULT_PARAMETER_INVALID;
  return new_simple_object(SL_OBJECTID_ENGINE, engine, count, ids, required);
}

SLresult slQueryNumSupportedEngineInterfaces(SLuint32 *count) {
  if (!count) return SL_RESULT_PARAMETER_INVALID;
  // This pair enumerates the *optional* engine interfaces.  Every platform
  // answers zero here: the engine interface itself is mandatory, not optional.
  *count = 0;
  return SL_RESULT_SUCCESS;
}

SLresult slQuerySupportedEngineInterfaces(SLuint32 index, SLInterfaceID *iid) {
  (void)index;
  if (iid) *iid = 0;
  return SL_RESULT_FEATURE_UNSUPPORTED;
}

#pragma clang diagnostic pop
