/*
 * fmod_audio_host.cpp - the arm64 guest half of Phigros' FMOD audio device.
 *
 * The adapter's ../ha-adapter/entry/src/main/cpp/fmod_audio_host.cpp replaced
 * only FMODAudioDevice.java's AudioTrack worker: fmodGetInfo and fmodProcess
 * stay the original libunity JNI implementations, and the adapter owned the
 * pull loop plus an OH_AudioRenderer sink.  On this port the sink is the host's
 * phx.audio.* API (host/platform/audio_alsa.cpp, PHX_AUDIO_DEVICE), so the same
 * pull loop feeds phx.audio.write instead of OH_AudioRenderer_OnWriteData.
 *
 * Native resolution: jni_emu_port.cpp records the JNINativeMethod table it gets
 * from RegisterNatives(org/fmod/FMODAudioDevice, count=3) and exposes it through
 * ReaFmodNative(name).  Those pointers are what the game itself registered, so
 * they are used first; the adapter's audited libunity offsets (0xfe8414 /
 * 0xfe84dc, from the original APK libunity) are only a fallback for a build
 * where the helper has not seen the class yet.
 */
#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <pthread.h>
#include <unistd.h>

#include <hilog/log.h>

#include "phx_guest_abi.h"

extern "C" void *ReaFrameworkEnv();
extern "C" void *ReaCreateDirectAudioBuffer(void *, size_t);
/* jni_emu_port.cpp: registered native of org/fmod/FMODAudioDevice, by name. */
extern "C" void *ReaFmodNative(const char *name);

#define LOGI(fmt, ...) OH_LOG_Print(LOG_APP, LOG_INFO, 0, "TransAudio", fmt, ##__VA_ARGS__)
#define LOGE(fmt, ...) OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "TransAudio", fmt, ##__VA_ARGS__)

