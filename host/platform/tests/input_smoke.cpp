// input_smoke — replay a script through the input hostcalls and print the
// normalised event stream.
//
//   cmake --build build-io --target phx_platform_smokes
//   build-io/host/platform/input_smoke <script>   # or set PHX_INPUT_SCRIPT
//   build-io/host/platform/input_smoke -          # built-in script (see below)
//   PHX_INPUT_SOCKET=tcp:127.0.0.1:4811 build-io/host/platform/input_smoke -
//       # then feed lines like "0.50 0.80 down 0" from any test client
//
// The built-in script is a single-tap-in-the-middle plus a short drag, which
// is the minimum sequence that tells us down/move/up are all delivered with
// the right coordinates and monotonic timestamps.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "clock.h"
#include "input.h"
#include "phx/hostcall.h"

namespace {

const char* kBuiltinScript =
    "# built-in replay: one tap then a drag, 10 ms apart\n"
    "0      0.50 0.80 down 0\n"
    "20000  0.50 0.80 move 0\n"
    "40000  0.52 0.78 move 0\n"
    "60000  0.52 0.78 up   0\n"
    "120000 0.20 0.30 down 1\n"
    "150000 0.20 0.30 up   1\n";

int64_t Call(const char* name, int64_t a = 0, int64_t b = 0, int64_t c = 0) {
  phx::HostFn fn = phx::FindHostFn(name);
  if (!fn) {
    std::fprintf(stderr, "FAIL: hostcall %s is not registered\n", name);
    std::exit(2);
  }
  uint64_t x[8] = {static_cast<uint64_t>(a), static_cast<uint64_t>(b),
                   static_cast<uint64_t>(c), 0, 0, 0, 0, 0};
  phx::Vec128 v[8] = {};
  fn(x, v);
  return static_cast<int64_t>(x[0]);
}

const char* ActionName(int32_t action) {
  switch (action) {
    case phx::platform::kActionDown: return "down";
    case phx::platform::kActionUp: return "up";
    case phx::platform::kActionMove: return "move";
    case phx::platform::kActionCancel: return "cancel";
    default: return "?";
  }
}

std::string WriteBuiltinScript() {
  const char* path = "/tmp/phx-input-smoke-script.txt";
  std::FILE* file = std::fopen(path, "w");
  if (!file) {
    std::perror("fopen builtin script");
    std::exit(2);
  }
  std::fwrite(kBuiltinScript, 1, std::strlen(kBuiltinScript), file);
  std::fclose(file);
  return path;
}

}  // namespace

int main(int argc, char** argv) {
  phx::RegisterPlatformHostFns();

  // Source selection:
  //   argv[1] = a path      -> replay that script
  //   argv[1] = "-" or none -> honour $PHX_INPUT_SCRIPT / $PHX_INPUT_SOCKET,
  //                            falling back to a built-in script.
  const bool use_env = (argc <= 1) || std::strcmp(argv[1], "-") == 0;
  const char* env_socket = std::getenv("PHX_INPUT_SOCKET");
  const bool socket_mode = use_env && env_socket && *env_socket;
  if (use_env && !socket_mode) {
    std::string script;
    if (const char* env = std::getenv("PHX_INPUT_SCRIPT"); env && *env) {
      script = env;
    } else {
      script = WriteBuiltinScript();
      std::printf("using built-in script %s\n", script.c_str());
      setenv("PHX_INPUT_SCRIPT", script.c_str(), 1);
    }
  } else if (!use_env) {
    setenv("PHX_INPUT_SCRIPT", argv[1], 1);
  }

  phx::platform::InputStart();
  phx::platform::InputSourceInfo info{};
  phx::platform::InputDescribe(&info);
  std::printf("source -> kind=%d devs=%d name=%s\n", info.kind, info.evdev_devices,
              info.name);

  const int64_t start_ns = Call("phx.clock.now_ns");
  int total = 0;
  int64_t last_time_ns = 0;
  bool monotonic = true;
  std::vector<phx::platform::PhxInputEvent> events(
      static_cast<size_t>(64));  // batch buffer, as a guest would use
  // Drain for a bounded window: the built-in script finishes in 150 ms, while
  // socket mode waits for an external injector.
  const int iterations = socket_mode ? 600 : 60;  // x 10 ms
  const int expected = socket_mode ? 4 : 6;
  for (int i = 0; i < iterations; ++i) {
    const int32_t count = phx::platform::InputPoll(
        events.data(), static_cast<int32_t>(events.size()), 10 * 1000 /*10 ms*/);
    for (int32_t k = 0; k < count; ++k) {
      const auto& ev = events[static_cast<size_t>(k)];
      if (ev.time_ns < last_time_ns) monotonic = false;
      last_time_ns = ev.time_ns;
      std::printf("t=%8lldus xy=(%.3f,%.3f) %-6s id=%d\n",
                  static_cast<long long>((ev.time_ns - start_ns) / 1000),
                  static_cast<double>(ev.x), static_cast<double>(ev.y),
                  ActionName(ev.action), ev.pointer_id);
      ++total;
    }
    if (total >= expected) break;
  }
  phx::platform::InputStop();

  const int64_t elapsed_ns = Call("phx.clock.now_ns") - start_ns;
  std::printf("poll -> %d event(s) in %.1f ms, timestamps monotonic=%s\n", total,
              static_cast<double>(elapsed_ns) / 1e6, monotonic ? "yes" : "no");

  // phx.input.inject must reach the same queue.
  phx::platform::PhxInputEvent injected{};
  injected.x = 0.25f;
  injected.y = 0.75f;
  injected.action = phx::platform::kActionDown;
  injected.pointer_id = 7;
  const int64_t inject_rc = Call("phx.input.inject",
                                 reinterpret_cast<int64_t>(&injected));
  phx::platform::PhxInputEvent got[4] = {};
  const int32_t injected_count = phx::platform::InputPoll(got, 4, 0);
  std::printf("inject -> rc=%lld, polled %d event (x=%.2f action=%d id=%d)\n",
              static_cast<long long>(inject_rc), injected_count,
              static_cast<double>(got[0].x), got[0].action, got[0].pointer_id);

  // Frame pacing: the guest sleeps on phx.clock.vsync_deadline_ns and expects
  // one deadline per refresh.  Confirm the period and that sleeping to 10
  // deadlines takes ~10 periods.
  const int64_t period_ns = Call("phx.clock.vsync_ns");
  const int64_t vsync_start = Call("phx.clock.now_ns");
  for (int i = 0; i < 10; ++i) {
    Call("phx.clock.sleep_until_ns", Call("phx.clock.vsync_deadline_ns"));
  }
  const int64_t vsync_elapsed = Call("phx.clock.now_ns") - vsync_start;
  std::printf("vsync -> period=%.3f ms, 10 frames slept %.3f ms (expect %.3f)\n",
              static_cast<double>(period_ns) / 1e6,
              static_cast<double>(vsync_elapsed) / 1e6,
              static_cast<double>(period_ns) * 10 / 1e6);
  if (period_ns <= 0 || vsync_elapsed < period_ns * 9) {
    std::fprintf(stderr, "FAIL: vsync pacing is not advancing\n");
    return 1;
  }

  if (total == 0) {
    std::fprintf(stderr, "FAIL: no events were delivered\n");
    return 1;
  }
  if (!monotonic) {
    std::fprintf(stderr, "FAIL: timestamps went backwards\n");
    return 1;
  }
  if (injected_count != 1 || got[0].pointer_id != 7) {
    std::fprintf(stderr, "FAIL: phx.input.inject did not round-trip\n");
    return 1;
  }
  std::printf("OK\n");
  return 0;
}
