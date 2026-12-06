// Host function registry used by the svc #3 ("hostcall") mechanism.
#include <map>
#include "phx/hostcall.h"
#include "config.h"

#include <pthread.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "phx/cpu.h"
#include "phx/runtime.h"

namespace phx {
namespace {

std::mutex g_lock;
std::unordered_map<std::string, HostFn> g_fns;

// PHX_HC_STATS: per-thread hostcall histogram, dumped every five seconds.  A
// stalled guest thread is otherwise indistinguishable from a busy one, and
// the histogram names the call it is looping on.
struct HcStatKey { int tid; std::string name; };
struct HcStatLess {
  bool operator()(const HcStatKey& a, const HcStatKey& b) const {
    return a.tid != b.tid ? a.tid < b.tid : a.name < b.name;
  }
};
std::mutex g_stat_lock;
std::map<HcStatKey, uint64_t, HcStatLess> g_stat_counts;
std::atomic<bool> g_stat_thread{false};

void StatsBump(int tid, const char* name) {
  static const bool enabled = std::getenv("PHX_HC_STATS") != nullptr;
  if (!enabled) return;
  if (!g_stat_thread.exchange(true)) {
    std::thread([] {
      for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        std::map<HcStatKey, uint64_t, HcStatLess> copy;
        {
          std::lock_guard<std::mutex> lock(g_stat_lock);
          copy.swap(g_stat_counts);
        }
        for (const auto& [key, count] : copy) {
          if (count >= 50)
            std::fprintf(stderr, "[phx] HCCNT tid=%d %s %llu\n", key.tid, key.name.c_str(),
                         (unsigned long long)count);
        }
      }
    }).detach();
  }
  std::lock_guard<std::mutex> lock(g_stat_lock);
  g_stat_counts[{tid, name}] += 1;
}

}  // namespace

void RegisterHostFn(const std::string& name, HostFn fn) {
  std::lock_guard<std::mutex> lock(g_lock);
  g_fns[name] = fn;
}

HostFn FindHostFn(const std::string& name) {
  std::lock_guard<std::mutex> lock(g_lock);
  auto it = g_fns.find(name);
  return it == g_fns.end() ? nullptr : it->second;
}

// ---------------------------------------------------------------------------
// Core host functions.

namespace {

void HostLogWrite(uint64_t* x, Vec128*) {
  const char* msg = reinterpret_cast<const char*>(x[0]);
  if (msg) std::fputs(msg, stderr);
  std::fputc('\n', stderr);
  x[0] = 0;
}

// The guest asks for the current level so it can drop suppressed lines BEFORE
// formatting them.  Returning it from here (rather than pushing it into the
// guest's environment) is what lets the overlay change it at runtime without a
// restart -- the one thing a user needs when a session is already struggling.
void HostLogLevel(uint64_t* x, Vec128*) {
  x[0] = static_cast<uint64_t>(GetConfig().log_level);
}

void HostLogVWrite(uint64_t* x, Vec128*) {
  const char* fmt = reinterpret_cast<const char*>(x[0]);
  if (!fmt) return;
  std::fprintf(stderr, fmt, (unsigned long long)x[1], (unsigned long long)x[2],
               (unsigned long long)x[3], (unsigned long long)x[4]);
  x[0] = 0;
}

void HostAbort(uint64_t* x, Vec128*) {
  const char* why = reinterpret_cast<const char*>(x[0]);
  std::fprintf(stderr, "[phx] guest abort: %s\n", why ? why : "(null)");
  std::fflush(nullptr);
  std::abort();
}

void HostGetenv(uint64_t* x, Vec128*) {
  const char* name = reinterpret_cast<const char*>(x[0]);
  char* buf = reinterpret_cast<char*>(x[1]);
  uint64_t cap = x[2];
  const char* value = name ? std::getenv(name) : nullptr;
  if (!value || !buf || cap == 0) {
    x[0] = static_cast<uint64_t>(-1);
    return;
  }
  size_t n = std::strlen(value);
  if (n + 1 > cap) n = cap - 1;
  std::memcpy(buf, value, n);
  buf[n] = '\0';
  x[0] = n;
}

// Native-bridge hooks used by teto's guest bionic (see exec.cpp).
void HostNbGetHostPthread(uint64_t* x, Vec128*) { x[0] = reinterpret_cast<uint64_t>(pthread_self()); }

void HostNbConfigStaticTls(uint64_t* x, Vec128*) {
  const uint64_t cfg = x[0];
  if (!cfg) {
    x[0] = static_cast<uint64_t>(-EINVAL);
    return;
  }
  const uint64_t* w = reinterpret_cast<const uint64_t*>(cfg);
  const uint64_t size = w[0];
  const uint64_t off_tp = w[1];
  const uint64_t block = w[2];
  const int32_t slot_tid = reinterpret_cast<const int32_t*>(w)[6];
  const int32_t slot_btls = reinterpret_cast<const int32_t*>(w)[7];
  std::fprintf(stderr, "[phx] nb: enter config_static_tls\n");
  GuestThread* t = CurrentThread();
  std::fprintf(stderr, "[phx] nb: thread=%p\n", (void*)t);
  const uint64_t tp = block + off_tp;
  uint64_t* words = reinterpret_cast<uint64_t*>(tp);
  if (slot_tid > 0 && slot_tid < 8) words[slot_tid] = words[1];
  if (slot_btls < 0 && slot_btls > -8) words[slot_btls] = reinterpret_cast<uint64_t>(t);
  t->cpu.tpidr = tp;
  std::fprintf(stderr, "[phx] nb: static TLS size=%llu off_tp=%#llx block=%#llx tp=%#llx slots(%d,%d)\n",
               (unsigned long long)size, (unsigned long long)off_tp, (unsigned long long)block,
               (unsigned long long)tp, slot_tid, slot_btls);
  x[0] = 0;
}

}  // namespace

