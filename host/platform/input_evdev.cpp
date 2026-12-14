// Input platform layer: one normalised event queue fed by exactly one backend.
//
// Backend selection (see input.h for the full contract):
//   $PHX_INPUT_SCRIPT  -> replay a text script in real time
//   $PHX_INPUT_SOCKET  -> listen on tcp:host:port or unix:/path
//   otherwise          -> every readable /dev/input/event*
//
// All three push into the same bounded queue, so `phx.input.poll` /
// `phx.input.wait` are backend-independent.  Timestamps are CLOCK_MONOTONIC
// nanoseconds — the same domain as phx.clock.now_ns and audio positions.
//
// Threading:
//   * one reader thread per backend (script, socket, evdev);
//   * the queue is mutex+condvar protected and consumed by any number of
//     guest threads; each event is handed to exactly one consumer;
//   * the queue is deliberately small (256 events).  Dropping input would be
//     worse than stalling a producer, so producers block when it is full —
//     except the socket/script paths, which are latency sensitive and drop the
//     oldest event with a stderr warning instead of stalling.
#include "input.h"
// PanelConsumeInput(): the TAB launcher panel's input gate.  Declared in
// window.h, which lives in this same directory.
#include "window.h"
#include "config.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "phx/hostcall.h"

namespace phx::platform {
// The single place events enter the game queue, and where the TAB launcher
// panel gets first refusal.  Declared before the anonymous namespace because
// the three backends inside it and InputInject outside it must resolve to the
// same function; a declaration inside the namespace would create a second,
// never-defined overload and make the call ambiguous.
void DeliverToGameOrPanel(PhxInputEvent event);

namespace {


// evdev hands us kernel-stamped timestamps.  Unless the device is told
// otherwise that clock is CLOCK_REALTIME, while every other phx timestamp
// (clock.now_ns, script replay, socket injection) is CLOCK_MONOTONIC.  Mixing
// them would make a guest frame scheduler compute a ~55-year delta, so the
// device clock is switched to MONOTONIC at open time and this helper converts
// whatever the kernel hands back, tolerating a device that refused the ioctl.
int64_t MonotonicNs() {
  struct timespec ts {};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

// Converts the kernel stamp to CLOCK_MONOTONIC ns.  `device_clock_is_monotonic`
// records whether EVIOCSCLOCKID was accepted; when it was not, the stamp is
// CLOCK_REALTIME and useless to a frame scheduler, so we stamp on read instead.
int64_t EvdevTimeNs(const struct input_event& ev, bool device_clock_is_monotonic) {
  if (!device_clock_is_monotonic) return MonotonicNs();
  if (ev.time.tv_sec == 0 && ev.time.tv_usec == 0) return MonotonicNs();
  return static_cast<int64_t>(ev.time.tv_sec) * 1000000000LL +
         static_cast<int64_t>(ev.time.tv_usec) * 1000LL;
}

constexpr int64_t kNsPerUs = 1000;
constexpr int64_t kNsPerMs = 1000000;
constexpr size_t kQueueCapacity = 256;

// ---------------------------------------------------------------------------
// Shared queue.

struct Queue {
  std::mutex mu;
  std::condition_variable cv;
  std::deque<PhxInputEvent> events;
  bool closed = false;
  int64_t dropped = 0;

  void Push(const PhxInputEvent& ev) {
    std::lock_guard<std::mutex> lock(mu);
    if (events.size() >= kQueueCapacity) {
      // Input latency matters more than completeness: drop the stale event.
      events.pop_front();
      ++dropped;
    }
    events.push_back(ev);
    cv.notify_one();
  }

  int32_t Pop(PhxInputEvent* out, int32_t max_events, int32_t timeout_us) {
    if (max_events <= 0) return 0;
    std::unique_lock<std::mutex> lock(mu);
    if (events.empty() && timeout_us != 0 && !closed) {
      if (timeout_us < 0) {
        cv.wait(lock, [this] { return !events.empty() || closed; });
      } else {
        cv.wait_for(lock, std::chrono::microseconds(timeout_us),
                    [this] { return !events.empty() || closed; });
      }
    }
    int32_t count = 0;
    while (count < max_events && !events.empty()) {
      out[count++] = events.front();
      events.pop_front();
    }
    return count;
  }
};

Queue& GetQueue() {
  static Queue queue;
  return queue;
}

struct Backend {
  std::atomic<bool> running{false};
  std::atomic<InputSourceKind> kind{InputSourceKind::kNone};
  std::atomic<int32_t> evdev_devices{0};
  std::thread thread;
  std::mutex name_mu;
  std::string name;

  ~Backend() {
    running.store(false, std::memory_order_release);
    if (thread.joinable()) thread.join();
  }
};

Backend& GetBackend() {
  static Backend backend;
  return backend;
}

int64_t NowNs() {
  struct timespec ts {};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

void SleepNs(int64_t ns) {
  if (ns <= 0) return;
  struct timespec ts {};
  ts.tv_sec = static_cast<time_t>(ns / 1000000000LL);
  ts.tv_nsec = static_cast<long>(ns % 1000000000LL);
  struct timespec rem {};
  while (::nanosleep(&ts, &rem) != 0 && errno == EINTR) ts = rem;
}

const char* Env(const char* name) {
  const char* value = std::getenv(name);
  return (value && *value) ? value : nullptr;
}

// Screen size used to interpret pixel coordinates in scripts, matching
// Phigros's portrait canvas.
struct ScreenSize {
  float w = 1080.0f;
  float h = 1920.0f;
};

ScreenSize ReadScreenSize() {
  ScreenSize size;
  if (const char* w = Env("PHX_SCREEN_W")) {
    const float v = static_cast<float>(std::atof(w));
    if (v > 0) size.w = v;
  }
  if (const char* h = Env("PHX_SCREEN_H")) {
    const float v = static_cast<float>(std::atof(h));
    if (v > 0) size.h = v;
  }
  return size;
}

// Normalises one coordinate: [0,1] is already normalised, anything larger is
// treated as pixels.
float NormaliseCoord(float value, float extent) {
  if (!std::isfinite(value)) return 0.0f;
  if (value > 1.0f || value < 0.0f) {
    if (extent <= 0) return 0.0f;
    return value / extent;
  }
  return value;
}

int32_t ParseAction(const char* token) {
  if (!token) return -1;
  if (std::strcmp(token, "down") == 0) return kActionDown;
  if (std::strcmp(token, "up") == 0) return kActionUp;
  if (std::strcmp(token, "move") == 0) return kActionMove;
  if (std::strcmp(token, "cancel") == 0) return kActionCancel;
  // Numeric form, for machines that prefer to emit codes directly.
  if (token[0] >= '0' && token[0] <= '3' && token[1] == '\0') return token[0] - '0';
  return -1;
}

// Splits a line into whitespace-separated tokens, in place.
int Tokenise(char* line, char** tokens, int max_tokens) {
  int count = 0;
  char* cursor = line;
  while (count < max_tokens) {
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' ||
           *cursor == '\n') {
      ++cursor;
    }
    if (*cursor == '\0' || *cursor == '#') break;
    tokens[count++] = cursor;
    while (*cursor && *cursor != ' ' && *cursor != '\t' && *cursor != '\r' &&
           *cursor != '\n') {
      ++cursor;
    }
    if (*cursor) *cursor++ = '\0';
  }
  return count;
}

// ---------------------------------------------------------------------------
// Script backend.

struct ScriptLine {
  int64_t time_ns;  // relative to replay start
  PhxInputEvent event;
};

bool ParseScript(const char* path, std::vector<ScriptLine>* out) {
  FILE* file = std::fopen(path, "r");
  if (!file) {
    std::fprintf(stderr, "[phx] input: cannot open script %s: %s\n", path,
                 std::strerror(errno));
    return false;
  }
  const ScreenSize screen = ReadScreenSize();
  char buffer[512];
  int line_number = 0;
  int bad_lines = 0;
  int64_t previous_ns = -1;
  while (std::fgets(buffer, sizeof(buffer), file)) {
    ++line_number;
    if (buffer[0] == '#') continue;
    char* tokens[6] = {};
    const int count = Tokenise(buffer, tokens, 6);
    if (count == 0) continue;
    if (count < 4) {
      std::fprintf(stderr,
                   "[phx] input: %s:%d: expected "
                   "<time_us> <x> <y> <down|up|move|cancel>, got %d field(s)\n",
                   path, line_number, count);
      if (++bad_lines > 8) {
        std::fprintf(stderr, "[phx] input: too many bad lines, aborting parse\n");
        break;
      }
      continue;
    }
    const int32_t action = ParseAction(tokens[3]);
    if (action < 0) {
      std::fprintf(stderr, "[phx] input: %s:%d: unknown action '%s'\n", path,
                   line_number, tokens[3]);
      ++bad_lines;
      continue;
    }
    ScriptLine line {};
    line.time_ns = static_cast<int64_t>(std::atof(tokens[0])) * kNsPerUs;
    line.event.x = NormaliseCoord(static_cast<float>(std::atof(tokens[1])), screen.w);
    line.event.y = NormaliseCoord(static_cast<float>(std::atof(tokens[2])), screen.h);
    line.event.action = action;
    line.event.pointer_id = (count >= 5) ? std::atoi(tokens[4]) : 0;
    // Keep the sequence strictly monotonic even if the script has a duplicate
    // or out-of-order timestamp.
    if (line.time_ns <= previous_ns) line.time_ns = previous_ns + 1;
    previous_ns = line.time_ns;
    out->push_back(line);
  }
  std::fclose(file);
  return !out->empty();
}

void RunScriptBackend(std::string path) {
  std::vector<ScriptLine> lines;
  if (!ParseScript(path.c_str(), &lines)) {
    std::lock_guard<std::mutex> lock(GetQueue().mu);
    GetQueue().closed = false;  // idle, not dead: poll/wait must keep working
    return;
  }
  double speed = 1.0;
  if (const char* value = Env("PHX_INPUT_SCRIPT_SPEED")) {
    const double parsed = std::atof(value);
    if (parsed > 0.01) speed = parsed;
  }
  const int64_t start = NowNs();
  size_t delivered = 0;
  for (const ScriptLine& line : lines) {
    if (!GetBackend().running.load(std::memory_order_relaxed)) return;
    const int64_t due = start + static_cast<int64_t>(
                                   static_cast<double>(line.time_ns) / speed);
    int64_t wait = due - NowNs();
    while (wait > 0) {
      if (!GetBackend().running.load(std::memory_order_relaxed)) return;
      // Sleep in slices so InputStop() is honoured promptly.
      SleepNs(wait > 5 * kNsPerMs ? 5 * kNsPerMs : wait);
      wait = due - NowNs();
    }
    PhxInputEvent event = line.event;
    event.time_ns = NowNs();
    DeliverToGameOrPanel(event);
    ++delivered;
  }
  std::fprintf(stderr, "[phx] input: script %s finished after %zu event(s)\n",
               path.c_str(), delivered);
}

// ---------------------------------------------------------------------------
// Socket backend.

bool SplitSocketSpec(const std::string& spec, bool* is_unix, std::string* host,
                     int* port) {
  *is_unix = false;
  *port = 0;
  host->clear();

  auto parse_host_port = [&](const std::string& body, int default_port) -> bool {
    const size_t colon = body.rfind(':');
    if (colon == std::string::npos) {
      *host = body;
      *port = default_port;
      return true;
    }
    *host = body.substr(0, colon);
    *port = std::atoi(body.c_str() + colon + 1);
    return *port > 0 && *port < 65536;
  };

  if (spec.rfind("unix:", 0) == 0) {
    *is_unix = true;
    *host = spec.substr(5);
    return !host->empty();
  }
  if (spec.rfind("tcp:", 0) == 0) {
    return parse_host_port(spec.substr(4), 4599);
  }
  if (!spec.empty() && spec[0] == '/') {  // bare path
    *is_unix = true;
    *host = spec;
    return true;
  }
  return parse_host_port(spec, 4599);
}

int OpenListener(bool is_unix, const std::string& address, int port) {
  if (is_unix) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (address.size() >= sizeof(addr.sun_path)) {
      std::fprintf(stderr, "[phx] input: unix socket path too long: %s\n",
                   address.c_str());
      ::close(fd);
      return -1;
    }
    std::strncpy(addr.sun_path, address.c_str(), sizeof(addr.sun_path) - 1);
    ::unlink(address.c_str());
    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
      std::fprintf(stderr, "[phx] input: bind %s failed: %s\n", address.c_str(),
                   std::strerror(errno));
      ::close(fd);
      return -1;
    }
    if (::listen(fd, 4) < 0) {
      std::fprintf(stderr, "[phx] input: listen %s failed: %s\n", address.c_str(),
                   std::strerror(errno));
      ::close(fd);
      return -1;
    }
    return fd;
  }

  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  int reuse = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  struct sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (address.empty() || address == "localhost") {
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  } else if (address == "any" || address == "*" || address == "0.0.0.0") {
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
  } else if (::inet_pton(AF_INET, address.c_str(), &addr.sin_addr) != 1) {
    std::fprintf(stderr, "[phx] input: bad IPv4 address '%s'\n", address.c_str());
    ::close(fd);
    return -1;
  }
  if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
    std::fprintf(stderr, "[phx] input: bind tcp %s:%d failed: %s\n", address.c_str(),
                 port, std::strerror(errno));
    ::close(fd);
    return -1;
  }
  if (::listen(fd, 4) < 0) {
    std::fprintf(stderr, "[phx] input: listen failed: %s\n", std::strerror(errno));
    ::close(fd);
    return -1;
  }
  return fd;
}

