// ALSA PCM output + the phx.audio.* / phx.aaudio.* / phx.sl.* hostcalls.
//
// Design notes
// ------------
// * One `Stream` object per open handle; all three hostcall families are thin
//   adapters over it, so AAudio and OpenSL ES callers get the same ALSA
//   behaviour (period 256, buffer 1024 by default) as our own tools.
// * Three sink kinds, chosen by Stream::Open in this order: a real ALSA device,
//   the ALSA "null" device (silent, real-time), and a WAV file writer.  The
//   null device needs libasound but no hardware; the WAV writer needs neither,
//   which keeps CI green on a box with no sound stack at all.
// * Low latency: period = burst (256 frames default), buffer = 4 periods,
//   start_threshold = 1 period so playback starts as soon as one burst is
//   queued, and writes block (sw_params/ blocking writei) instead of spinning.
// * Every write is serialised by Stream::mu; a partial period is retried in
//   the caller's thread.  xruns are recovered with snd_pcm_recover and counted.
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "alsa_api.h"
#include "audio.h"
#include "handle_table.h"
#include "phx/hostcall.h"

namespace phx::platform {
namespace {

using alsa::snd_pcm_t;
using alsa::snd_pcm_hw_params_t;
using alsa::snd_pcm_sw_params_t;
using alsa::snd_pcm_uframes_t;
using alsa::snd_pcm_sframes_t;

constexpr int32_t kDefaultBurst = 256;
constexpr int32_t kDefaultPeriodsPerBuffer = 4;
constexpr int32_t kMaxBurst = 16384;

int64_t NowNs() {
  struct timespec ts {};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

int32_t AlsaFormat(int32_t format) {
  switch (format) {
    case kFormatPcmI16: return alsa::kFormatS16Le;
    case kFormatPcmFloat: return alsa::kFormatFloatLe;
    case kFormatPcmI24Packed: return alsa::kFormatS24_3Le;
    case kFormatPcmI32: return alsa::kFormatS32Le;
    default: return -1;
  }
}

// Little-endian WAV header (44 bytes), PCM or IEEE float.
struct WavHeader {
  char riff[4] = {'R', 'I', 'F', 'F'};
  uint32_t riff_size = 0;
  char wave[4] = {'W', 'A', 'V', 'E'};
  char fmt_id[4] = {'f', 'm', 't', ' '};
  uint32_t fmt_size = 16;
  uint16_t audio_format = 1;  // 1 = PCM, 3 = IEEE float
  uint16_t channels = 0;
  uint32_t sample_rate = 0;
  uint32_t byte_rate = 0;
  uint16_t block_align = 0;
  uint16_t bits_per_sample = 0;
  char data_id[4] = {'d', 'a', 't', 'a'};
  uint32_t data_size = 0;
};
static_assert(sizeof(WavHeader) == 44, "canonical 44-byte WAV header");

enum class Sink { kNone, kAlsa, kNull, kFile };

// One audio output stream.  Lives behind a handle.
// Reported once, on the first Stream::Open, rather than at registration time:
// a process that never opens an audio stream (every non-audio tool, and the
// guest before it starts a track) then stays quiet.
std::once_flag g_backend_reported;

void ReportBackendOnce() {
  std::call_once(g_backend_reported, [] {
    if (!alsa::Available()) {
      std::fprintf(stderr, "[phx] audio: %s; using the WAV file sink\n",
                   alsa::LoadError() ? alsa::LoadError() : "libasound unavailable");
    }
  });
}

class Stream {
 public:
  ~Stream() { Close(); }

  int32_t Open(int32_t rate, int32_t channels, int32_t format, int32_t burst,
               int32_t usage, int32_t device_id) {
    ReportBackendOnce();
    if (rate < 1000 || rate > 768000) return -EINVAL;
    if (channels < 1 || channels > 8) return -EINVAL;
    if (FormatBytesPerSample(format) == 0) return -EINVAL;
    if (burst < 0 || burst > kMaxBurst) return -EINVAL;
    if (burst == 0) burst = kDefaultBurst;
    if (usage == kUsageMedia || usage == kUsageVoice) burst *= 2;

    rate_ = rate;
    channels_ = channels;
    format_ = format;
    burst_ = burst;
    device_id_ = device_id;

    // A file named by the env var means "the user wants the file sink", even
    // when ALSA happens to be present.
    const char* want_file = std::getenv("PHX_AUDIO_FILE");
    const bool file_requested = want_file && *want_file;

    int rc = -ENOENT;
    if (!file_requested) {
      rc = OpenAlsa(rate, channels, format, burst);
      if (rc == 0) {
        sink_ = IsNullDevice() ? Sink::kNull : Sink::kAlsa;
        state_ = kStateStarted;
        return 0;
      }
      const char* why = alsa::Available() ? "device open failed"
                                         : "libasound unavailable";
      std::fprintf(stderr, "[phx] audio: %s, trying next sink\n", why);
    }

    rc = OpenWav(file_requested ? want_file : nullptr);
    if (rc != 0) return rc;
    sink_ = Sink::kFile;
    state_ = kStateStarted;
    return 0;
  }

  // Blocking write of exactly `frames` frames (or a short count on timeout).
  int32_t Write(const void* data, int32_t frames, int32_t timeout_ms) {
    if (frames < 0) return -EINVAL;
    if (frames == 0) return 0;
    if (!data) return -EINVAL;
    const int32_t fs = FrameSize(format_, channels_);
    if (fs <= 0) return -EINVAL;

    std::lock_guard<std::mutex> lock(mu_);
    if (closed_) return -ENODEV;

    if (sink_ == Sink::kFile) return WriteWav(data, frames);
    if (sink_ == Sink::kNull || sink_ == Sink::kAlsa) {
      return WriteAlsa(data, frames, timeout_ms);
    }
    return -ENODEV;
  }

  int32_t Control(int32_t ctrl, int32_t value) {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_) return -ENODEV;
    switch (ctrl) {
      case kCtrlStart: return ResumeLocked();
      case kCtrlPause: return PauseLocked();
      case kCtrlStop: return PauseLocked();
      case kCtrlFlush: return FlushLocked();
      case kCtrlSetBurst:
        if (value <= 0 || value > kMaxBurst) return -EINVAL;
        burst_ = value;
        return 0;
      case kCtrlSetBufferSize:
        if (value <= 0 || value > kMaxBurst * kDefaultPeriodsPerBuffer) return -EINVAL;
        buffer_frames_ = value;
        return 0;
      case kCtrlSetWriteTimeout:
        if (value < 0) return -EINVAL;
        timeout_ms_ = value;
        return 0;
      default: return -EINVAL;
    }
  }

  int64_t LatencyNs() {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_) return -EBADF;
    int64_t frames = 0;
    if (pcm_ && alsa::Get().pcm_delay) {
      snd_pcm_sframes_t delay = 0;
      if (alsa::Get().pcm_delay(pcm_, &delay) == 0 && delay > 0) frames = delay;
    } else if (sink_ == Sink::kFile && realtime_) {
      frames = queued_ns_ * rate_ / 1000000000LL;
    }
    return frames * 1000000000LL / rate_;
  }

