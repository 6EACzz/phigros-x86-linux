// Audio platform layer — hostcall contract + shared types.
//
// Three hostcall families share one implementation (host/platform/audio_alsa.cpp):
//
//   phx.audio.*   native API.  Used by our own tools (tests/audio_smoke.cpp)
//                 and by anything that wants a plain "give me PCM out" handle.
//   phx.aaudio.*  AAudio-shaped API.  The guest-side proxy of libaaudio.so
//                 translates AAudioStreamBuilder / AAudioStream calls into
//                 these; argument order and format codes match AAudio so the
//                 proxy stays a thin switch.
//   phx.sl.*      OpenSL ES 1.0.1-shaped API.  The guest-side proxy of
//                 libOpenSLES.so translates engine / output mix / audio player
//                 / Android simple buffer queue onto these.
//
// All three are implemented and registered today over one PCM stream object.
//
// ---------------------------------------------------------------------------
// Calling convention (docs/DESIGN.md invariant 4)
//
// `svc #3`, x17 -> NUL-terminated name in guest memory, args in x0..x7
// (AAPCS64), result in x0; negative result = -errno.  Guest pointers are
// identity-mapped, so the host dereferences PCM buffers directly.
//
// Handles are positive int32, opaque, per family (an audio handle is not an
// AAudio handle is not an SL player); handle <= 0 and forged handles give
// -EBADF.  Every hostcall here is thread-safe; concurrent writes to one stream
// are serialised inside the stream, and close() during a write either lets the
// write finish or returns -ENODEV.
//
// ---------------------------------------------------------------------------
// (Sample format and usage enums are declared inside the namespace below.)
//
// OpenSL ES maps by bit depth on the proxy side: SL_PCMSAMPLEFORMAT_FIXED_16
// (16) -> kFormatPcmI16, _FIXED_32 (32) -> kFormatPcmI32 (or PcmFloat when the
// container flag says float), SL_PCMSAMPLEFORMAT_FIXED_24 (24) ->
// kFormatPcmI24Packed.  The host only ever sees the codes above.
//
// ---------------------------------------------------------------------------
// phx.audio.* — native API
//
//   phx.audio.open   (i32 sample_rate, i32 channels, i32 format,
//                     i32 burst_frames, i32 usage)            -> i64 handle
//   phx.audio.write  (i64 h, const void* data, i32 frames,
//                     i32 timeout_ms)                         -> i32 frames
//   phx.audio.close  (i64 h)                                  -> 0
//   phx.audio.latency(i64 h)                                  -> u64 ns
//   phx.audio.pause  (i64 h)                                  -> 0
//   phx.audio.resume (i64 h)                                  -> 0
//
// open — device selection, first success wins:
//   1. $PHX_AUDIO_DEVICE  ("null", "plughw:1,0", "pipewire", ...)
//   2. "default"
//   3. "null"   (ALSA null plugin: consumes audio at real time, no device)
//   4. file sink -> $PHX_AUDIO_FILE (default "phx-audio.wav"), a WAV written
//      by the host itself, for machines without any ALSA at all.
//   Step 3/4 are why headless CI and this container (no /dev/snd, no
//   libasound in /usr) still produce a valid audio path.
//
//   burst_frames is the ALSA period size (0 -> 256).  The buffer is sized to
//   4 * burst and never smaller than burst, i.e. the default is period 256 /
//   buffer 1024 frames = 5.33 ms per period at 48 kHz: four periods of
//   headroom, enough for one missed wakeup without an xrun.
//
//   usage only biases the period for power saving (kUsageGame keeps the
//   caller's burst; kUsageMedia may double it); it is otherwise ignored.
//
// write — blocking, low latency.  Writes exactly `frames` frames or fails;
//   a short positive return only happens when timeout_ms != 0 and the period
//   could not be completed in time (0 = block until done, the normal case).
//   -EINVAL on a bad format/pointer/frame count, -ENODEV after close.
//   On the null/file sink the call returns once the data is consumed (real
//   time is simulated by the ALSA null plugin; the WAV sink is paced only
//   when PHX_AUDIO_FILE_REALTIME=1, for latency measurements).
//
// latency — frames still queued in the device (snd_pcm_delay) x 1e9/rate.
//   On the null plugin this tracks the buffer drain, so it is a real number.
//
// ---------------------------------------------------------------------------
// phx.aaudio.* — AAudio-shaped API (target of the guest libaaudio proxy)
//
//   phx.aaudio.open       (i32 rate, i32 channels, i32 format, i32 device_id,
//                          i32 direction, i32 sharing_mode,
//                          i32 performance_mode, i32 capacity_frames)
//                                                            -> i64 handle
//   phx.aaudio.write      (i64 h, const void* data, i32 frames) -> i32 frames
//   phx.aaudio.read       (i64 h, void* data, i32 frames)       -> i32 frames
//   phx.aaudio.new_burst  (i64 h, i32 frames_per_burst)         -> 0
//   phx.aaudio.control    (i64 h, i32 ctrl, i32 value)          -> 0
//   phx.aaudio.info       (i64 h, void* out_AudioStreamInfo)    -> 0
//   phx.aaudio.timestamp  (i64 h, void* out_AaudioTimestamp)    -> 0
//   phx.aaudio.close      (i64 h)                               -> 0
//   phx.aaudio.latency    (i64 h)                               -> u64 ns
//
// direction: 1 = output, 2 = input.  Input returns -ENOSYS until a capture
// source exists (AAudio recording is not on the Phigros path).
// sharing_mode: AAUDIO_SHARING_MODE_EXCLUSIVE = 0, SHARED = 1 — both map to
//   the same hw device here; "exclusive" only means we do not let the ALSA
//   plug layer resample.
// performance_mode: NONE = 10, POWER_SAVING = 11, LOW_LATENCY = 12.  Only
//   LOW_LATENCY pins period == burst; the others let the plugin grow it.
// control codes: see enum AudioControl.  These back
//   AAudioStream_requestStart/Pause/Stop/Flush, setBufferSize and
//   setFramesPerDataCallback.
// timestamp backs AAudioStream_getTimestamp and is taken from
//   snd_pcm_htimestamp, so a guest that trusts the audio hardware clock sees
//   the same time base as our CLOCK_MONOTONIC hostcalls.
//
// ---------------------------------------------------------------------------
// phx.sl.* — OpenSL ES-shaped API (target of the guest libOpenSLES proxy)
//
//   phx.sl.engine_create  (i32 rate, i32 channels, i32 format) -> i64 handle
//   phx.sl.engine_destroy (i64 engine)                         -> 0
//   phx.sl.player_create  (i64 engine, i32 rate, i32 channels, i32 format,
//                          i32 buffer_frames)                  -> i64 handle
//   phx.sl.player_enqueue (i64 player, const void* data, i32 bytes) -> 0
//   phx.sl.player_play_state (i64 player, i32 state)           -> 0
//   phx.sl.player_position_ms (i64 player, void* out_ms)       -> 0
//   phx.sl.player_clear   (i64 player)                         -> 0
//   phx.sl.player_destroy (i64 player)                         -> 0
//
// SL_PLAYSTATE_STOPPED = 1, _PAUSED = 2, _PLAYING = 3.
//
// player_enqueue is synchronous: the bytes are copied into ALSA before it
// returns, so a Unity/OpenSLES short-buffer-queue callback may refill the
// buffer immediately and the proxy needs no cross-thread buffer lifetime
// bookkeeping.  An async variant can later be added as a control code without
// changing the signature.
//
// Unsupported SLES surface, so the proxy can return
// SL_RESULT_FEATURE_UNSUPPORTED honestly instead of guessing: audio effects /
// equalizer / bass boost / virtualizer, 3D positional audio, MIDI, recording,
// decode-to-PCM, and the SL Object/Interface plumbing.
#pragma once