// Parses one socket line:
//     "<x> <y> <action> [id]"            -> stamped on arrival (low latency)
//     "<time_us> <x> <y> <action> [id]"  -> explicit absolute CLOCK_MONOTONIC
// The action token (a name, or a bare 0..3) is what anchors the parse; the
// one or two numeric fields before it are the coordinates, and a third is the
// timestamp.  Coordinates are always decimal ("0.5"), so a bare 0..3 cannot
// be mistaken for one.
bool ParseSocketLine(char* line, const ScreenSize& screen, PhxInputEvent* out) {
  char* tokens[6] = {};
  const int count = Tokenise(line, tokens, 6);
  if (count < 3) return false;

  int action_index = -1;
  for (int i = 0; i < count; ++i) {
    const bool bare_digit = tokens[i][0] >= '0' && tokens[i][0] <= '3' &&
                            tokens[i][1] == '\0';
    const bool named = std::strcmp(tokens[i], "down") == 0 ||
                       std::strcmp(tokens[i], "up") == 0 ||
                       std::strcmp(tokens[i], "move") == 0 ||
                       std::strcmp(tokens[i], "cancel") == 0;
    if (bare_digit || named) {
      action_index = i;
      break;
    }
  }
  if (action_index < 2) {
    std::fprintf(stderr, "[phx] input: socket line has no action: '%s'\n", tokens[0]);
    return false;
  }
  const int32_t action = ParseAction(tokens[action_index]);
  if (action < 0) return false;

  bool has_time = (action_index == 3);
  if (action_index > 3) {
    std::fprintf(stderr, "[phx] input: socket line has too many fields: '%s'\n",
                 tokens[0]);
    return false;
  }
  const int coord = action_index - 2;
  out->x = NormaliseCoord(static_cast<float>(std::atof(tokens[coord])), screen.w);
  out->y = NormaliseCoord(static_cast<float>(std::atof(tokens[coord + 1])), screen.h);
  out->action = action;
  out->pointer_id = (action_index + 1 < count) ? std::atoi(tokens[action_index + 1]) : 0;
  out->time_ns = has_time
                     ? static_cast<int64_t>(std::atof(tokens[0])) * kNsPerUs
                     : NowNs();
  return true;
}