// Platform groups register themselves; the weak declarations keep the host
// buildable while a group is still a stub.
__attribute__((weak)) void RegisterWindowHostFns();
__attribute__((weak)) void RegisterGlHostFns();
__attribute__((weak)) void RegisterAudioHostFns();
__attribute__((weak)) void RegisterInputHostFns();
__attribute__((weak)) void RegisterClockHostFns();
// TapTap SDK bridge (host/src/tapsdk.cpp).  Deliberately NOT weak: a weak
// reference does not pull the object out of libphx_core.a, so the linker
// dropped tapsdk.cpp.o entirely and phx.sdk.request / phx.sdk.poll were never
// registered -- the guest's pump then had nothing to call.  This group is
// always present in this tree.
void RegisterSdkHostFns();

// Guest name resolution.  Declared STRONG on purpose: a weak reference does not
// pull an object out of a static archive, so the linker would silently drop
// net_dns.cpp.o and every guest getaddrinfo would keep failing.
void RegisterNetHostFns();
  // Host identity (language, device model, manufacturer).  STRONG for the same
  // reason as RegisterNetHostFns above: identity.cpp.o must not be dropped by
  // the archive linker, or the guest silently keeps its spoofed phone values.
  void RegisterIdentityHostFns();

void RegisterPlatformHostFns() {
  static bool once = false;
  if (once) return;
  once = true;
  RegisterHostFn("phx.log.write", HostLogWrite);
  RegisterHostFn("phx.log.vwrite", HostLogVWrite);
  RegisterHostFn("phx.log.level", HostLogLevel);
  RegisterHostFn("phx.abort", HostAbort);
  RegisterHostFn("phx.getenv", HostGetenv);
  RegisterHostFn("phx.nb.get_host_pthread", HostNbGetHostPthread);
  RegisterHostFn("phx.nb.config_static_tls", HostNbConfigStaticTls);
  if (RegisterWindowHostFns) RegisterWindowHostFns();
  if (RegisterGlHostFns) RegisterGlHostFns();
  if (RegisterAudioHostFns) RegisterAudioHostFns();
  if (RegisterInputHostFns) RegisterInputHostFns();
  if (RegisterClockHostFns) RegisterClockHostFns();
  RegisterSdkHostFns();
  RegisterNetHostFns();
  RegisterIdentityHostFns();
}

bool InvokeHostFn(GuestThread& thread, uint64_t name_addr) {
  if (name_addr == 0) return false;
  const char* name = reinterpret_cast<const char*>(name_addr);
  // Bounded scan so a corrupt pointer cannot walk off the arena.
  char buf[256];
  size_t n = 0;
  for (; n + 1 < sizeof(buf); ++n) {
    char c = name[n];
    if (c == '\0') break;
    buf[n] = c;
  }
  buf[n] = '\0';
  if (n + 1 >= sizeof(buf)) return false;

  StatsBump(thread.tid, buf);
  HostFn fn = FindHostFn(buf);
  if (!fn) {
    std::fprintf(stderr, "[phx] unknown hostcall '%s' (pc=0x%llx)\n", buf,
                 (unsigned long long)thread.cpu.pc);
    return false;
  }
  uint64_t x[8];
  Vec128 v[8];
  for (int i = 0; i < 8; ++i) {
    x[i] = thread.cpu.x[i];
    v[i] = thread.cpu.v[i];
  }
  fn(x, v);
  for (int i = 0; i < 8; ++i) {
    thread.cpu.x[i] = x[i];
    thread.cpu.v[i] = v[i];
  }
  return true;
}

}  // namespace phx