  int32_t FillInfo(AudioStreamInfo* out) {
    if (!out) return -EINVAL;
    std::lock_guard<std::mutex> lock(mu_);
    out->sample_rate = rate_;
    out->channels = channels_;
    out->format = format_;
    out->frames_per_burst = burst_;
    out->buffer_frames = buffer_frames_ > 0 ? buffer_frames_ : burst_ * kDefaultPeriodsPerBuffer;
    out->buffer_capacity = out->buffer_frames;
    out->state = state_;
    out->xruns = xruns_;
    out->frames_written = frames_written_;
    out->frames_read = 0;
    out->device_id = device_id_;
    out->reserved0 = static_cast<int32_t>(sink_);
    return 0;
  }

  int32_t FillTimestamp(AaudioTimestamp* out) {
    if (!out) return -EINVAL;
    std::lock_guard<std::mutex> lock(mu_);
    alsa::Timespec ts {};
    snd_pcm_uframes_t frames = 0;
    if (pcm_ && alsa::Get().pcm_htimestamp &&
        alsa::Get().pcm_htimestamp(pcm_, &frames, &ts) == 0) {
      out->timestamp_ns = frames * 1000000000LL / rate_;
      out->frames = static_cast<int64_t>(frames);
      return 0;
    }
    // No hardware clock (null/file sink): report our own position, tagged with
    // the wall time it was sampled at, which is what AAudio promises when the
    // device cannot supply a hardware timestamp.
    out->timestamp_ns = NowNs();
    out->frames = frames_written_;
    return 0;
  }

  void Close() {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_) return;
    closed_ = true;
    ClosePcmLocked();
    CloseWavLocked();
  }

  // --- OpenSL ES convenience (engine/player share one stream) -------------
  int32_t EnqueueBytes(const void* data, int32_t bytes) {
    const int32_t fs = FrameSize(format_, channels_);
    if (fs <= 0 || bytes < 0 || (bytes % fs) != 0) return -EINVAL;
    if (bytes == 0) return 0;
    return Write(data, bytes / fs, 0) < 0 ? -EIO : 0;
  }