void RunSocketBackend(bool is_unix, std::string address, int port) {
  const int listener = OpenListener(is_unix, address, port);
  if (listener < 0) {
    std::fprintf(stderr, "[phx] input: socket backend unavailable\n");
    return;
  }
  std::fprintf(stderr, "[phx] input: listening on %s\n",
               is_unix ? address.c_str() : "tcp");
  const ScreenSize screen = ReadScreenSize();
  while (GetBackend().running.load(std::memory_order_relaxed)) {
    struct pollfd pfd {};
    pfd.fd = listener;
    pfd.events = POLLIN;
    const int ready = ::poll(&pfd, 1, 100);
    if (ready <= 0) continue;
    const int client = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
    if (client < 0) continue;
    std::fprintf(stderr, "[phx] input: injector connected\n");

    std::string pending;
    char chunk[4096];
    while (GetBackend().running.load(std::memory_order_relaxed)) {
      struct pollfd cpfd {};
      cpfd.fd = client;
      cpfd.events = POLLIN;
      const int cready = ::poll(&cpfd, 1, 100);
      if (cready < 0) break;
      if (cready == 0) continue;
      const ssize_t got = ::recv(client, chunk, sizeof(chunk), 0);
      if (got == 0) break;
      if (got < 0) {
        if (errno == EINTR || errno == EAGAIN) continue;
        break;
      }
      pending.append(chunk, static_cast<size_t>(got));
      size_t newline = 0;
      while ((newline = pending.find('\n')) != std::string::npos) {
        std::string line = pending.substr(0, newline);
        pending.erase(0, newline + 1);
        if (line.empty() || line[0] == '#') continue;
        PhxInputEvent event {};
        if (ParseSocketLine(&line[0], screen, &event)) {
          DeliverToGameOrPanel(event);
        }
      }
    }
    ::close(client);
    std::fprintf(stderr, "[phx] input: injector disconnected\n");
  }
  ::close(listener);
  if (is_unix) ::unlink(address.c_str());
}