#include <cstdint>

namespace phx::platform {

// Sample formats — values match Android AAudioFormat so the AAudio proxy can
// forward its argument unchanged.
enum AudioFormat : int32_t {
  kFormatInvalid = 0,
  kFormatPcmI16 = 1,        // 2 bytes/sample, ALSA S16_LE
  kFormatPcmFloat = 2,      // 4 bytes/sample, ALSA FLOAT_LE
  kFormatPcmI24Packed = 3,  // 3 bytes/sample, ALSA S24_3LE
  kFormatPcmI32 = 4,        // 4 bytes/sample, ALSA S32_LE
};

// `usage` argument of phx.audio.open (matches AAudio usage after ranking).
enum AudioUsage : int32_t {
  kUsageMedia = 1,
  kUsageGame = 2,
  kUsageVoice = 3,
  kUsageNotification = 4,
};

// Bytes per sample for a format code, 0 when unsupported.
int32_t FormatBytesPerSample(int32_t format);

// Frame size in bytes (channels * bytes/sample), 0 when invalid.
int32_t FrameSize(int32_t format, int32_t channels);

// Control codes shared by phx.aaudio.control and the native layer.
enum AudioControl : int32_t {
  kCtrlStart = 1,
  kCtrlPause = 2,
  kCtrlStop = 3,
  kCtrlFlush = 4,
  kCtrlSetBurst = 5,         // value = frames per burst
  kCtrlSetBufferSize = 6,    // value = buffer frames (>= burst)
  kCtrlSetWriteTimeout = 7,  // value = ms, 0 = block forever
};

// Stream state reported in AudioStreamInfo::state.
enum AudioState : int32_t {
  kStateStarted = 1,
  kStatePaused = 2,
  kStateStopped = 3,
};

// phx.aaudio.info out-param.  Mirrors the AAudio getters a proxy needs so it
// can answer without a second hostcall round trip.
struct AudioStreamInfo {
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
  int32_t reserved0;
  int32_t reserved1;
  int32_t reserved2;
};
static_assert(sizeof(AudioStreamInfo) == 64, "AudioStreamInfo ABI is fixed");

// phx.aaudio.timestamp out-param (AAudioStream_getTimestamp shape).
struct AaudioTimestamp {
  int64_t timestamp_ns;  // CLOCK_MONOTONIC
  int64_t frames;        // frames presented at timestamp_ns
};
static_assert(sizeof(AaudioTimestamp) == 16, "AaudioTimestamp ABI is fixed");

// ---------------------------------------------------------------------------
// Host-side entry points.

// Registers phx.audio.* / phx.aaudio.* / phx.sl.*.  Idempotent.
void RegisterAudioHostcalls();

// Closes every live stream (shutdown path / test teardown).  Safe anytime.
void AudioShutdownAll();

}  // namespace phx::platform