  int64_t PositionMs() {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_) return -EBADF;
    return frames_written_ * 1000LL / rate_;
  }

  int64_t PositionedFrames() { return frames_written_; }

 private:
  // ------------------------------------------------------------------ ALSA
  int OpenAlsa(int32_t rate, int32_t channels, int32_t format, int32_t burst) {
    if (!alsa::Available()) return -ENOENT;
    alsa::Api& api = alsa::Get();

    const char* env_device = std::getenv("PHX_AUDIO_DEVICE");
    std::string wanted = (env_device && *env_device) ? env_device : "default";

    // Candidate list: the requested device, then "default", then "null" — the
    // last one always works on a machine with alsa-lib installed, which is
    // what makes CI on a devbox without a sound card work.
    std::vector<std::string> candidates{wanted};
    if (wanted != "default") candidates.push_back("default");
    if (wanted != "null") candidates.push_back("null");

    int last_rc = -ENOENT;
    for (const std::string& name : candidates) {
      snd_pcm_t* pcm = nullptr;
      int rc = api.pcm_open(&pcm, name.c_str(), alsa::kStreamPlayback, 0 /*blocking*/);
      if (rc < 0) {
        last_rc = rc;
        continue;
      }
      rc = ConfigurePcm(pcm, rate, channels, format, burst);
      if (rc < 0) {
        api.pcm_close(pcm);
        last_rc = rc;
        continue;
      }
      pcm_ = pcm;
      device_name_ = name;
      null_device_ = (name == "null");
      state_ = kStateStarted;
      if (const char* v = std::getenv("PHX_AUDIO_VERBOSE"); v && *v) {
        std::fprintf(stderr, "[phx] audio: opened ALSA device '%s' %d Hz %d ch fmt=%d "
                             "period=%d buffer=%d\n",
                     name.c_str(), rate, channels, format, burst_, buffer_frames_);
      }
      return 0;
    }
    return last_rc < 0 ? last_rc : -ENOENT;
  }

  int ConfigurePcm(snd_pcm_t* pcm, int32_t rate, int32_t channels, int32_t format,
                   int32_t burst) {
    alsa::Api& api = alsa::Get();
    const int32_t alsa_format = AlsaFormat(format);
    if (alsa_format < 0) return -EINVAL;

    const size_t hw_size = api.hw_params_sizeof ? api.hw_params_sizeof() : 0;
    if (hw_size == 0) return -ENOSYS;
    std::vector<unsigned char> hw_storage(hw_size);
    auto* hw = reinterpret_cast<snd_pcm_hw_params_t*>(hw_storage.data());

    int rc = api.hw_params_any(pcm, hw);
    if (rc < 0) return rc;
    rc = api.hw_params_set_access(pcm, hw, alsa::kAccessRwInterleaved);
    if (rc < 0) return rc;
    rc = api.hw_params_set_format(pcm, hw, alsa_format);
    if (rc < 0) return rc;
    rc = api.hw_params_set_channels(pcm, hw, static_cast<unsigned>(channels));
    if (rc < 0) return rc;

    unsigned int rate_arg = static_cast<unsigned>(rate);
    int dir = 0;
    rc = api.hw_params_set_rate_near(pcm, hw, &rate_arg, &dir);
    if (rc < 0) return rc;
    if (static_cast<int32_t>(rate_arg) != rate) {
      std::fprintf(stderr, "[phx] audio: rate %d not available, using %u\n", rate, rate_arg);
      rate_ = static_cast<int32_t>(rate_arg);
    }

    // period = burst, buffer = 4 * burst (1024 frames at the default), with the
    // plugin free to adjust; whatever it picks is what we report to the guest.
    snd_pcm_uframes_t period = static_cast<snd_pcm_uframes_t>(burst);
    dir = 0;
    rc = api.hw_params_set_period_size_near(pcm, hw, &period, &dir);
    if (rc < 0) return rc;
    snd_pcm_uframes_t buffer =
        static_cast<snd_pcm_uframes_t>(burst) * kDefaultPeriodsPerBuffer;
    rc = api.hw_params_set_buffer_size_near(pcm, hw, &buffer);
    if (rc < 0) return rc;
    if (buffer < period) buffer = period;

    rc = api.hw_params(pcm, hw);
    if (rc < 0) return rc;

    // Read back what the plugin actually granted.
    snd_pcm_uframes_t got_period = period;
    snd_pcm_uframes_t got_buffer = buffer;
    dir = 0;
    if (api.hw_params_get_period_size && api.hw_params_get_period_size(hw, &got_period, &dir) == 0 &&
        got_period > 0) {
      period = got_period;
    }
    if (api.hw_params_get_buffer_size &&
        api.hw_params_get_buffer_size(hw, &got_buffer) == 0 && got_buffer > 0) {
      buffer = got_buffer;
    }
    burst_ = static_cast<int32_t>(period);
    buffer_frames_ = static_cast<int32_t>(buffer);

    // Start as soon as one period is queued: the smallest start-up latency
    // ALSA allows without starting on an empty buffer (which would underrun).
    const size_t sw_size = api.sw_params_sizeof ? api.sw_params_sizeof() : 0;
    if (sw_size > 0) {
      std::vector<unsigned char> sw_storage(sw_size);
      auto* sw = reinterpret_cast<snd_pcm_sw_params_t*>(sw_storage.data());
      if (api.sw_params_current(pcm, sw) == 0 &&
          api.sw_params_set_start_threshold(pcm, sw, period) == 0) {
        api.sw_params(pcm, sw);  // best effort; a failure only costs latency
      }
    }
    api.pcm_prepare(pcm);
    return 0;
  }

  int32_t WriteAlsa(const void* data, int32_t frames, int32_t timeout_ms) {
    alsa::Api& api = alsa::Get();
    const int32_t fs = FrameSize(format_, channels_);
    const auto* bytes = static_cast<const unsigned char*>(data);
    // A single write may span several device periods, so the timeout applies to
    // the whole call.  Without this deadline a stalled device (suspended pipe,
    // a null plugin whose peer stopped draining) would spin here forever and
    // take the guest audio thread -- and therefore the guest -- with it.
    const int64_t deadline_ns =
        timeout_ms > 0 ? NowNs() + static_cast<int64_t>(timeout_ms) * 1000000LL : 0;
    int32_t done = 0;
    while (done < frames) {
      const int32_t chunk = frames - done;
      snd_pcm_sframes_t n = api.pcm_writei(pcm_, bytes + static_cast<int64_t>(done) * fs,
                                           static_cast<snd_pcm_uframes_t>(chunk));
      if (n < 0) {
        if (n == -EAGAIN) {
          if (deadline_ns != 0) {
            const int64_t left = (deadline_ns - NowNs()) / 1000000LL;
            if (left <= 0) break;  // timed out: report the partial write
            if (api.pcm_wait) api.pcm_wait(pcm_, static_cast<int>(left));
          } else if (api.pcm_wait) {
            api.pcm_wait(pcm_, 1000);
          }
          continue;
        }
        ++xruns_;
        const int rc = api.pcm_recover(pcm_, static_cast<int>(n), 1 /*silent*/);
        if (rc < 0) return done > 0 ? done : static_cast<int32_t>(n);
        continue;
      }
      if (n == 0) break;
      done += static_cast<int32_t>(n);
      if (deadline_ns != 0 && NowNs() > deadline_ns) break;
    }
    frames_written_ += done;
    return done;
  }

  void ClosePcmLocked() {
    if (!pcm_) return;
    alsa::Api& api = alsa::Get();
    if (api.pcm_drain) api.pcm_drain(pcm_);  // best effort, keeps the tail
    api.pcm_close(pcm_);
    pcm_ = nullptr;
  }

  bool IsNullDevice() const { return null_device_; }

  int32_t PauseLocked() {
    state_ = kStatePaused;
    if (pcm_ && alsa::Get().pcm_pause) alsa::Get().pcm_pause(pcm_, 1);
    return 0;
  }

  int32_t ResumeLocked() {
    state_ = kStateStarted;
    if (pcm_ && alsa::Get().pcm_pause) alsa::Get().pcm_pause(pcm_, 0);
    return 0;
  }

  int32_t FlushLocked() {
    if (pcm_ && alsa::Get().pcm_drop) alsa::Get().pcm_drop(pcm_);
    return 0;
  }

  // ------------------------------------------------------------------- WAV
  int OpenWav(const char* requested) {
    std::string path;
    if (requested && *requested) {
      path = requested;
    } else if (const char* env = std::getenv("PHX_AUDIO_FILE"); env && *env) {
      path = env;
    } else {
      path = "phx-audio.wav";
    }
    file_ = std::fopen(path.c_str(), "wb");
    if (!file_) return -errno;
    path_ = path;

    WavHeader h;
    h.audio_format = (format_ == kFormatPcmFloat) ? 3 : 1;
    h.channels = static_cast<uint16_t>(channels_);
    h.sample_rate = static_cast<uint32_t>(rate_);
    h.bits_per_sample = static_cast<uint16_t>(FormatBytesPerSample(format_) * 8);
    h.block_align = static_cast<uint16_t>(h.channels * h.bits_per_sample / 8);
    h.byte_rate = h.sample_rate * h.block_align;
    header_ = h;
    std::fwrite(&header_, sizeof(header_), 1, file_);
    header_written_ = true;

    // Pacing: a WAV sink normally runs at disk speed, which makes it useless
    // for latency-sensitive tests, so PHX_AUDIO_FILE_REALTIME=1 sleeps in the
    // writer instead.
    const char* rt = std::getenv("PHX_AUDIO_FILE_REALTIME");
    realtime_ = rt && *rt && std::strcmp(rt, "0") != 0;
    // The WAV sink reports itself as the "null" style sink for info purposes.
    buffer_frames_ = burst_ * kDefaultPeriodsPerBuffer;
    if (const char* v = std::getenv("PHX_AUDIO_VERBOSE"); v && *v) {
      std::fprintf(stderr, "[phx] audio: writing WAV to '%s' (%d Hz, %d ch, %d bit)\n",
                   path_.c_str(), rate_, channels_, h.bits_per_sample);
    }
    return 0;
  }

  int32_t WriteWav(const void* data, int32_t frames) {
    const int32_t fs = FrameSize(format_, channels_);
    const size_t bytes = static_cast<size_t>(frames) * fs;
    if (std::fwrite(data, 1, bytes, file_) != bytes) return -EIO;
    frames_written_ += frames;
    if (realtime_) {
      const int64_t want_ns = static_cast<int64_t>(frames) * 1000000000LL / rate_;
      const int64_t now = NowNs();
      if (last_write_ns_ == 0) last_write_ns_ = now;
      const int64_t target = last_write_ns_ + want_ns;
      if (target > now) {
        const int64_t sleep_ns = target - now;
        struct timespec ts {static_cast<time_t>(sleep_ns / 1000000000LL),
                            static_cast<long>(sleep_ns % 1000000000LL)};
        ::nanosleep(&ts, nullptr);
      }
      last_write_ns_ = target;
    }
    return frames;
  }

  void CloseWavLocked() {
    if (!file_) return;
    std::fflush(file_);
    if (header_written_) {
      // Backpatch the two size fields so the file is a valid WAV.
      WavHeader h = header_;
      h.data_size = static_cast<uint32_t>(frames_written_ *
                                          FrameSize(format_, channels_));
      h.riff_size = h.data_size + sizeof(WavHeader) - 8;
      if (std::fseek(file_, 0, SEEK_SET) == 0) {
        std::fwrite(&h, sizeof(h), 1, file_);
        std::fflush(file_);
      }
    }
    std::fclose(file_);
    file_ = nullptr;
    header_written_ = false;
  }

  // ----------------------------------------------------------------- state
  std::mutex mu_;
  bool closed_ = false;
  Sink sink_ = Sink::kNone;

  int32_t rate_ = 48000;
  int32_t channels_ = 2;
  int32_t format_ = kFormatPcmI16;
  int32_t burst_ = kDefaultBurst;
  int32_t buffer_frames_ = 0;
  int32_t timeout_ms_ = 0;
  int32_t device_id_ = 0;
  int32_t state_ = kStateStopped;
  int32_t xruns_ = 0;
  int64_t frames_written_ = 0;

  snd_pcm_t* pcm_ = nullptr;
  std::string device_name_;
  bool null_device_ = false;

  std::FILE* file_ = nullptr;
  std::string path_;
  WavHeader header_;
  bool header_written_ = false;
  bool realtime_ = false;
  int64_t last_write_ns_ = 0;
  int64_t queued_ns_ = 0;
};