// ---------------------------------------------------------------------------
// evdev backend.

struct EvdevDevice {
  int fd = -1;
  bool clock_is_monotonic = false;
  int32_t abs_x_max = 0;
  int32_t abs_y_max = 0;
  // Committed state: what the guest has already been told about.
  bool touching = false;
  float committed_x = 0.0f;
  float committed_y = 0.0f;
  int32_t slot = 0;
  // Pending state for the packet currently being assembled.  evdev delivers a
  // frame between SYN_REPORTs and the order of ABS codes inside a frame is
  // driver-dependent -- a TRACKING_ID (the down edge) can arrive *before* the
  // coordinates it belongs to.  Emitting as we go therefore produces a down at
  // (0,0) that misses the note the player actually hit, so events are only
  // emitted once the whole frame is in hand.
  bool pending_touching = false;
  float pending_x = 0.0f;
  float pending_y = 0.0f;
  int64_t pending_time_ns = 0;
  bool have_pending_time = false;
};

float NormalizeAxis(int32_t value, int32_t extent) {
  const float span = (extent > 0) ? static_cast<float>(extent) : 1.0f;
  float out = static_cast<float>(value) / span;
  if (out < 0.0f) out = 0.0f;
  if (out > 1.0f) out = 1.0f;
  return out;
}

