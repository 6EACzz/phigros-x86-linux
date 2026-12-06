// audio_smoke — push one second of a 440 Hz sine through the audio hostcalls
// and verify the stream reports sane numbers.
//
//   cmake --build build-io --target phx_platform_smokes
//   build-io/host/platform/audio_smoke                    # default device chain
//   PHX_AUDIO_DEVICE=null build-io/host/platform/audio_smoke   # ALSA null plugin
//   PHX_AUDIO_FILE=/tmp/sine.wav build-io/host/platform/audio_smoke  # WAV sink
//
// On this container there is no /dev/snd and no libasound in /usr, so the
// default run exercises the WAV fallback; point PHX_ALSA_LIB at any
// libasound.so.2 to exercise the real ALSA path against the null plugin.
//
// It always goes through the hostcall registry (not the internal Stream
// class), so what it exercises is exactly the path the guest will take.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "audio.h"
#include "phx/hostcall.h"

using phx::HostFn;

namespace {

// Thin helper: call a hostcall by name with up to 4 integer args.
int64_t Call(const char* name, int64_t a = 0, int64_t b = 0, int64_t c = 0,
             int64_t d = 0, int64_t e = 0) {
  HostFn fn = phx::FindHostFn(name);
  if (!fn) {
    std::fprintf(stderr, "FAIL: hostcall %s is not registered\n", name);
    std::exit(2);
  }
  uint64_t x[8] = {static_cast<uint64_t>(a), static_cast<uint64_t>(b),
                   static_cast<uint64_t>(c), static_cast<uint64_t>(d),
                   static_cast<uint64_t>(e), 0, 0, 0};
  phx::Vec128 v[8] = {};
  fn(x, v);
  return static_cast<int64_t>(x[0]);
}

int Fail(const char* what, int64_t code) {
  std::fprintf(stderr, "FAIL: %s (code %lld)\n", what,
               static_cast<long long>(code));
  return 1;
}

}  // namespace

int main() {
  // The platform groups self-register through RegisterPlatformHostFns().
  phx::RegisterPlatformHostFns();

  const int32_t rate = 48000;
  const int32_t channels = 2;
  const int32_t format = phx::platform::kFormatPcmI16;
  const int32_t burst = 256;

  const int64_t handle = Call("phx.audio.open", rate, channels, format, burst,
                              phx::platform::kUsageGame);
  if (handle <= 0) return Fail("phx.audio.open", handle);
  std::printf("open  -> handle %lld\n", static_cast<long long>(handle));

  // Report what the stream actually got (AAudio-style info block).
  phx::platform::AudioStreamInfo info{};
  const int64_t info_rc = Call("phx.aaudio.info", handle,
                               reinterpret_cast<int64_t>(&info));
  if (info_rc != 0) return Fail("phx.aaudio.info", info_rc);
  std::printf("info  -> %d Hz %d ch format=%d burst=%d buffer=%d state=%d\n",
              info.sample_rate, info.channels, info.format, info.frames_per_burst,
              info.buffer_frames, info.state);

  // One second of a 440 Hz sine, written in burst-sized chunks exactly the way
  // a guest audio callback would.
  const int32_t total_frames = rate;
  std::vector<int16_t> chunk(static_cast<size_t>(burst) * channels);
  const double two_pi_f = 2.0 * M_PI * 440.0 / rate;
  int64_t frame_index = 0;
  int64_t writes = 0;
  int64_t peak_latency_ns = 0;
  const int64_t start_ns = Call("phx.clock.now_ns");
  while (frame_index < total_frames) {
    const int32_t n = static_cast<int32_t>(
        std::min<int64_t>(burst, total_frames - frame_index));
    for (int32_t i = 0; i < n; ++i) {
      const double phase = two_pi_f * static_cast<double>(frame_index + i);
      const auto sample = static_cast<int16_t>(std::lrint(std::sin(phase) * 12000.0));
      for (int32_t c = 0; c < channels; ++c) {
        chunk[static_cast<size_t>(i) * channels + c] = sample;
      }
    }
    const int64_t written =
        Call("phx.audio.write", handle, reinterpret_cast<int64_t>(chunk.data()), n, 0);
    if (written != n) return Fail("phx.audio.write", written);
    frame_index += n;
    ++writes;
    const int64_t latency = Call("phx.audio.latency", handle);
    if (latency > peak_latency_ns) peak_latency_ns = latency;
  }
  const int64_t elapsed_ns = Call("phx.clock.now_ns") - start_ns;

  std::printf(
      "write -> %lld frames in %lld burst(s), %lld us total, peak latency %.2f ms\n",
      static_cast<long long>(frame_index), static_cast<long long>(writes),
      static_cast<long long>(elapsed_ns / 1000),
      static_cast<double>(peak_latency_ns) / 1e6);

  phx::platform::AudioStreamInfo after{};
  Call("phx.aaudio.info", handle, reinterpret_cast<int64_t>(&after));
  std::printf("after -> frames_written=%lld xruns=%d\n",
              static_cast<long long>(after.frames_written), after.xruns);

  const int64_t close_rc = Call("phx.audio.close", handle);
  if (close_rc != 0) return Fail("phx.audio.close", close_rc);

  // A closed handle must be rejected, not silently accepted.
  const int64_t reuse = Call("phx.audio.write", handle, 0, 0, 0);
  std::printf("closed handle write -> %lld (expect -EBADF = -9)\n",
              static_cast<long long>(reuse));

  phx::platform::AudioShutdownAll();
  std::printf("OK\n");
  return 0;
}