HandleTable<Stream> g_streams;

Stream* Lookup(int64_t handle) {
  if (handle <= 0 || handle > 0x7fffffff) return nullptr;
  return g_streams.Get(static_cast<int32_t>(handle));
}

// ---------------------------------------------------------------------------
// Hostcall trampolines.  x[0..7] are the arm64 argument registers.

void HAudioOpen(uint64_t* x, Vec128*) {
  auto* s = new (std::nothrow) Stream();
  if (!s) {
    x[0] = static_cast<uint64_t>(-ENOMEM);
    return;
  }
  const int32_t rc = s->Open(static_cast<int32_t>(x[0]), static_cast<int32_t>(x[1]),
                             static_cast<int32_t>(x[2]), static_cast<int32_t>(x[3]),
                             static_cast<int32_t>(x[4]), 0);
  if (rc != 0) {
    delete s;
    x[0] = static_cast<uint64_t>(static_cast<int64_t>(rc));
    return;
  }
  const int32_t h = g_streams.Add(std::unique_ptr<Stream>(s));
  x[0] = h < 0 ? static_cast<uint64_t>(static_cast<int64_t>(h))
               : static_cast<uint64_t>(static_cast<int64_t>(h));
}

void HAudioWrite(uint64_t* x, Vec128*) {
  Stream* s = Lookup(static_cast<int64_t>(x[0]));
  if (!s) {
    x[0] = static_cast<uint64_t>(-EBADF);
    return;
  }
  const int32_t frames = s->Write(reinterpret_cast<const void*>(x[1]),
                                  static_cast<int32_t>(x[2]),
                                  static_cast<int32_t>(x[3]));
  x[0] = static_cast<uint64_t>(static_cast<int64_t>(frames));
}