// Translates a type-B multitouch stream into single-pointer touch events at
// frame granularity.  Phigros only needs one finger for play, but the MT slot is
// preserved as pointer_id so a stray second finger cannot corrupt the first.
void HandleEvdevEvent(EvdevDevice* device, const struct input_event& ev) {
  if (ev.type == EV_ABS) {
    switch (ev.code) {
      case ABS_MT_SLOT:
        device->slot = ev.value;
        break;
      case ABS_MT_POSITION_X:
      case ABS_X:
        device->pending_x = NormalizeAxis(ev.value, device->abs_x_max);
        break;
      case ABS_MT_POSITION_Y:
      case ABS_Y:
        device->pending_y = NormalizeAxis(ev.value, device->abs_y_max);
        break;
      case ABS_MT_TRACKING_ID:
        device->pending_touching = ev.value >= 0;
        break;
      default:
        break;
    }
    if (!device->have_pending_time) {
      device->pending_time_ns = EvdevTimeNs(ev, device->clock_is_monotonic);
      device->have_pending_time = true;
    }
    return;
  }

  if (ev.type == EV_KEY && (ev.code == BTN_TOUCH || ev.code == BTN_LEFT ||
                            ev.code == BTN_TOOL_FINGER)) {
    device->pending_touching = ev.value != 0;
    if (!device->have_pending_time) {
      device->pending_time_ns = EvdevTimeNs(ev, device->clock_is_monotonic);
      device->have_pending_time = true;
    }
    return;
  }

  // Frame boundary: publish the accumulated state as at most one event.
  if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
    const bool down_edge = device->pending_touching && !device->touching;
    const bool up_edge = !device->pending_touching && device->touching;
    const bool moved = device->pending_touching &&
                       (device->pending_x != device->committed_x ||
                        device->pending_y != device->committed_y);
    device->touching = device->pending_touching;
    device->committed_x = device->pending_x;
    device->committed_y = device->pending_y;
    if (down_edge || up_edge || moved) {
      PhxInputEvent out {};
      // A frame with no ABS/KEY data (e.g. a pure SYN flush) has no kernel
      // stamp of its own; fall back to "now" so the guest never sees t=0.
      out.time_ns = device->have_pending_time ? device->pending_time_ns
                                              : MonotonicNs();
      out.x = device->committed_x;
      out.y = device->committed_y;
      out.action = down_edge ? kActionDown : (up_edge ? kActionUp : kActionMove);
      out.pointer_id = device->slot;
      DeliverToGameOrPanel(out);
    }
    device->have_pending_time = false;
  }
}

