// libasound loader.
//
// The host must build and run on machines that have no libasound2-dev (no
// <alsa/asoundlib.h>) and, in this container, not even libasound.so.2 in /usr
// (the runtime library lives inside a bundled runtime directory).  So we do
// not link against ALSA and we do not include its headers: the subset of the
// API we need is declared here and resolved with dlopen/dlsym at first use.
//
// Search order for the library (first hit wins):
//   1. $PHX_ALSA_LIB
//   2. libasound.so.2, libasound.so   (normal dynamic lookup)
//   3. a bundled runtime copy, if this build was told where it is
//      (CMAKE variable PHX_ALSA_FALLBACK_LIB -> kFallbackLib below)
// When nothing is found `Available()` is false and the audio layer falls back
// to the WAV file sink, so a missing ALSA never breaks the build or a run.
//
// ALSA configuration: a stock install has /usr/share/alsa/alsa.conf.  This
// container has no alsa-lib data package at all, and then *every* device name
// fails with "Cannot access file /usr/share/alsa/alsa.conf" — including the
// built-in "null" plugin, which needs no hardware.  So when no usable config
// is found we generate a minimal one (null + plug + hw + file) into
// $TMPDIR/phx-alsa-<pid>/asound.conf and export ALSA_CONFIG_PATH before the
// first snd_pcm_open.  A real system config is never overridden.
#pragma once

#include <cstddef>
#include <cstdint>

// Opaque ALSA types (never dereferenced by us).
struct _snd_pcm;
struct _snd_pcm_hw_params;
struct _snd_pcm_sw_params;

namespace phx::platform::alsa {

using snd_pcm_t = struct _snd_pcm;
using snd_pcm_hw_params_t = struct _snd_pcm_hw_params;
using snd_pcm_sw_params_t = struct _snd_pcm_sw_params;
using snd_pcm_uframes_t = unsigned long;
using snd_pcm_sframes_t = long;

// ALSA enums, values frozen by the ABI.
enum : int {
  kStreamPlayback = 0,
  kStreamCapture = 1,
  kAccessRwInterleaved = 3,
  kFormatS16Le = 2,
  kFormatS32Le = 10,
  kFormatFloatLe = 14,
  kFormatS24_3Le = 32,
};

struct Timespec {
  int64_t tv_sec;
  int64_t tv_nsec;
};

// Table of resolved entry points.  Every pointer is non-null when `ok` is true.
struct Api {
  bool ok = false;
  void* handle = nullptr;

  int (*pcm_open)(snd_pcm_t**, const char*, int stream, int mode) = nullptr;
  int (*pcm_close)(snd_pcm_t*) = nullptr;
  int (*hw_params_any)(snd_pcm_t*, snd_pcm_hw_params_t*) = nullptr;
  size_t (*hw_params_sizeof)() = nullptr;
  int (*hw_params_set_access)(snd_pcm_t*, snd_pcm_hw_params_t*, int) = nullptr;
  int (*hw_params_set_format)(snd_pcm_t*, snd_pcm_hw_params_t*, int) = nullptr;
  int (*hw_params_set_channels)(snd_pcm_t*, snd_pcm_hw_params_t*, unsigned) = nullptr;
  int (*hw_params_set_rate_near)(snd_pcm_t*, snd_pcm_hw_params_t*, unsigned*, int*) = nullptr;
  int (*hw_params_set_period_size_near)(snd_pcm_t*, snd_pcm_hw_params_t*,
                                        snd_pcm_uframes_t*, int*) = nullptr;
  int (*hw_params_set_buffer_size_near)(snd_pcm_t*, snd_pcm_hw_params_t*,
                                        snd_pcm_uframes_t*) = nullptr;
  int (*hw_params)(snd_pcm_t*, snd_pcm_hw_params_t*) = nullptr;
  int (*hw_params_get_period_size)(const snd_pcm_hw_params_t*, snd_pcm_uframes_t*,
                                   int*) = nullptr;
  int (*hw_params_get_buffer_size)(const snd_pcm_hw_params_t*, snd_pcm_uframes_t*) = nullptr;
  size_t (*sw_params_sizeof)() = nullptr;
  int (*sw_params_current)(snd_pcm_t*, snd_pcm_sw_params_t*) = nullptr;
  int (*sw_params_set_start_threshold)(snd_pcm_t*, snd_pcm_sw_params_t*,
                                       snd_pcm_uframes_t) = nullptr;
  int (*sw_params)(snd_pcm_t*, snd_pcm_sw_params_t*) = nullptr;
  snd_pcm_sframes_t (*pcm_writei)(snd_pcm_t*, const void*, snd_pcm_uframes_t) = nullptr;
  int (*pcm_delay)(snd_pcm_t*, snd_pcm_sframes_t*) = nullptr;
  int (*pcm_drain)(snd_pcm_t*) = nullptr;
  int (*pcm_drop)(snd_pcm_t*) = nullptr;
  int (*pcm_prepare)(snd_pcm_t*) = nullptr;
  int (*pcm_start)(snd_pcm_t*) = nullptr;
  int (*pcm_pause)(snd_pcm_t*, int) = nullptr;
  int (*pcm_recover)(snd_pcm_t*, int, int) = nullptr;
  int (*pcm_htimestamp)(snd_pcm_t*, snd_pcm_uframes_t*, Timespec*) = nullptr;
  int (*pcm_wait)(snd_pcm_t*, int) = nullptr;
  int (*pcm_state)(snd_pcm_t*) = nullptr;
  const char* (*strerror)(int) = nullptr;
};

// Loads libasound once (thread-safe, idempotent).  On failure `ok` stays false
// and `error` explains why for the log.
Api& Get();
bool Available();

// Human readable reason the loader failed, or nullptr.
const char* LoadError();

// Makes sure ALSA can find a configuration file; sets ALSA_CONFIG_PATH when it
// had to generate a minimal one.  Idempotent, safe to call from any thread.
// Returns true when a config is in place.
bool EnsureConfig();

// Path of the generated config, or nullptr when the system one is used.
const char* GeneratedConfigPath();

}  // namespace phx::platform::alsa