namespace {

using GetInfo = int (*)(void *, void *, int);
using Process = int (*)(void *, void *, void *);

/* `what` codes, as used by the adapter (and by this port's log lines). */
constexpr int kWhatSampleRate = 0;
constexpr int kWhatBufferFrames = 1;
constexpr int kWhatCanRender = 3;
constexpr int kWhatChannels = 4;

/* Sink shape: the HA adapter asked OHAudio for S16LE, 192-frame callbacks and
 * AUDIOSTREAM_USAGE_GAME, so the host stream is opened the same way. */
constexpr int32_t kBurstFrames = 192;
constexpr int32_t kUsageGame = 2; /* phx.audio.open usage (AudioUsage) */
constexpr int64_t kPollNs = 10000000LL; /* 10 ms poll slice */

struct Device {
  std::atomic<bool> active{true};
  std::atomic<bool> running{false};
  GetInfo info = nullptr;
  Process process = nullptr;
  void *object = nullptr;       /* the org/fmod/FMODAudioDevice instance */
  void *bufferObject = nullptr; /* java/nio/DirectByteBuffer over pcm.data() */
  std::vector<unsigned char> pcm;
  int32_t rate = 0;
  int32_t channels = 0;
  int32_t frames = 0;
  int64_t stream = 0; /* phx.audio.open handle, <= 0 when there is none */
  unsigned long blocks = 0;
  unsigned long nonzero = 0;
  unsigned long errors = 0;
};

std::mutex deviceMutex;
std::shared_ptr<Device> device;

int64_t NowNs() {
  const uint64_t host = phx_hc0(PHX_HC_CLOCK_NOW_NS);
  if (host != 0) return static_cast<int64_t>(host);
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

/* 10 ms poll loop: sleep in slices and stop as soon as ReaFmodStop flips
 * active.  The deadline keeps the pull loop at the device rate instead of
 * accumulating drift from the sleeps. */
void PaceUntil(int64_t deadline_ns, const std::shared_ptr<Device> &d) {
  while (d->active.load()) {
    const int64_t now = NowNs();
    const int64_t left = deadline_ns - now;
    if (left <= 0) return;
    const int64_t slice = std::min<int64_t>(left, kPollNs);
    if (slice <= 0) return;
    usleep(static_cast<useconds_t>(slice / 1000 > 0 ? slice / 1000 : 1));
  }
}

/* Pull one block from libunity and hand it to the host.  Returns false when
 * the block cannot be produced any more (device gone / FMOD stopped). */
bool RenderBlock(const std::shared_ptr<Device> &d) {
  if (d->info(ReaFrameworkEnv(), d->object, kWhatCanRender) != 1) return false;
  const int result = d->process(ReaFrameworkEnv(), d->object, d->bufferObject);
  if (result < 0) {
    ++d->errors;
    return false;
  }
  ++d->blocks;
  for (unsigned char sample : d->pcm) {
    if (sample) {
      ++d->nonzero;
      break;
    }
  }
  if (d->blocks == 1 || d->blocks % 2000 == 0) {
    LOGI("FMOD_PCM blocks=%lu nonzeroBlocks=%lu errors=%lu", d->blocks, d->nonzero, d->errors);
  }
  if (d->stream > 0) {
    /* phx.audio.write takes frames, not bytes (host/platform/audio.h). */
    const uint64_t written = phx_hc4(PHX_HC_AUDIO_WRITE, static_cast<uint64_t>(d->stream),
                                     reinterpret_cast<uint64_t>(d->pcm.data()),
                                     static_cast<uint64_t>(d->frames), 0);
    const int32_t frames = static_cast<int32_t>(static_cast<int64_t>(written));
    if (frames < 0) {
      ++d->errors;
      LOGE("FMOD_WRITE result=%d (device gone)", frames);
      return false;
    }
    if (frames != d->frames) ++d->errors; /* short write: keep going, count it */
  }
  return true;
}

void Worker(std::shared_ptr<Device> d) {
  pthread_setname_np(pthread_self(), "ReaFMODAudio");
  int32_t rate = 0;
  int32_t channels = 0;
  int32_t frames = 0;
  for (int i = 0; i < 500 && d->active.load(); ++i) {
    rate = d->info(ReaFrameworkEnv(), d->object, kWhatSampleRate);
    channels = d->info(ReaFrameworkEnv(), d->object, kWhatChannels);
    frames = d->info(ReaFrameworkEnv(), d->object, kWhatBufferFrames);
    if (rate >= 8000 && rate <= 192000 && channels >= 1 && channels <= 2 && frames > 0 &&
        frames <= 8192) {
      break;
    }
    usleep(10000);
  }
  if (!d->active.load() || rate < 8000 || rate > 192000 || channels < 1 || channels > 2 ||
      frames <= 0 || frames > 8192) {
    d->running = false;
    LOGE("FMOD_INVALID_CONFIG rate=%d channels=%d frames=%d", rate, channels, frames);
    return;
  }

  d->rate = rate;
  d->channels = channels;
  d->frames = frames;
  d->pcm.assign(static_cast<size_t>(frames) * static_cast<size_t>(channels) * 2u, 0);
  d->bufferObject = ReaCreateDirectAudioBuffer(d->pcm.data(), d->pcm.size());

  /* Result is the handle (positive) or -errno, exactly like the OHAudio result
   * the adapter logged. */
  const uint64_t opened = phx_hc5(
      PHX_HC_AUDIO_OPEN, static_cast<uint64_t>(rate), static_cast<uint64_t>(channels),
      static_cast<uint64_t>(PHX_AUDIO_FORMAT_S16), static_cast<uint64_t>(kBurstFrames),
      static_cast<uint64_t>(kUsageGame));
  d->stream = static_cast<int64_t>(opened);
  const int result = d->stream > 0 ? 0 : static_cast<int>(d->stream);
  LOGI("FMOD_RENDERER result=%d rate=%d channels=%d blockFrames=%d", result, rate, channels, frames);
  if (d->stream > 0) {
    const int64_t block_ns = static_cast<int64_t>(frames) * 1000000000LL / rate;
    int64_t deadline = NowNs();
    while (d->active.load()) {
      if (!RenderBlock(d)) break;
      deadline += block_ns;
      /* A long stall (debugger, first-frame hitch) must not turn into a burst
       * of catch-up blocks: resync instead. */
      const int64_t now = NowNs();
      if (deadline < now - 200000000LL) deadline = now;
      PaceUntil(deadline, d);
    }
    phx_hc1(PHX_HC_AUDIO_CLOSE, static_cast<uint64_t>(d->stream));
    d->stream = 0;
    LOGI("FMOD_PCM blocks=%lu nonzeroBlocks=%lu errors=%lu (final)", d->blocks, d->nonzero,
         d->errors);
  }
  d->running = false;
}

}  // namespace

extern "C" void ReaFmodStart(uintptr_t unityBase, void *object) {
  std::lock_guard<std::mutex> lock(deviceMutex);
  if (device && device->active.load() && device->object == object) return;
  if (device) device->active = false;
  if (!unityBase) {
    LOGI("FMOD_HOST not started (no libunity base)");
    return;
  }
  GetInfo info = reinterpret_cast<GetInfo>(ReaFmodNative("fmodGetInfo"));
  Process process = reinterpret_cast<Process>(ReaFmodNative("fmodProcess"));
  const char *infoSource = "registered";
  const char *processSource = "registered";
  /* Fallback only: the adapter's audited libunity offsets (static JNI table at
   * libunity+0x1354950/0x1354968 for the APK libunity the port runs). */
  if (!info) {
    info = reinterpret_cast<GetInfo>(unityBase + 0xfe8414);
    infoSource = "offset";
  }
  if (!process) {
    process = reinterpret_cast<Process>(unityBase + 0xfe84dc);
    processSource = "offset";
  }

  auto d = std::make_shared<Device>();
  d->object = object;
  d->info = info;
  d->process = process;
  d->running = true;
  device = d;
  LOGI("FMOD_HOST start object=0x%lx getInfo=0x%lx(%s) process=0x%lx(%s)",
       static_cast<unsigned long>(reinterpret_cast<uintptr_t>(object)),
       static_cast<unsigned long>(reinterpret_cast<uintptr_t>(info)), infoSource,
       static_cast<unsigned long>(reinterpret_cast<uintptr_t>(process)), processSource);
  std::thread(Worker, d).detach();
}

extern "C" void ReaFmodStop() {
  std::lock_guard<std::mutex> lock(deviceMutex);
  if (device) device->active = false;
}

extern "C" bool ReaFmodRunning() {
  std::lock_guard<std::mutex> lock(deviceMutex);
  return device && device->running.load() && device->active.load();
}