bool OpenEvdevDevice(const std::string& path, EvdevDevice* device) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return false;
  struct input_absinfo abs_x {};
  struct input_absinfo abs_y {};
  if (::ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x) == 0) {
    device->abs_x_max = abs_x.maximum - abs_x.minimum;
  } else if (::ioctl(fd, EVIOCGABS(ABS_X), &abs_x) == 0) {
    device->abs_x_max = abs_x.maximum - abs_x.minimum;
  }
  if (::ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y) == 0) {
    device->abs_y_max = abs_y.maximum - abs_y.minimum;
  } else if (::ioctl(fd, EVIOCGABS(ABS_Y), &abs_y) == 0) {
    device->abs_y_max = abs_y.maximum - abs_y.minimum;
  }
  // A FIFO or udev-less fake node cannot answer EVIOCGABS, so allow the ranges
  // to be supplied out of band for automated testing.
  if (device->abs_x_max <= 0) {
    const char* env = Env("PHX_EVDEV_ABS_X_MAX");
    device->abs_x_max = env ? std::atoi(env) : 0;
  }
  if (device->abs_y_max <= 0) {
    const char* env = Env("PHX_EVDEV_ABS_Y_MAX");
    device->abs_y_max = env ? std::atoi(env) : 0;
  }
  if (device->abs_x_max <= 0) device->abs_x_max = 1;
  if (device->abs_y_max <= 0) device->abs_y_max = 1;
  // Ask for CLOCK_MONOTONIC event stamps so they are directly comparable with
  // phx.clock.now_ns.  Failure is fine: EvdevTimeNs() then falls back to a
  // monotonic "now" computed at read time.
  int clock_id = CLOCK_MONOTONIC;
  device->clock_is_monotonic = ::ioctl(fd, EVIOCSCLOCKID, &clock_id) == 0;
  device->fd = fd;
  return true;
}

