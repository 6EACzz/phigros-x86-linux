// TapTap SDK bridge on the host side.
//
// The guest stubs com/tds/common/bridge/Bridge: it queues every callHandler /
// registerHandler request and expects the host to answer.  Nothing ever
// drained that queue, so the first request that needs a reply -- the
// registerLoginCallback that Phigros issues when the player presses the TapTap
// button -- left the game awaiting forever.  This file is the missing half.
//
// Division of labour, and why:
//   * This file owns the *transport* only.  It spawns a helper process, speaks
//     one line-oriented protocol to it, and hands replies back to the guest.
//   * The helper (tools/tapsdk_helper.py) owns TLS and the OAuth flow.  The
//     build machine has libcurl.so.4 / libssl.so.3 but no development headers,
//     so linking HTTPS into phx-run is not an option; and keeping the protocol
//     in Python means the login flow can be iterated on without rebuilding a
//     guest binary.
//
// Protocol (both directions are single lines, UTF-8, '\n' terminated):
//   host -> helper   R <id> <json request>     one SDK request to handle
//   host -> helper   P <json>                  poll for anything ready
//   helper -> host   K <id> <json>             reply for request <id>
//   helper -> host   Z                         nothing pending (answer to P)
//   helper -> host   S <json>                  login state changed (unsolicited)
//
// The S line is how the device-code URL and user code reach the player: the
// overlay renders them in a login card (see phx/tapsdk.h), because stderr is
// not visible when the game was started from a launcher.  S is parsed here and
// never forwarded to the guest -- it is host UI data, not an SDK reply.
//
// A request with callback=false needs no reply; the guest never registers a
// proxy for it, so there is nothing to deliver to.  The helper may still send
// nothing for it.  Replies are only forwarded for ids the guest holds a proxy
// for, which the guest decides -- ReaSdkReply returns false otherwise.
//
// Payloads may carry access tokens and identity data, so nothing here logs a
// payload.  Only ids and byte counts go to stderr.

#include "phx/hostcall.h"
#include "phx/tapsdk.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