void HAudioClose(uint64_t* x, Vec128*) {
  std::unique_ptr<Stream> s = g_streams.Remove(static_cast<int32_t>(x[0]));
  if (!s) {
    x[0] = static_cast<uint64_t>(-EBADF);
    return;
  }
  x[0] = 0;
}

void HAudioLatency(uint64_t* x, Vec128*) {
  Stream* s = Lookup(static_cast<int64_t>(x[0]));
  if (!s) {
    x[0] = static_cast<uint64_t>(-EBADF);
    return;
  }
  x[0] = static_cast<uint64_t>(s->LatencyNs());
}

void HAudioPause(uint64_t* x, Vec128*) {
  Stream* s = Lookup(static_cast<int64_t>(x[0]));
  x[0] = s ? static_cast<uint64_t>(static_cast<int64_t>(s->Control(kCtrlPause, 1)))
           : static_cast<uint64_t>(-EBADF);
}

void HAudioResume(uint64_t* x, Vec128*) {
  Stream* s = Lookup(static_cast<int64_t>(x[0]));
  x[0] = s ? static_cast<uint64_t>(static_cast<int64_t>(s->Control(kCtrlStart, 1)))
           : static_cast<uint64_t>(-EBADF);
}

// --- AAudio ---------------------------------------------------------------
void HAaudioOpen(uint64_t* x, Vec128*) {
  const int32_t direction = static_cast<int32_t>(x[4]);
  if (direction == 2) {  // AAUDIO_DIRECTION_INPUT
    x[0] = static_cast<uint64_t>(-ENOSYS);
    return;
  }
  auto* s = new (std::nothrow) Stream();
  if (!s) {
    x[0] = static_cast<uint64_t>(-ENOMEM);
    return;
  }
  // performance_mode LOW_LATENCY (12) keeps the caller's burst; anything else
  // lets Open() apply its usage-based bump.
  const int32_t perf = static_cast<int32_t>(x[6]);
  const int32_t usage = perf == 11 ? kUsageMedia : kUsageGame;
  int32_t burst = static_cast<int32_t>(x[7]);
  if (burst <= 0) burst = kDefaultBurst;
  const int32_t rc = s->Open(static_cast<int32_t>(x[0]), static_cast<int32_t>(x[1]),
                             static_cast<int32_t>(x[2]), burst, usage,
                             static_cast<int32_t>(x[3]));
  if (rc != 0) {
    delete s;
    x[0] = static_cast<uint64_t>(static_cast<int64_t>(rc));
    return;
  }
  const int32_t h = g_streams.Add(std::unique_ptr<Stream>(s));
  x[0] = static_cast<uint64_t>(static_cast<int64_t>(h));
}