void RunEvdevBackend() {
  std::vector<EvdevDevice> devices;
  // PHX_INPUT_EVDEV_DIR lets a test harness point the loader at a directory of
  // FIFOs / fake nodes instead of the real /dev/input.
  const char* dir_env = Env("PHX_INPUT_EVDEV_DIR");
  const std::string dir_path = dir_env ? dir_env : "/dev/input";
  DIR* dir = ::opendir(dir_path.c_str());
  if (!dir) {
    std::fprintf(stderr,
                 "[phx] input: %s unavailable (%s); use PHX_INPUT_SCRIPT "
                 "or PHX_INPUT_SOCKET\n",
                 dir_path.c_str(), std::strerror(errno));
    return;
  }
  while (struct dirent* entry = ::readdir(dir)) {
    if (std::strncmp(entry->d_name, "event", 5) != 0) continue;
    const std::string path = dir_path + "/" + entry->d_name;
    EvdevDevice device;
    if (OpenEvdevDevice(path, &device)) {
      std::fprintf(stderr, "[phx] input: opened %s (x_max=%d y_max=%d)\n",
                   path.c_str(), device.abs_x_max, device.abs_y_max);
      devices.push_back(device);
    }
  }
  ::closedir(dir);
  GetBackend().evdev_devices.store(static_cast<int32_t>(devices.size()));
  if (devices.empty()) {
    std::fprintf(stderr,
                 "[phx] input: no readable /dev/input/event*; input will be idle "
                 "(set PHX_INPUT_SCRIPT or PHX_INPUT_SOCKET)\n");
    return;
  }

  std::vector<struct pollfd> fds(devices.size());
  for (size_t i = 0; i < devices.size(); ++i) {
    fds[i].fd = devices[i].fd;
    fds[i].events = POLLIN;
  }
  while (GetBackend().running.load(std::memory_order_relaxed)) {
    const int ready = ::poll(fds.data(), fds.size(), 100);
    if (ready <= 0) continue;
    for (size_t i = 0; i < fds.size(); ++i) {
      if ((fds[i].revents & POLLIN) == 0) continue;
      struct input_event batch[64];
      const ssize_t bytes = ::read(fds[i].fd, batch, sizeof(batch));
      if (bytes <= 0) continue;
      const size_t count = static_cast<size_t>(bytes) / sizeof(struct input_event);
      for (size_t j = 0; j < count; ++j) {
        HandleEvdevEvent(&devices[i], batch[j]);
      }
    }
  }
  for (EvdevDevice& device : devices) {
    if (device.fd >= 0) ::close(device.fd);
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// Public API.

void InputStart() {
  Backend& backend = GetBackend();
  bool expected = false;
  if (!backend.running.compare_exchange_strong(expected, true)) return;

  Queue& queue = GetQueue();
  {
    std::lock_guard<std::mutex> lock(queue.mu);
    queue.closed = false;
  }

  if (const char* script = Env("PHX_INPUT_SCRIPT")) {
    backend.kind.store(InputSourceKind::kScript);
    {
      std::lock_guard<std::mutex> lock(backend.name_mu);
      backend.name = script;
    }
    std::fprintf(stderr, "[phx] input: replaying script %s\n", script);
    backend.thread = std::thread(RunScriptBackend, std::string(script));
    return;
  }

  if (const char* spec = Env("PHX_INPUT_SOCKET")) {
    bool is_unix = false;
    std::string host;
    int port = 0;
    if (SplitSocketSpec(spec, &is_unix, &host, &port)) {
      backend.kind.store(InputSourceKind::kSocket);
      {
        std::lock_guard<std::mutex> lock(backend.name_mu);
        backend.name = spec;
      }
      std::fprintf(stderr, "[phx] input: injecting from socket %s\n", spec);
      backend.thread =
          std::thread(RunSocketBackend, is_unix, host, port);
      return;
    }
    std::fprintf(stderr, "[phx] input: bad PHX_INPUT_SOCKET '%s'\n", spec);
  }

  backend.kind.store(InputSourceKind::kEvdev);
  {
    std::lock_guard<std::mutex> lock(backend.name_mu);
    backend.name = "evdev";
  }
  backend.thread = std::thread(RunEvdevBackend);
}

void InputStop() {
  Backend& backend = GetBackend();
  bool expected = true;
  if (!backend.running.compare_exchange_strong(expected, false)) return;
  {
    std::lock_guard<std::mutex> lock(GetQueue().mu);
    GetQueue().closed = true;
  }
  GetQueue().cv.notify_all();
  if (backend.thread.joinable()) backend.thread.join();
}

int32_t InputPoll(PhxInputEvent* out, int32_t max_events, int32_t timeout_us) {
  if (!out || max_events <= 0) return 0;
  return GetQueue().Pop(out, max_events, timeout_us);
}

// Every input source funnels through this, and this is the ONLY place the queue
// is pushed to.  The four original call sites pushed directly, which meant a tap
// on the TAB panel also reached the game underneath it -- and that the gate in
// InputInject() could be bypassed simply by using the scripted or evdev backend
// instead of wl_pointer.  Routing all of them through one function is what makes
// the gate actually hold.
void DeliverToGameOrPanel(PhxInputEvent event) {
  if (event.time_ns == 0) event.time_ns = NowNs();
  if (PanelConsumeInput(event.action, event.x, event.y)) return;
  const FlipMode flip = phx::ActiveFlipMode();
  if (flip == FlipMode::kRotate180) {
    event.x = 1.0f - event.x;
    event.y = 1.0f - event.y;
  } else if (flip == FlipMode::kFlipVertical) {
    event.y = 1.0f - event.y;
  }
  GetQueue().Push(event);
}

int32_t InputInject(const PhxInputEvent& event) {
  if (event.action < kActionDown || event.action > kActionCancel) return -EINVAL;
  if (!std::isfinite(event.x) || !std::isfinite(event.y)) return -EINVAL;
  // The panel gate lives in DeliverToGameOrPanel(), shared by every source.
  DeliverToGameOrPanel(event);
  return 0;
}

void InputDescribe(InputSourceInfo* out) {
  if (!out) return;
  std::memset(out, 0, sizeof(*out));
  Backend& backend = GetBackend();
  out->kind = static_cast<int32_t>(backend.kind.load());
  out->evdev_devices = backend.evdev_devices.load();
  {
    std::lock_guard<std::mutex> lock(GetQueue().mu);
    out->queue_depth = static_cast<int32_t>(GetQueue().events.size());
  }
  std::lock_guard<std::mutex> lock(backend.name_mu);
  const size_t length = std::min(backend.name.size(), sizeof(out->name) - 1);
  std::memcpy(out->name, backend.name.data(), length);
}

// ---------------------------------------------------------------------------
// Hostcalls.

namespace {

void HInputPoll(uint64_t* x, Vec128*) {
  // args: buf, cap_bytes ; returns event count
  auto* buffer = reinterpret_cast<PhxInputEvent*>(static_cast<uintptr_t>(x[0]));
  const int32_t capacity =
      static_cast<int32_t>(static_cast<uint64_t>(x[1]) / sizeof(PhxInputEvent));
  x[0] = static_cast<uint64_t>(static_cast<int64_t>(InputPoll(buffer, capacity, 0)));
}

void HInputWait(uint64_t* x, Vec128*) {
  // args: timeout_us, buf, cap_bytes ; returns event count
  const int32_t timeout_us = static_cast<int32_t>(static_cast<int32_t>(x[0]));
  auto* buffer = reinterpret_cast<PhxInputEvent*>(static_cast<uintptr_t>(x[1]));
  const int32_t capacity =
      static_cast<int32_t>(static_cast<uint64_t>(x[2]) / sizeof(PhxInputEvent));
  x[0] = static_cast<uint64_t>(
      static_cast<int64_t>(InputPoll(buffer, capacity, timeout_us)));
}

void HInputInject(uint64_t* x, Vec128*) {
  auto* event = reinterpret_cast<const PhxInputEvent*>(static_cast<uintptr_t>(x[0]));
  if (!event) {
    x[0] = static_cast<uint64_t>(static_cast<int64_t>(-EINVAL));
    return;
  }
  x[0] = static_cast<uint64_t>(static_cast<int64_t>(InputInject(*event)));
}

void HInputSourceInfo(uint64_t* x, Vec128*) {
  auto* info = reinterpret_cast<InputSourceInfo*>(static_cast<uintptr_t>(x[0]));
  InputDescribe(info);
  x[0] = 0;
}

}  // namespace

void RegisterInputHostcalls() {
  RegisterHostFn("phx.input.poll", HInputPoll);
  RegisterHostFn("phx.input.wait", HInputWait);
  RegisterHostFn("phx.input.inject", HInputInject);
  RegisterHostFn("phx.input.source_info", HInputSourceInfo);
  // Nothing else starts the backend, and a queue with no producer would make
  // every tap from PHX_INPUT_SCRIPT/PHX_INPUT_SOCKET silently vanish.  Start is
  // idempotent, so this runs once at registration time.
  InputStart();
}

}  // namespace phx::platform

// Registration entry points.  host/src/hostcall.cpp's weak declarations live in
// namespace phx, so both spellings are provided (see audio_alsa.cpp).
namespace phx {
void RegisterInputHostFns() { platform::RegisterInputHostcalls(); }
}  // namespace phx

void RegisterInputHostFns() { phx::platform::RegisterInputHostcalls(); }
