// Guest thread execution loop: runs one Engine until the guest stops, then
// services syscalls / hostcalls / faults and resumes.
#include "phx/cpu.h"

#include <cstdio>
#include <fstream>
#include <dlfcn.h>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <pthread.h>
#include <unistd.h>
#include <mutex>
#include <unordered_map>
#include <thread>
#include <chrono>

#include "phx/hostcall.h"
#include "phx/runtime.h"
#include "guest_describe.h"


namespace {
// Diagnostic watchdog: if a guest thread has not advanced for a while, print
// where it is stuck.  Guest hangs are otherwise almost invisible because the
// engine simply blocks inside Run().
struct WatchEntry {
  uint64_t pc = 0, lr = 0, fp = 0;
  uint64_t stamp = 0;
  char name[64] = {0};
  int tid = 0;
  uint64_t iters = 0;
  // Set while the thread is parked inside BlockUntil(); the watchdog can read it
  // even though WatchUpdate() only runs between engine slices, which is exactly
  // the state a hung thread is never in.
  phx::GuestThread* thread = nullptr;
};
std::mutex g_watch_lock;
std::unordered_map<int, std::unordered_map<uint64_t, uint64_t>> g_sys_count;
void SysCount(int tid, uint64_t nr) {
  if (!std::getenv("PHX_SYSSTATS")) return;
  std::lock_guard<std::mutex> lock(g_watch_lock);
  ++g_sys_count[tid][nr];
}
std::unordered_map<void*, WatchEntry> g_watch;
bool g_watch_started = false;

uint64_t NowSteadyNs() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}

