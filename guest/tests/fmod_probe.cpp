/*
 * fmod_probe.cpp - plumbing probe for guest/src/platform/fmod_audio_host.cpp.
 *
 * The game reaches ReaFmodStart (see logs/fmod-run1.log) but the libil2cpp crash
 * on the very first audio block means FMOD has no mixer output yet, so the guest
 * counter stays at nonzeroBlocks=0 and phx.audio.write cannot be shown to carry
 * real samples.  This probe links the real fmod_audio_host.cpp against stub
 * replacements for the three guest providers it calls
 *
 *   ReaFrameworkEnv()                     -> any non-null token
 *   ReaCreateDirectAudioBuffer(p, size)   -> record of (p, size)
 *   ReaFmodNative("fmodGetInfo"/"fmodProcess") -> synthetic natives below
 *
 * so the *worker loop and the hostcalls* run exactly as in the game, but FMOD is
 * replaced by a sine generator.  It proves: config read, phx.audio.open handle,
 * phx.audio.write framing (frames not bytes), 10 ms pacing, nonzero detection,
 * periodic FMOD_PCM logging, and a clean phx.audio.close on ReaFmodStop.
 *
 * Deliberately does NOT link jni_emu_port.cpp: it defines these same three
 * symbols, and none of the JNI machinery is needed to exercise the audio path.
 */
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <unistd.h>

#include <hilog/log.h>

#include "phx_guest_abi.h"

extern "C" void ReaFmodStart(uintptr_t unityBase, void *audioObject);
extern "C" void ReaFmodStop();
extern "C" bool ReaFmodRunning();

namespace {

int32_t g_rate = 44100;
int32_t g_channels = 2;
constexpr int32_t kFrames = 512; /* deliberately != 192: burst must not gate it */

struct FakeBuffer {
  void *data;
  size_t size;
};

FakeBuffer g_buffer{nullptr, 0};
double g_phase = 0.0;
int g_blocks_left = 0; /* >0 while the fake device still produces audio */
int g_stop_guess = 0;
/* When set, ReaFmodNative reports "not registered" so fmod_audio_host.cpp takes
 * its unityBase+0xfe8414 / unityBase+0xfe84dc fallback; main() then passes a
 * base engineered so those offsets land exactly on the fakes below. */
bool g_hide_natives = false;

int FakeGetInfo(void *, void *, int what) {
  switch (what) {
    case 0: return g_rate;
    case 1: return kFrames;
    /* canRender also goes false in fallback mode: there the two synthetic
     * natives are not 0xc8 bytes apart (that is a libunity layout fact, not
     * something a probe can reproduce), so the worker would call a garbage
     * fmodProcess.  Stopping at canRender still exercises everything the
     * fallback is about -- resolution through unityBase+offset and a live
     * getInfo call through that pointer. */
    case 3: return (g_stop_guess || g_blocks_left <= 0 || g_hide_natives) ? 0 : 1;
    case 4: return g_channels;
    default: return -1;
  }
}

int FakeProcess(void *, void *, void *buffer) {
  auto *b = static_cast<FakeBuffer *>(buffer);
  if (!b || !b->data || b->size == 0) return -1;
  auto *samples = static_cast<int16_t *>(b->data);
  const size_t count = b->size / sizeof(int16_t);
  for (size_t i = 0; i < count; ++i) {
    const double value = std::sin(g_phase) * 12000.0;
    samples[i] = static_cast<int16_t>(value);
    g_phase += 2.0 * 3.14159265358979 * 440.0 / g_rate;
    if (g_phase > 6.28318530717959) g_phase -= 6.28318530717959;
  }
  --g_blocks_left;
  return 0;
}

}  // namespace

/* The three providers fmod_audio_host.cpp links against. */
extern "C" void *ReaFrameworkEnv() { return reinterpret_cast<void *>(0x1); }

extern "C" void *ReaCreateDirectAudioBuffer(void *data, size_t length) {
  g_buffer.data = data;
  g_buffer.size = length;
  return &g_buffer;
}

extern "C" void *ReaFmodNative(const char *name) {
  if (g_hide_natives) return nullptr;
  if (std::strcmp(name, "fmodGetInfo") == 0) return reinterpret_cast<void *>(&FakeGetInfo);
  if (std::strcmp(name, "fmodProcess") == 0) return reinterpret_cast<void *>(&FakeProcess);
  return nullptr;
}