namespace phx {
namespace {

// ---------------------------------------------------------------------------
// Helper process.
// ---------------------------------------------------------------------------

std::mutex g_mutex;
pid_t g_pid = -1;
int g_to_helper = -1;    // write end: host -> helper
int g_from_helper = -1;  // read end: helper -> host
std::thread g_reader;
std::atomic<bool> g_running{false};
bool g_started = false;
bool g_failed = false;

// Pending replies, keyed by SDK request id.  The guest drains them through
// phx.sdk.poll; see ReaSdkBridgePoll below.
struct Pending {
  uint32_t id;
  std::string payload;
};
std::vector<Pending> g_pending;

// Requests written before the helper process is up.  Spawning python3 costs
// ~1.4 s of interpreter start plus imports, and the SDK's first request arrives
// on the render thread, so doing that inline stalls a frame for 1.4 s -- which
// the FRAME_HITCH detector duly reports once per run.  The spawn therefore
// happens on its own thread and requests queue here until the pipe is writable;
// a run that never touches TapTap still pays nothing.
std::vector<std::string> g_outbox;
std::thread g_spawner;
std::atomic<bool> g_spawning{false};

// Most recent device-code login state, as reported by the helper's S lines.
// Guarded by its own mutex rather than g_mutex: the overlay thread reads it on
// every frame, and g_mutex is held while a request is written to the helper.
std::mutex g_login_mutex;
TapLoginStatus g_login;
bool g_login_reported = false;

// Reads one string field out of the flat JSON the helper emits.  The payload is
// ours (fixed keys, no nesting, no escaped quotes in any of the values), so a
// hand parser is safer than pulling a JSON library into this file for six
// fields.
bool JsonString(const std::string& json, const char* key, std::string* out) {
  const std::string pat = std::string("\"") + key + "\":\"";
  size_t p = json.find(pat);
  if (p == std::string::npos) return false;
  p += pat.size();
  size_t e = p;
  while (e < json.size() && json[e] != '"') {
    if (json[e] == '\\' && e + 1 < json.size()) ++e;
    ++e;
  }
  if (e >= json.size()) return false;
  out->assign(json, p, e - p);
  return true;
}

bool JsonInt(const std::string& json, const char* key, int64_t* out) {
  const std::string pat = std::string("\"") + key + "\":";
  size_t p = json.find(pat);
  if (p == std::string::npos) return false;
  p += pat.size();
  char* end = nullptr;
  const long long v = std::strtoll(json.c_str() + p, &end, 10);
  if (end == json.c_str() + p) return false;
  *out = static_cast<int64_t>(v);
  return true;
}

void ApplyLoginStatus(const std::string& json) {
  TapLoginStatus st;
  std::string state;
  if (!JsonString(json, "state", &state)) return;
  if (state == "pending") st.state = TapLoginStatus::kPending;
  else if (state == "done") st.state = TapLoginStatus::kDone;
  else if (state == "failed") st.state = TapLoginStatus::kFailed;
  else st.state = TapLoginStatus::kNone;
  JsonString(json, "url", &st.url);
  JsonString(json, "complete", &st.complete_url);
  JsonString(json, "code", &st.code);
  JsonString(json, "error", &st.error);
  JsonInt(json, "lifetime", &st.lifetime_seconds);

  std::lock_guard<std::mutex> lock(g_login_mutex);
  st.seq = g_login.seq + (g_login_reported ? 1 : 0);
  g_login = std::move(st);
  g_login_reported = true;
  // Deliberately no payload in the log: the code is the player's, but the log is
  // shared with bug reports, and the state alone is what matters for diagnosis.
  std::fprintf(stderr, "[phx] tapsdk: login state -> %s\n", state.c_str());
}

// Reads one '\n'-terminated line.  Returns false on EOF or error.  Partial
// lines at EOF are discarded: a truncated JSON payload would be worse than no
// payload, because the guest would hand the game a malformed reply.
bool ReadLine(int fd, std::string* out) {
  out->clear();
  char buf[4096];
  for (;;) {
    ssize_t n = ::read(fd, buf, sizeof buf);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    const char* nl = static_cast<const char*>(std::memchr(buf, '\n', static_cast<size_t>(n)));
    if (nl) {
      out->append(buf, static_cast<size_t>(nl - buf));
      return true;
    }
    out->append(buf, static_cast<size_t>(n));
    if (out->size() > (1u << 20)) return false;  // runaway, not a protocol line
  }
}

bool WriteLine(int fd, const std::string& line) {
  std::string s = line;
  s.push_back('\n');
  size_t off = 0;
  while (off < s.size()) {
    ssize_t n = ::write(fd, s.data() + off, s.size() - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

// Reader thread: every K line becomes a pending reply.
void ReaderLoop() {
  std::string line;
  while (g_running.load()) {
    if (!ReadLine(g_from_helper, &line)) break;
    if (line.size() < 2) continue;
    if (line[0] == 'K') {
      // "K <id> <json>"
      size_t sp = line.find(' ');
      if (sp == std::string::npos || sp + 1 >= line.size()) continue;
      size_t sp2 = line.find(' ', sp + 1);
      if (sp2 == std::string::npos) continue;
      uint32_t id = static_cast<uint32_t>(std::strtoul(line.c_str() + sp + 1, nullptr, 10));
      std::string payload = line.substr(sp2 + 1);
      if (payload.empty()) continue;
      std::lock_guard<std::mutex> lock(g_mutex);
      if (g_pending.size() < 256) g_pending.push_back({id, std::move(payload)});
    } else if (line[0] == 'S') {
      // "S <json>" -- host UI state, see ApplyLoginStatus.
      size_t sp = line.find(' ');
      if (sp != std::string::npos && sp + 1 < line.size()) {
        ApplyLoginStatus(line.substr(sp + 1));
      }
    }
    // 'Z' (nothing pending) and anything unknown are ignored on purpose: an
    // unrecognised line must never be forwarded to the guest as a reply.
  }
  g_running.store(false);
  std::fprintf(stderr, "[phx] tapsdk: helper closed the pipe\n");
}

void SpawnHelperOnWorker();
bool SpawnHelperBodyLocked();

// Spawns the helper.  Called lazily on the first SDK request, so a run that
// never touches TapTap never pays for a process or a failure path.
//
// The actual posix_spawnp runs on g_spawner, not here: this function is called
// from the guest's render thread and CPython's cold start is over a second.
bool StartHelperLocked() {
  if (g_started) return !g_failed && !g_spawning.load();
  g_started = true;
  g_spawning.store(true);
  g_spawner = std::thread([] { SpawnHelperOnWorker(); });
  return false;  // not ready yet; the caller queues instead
}

// The blocking half of the spawn.  Runs on its own thread.
void SpawnHelperOnWorker() {
  std::lock_guard<std::mutex> lock(g_mutex);
  bool ok = SpawnHelperBodyLocked();
  g_spawning.store(false);
  if (!ok) {
    g_failed = true;
    return;
  }
  // Flush whatever arrived while python was starting.
  for (const std::string& line : g_outbox) {
    if (!WriteLine(g_to_helper, line)) {
      std::fprintf(stderr, "[phx] tapsdk: queued write failed\n");
      break;
    }
  }
  g_outbox.clear();
}

bool SpawnHelperBodyLocked() {

  const char* override_path = std::getenv("PHX_TAPSDK_HELPER");
  std::string helper = override_path ? override_path : "";

  if (helper.empty()) {
    // Default: tools/tapsdk_helper.py next to the executable, then relative to
    // the working directory, so both an installed bundle and a dev checkout
    // work without configuration.
    char exe[4096];
    ssize_t n = ::readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
      exe[n] = '\0';
      std::string dir(exe);
      size_t slash = dir.find_last_of('/');
      if (slash != std::string::npos) {
        dir.resize(slash);
        const char* candidates[] = {"/tools/tapsdk_helper.py", "/../tools/tapsdk_helper.py"};
        for (const char* c : candidates) {
          std::string p = dir + c;
          if (::access(p.c_str(), R_OK) == 0) { helper = p; break; }
        }
      }
    }
    if (helper.empty() && ::access("tools/tapsdk_helper.py", R_OK) == 0) helper = "tools/tapsdk_helper.py";
  }

  if (helper.empty()) {
    std::fprintf(stderr, "[phx] tapsdk: no helper found (set PHX_TAPSDK_HELPER); "
                         "SDK requests will go unanswered\n");
    g_failed = true;
    return false;
  }

  int in_pipe[2];   // host writes -> helper reads
  int out_pipe[2];  // helper writes -> host reads
  // O_CLOEXEC ensures ResetGame()'s execv() does not inherit the pipe and
  // keep the previous tapsdk_helper.py child alive as an orphan.
  if (::pipe2(in_pipe, O_CLOEXEC) != 0 || ::pipe2(out_pipe, O_CLOEXEC) != 0) {
    std::fprintf(stderr, "[phx] tapsdk: pipe failed: %s\n", std::strerror(errno));
    g_failed = true;
    return false;
  }

  const char* py = std::getenv("PHX_TAPSDK_PYTHON");
  std::string python = py && *py ? py : "python3";

  std::vector<char*> argv;
  argv.push_back(const_cast<char*>(python.c_str()));
  argv.push_back(const_cast<char*>(helper.c_str()));
  argv.push_back(nullptr);

  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, in_pipe[0], STDIN_FILENO);
  posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
  posix_spawn_file_actions_addclose(&actions, in_pipe[0]);
  posix_spawn_file_actions_addclose(&actions, in_pipe[1]);
  posix_spawn_file_actions_addclose(&actions, out_pipe[0]);
  posix_spawn_file_actions_addclose(&actions, out_pipe[1]);

  pid_t pid = -1;
  int rc = ::posix_spawnp(&pid, python.c_str(), &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  ::close(in_pipe[0]);
  ::close(out_pipe[1]);

  if (rc != 0) {
    std::fprintf(stderr, "[phx] tapsdk: cannot spawn %s: %s\n", python.c_str(), std::strerror(rc));
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    g_failed = true;
    return false;
  }

  g_pid = pid;
  g_to_helper = in_pipe[1];
  g_from_helper = out_pipe[0];
  g_running.store(true);
  g_reader = std::thread(ReaderLoop);
  std::fprintf(stderr, "[phx] tapsdk: helper %s pid=%d\n", helper.c_str(), static_cast<int>(pid));
  return true;
}

// ---------------------------------------------------------------------------
// Host functions.
//
// A guest buffer pointer is a host pointer: the guest address space is
// identity-mapped, so x[i] can be dereferenced directly (see phx/hostcall.h).
// ---------------------------------------------------------------------------

// phx.sdk.request (const char* command, u64 len) -> i32 accepted
//
// Forwards one bridge request.  The guest has already split the request into
// its id and its JSON body; the id is passed separately so the host never has
// to parse the JSON.
void HostSdkRequest(uint64_t* x, Vec128*) {
  const char* command = reinterpret_cast<const char*>(x[0]);
  const uint64_t len = x[1];
  const uint64_t id = x[2];
  if (!command || len == 0 || len > 262144) { x[0] = 0; return; }

  std::lock_guard<std::mutex> lock(g_mutex);
  StartHelperLocked();
  if (g_failed) { x[0] = 0; return; }

  std::string line = "R " + std::to_string(static_cast<unsigned long long>(id)) + " ";
  line.append(command, static_cast<size_t>(len));

  if (g_spawning.load() || g_to_helper < 0) {
    // The helper is still starting.  Accept the request and send it when the
    // pipe exists: reporting failure here would make the guest drop an
    // initWithConfig it must not lose.
    if (g_outbox.size() < 64) {
      g_outbox.push_back(std::move(line));
      std::fprintf(stderr, "[phx] tapsdk: queued id=%llu (helper starting)\n",
                   static_cast<unsigned long long>(id));
      x[0] = 1;
    } else {
      x[0] = 0;
    }
    return;
  }

  if (!WriteLine(g_to_helper, line)) {
    std::fprintf(stderr, "[phx] tapsdk: write failed for id=%llu\n",
                 static_cast<unsigned long long>(id));
    x[0] = 0;
    return;
  }
  std::fprintf(stderr, "[phx] tapsdk: request id=%llu bytes=%llu\n",
               static_cast<unsigned long long>(id), static_cast<unsigned long long>(len));
  x[0] = 1;
}

// phx.sdk.poll (char* out, u64 cap, u32* out_id) -> u32 bytes written, 0 = none
//
// Returns at most one reply per call, formatted as the raw JSON the guest will
// hand to ReaSdkReply.  One per call keeps the guest-side copy trivial and
// avoids needing a length-prefixed framing over the guest boundary.
void HostSdkPoll(uint64_t* x, Vec128*) {
  char* out = reinterpret_cast<char*>(x[0]);
  const uint64_t cap = x[1];
  uint64_t* out_id = reinterpret_cast<uint64_t*>(x[2]);
  if (!out || cap == 0) { x[0] = 0; return; }

  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_pending.empty()) {
    // Ask the helper whether anything became ready (e.g. an OAuth poll timer
    // expired) without blocking: a write never waits for a read.
    if (g_to_helper >= 0 && g_running.load()) WriteLine(g_to_helper, "P {}");
    x[0] = 0;
    return;
  }
  Pending p = std::move(g_pending.front());
  g_pending.erase(g_pending.begin());
  const uint64_t n = p.payload.size() < cap - 1 ? p.payload.size() : cap - 1;
  std::memcpy(out, p.payload.data(), static_cast<size_t>(n));
  out[n] = '\0';
  if (out_id) *out_id = p.id;
  std::fprintf(stderr, "[phx] tapsdk: reply id=%u bytes=%llu\n", p.id,
               static_cast<unsigned long long>(n));
  x[0] = n;
}

}  // namespace

bool TapLoginStatusGet(TapLoginStatus* out) {
  if (!out) return false;
  std::lock_guard<std::mutex> lock(g_login_mutex);
  if (!g_login_reported) return false;
  *out = g_login;
  return true;
}

void RegisterSdkHostFns() {
  RegisterHostFn("phx.sdk.request", HostSdkRequest);
  RegisterHostFn("phx.sdk.poll", HostSdkPoll);
}

}  // namespace phx