void WatchdogMain() {
  for (;;) {
    std::this_thread::sleep_for(std::chrono::seconds(5));
    std::lock_guard<std::mutex> lock(g_watch_lock);
    const uint64_t now = NowSteadyNs();
    if (std::getenv("PHX_DUMPMAPS")) {
      std::ifstream m("/proc/self/maps"); std::string l; int n=0;
      while (std::getline(m,l) && n<400) {
        const char* want = std::getenv("PHX_DUMPMAPS_FILTER");
        const bool hit = want ? l.find(want) != std::string::npos
                              : (l.find("2ffe6")!=std::string::npos || l.find("2ffe5")!=std::string::npos ||
                                 l.find("2ffe7")!=std::string::npos);
        if (hit) { std::fprintf(stderr,"[map] %s\n", l.c_str()); ++n; }
      }
    }
    // PHX_DUMP_GC: read the Boehm GC globals out of libil2cpp's .bss.  The
    // library's first LOAD segment has p_vaddr 0 and a distinctive size, so its
    // mapping base is the module base; the addresses below are the file's own
    // offsets for GC_stop_count / GC_world_is_stopped / GC_suspend_ack_sem.
    if (std::getenv("PHX_DUMP_GC")) {
      std::ifstream m("/proc/self/maps");
      std::string l;
      while (std::getline(m, l)) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (std::sscanf(l.c_str(), "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
        if (hi - lo != 0x1944000ull) continue;
        auto& sp = phx::AddressSpace::Get();
        auto read64 = [&](uint64_t addr) -> unsigned long long {
          unsigned long long v = 0;
          if (!sp.AnyMapped(addr, 8)) return ~0ull;
          std::memcpy(&v, reinterpret_cast<const void*>(addr), 8);
          return v;
        };
        const unsigned long long stop_count = read64(lo + 0x469bf70);
        const unsigned long long world_stopped = read64(lo + 0x469bf78);
        // pthread sem_t: [0]=count, [1]=lock, [2]=padding
        const unsigned long long sem_count = read64(lo + 0x469bf80);
        const unsigned long long sem_lock = read64(lo + 0x469bf88);
        std::fprintf(stderr,
                     "[phx] GCLIB base=0x%llx stop_count=%llu world_stopped=%llu "
                     "ack_sem_count=%llu ack_sem_lock=%llu\n",
                     lo, stop_count, world_stopped, sem_count, sem_lock);
        break;
      }
    }
    if (!g_sys_count.empty()) {
      for (auto& [tid, m] : g_sys_count) {
        std::vector<std::pair<uint64_t,uint64_t>> v(m.begin(), m.end());
        std::sort(v.begin(), v.end(), [](auto&a, auto&b){return a.second>b.second;});
        std::fprintf(stderr, "[phx] SYSCNT tid=%d:", tid);
        for (size_t i=0;i<v.size() && i<8;i++) std::fprintf(stderr, " nr%llu=%llu", (unsigned long long)v[i].first, (unsigned long long)v[i].second);
        std::fprintf(stderr, "\n");
      }
      g_sys_count.clear();
    }
    for (auto& [key, e] : g_watch) {
      static uint64_t last_report = 0;
      (void)last_report;
      if (now - e.stamp < 10ull * 1000000000ull) {
        unsigned char bytes[8] = {0};
        if (phx::AddressSpace::Get().AnyMapped(e.pc, 8))
          std::memcpy(bytes, reinterpret_cast<const void*>(e.pc), 8);
        const char* blocked = e.thread ? e.thread->blocked_in.load(std::memory_order_relaxed) : nullptr;
        const unsigned long long sm = e.thread ? (unsigned long long)e.thread->sigmask : 0ull;
        const unsigned long long pd = e.thread ? (unsigned long long)e.thread->pending.load(std::memory_order_relaxed) : 0ull;
        std::fprintf(stderr, "[phx] HB %s tid=%d pc=0x%llx [%s] iters=%llu sigmask=0x%llx pending=0x%llx%s%s bytes=%02x%02x%02x%02x %02x%02x%02x%02x\n",
                     e.name, e.tid, (unsigned long long)e.pc, DescribeGuestAddress(e.pc).c_str(),
                     (unsigned long long)e.iters, sm, pd, blocked ? " blocked_in=" : "", blocked ? blocked : "",
                     bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5],
                     bytes[6], bytes[7]);
        if (std::getenv("PHX_DUMPFRAMES") && std::string(e.name) == "UnityMain") {
          uint64_t fp = e.fp; auto& sp2 = phx::AddressSpace::Get();
          for (int d = 0; d < 14 && fp; ++d) {
            if (!sp2.AnyMapped(fp, 16)) break;
            uint64_t frame[2]; std::memcpy(frame, reinterpret_cast<const void*>(fp), sizeof frame);
            std::fprintf(stderr, "[phx]   uframe %d pc=0x%llx\n", d, (unsigned long long)frame[1]);
            if (frame[0] <= fp) break; fp = frame[0];
          }
        }
        continue;
      }
      const char* blocked_stuck = e.thread ? e.thread->blocked_in.load(std::memory_order_relaxed) : nullptr;
      const unsigned long long sm2 = e.thread ? (unsigned long long)e.thread->sigmask : 0ull;
      const unsigned long long pd2 = e.thread ? (unsigned long long)e.thread->pending.load(std::memory_order_relaxed) : 0ull;
      std::fprintf(stderr, "[phx] WATCHDOG %s tid=%d stuck pc=0x%llx lr=0x%llx sigmask=0x%llx pending=0x%llx%s%s\n",
                   e.name, e.tid, (unsigned long long)e.pc, (unsigned long long)e.lr, sm2, pd2,
                   blocked_stuck ? " blocked_in=" : "", blocked_stuck ? blocked_stuck : "");
      uint64_t fp = e.fp;
      auto& sp = phx::AddressSpace::Get();
      for (int depth = 0; depth < 12 && fp; ++depth) {
        if (!sp.AnyMapped(fp, 16)) break;
        uint64_t frame[2];
        std::memcpy(frame, reinterpret_cast<const void*>(fp), sizeof frame);
        std::fprintf(stderr, "[phx]   frame %d fp=0x%llx lr/pc=0x%llx\n", depth,
                     (unsigned long long)fp, (unsigned long long)frame[1]);
        if (frame[0] <= fp) break;
        fp = frame[0];
      }
    }
  }
}