int main(int argc, char **argv) {
  const int seconds = argc > 1 ? atoi(argv[1]) : 3;
  if (argc > 2) g_rate = atoi(argv[2]);
  if (argc > 3) g_channels = atoi(argv[3]);
  /* Optional external stop: exercise the ReaFmodStop path while the worker is
   * still pulling, instead of letting the fake device run dry. */
  const int stop_ms = argc > 4 ? atoi(argv[4]) : 0;
  /* argv[5] == "fallback": hide the registered natives and hand ReaFmodStart a
   * base such that base+0xfe8414 / base+0xfe84dc are exactly FakeGetInfo /
   * FakeProcess.  That exercises the offset arithmetic in fmod_audio_host.cpp
   * instead of the RegisterNatives path. */
  const bool fallback = argc > 5 && std::strcmp(argv[5], "fallback") == 0;
  g_hide_natives = fallback;
  /* ~440 Hz for `seconds`, then let canRender go false so the worker exits on
   * its own instead of being killed at exit. */
  g_blocks_left = g_rate / kFrames * seconds;
  OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransAudio", "FMOD_PROBE begin blocks=%d", g_blocks_left);
  uintptr_t base = 0x1000; /* non-zero: the offset path must not be taken */
  if (fallback) {
    const uintptr_t delta = reinterpret_cast<uintptr_t>(&FakeProcess) -
                            reinterpret_cast<uintptr_t>(&FakeGetInfo);
    OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransAudio",
                 "FMOD_PROBE fallback delta=0x%lx (libunity 0xfe84dc-0xfe8414=0xc8)",
                 static_cast<unsigned long>(delta));
    base = reinterpret_cast<uintptr_t>(&FakeGetInfo) - 0xfe8414;
  }
  if (fallback) {
    OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransAudio",
                 "FMOD_PROBE fallback base=0x%lx getInfo=base+0xfe8414 process=base+0xfe84dc",
                 static_cast<unsigned long>(base));
  }
  ReaFmodStart(base, reinterpret_cast<void *>(0x4242));
  OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransAudio", "FMOD_PROBE running=%d",
               ReaFmodRunning() ? 1 : 0);
  timespec t0{};
  clock_gettime(CLOCK_MONOTONIC, &t0);
  const int64_t start_ms = static_cast<int64_t>(t0.tv_sec) * 1000 + t0.tv_nsec / 1000000;
  bool stopped = false;
  while (ReaFmodRunning()) {
    usleep(10000);
    timespec tn{};
    clock_gettime(CLOCK_MONOTONIC, &tn);
    const int64_t elapsed_ms = static_cast<int64_t>(tn.tv_sec) * 1000 + tn.tv_nsec / 1000000 - start_ms;
    if (stop_ms > 0 && !stopped && elapsed_ms >= stop_ms) {
      OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransAudio", "FMOD_PROBE stopping externally at %lldms",
                   static_cast<long long>(elapsed_ms));
      ReaFmodStop();
      stopped = true;
    }
    if (elapsed_ms > static_cast<int64_t>(seconds) * 1000 + 8000) {
      OH_LOG_Print(LOG_APP, LOG_WARN, 0, "TransAudio", "FMOD_PROBE timeout, forcing stop");
      ReaFmodStop();
      stopped = true;
      break;
    }
  }
  OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransAudio", "FMOD_PROBE after-loop running=%d",
               ReaFmodRunning() ? 1 : 0);
  ReaFmodStop();
  usleep(200000);
  OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransAudio", "FMOD_PROBE done running=%d buffer=%p size=%zu",
               ReaFmodRunning() ? 1 : 0, g_buffer.data, g_buffer.size);
  if (g_buffer.data && g_buffer.size) {
    size_t nonzero = 0;
    for (size_t i = 0; i < g_buffer.size; ++i) {
      if (static_cast<unsigned char *>(g_buffer.data)[i]) ++nonzero;
    }
    OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransAudio", "FMOD_PROBE last-buffer size=%zu nonzero=%zu",
                 g_buffer.size, nonzero);
  }
  return 0;
}