void HAaudioWrite(uint64_t* x, Vec128*) {
  Stream* s = Lookup(static_cast<int64_t>(x[0]));
  if (!s) {
    x[0] = static_cast<uint64_t>(-EBADF);
    return;
  }
  x[0] = static_cast<uint64_t>(static_cast<int64_t>(
      s->Write(reinterpret_cast<const void*>(x[1]), static_cast<int32_t>(x[2]), 0)));
}

void HAaudioRead(uint64_t* x, Vec128*) { x[0] = static_cast<uint64_t>(-ENOSYS); }

void HAaudioNewBurst(uint64_t* x, Vec128*) {
  Stream* s = Lookup(static_cast<int64_t>(x[0]));
  x[0] = s ? static_cast<uint64_t>(static_cast<int64_t>(
                 s->Control(kCtrlSetBurst, static_cast<int32_t>(x[1]))))
           : static_cast<uint64_t>(-EBADF);
}

void HAaudioControl(uint64_t* x, Vec128*) {
  Stream* s = Lookup(static_cast<int64_t>(x[0]));
  x[0] = s ? static_cast<uint64_t>(static_cast<int64_t>(
                 s->Control(static_cast<int32_t>(x[1]), static_cast<int32_t>(x[2]))))
           : static_cast<uint64_t>(-EBADF);
}

void HAaudioInfo(uint64_t* x, Vec128*) {
  Stream* s = Lookup(static_cast<int64_t>(x[0]));
  x[0] = s ? static_cast<uint64_t>(static_cast<int64_t>(
                 s->FillInfo(reinterpret_cast<AudioStreamInfo*>(x[1]))))
           : static_cast<uint64_t>(-EBADF);
}