void WatchUpdate(phx::GuestThread& thread) {
  {
    std::lock_guard<std::mutex> lock(g_watch_lock);
    WatchEntry& e = g_watch[&thread];
    e.pc = thread.cpu.pc;
    e.lr = thread.cpu.x[30];
    e.fp = thread.cpu.x[29];
    e.stamp = NowSteadyNs();
    e.tid = thread.tid;
    e.thread = &thread;
    ++e.iters;
    std::snprintf(e.name, sizeof e.name, "%s", thread.name.c_str());
    if (!g_watch_started) {
      g_watch_started = true;
      std::thread(WatchdogMain).detach();
    }
  }
}
}  // namespace

namespace phx {
namespace {

thread_local std::unique_ptr<Engine> g_thread_engine;
thread_local Engine* g_thread_engine_raw = nullptr;

}  // namespace

Engine* CurrentEngine() { return g_thread_engine_raw; }

Engine* CreateEngineForThread(GuestThread& thread) {
  const char* sel = std::getenv("PHX_ENGINE");
  std::unique_ptr<Engine> engine;
#if defined(PHX_HAS_DIGITALIS)
  if (!sel || !std::strcmp(sel, "digitalis") || !std::strcmp(sel, "auto")) {
    engine = CreateDigitalisEngine(thread);
  }
#endif
#if defined(PHX_HAS_DYNARMIC)
  if (!engine && (!sel || std::strcmp(sel, "digitalis") != 0)) {
    engine = CreateDynarmicEngine(thread);
  }
#endif
  if (!engine) {
    std::fprintf(stderr, "[phx] no CPU engine available (PHX_ENGINE=%s)\n", sel ? sel : "auto");
    std::abort();
  }
  g_thread_engine = std::move(engine);
  g_thread_engine_raw = g_thread_engine.get();
  return g_thread_engine_raw;
}

int RunGuestThread(GuestThread& thread) {
  Engine* engine = CreateEngineForThread(thread);
  bool first = true;
  for (;;) {
    if (!first) DeliverPendingSignals(thread);
    first = false;
    // A queued signal wakes blocked syscalls through GuestThread::Interrupt();
    // that latch must be reset before re-entering the engine, or every
    // subsequent blocking syscall returns -EINTR forever (rt_sigsuspend spin).
    thread.ClearInterrupt();
    engine->ClearInterrupt();

    WatchUpdate(thread);
    EngineResult result = engine->Run(thread, /*block_budget=*/20000);
    switch (result.reason) {
      case Stop::Yield:
        break;

      case Stop::Svc: {
        // The engine leaves PC on the SVC instruction.
        uint64_t next_pc = thread.cpu.pc + 4;
        if (result.immediate == 0) {
          uint64_t args[6] = {thread.cpu.x[0], thread.cpu.x[1], thread.cpu.x[2],
                              thread.cpu.x[3], thread.cpu.x[4], thread.cpu.x[5]};
          int64_t ret = HandleSyscall(thread, thread.cpu.x[8], args);
          SysCount((int)thread.tid, thread.cpu.x[8]);
          static int trace_left = -1;
          static int trace_tid = -2;
          if (trace_left < 0) {
            trace_left = std::getenv("PHX_TRACE_SYSCALL") ? 300 : 0;
            if (const char* t = std::getenv("PHX_TRACE_TID")) { trace_tid = std::atoi(t); trace_left = std::getenv("PHX_TRACE_SYSCALL") ? 400 : 0; }
          }
          if (trace_left > 0 && (trace_tid == -2 || trace_tid == (int)thread.tid)) {
            --trace_left;
            std::fprintf(stderr, "[sys] tid=%d pc=%llx lr=%llx nr=%llu a0=%llx a1=%llx a2=%llx -> %lld\n",
                         (int)thread.tid, (unsigned long long)(thread.cpu.pc), (unsigned long long)thread.cpu.x[30], (unsigned long long)thread.cpu.x[8], (unsigned long long)args[0],
                         (unsigned long long)args[1], (unsigned long long)args[2], (long long)ret);
          }
          thread.cpu.pc = next_pc;
          thread.cpu.x[0] = static_cast<uint64_t>(ret);
        } else if (result.immediate == 3) {
          thread.cpu.pc = next_pc;
          InvokeHostFn(thread, thread.cpu.x[17]);
        } else {
          std::fprintf(stderr, "[phx] unsupported SVC #%u at pc=0x%llx\n", result.immediate,
                       (unsigned long long)thread.cpu.pc);
          GuestThreadExit(thread, 132);
        }
        break;
      }

      case Stop::MemoryFault: {
        if (std::getenv("PHX_TRACE_FAULT")) {
          static int fl = 200;
          if (fl-- > 0)
            std::fprintf(stderr, "[phx] fault addr=0x%llx pc=0x%llx tid=%d sp=0x%llx\n",
                         (unsigned long long)result.address, (unsigned long long)thread.cpu.pc,
                         (int)thread.tid, (unsigned long long)thread.cpu.sp);
        }
        if (AddressSpace::Get().HandleFault(result.address, /*write=*/true, /*execute=*/false)) {
          continue;  // retry the faulting instruction
        }
        // Not a lazy-commit fault: reflect a real SIGSEGV into the guest.
        if (std::getenv("PHX_MAPS")) {
          std::ifstream m("/proc/self/maps");
          std::string l;
          while (std::getline(m, l)) {
            if (l.find(" r-xp ") != std::string::npos || l.find(" rwxp ") != std::string::npos)
              std::fprintf(stderr, "[maps] %s\n", l.c_str());
          }
        }
        const std::string where = DescribeGuestAddress(thread.cpu.pc);
        if (std::getenv("PHX_BYTES")) {
          const unsigned char *b = reinterpret_cast<const unsigned char *>(thread.cpu.pc);
          std::fprintf(stderr, "[bytes]");
          for (int i = 0; i < 32; ++i) std::fprintf(stderr, " %02x", b[i]);
          std::fprintf(stderr, "\n");
        }
        std::fprintf(stderr, "[phx] guest SIGSEGV at 0x%llx (pc=0x%llx [%s], tid=%d) x0=0x%llx x1=0x%llx lr=0x%llx tp=0x%llx\n",
                     (unsigned long long)result.address, (unsigned long long)thread.cpu.pc, where.c_str(),
                     thread.tid, (unsigned long long)thread.cpu.x[0], (unsigned long long)thread.cpu.x[1],
                     (unsigned long long)thread.cpu.x[30], (unsigned long long)thread.cpu.tpidr);
        if (std::getenv("PHX_FULL_REGS")) {
          for (int i = 0; i < 31; ++i)
            std::fprintf(stderr, "[phx]   x%d=%016llx\n", i, (unsigned long long)thread.cpu.x[i]);
          std::fprintf(stderr, "[phx]   sp=%016llx pc=%016llx\n",
                       (unsigned long long)thread.cpu.sp, (unsigned long long)thread.cpu.pc);
        }
        {
          uint64_t fp = thread.cpu.x[29];
          auto& sp = phx::AddressSpace::Get();
          for (int depth = 0; depth < 20 && fp; ++depth) {
            if (!sp.AnyMapped(fp, 16)) break;
            uint64_t frame[2];
            std::memcpy(frame, reinterpret_cast<const void*>(fp), sizeof frame);
            std::fprintf(stderr, "[phx]   frame %d fp=%016llx lr/pc=%016llx\n", depth,
                         (unsigned long long)fp, (unsigned long long)frame[1]);
            if (frame[0] <= fp) break;
            fp = frame[0];
          }
        }
        GuestThreadExit(thread, 139);
      }

      case Stop::Undefined:
        std::fprintf(stderr, "[phx] undefined instruction at pc=0x%llx (tid=%d)\n",
                     (unsigned long long)thread.cpu.pc, thread.tid);
        GuestThreadExit(thread, 132);
        break;

      case Stop::Breakpoint:
        std::fprintf(stderr, "[phx] breakpoint at pc=0x%llx (tid=%d)\n",
                     (unsigned long long)thread.cpu.pc, thread.tid);
        GuestThreadExit(thread, 133);
        break;
    }
  }
}

void GuestThreadExit(GuestThread& thread, int code) {
  std::fflush(nullptr);
  Process::Get().RemoveThread(thread.tid);
  if (thread.tid == 1000 || thread.name == "main") {
    _exit(code);
  }
  pthread_exit(reinterpret_cast<void*>(static_cast<intptr_t>(code)));
}

}  // namespace phx