void HAaudioTimestamp(uint64_t* x, Vec128*) {
  Stream* s = Lookup(static_cast<int64_t>(x[0]));
  x[0] = s ? static_cast<uint64_t>(static_cast<int64_t>(
                 s->FillTimestamp(reinterpret_cast<AaudioTimestamp*>(x[1]))))
           : static_cast<uint64_t>(-EBADF);
}

void HAaudioClose(uint64_t* x, Vec128*) { HAudioClose(x, nullptr); }

void HAaudioLatency(uint64_t* x, Vec128*) { HAudioLatency(x, nullptr); }

// --- OpenSL ES ------------------------------------------------------------
// An "engine" is just a validated parameter set; the player owns the stream.
struct SlEngine {
  int32_t rate = 48000;
  int32_t channels = 2;
  int32_t format = kFormatPcmI16;
};

struct SlPlayer {
  std::unique_ptr<Stream> stream;
  int32_t state = 1;  // SL_PLAYSTATE_STOPPED
};

HandleTable<SlEngine> g_engines;
HandleTable<SlPlayer> g_players;

int32_t PlayStateToControl(int32_t state) {
  switch (state) {
    case 1: return kCtrlStop;    // SL_PLAYSTATE_STOPPED
    case 2: return kCtrlPause;   // SL_PLAYSTATE_PAUSED
    case 3: return kCtrlStart;   // SL_PLAYSTATE_PLAYING
    default: return 0;
  }
}

void HSlEngineCreate(uint64_t* x, Vec128*) {
  auto* e = new (std::nothrow) SlEngine();
  if (!e) {
    x[0] = static_cast<uint64_t>(-ENOMEM);
    return;
  }
  e->rate = static_cast<int32_t>(x[0]) > 0 ? static_cast<int32_t>(x[0]) : 48000;
  e->channels = static_cast<int32_t>(x[1]) > 0 ? static_cast<int32_t>(x[1]) : 2;
  e->format = static_cast<int32_t>(x[2]) > 0 ? static_cast<int32_t>(x[2]) : kFormatPcmI16;
  x[0] = static_cast<uint64_t>(static_cast<int64_t>(
      g_engines.Add(std::unique_ptr<SlEngine>(e))));
}

void HSlEngineDestroy(uint64_t* x, Vec128*) {
  std::unique_ptr<SlEngine> e = g_engines.Remove(static_cast<int32_t>(x[0]));
  x[0] = e ? 0 : static_cast<uint64_t>(-EBADF);
}

void HSlPlayerCreate(uint64_t* x, Vec128*) {
  SlEngine* engine = g_engines.Get(static_cast<int32_t>(x[0]));
  auto* player = new (std::nothrow) SlPlayer();
  if (!player) {
    x[0] = static_cast<uint64_t>(-ENOMEM);
    return;
  }
  player->stream.reset(new (std::nothrow) Stream());
  if (!player->stream) {
    delete player;
    x[0] = static_cast<uint64_t>(-ENOMEM);
    return;
  }
  // Explicit args win over the engine defaults (OpenSL ES setBufferQueueState
  // lets the caller override per player).
  const int32_t rate = static_cast<int32_t>(x[1]) > 0
                           ? static_cast<int32_t>(x[1])
                           : (engine ? engine->rate : 48000);
  const int32_t channels = static_cast<int32_t>(x[2]) > 0
                               ? static_cast<int32_t>(x[2])
                               : (engine ? engine->channels : 2);
  const int32_t format = static_cast<int32_t>(x[3]) > 0
                             ? static_cast<int32_t>(x[3])
                             : (engine ? engine->format : kFormatPcmI16);
  int32_t burst = static_cast<int32_t>(x[4]);
  if (burst <= 0) burst = kDefaultBurst;

  const int32_t rc = player->stream->Open(rate, channels, format, burst, kUsageGame, 0);
  if (rc != 0) {
    delete player;
    x[0] = static_cast<uint64_t>(static_cast<int64_t>(rc));
    return;
  }
  x[0] = static_cast<uint64_t>(static_cast<int64_t>(
      g_players.Add(std::unique_ptr<SlPlayer>(player))));
}

void HSlPlayerEnqueue(uint64_t* x, Vec128*) {
  SlPlayer* p = g_players.Get(static_cast<int32_t>(x[0]));
  if (!p) {
    x[0] = static_cast<uint64_t>(-EBADF);
    return;
  }
  x[0] = static_cast<uint64_t>(static_cast<int64_t>(
      p->stream->EnqueueBytes(reinterpret_cast<const void*>(x[1]),
                              static_cast<int32_t>(x[2]))));
}

void HSlPlayerPlayState(uint64_t* x, Vec128*) {
  SlPlayer* p = g_players.Get(static_cast<int32_t>(x[0]));
  if (!p) {
    x[0] = static_cast<uint64_t>(-EBADF);
    return;
  }
  const int32_t state = static_cast<int32_t>(x[1]);
  const int32_t ctrl = PlayStateToControl(state);
  if (ctrl == 0) {
    x[0] = static_cast<uint64_t>(-EINVAL);
    return;
  }
  if (state == 1) p->stream->Control(kCtrlStop, 0);
  p->state = state;
  x[0] = static_cast<uint64_t>(static_cast<int64_t>(p->stream->Control(ctrl, 0)));
}

void HSlPlayerPositionMs(uint64_t* x, Vec128*) {
  SlPlayer* p = g_players.Get(static_cast<int32_t>(x[0]));
  if (!p) {
    x[0] = static_cast<uint64_t>(-EBADF);
    return;
  }
  auto* out = reinterpret_cast<int32_t*>(x[1]);
  const int64_t ms = p->stream->PositionMs();
  if (out) *out = static_cast<int32_t>(ms);
  x[0] = 0;
}

void HSlPlayerClear(uint64_t* x, Vec128*) {
  SlPlayer* p = g_players.Get(static_cast<int32_t>(x[0]));
  x[0] = p ? static_cast<uint64_t>(static_cast<int64_t>(p->stream->Control(kCtrlFlush, 0)))
           : static_cast<uint64_t>(-EBADF);
}

void HSlPlayerDestroy(uint64_t* x, Vec128*) {
  std::unique_ptr<SlPlayer> p = g_players.Remove(static_cast<int32_t>(x[0]));
  x[0] = p ? 0 : static_cast<uint64_t>(-EBADF);
}

}  // namespace

int32_t FormatBytesPerSample(int32_t format) {
  switch (format) {
    case kFormatPcmI16: return 2;
    case kFormatPcmFloat: return 4;
    case kFormatPcmI24Packed: return 3;
    case kFormatPcmI32: return 4;
    default: return 0;
  }
}

int32_t FrameSize(int32_t format, int32_t channels) {
  const int32_t bps = FormatBytesPerSample(format);
  if (bps == 0 || channels <= 0) return 0;
  return bps * channels;
}

void RegisterAudioHostcalls() {
  RegisterHostFn("phx.audio.open", HAudioOpen);
  RegisterHostFn("phx.audio.write", HAudioWrite);
  RegisterHostFn("phx.audio.close", HAudioClose);
  RegisterHostFn("phx.audio.latency", HAudioLatency);
  RegisterHostFn("phx.audio.pause", HAudioPause);
  RegisterHostFn("phx.audio.resume", HAudioResume);

  RegisterHostFn("phx.aaudio.open", HAaudioOpen);
  RegisterHostFn("phx.aaudio.write", HAaudioWrite);
  RegisterHostFn("phx.aaudio.read", HAaudioRead);
  RegisterHostFn("phx.aaudio.new_burst", HAaudioNewBurst);
  RegisterHostFn("phx.aaudio.control", HAaudioControl);
  RegisterHostFn("phx.aaudio.info", HAaudioInfo);
  RegisterHostFn("phx.aaudio.timestamp", HAaudioTimestamp);
  RegisterHostFn("phx.aaudio.close", HAaudioClose);
  RegisterHostFn("phx.aaudio.latency", HAaudioLatency);

  RegisterHostFn("phx.sl.engine_create", HSlEngineCreate);
  RegisterHostFn("phx.sl.engine_destroy", HSlEngineDestroy);
  RegisterHostFn("phx.sl.player_create", HSlPlayerCreate);
  RegisterHostFn("phx.sl.player_enqueue", HSlPlayerEnqueue);
  RegisterHostFn("phx.sl.player_play_state", HSlPlayerPlayState);
  RegisterHostFn("phx.sl.player_position_ms", HSlPlayerPositionMs);
  RegisterHostFn("phx.sl.player_clear", HSlPlayerClear);
  RegisterHostFn("phx.sl.player_destroy", HSlPlayerDestroy);
}

void AudioShutdownAll() {
  g_players.Clear();
  g_engines.Clear();
  g_streams.Clear();
}

}  // namespace phx::platform

// Registration entry points.  host/src/hostcall.cpp declares these with
// `__attribute__((weak))` *inside* `namespace phx`, so the symbol it resolves is
// phx::RegisterAudioHostFns, not ::RegisterAudioHostFns.  Both spellings are
// defined here so the group registers whether the caller uses the namespace or
// the global scope; registration is idempotent.
namespace phx {
void RegisterAudioHostFns() { platform::RegisterAudioHostcalls(); }
}  // namespace phx

void RegisterAudioHostFns() { phx::platform::RegisterAudioHostcalls(); }
