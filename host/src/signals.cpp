// Guest signals: delivery, handlers, the arm64 sigframe, and host faults.
//
// The guest is an arm64 process, so its signal ABI is the arm64 one: a handler
// is entered with the kernel's rt_sigframe on the stack (siginfo + ucontext),
// x0 = signal number, x1 = &siginfo, x2 = &ucontext, x30 = restorer, and it
// leaves through rt_sigreturn, which the restorer issues as `mov x8, #139;
// svc #0`.
//
// Two sources feed deliveries:
//
//   * kill/tgkill/raise   - queued on the target GuestThread (pending bit +
//                           siginfo queue) and checked when the thread is about
//                           to return to guest code (cpu.cpp calls
//                           DeliverPendingSignals() at the top of its loop, and
//                           blocking syscalls check SignalReady()).
//   * host faults         - SIGSEGV/SIGBUS in the engine or in host code that
//                           touches guest memory.  AddressSpace::Get().
//                           HandleFault() gets first refusal (a lazy file page),
//                           and only a fault it cannot satisfy becomes a guest
//                           SIGSEGV.
//
// The frame layout is the kernel's, not bionic's: rt_sigframe starts with the
// siginfo (128 bytes) and its ucontext keeps the kernel's 8-byte sigset_t plus
// the 120 bytes of glibc padding, which puts uc_mcontext at 176 and the
// sigcontext's 4 KiB FP/SIMD area (a fpsimd_context record) at 288.

#include "sys_internal.h"

#include "phx/cpu.h"

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <execinfo.h>
#include <cstdlib>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace phx {
namespace {

using namespace phx::abi;

// ---------------------------------------------------------------------------
// rt_sigframe layout (arch/arm64/include/uapi/asm/sigcontext.h, ucontext.h)

constexpr uint64_t kUcOffset = 128;      // sizeof(siginfo)
constexpr uint64_t kUcFlags = 0;
constexpr uint64_t kUcLink = 8;
constexpr uint64_t kUcStack = 16;        // stack_t {ss_sp, ss_flags, ss_size}
constexpr uint64_t kUcSigmask = 40;
constexpr uint64_t kUcMcontext = 176;    // 16-byte aligned after the 1024-bit set
constexpr uint64_t kScFaultAddress = 0;
constexpr uint64_t kScRegs = 8;          // x0..x30
constexpr uint64_t kScSp = 256;
constexpr uint64_t kScPc = 264;
constexpr uint64_t kScPstate = 272;
constexpr uint64_t kScReserved = 288;    // struct fpsimd_context, then free space
constexpr uint32_t kFpsimdMagic = 0x46508001;
constexpr uint64_t kFpsimdSize = 528;
constexpr uint64_t kFrameSize = kUcOffset + kUcMcontext + kScReserved + 4096;  // 4688
constexpr uint64_t kFrameTotal = ((kFrameSize + 15) & ~15ull) + 16;

constexpr uint32_t kFrameMagic = 0x53494746u;  // "SIGF", guards the record below

uint64_t SigBit(int signal) { return signal >= 1 && signal <= 64 ? (1ull << (signal - 1)) : 0; }

// Signals whose default action is to be ignored.
bool IgnoredByDefault(int signal) {
  switch (signal) {
    case SIGCHLD_:
    case SIGURG_:
    case SIGWINCH_:
    case SIGCONT_:
      return true;
    default:
      return false;
  }
}

const char* SignalName(int signal) {
  switch (signal) {
    case SIGSEGV_: return "SIGSEGV";
    case SIGBUS_: return "SIGBUS";
    case SIGILL_: return "SIGILL";
    case SIGFPE_: return "SIGFPE";
    case SIGTRAP_: return "SIGTRAP";
    case SIGABRT_: return "SIGABRT";
    case SIGPIPE_: return "SIGPIPE";
    case SIGKILL_: return "SIGKILL";
    case SIGTERM_: return "SIGTERM";
    case SIGINT_: return "SIGINT";
    default: return "signal";
  }
}

void DumpRegisters(GuestThread& thread) {
  std::fprintf(stderr, "[phx] guest %s: register dump (tid %d)\n", thread.name.c_str(), thread.tid);
  for (int i = 0; i < 31; i += 4) {
    std::fprintf(stderr, "  x%-2d %016llx  x%-2d %016llx  x%-2d %016llx  x%-2d %016llx\n", i,
                 (unsigned long long)thread.cpu.x[i], i + 1, (unsigned long long)thread.cpu.x[i + 1], i + 2,
                 (unsigned long long)thread.cpu.x[i + 2], i + 3, (unsigned long long)thread.cpu.x[i + 3]);
  }
  std::fprintf(stderr, "  sp  %016llx  pc   %016llx  pstate %016llx\n",
               (unsigned long long)thread.cpu.sp, (unsigned long long)thread.cpu.pc,
               (unsigned long long)thread.cpu.pstate);
  // Walk the guest frame-pointer chain: on AArch64 x29 points at {fp, lr} pairs.
  // Only addresses inside mapped guest memory are followed, so a corrupt chain
  // stops immediately instead of faulting the dumper.
  uint64_t fp = thread.cpu.x[29];
  for (int depth = 0; depth < 16 && fp; ++depth) {
    auto& space = AddressSpace::Get();
    if (!space.AnyMapped(fp, 16)) break;
    uint64_t frame[2];
    std::memcpy(frame, reinterpret_cast<const void*>(fp), sizeof frame);
    std::fprintf(stderr, "[phx]   frame %d fp=%016llx lr/pc=%016llx\n", depth,
                 (unsigned long long)fp, (unsigned long long)frame[1]);
    if (frame[0] <= fp) break;
    fp = frame[0];
  }
}

// ---------------------------------------------------------------------------
// Process-wide signal table

struct SigEntry {
  ksigaction action{};
  std::deque<ksiginfo> queue;
};

struct AltStack {
  uint64_t sp = 0;
  uint64_t size = 0;
  int32_t flags = SS_DISABLE_;
  bool active = false;
};
thread_local AltStack g_thread_altstack;
// cpu.cpp overwrites cpu.pc and cpu.x[0] after every syscall, which would
// clobber the context rt_sigreturn just restored. Stash the restored PC/X0
// here and re-apply them from DeliverPendingSignals, which runs at the top of
// the very next RunGuestThread iteration.
thread_local bool g_pending_resume = false;
thread_local uint64_t g_resume_pc = 0;
thread_local uint64_t g_resume_x0 = 0;

struct SignalTable {
  std::mutex lock;
  SigEntry entries[NSIG_];
  uint64_t trampoline = 0;
  bool initialized = false;
};

SignalTable& Table() {
  static SignalTable table;
  return table;
}

// The guest's alternate signal stack as set by sigaltstack(2).
bool OnAltStack(const AltStack& stack, uint64_t sp) {
  return stack.active && sp >= stack.sp && sp < stack.sp + stack.size;
}

// The handler for a signal, resolving SIG_DFL/SIG_IGN.
uint64_t HandlerFor(int signal) {
  if (signal < 1 || signal >= NSIG_) return SIG_DFL_;
  std::lock_guard<std::mutex> held(Table().lock);
  return Table().entries[signal].action.handler;
}

// ---------------------------------------------------------------------------
// The sigreturn trampoline: `mov x8, #139; svc #0`, in its own executable page.

uint64_t BuildTrampoline() {
  // The trampoline must live inside the guest arena: the engine fetches it as
  // guest code and has no translation for host addresses.
  auto page = static_cast<uint64_t>(AddressSpace::Get().Mmap(
      0, 4096, PROT_READ_ | PROT_WRITE_ | PROT_EXEC_, MAP_PRIVATE_ | MAP_ANONYMOUS_, nullptr, 0));
  if (static_cast<int64_t>(page) < 0) return 0;
  auto* words = reinterpret_cast<uint32_t*>(page);
  // A page full of the pair, so a handler that returns one instruction late
  // still lands on a `svc #0` with x8 = 139 rather than random bytes.
  for (int i = 0; i + 1 < 1024; i += 2) {
    words[i] = 0xd2801168u;    // mov x8, #0x8b (139)
    words[i + 1] = 0xd4000001u;  // svc #0
  }
  AddressSpace::Get().Mprotect(page, 4096, PROT_READ_ | PROT_EXEC_);
  AddressSpace::Get().NameRange(page, 4096, "[sigreturn trampoline]");
  return page;
}

}  // namespace

void SetPendingResume(uint64_t pc, uint64_t x0) {
  g_pending_resume = true;
  g_resume_pc = pc;
  g_resume_x0 = x0;
}

uint64_t SigreturnTrampoline() {
  std::lock_guard<std::mutex> held(Table().lock);
  if (!Table().trampoline) Table().trampoline = BuildTrampoline();
  return Table().trampoline;
}

namespace {

// ---------------------------------------------------------------------------
// Frame construction

// Pushes an rt_sigframe and points the thread at `handler`.
void PushFrame(GuestThread& thread, int signal, const ksiginfo& info, uint64_t handler, uint64_t restorer,
               uint64_t action_flags, uint64_t action_mask) {
  const AltStack& alt = g_thread_altstack;
  uint64_t sp = thread.cpu.sp;
  const bool was_on_alt = OnAltStack(alt, sp);
  if (::getenv("PHX_DBG_SIG")) {
    std::fprintf(stderr, "[dbg] push frame sig=%d sp=0x%llx handler=0x%llx restorer=0x%llx tramp=0x%llx\n",
                 signal, (unsigned long long)sp, (unsigned long long)handler,
                 (unsigned long long)restorer, (unsigned long long)SigreturnTrampoline());
  }
  if ((action_flags & SA_ONSTACK_) && alt.active && !was_on_alt && alt.size &&
      !::getenv("PHX_NO_ALTSTACK")) {
    sp = alt.sp + alt.size;
  }
  const uint64_t frame = (sp - kFrameTotal) & ~15ull;
  if (!vmm::Check(frame, kFrameSize, PROT_READ_ | PROT_WRITE_)) {
    std::fprintf(stderr, "[phx] guest %s: cannot push a signal frame for %s (sp=0x%llx)\n",
                 thread.name.c_str(), SignalName(signal), (unsigned long long)thread.cpu.sp);
    return;
  }

  uint8_t buffer[kFrameSize];
  std::memset(buffer, 0, sizeof buffer);
  auto* base = buffer;
  // siginfo
  std::memcpy(base, &info, sizeof(ksiginfo));
  // ucontext
  const uint64_t uc = kUcOffset;
  auto put64 = [&](uint64_t offset, uint64_t value) {
    std::memcpy(base + offset, &value, sizeof value);
  };
  put64(uc + kUcFlags, 0);
  put64(uc + kUcLink, 0);
  // uc_stack describes the alternate stack the handler is *not* currently on.
  kstack_t stack{};
  stack.ss_sp = alt.active ? alt.sp : 0;
  stack.ss_size = alt.active ? alt.size : 0;
  stack.ss_flags = (alt.active && was_on_alt) ? SS_ONSTACK_ : (alt.active ? 0 : SS_DISABLE_);
  std::memcpy(base + uc + kUcStack, &stack, sizeof stack);
  const uint64_t saved_mask = thread.sigmask;
  std::memcpy(base + uc + kUcSigmask, &saved_mask, sizeof saved_mask);
  // sigcontext
  const uint64_t sc = uc + kUcMcontext;
  put64(sc + kScFaultAddress, info.si_code > 0 ? info.fields.fault.addr : 0);
  for (int i = 0; i < 31; ++i) put64(sc + kScRegs + static_cast<uint64_t>(i) * 8, thread.cpu.x[i]);
  put64(sc + kScSp, thread.cpu.sp);
  put64(sc + kScPc, thread.cpu.pc);
  put64(sc + kScPstate, thread.cpu.pstate);
  // fpsimd_context: magic, size, fpsr, fpcr, then the 32 vector registers.
  const uint64_t fp = sc + kScReserved;
  auto put32 = [&](uint64_t offset, uint32_t value) { std::memcpy(base + offset, &value, sizeof value); };
  put32(fp + 0, kFpsimdMagic);
  put32(fp + 4, static_cast<uint32_t>(kFpsimdSize));
  put32(fp + 8, static_cast<uint32_t>(thread.cpu.fpsr));
  put32(fp + 12, static_cast<uint32_t>(thread.cpu.fpcr));
  std::memcpy(base + fp + 16, thread.cpu.v, sizeof thread.cpu.v);

  if (!vmm::GuestWrite(frame, buffer, sizeof buffer)) return;

  // Enter the handler.
  thread.cpu.x[0] = static_cast<uint64_t>(signal);
  thread.cpu.x[1] = frame;
  thread.cpu.x[2] = frame + kUcOffset;
  thread.cpu.x[29] = frame;
  thread.cpu.x[30] = restorer ? restorer : SigreturnTrampoline();
  thread.cpu.sp = frame;
  thread.cpu.pc = handler;
  // The mask in effect inside the handler.
  uint64_t mask = saved_mask | action_mask;
  if (!(action_flags & SA_NODEFER_)) mask |= SigBit(signal);
  mask &= ~(SigBit(SIGKILL_) | SigBit(SIGSTOP_));
  thread.sigmask = mask;
  thread.in_handler.store(true, std::memory_order_relaxed);
}

// The default action: a fatal signal kills the process (128 + signal).
[[noreturn]] void DieOfSignal(GuestThread& thread, int signal, const char* what) {
  std::fprintf(stderr, "[phx] guest %s (%s) killed by %s (tid %d)\n", thread.name.c_str(),
               what ? what : "signal", SignalName(signal), thread.tid);
  DumpRegisters(thread);
  std::fflush(nullptr);
  _exit(128 + signal);
}

}  // namespace

// ---------------------------------------------------------------------------
// Queueing

int64_t SendSignal(GuestThread& target, int signal, const ksiginfo& info) {
  // A signal number of zero is the standard "does this thread exist" probe:
  // it must be accepted and must not queue anything.
  if (signal == 0) return 0;
  if (signal < 1 || signal >= NSIG_) return -EINVAL_;
  if (signal == SIGKILL_) {
    DieOfSignal(target, signal, "kill");
  }
  const uint64_t bit = SigBit(signal);
  const bool realtime = signal >= SIGRTMIN_;
  bool deliver = true;
  {
    std::lock_guard<std::mutex> held(Table().lock);
    SigEntry& entry = Table().entries[signal];
    if (!realtime && (target.pending.load(std::memory_order_relaxed) & bit)) {
      // Standard signals coalesce: one instance is already queued.
      deliver = false;
    } else if (entry.action.handler == SIG_IGN_) {
      deliver = false;
    } else {
      if (entry.queue.size() < 256) entry.queue.push_back(info);
      target.pending.fetch_or(bit, std::memory_order_release);
      std::lock_guard<std::mutex> queued(target.signal_lock);
      target.pending_signals.push_back(signal);
    }
  }
  if (deliver) {
    // Wake the target if it is blocked in a syscall so it can act on the signal.
    target.Interrupt();
  }
  if (std::getenv("PHX_TRACE_SIG")) {
    static long long n = -1;
    if (n < 0) {
      const char* cap = std::getenv("PHX_TRACE_SIG_N");
      n = cap ? std::strtoll(cap, nullptr, 10) : 80;
    }
    if (n-- > 0) {
      GuestThread* self = CurrentThread();
      std::fprintf(stderr, "[phx] send sig=%d from=%d to=%d queued=%d\n", signal,
                   (int)(self ? self->tid : -1), (int)target.tid, (int)deliver);
    }
  }
  return 0;
}

namespace {
const bool g_forceSuspendSig = ::getenv("PHX_FORCE_SUSPEND_SIG") != nullptr;
}

void DeliverPendingSignals(GuestThread& thread) {
  if (g_pending_resume) {
    g_pending_resume = false;
    if (::getenv("PHX_DBG_SIG")) {
      std::fprintf(stderr, "[dbg] resume pc 0x%llx -> 0x%llx x0=%llu\n",
                   (unsigned long long)thread.cpu.pc, (unsigned long long)g_resume_pc,
                   (unsigned long long)g_resume_x0);
    }
    thread.cpu.pc = g_resume_pc;
    thread.cpu.x[0] = g_resume_x0;
  }
  for (;;) {
    uint64_t ready = thread.pending.load(std::memory_order_acquire) & ~thread.sigmask;
    if (!ready && g_forceSuspendSig) {
      // Some il2cpp builds park worker threads with nearly every signal blocked
      // and then rely on the collector signal to make progress.  A mask that
      // contains SIGPWR would strand that thread forever: the bit stays set,
      // the handler never runs, and the stop-the-world never completes.  When
      // PHX_FORCE_SUSPEND_SIG is set we let the collector signals through the
      // mask so the suspension handshake can finish.
      const uint64_t all = thread.pending.load(std::memory_order_acquire);
      ready = all & (SigBit(SIGPWR_) | SigBit(SIGXCPU_));
    }
    if (!ready) return;
    int signal = 0;
    for (int i = 1; i < NSIG_; ++i) {
      if (ready & SigBit(i)) {
        signal = i;
        break;
      }
    }
    if (!signal) return;
    const uint64_t bit = SigBit(signal);
    ksiginfo info{};
    uint64_t handler = SIG_DFL_;
    uint64_t flags = 0;
    uint64_t restorer = 0;
    uint64_t mask = 0;
    {
      std::lock_guard<std::mutex> held(Table().lock);
      SigEntry& entry = Table().entries[signal];
      info = entry.queue.empty() ? ksiginfo{} : entry.queue.front();
      if (!entry.queue.empty()) entry.queue.pop_front();
      handler = entry.action.handler;
      flags = entry.action.flags;
      restorer = entry.action.restorer;
      mask = entry.action.mask;
      // A non-realtime signal coalesces: once this instance has been turned
      // into a frame there is nothing left to remember about it, so the bit must
      // go away unconditionally.  Keeping it set while the *shared* queue still
      // held entries for other threads left every parked thread with a
      // permanently pending SIGPWR, which made il2cpp's suspend loop spin in
      // sigsuspend forever and stalled the stop-the-world handshake.
      if (entry.queue.empty() || signal < SIGRTMIN_) {
        thread.pending.fetch_and(~bit, std::memory_order_release);
      }
    }
    {
      std::lock_guard<std::mutex> held(thread.signal_lock);
      if (!thread.pending_signals.empty()) thread.pending_signals.pop_front();
    }
    if (info.si_signo == 0) {
      info.si_signo = signal;
      info.si_code = SI_USER_;
      info.fields.kill.pid = GuestPid();
      info.fields.kill.uid = GuestUid();
    }
    if (std::getenv("PHX_TRACE_SIG")) {
      static long long n = -1;
      if (n < 0) {
        const char* cap = std::getenv("PHX_TRACE_SIG_N");
        n = cap ? std::strtoll(cap, nullptr, 10) : 80;
      }
      if (n-- > 0) std::fprintf(stderr, "[phx] deliver sig=%d tid=%d pc=0x%llx handler=0x%llx\n",
                                signal, (int)thread.tid, (unsigned long long)thread.cpu.pc,
                                (unsigned long long)handler);
    }
    if (handler == SIG_IGN_) continue;
    if (handler == SIG_DFL_) {
      if (IgnoredByDefault(signal)) continue;
      DieOfSignal(thread, signal, "default action");
    }
    PushFrame(thread, signal, info, handler, restorer, flags, mask);
    return;
  }
}

bool RaiseGuestFault(GuestThread& thread, int signal, int code, uint64_t address) {
  ksiginfo info{};
  info.si_signo = signal;
  info.si_errno = 0;
  info.si_code = code;
  info.fields.fault.addr = address;
  const uint64_t handler = HandlerFor(signal);
  const bool blocked = (thread.sigmask & SigBit(signal)) != 0;
  if (handler == SIG_DFL_ || handler == SIG_IGN_ || blocked) {
    DieOfSignal(thread, signal, address ? "fault" : "fault");
  }
  uint64_t flags = 0;
  uint64_t restorer = 0;
  uint64_t mask = 0;
  {
    std::lock_guard<std::mutex> held(Table().lock);
    const SigEntry& entry = Table().entries[signal];
    flags = entry.action.flags;
    restorer = entry.action.restorer;
    mask = entry.action.mask;
  }
  PushFrame(thread, signal, info, handler, restorer, flags, mask);
  return thread.cpu.pc == handler;
}

// ---------------------------------------------------------------------------
// Host faults

namespace {

GuestThread* FaultingThread() {
  GuestThread* thread = CurrentThread();
  if (thread) return thread;
  // A fault on a host thread that never registered: use the main thread so the
  // guest still sees the signal.
  return Process::Get().FindThread(1000);
}

void HostFaultHandler(int host_signal, siginfo_t* info, void* raw) {
  auto* context = static_cast<ucontext_t*>(raw);
  GuestThread* thread = FaultingThread();
  const uint64_t address = info ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(info->si_addr)) : 0;

  // A lazy page of a large file mapping: satisfying it and returning makes the
  // host retry the instruction, which now succeeds.
  if (AddressSpace::Get().HandleFault(address, /*write=*/true, /*execute=*/false)) return;

  int guest_signal = SIGSEGV_;
  int code = SEGV_MAPERR_;
  switch (host_signal) {
    case SIGBUS: guest_signal = SIGBUS_; code = BUS_ADRALN_; break;
    case SIGILL: guest_signal = SIGILL_; code = ILL_ILLOPC_; break;
    case SIGFPE: guest_signal = SIGFPE_; code = 1; break;
    case SIGTRAP: guest_signal = SIGTRAP_; code = TRAP_BRKPT_; break;
    default: break;
  }
  if (!thread) {
    std::fprintf(stderr, "[phx] host fault (%s) at 0x%llx with no guest thread\n", SignalName(guest_signal),
                 (unsigned long long)address);
    _exit(128 + guest_signal);
  }

  // The fault is not a guest memory access the address space can resolve, so it
  // is either a guest bug or an engine bug.  Report it from the guest's point
  // of view: its pc and registers are the interesting ones.
  std::fprintf(stderr, "[phx] guest %s at 0x%llx (pc=0x%llx, tid=%d tp=0x%llx lr=0x%llx sp=0x%llx)\n",
               SignalName(guest_signal), (unsigned long long)address, (unsigned long long)thread->cpu.pc,
               thread->tid, (unsigned long long)thread->cpu.tpidr, (unsigned long long)thread->cpu.x[30],
               (unsigned long long)thread->cpu.sp);
  if (std::getenv("PHX_FAULT_BT")) {
    void* frames[24];
    int count = ::backtrace(frames, 24);
    std::fprintf(stderr, "[phx] host backtrace (%d frames):\n", count);
    ::backtrace_symbols_fd(frames, count, 2);
  }
  if (!RaiseGuestFault(*thread, guest_signal, code, address)) {
    DumpRegisters(*thread);
  }
  // Returning to the engine is only useful if it notices; mark the thread so
  // the loop can pick the handler up instead of re-entering the fault.
  thread->Interrupt();
  (void)context;
}

void InstallHostHandler(int signal) {
  struct sigaction action {};
  action.sa_sigaction = &HostFaultHandler;
  action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&action.sa_mask);
  ::sigaction(signal, &action, nullptr);
}

}  // namespace

void InstallFaultHandler() {
  {
    std::lock_guard<std::mutex> held(Table().lock);
    if (Table().initialized) return;
    Table().initialized = true;
    for (auto& entry : Table().entries) {
      entry.action.handler = SIG_DFL_;
      entry.action.flags = 0;
      entry.action.restorer = 0;
      entry.action.mask = 0;
    }
  }
  SigreturnTrampoline();
  // A dedicated alternate stack so a guest stack overflow is still reportable.
  static uint8_t alt_storage[64 * 1024];
  stack_t alt{};
  alt.ss_sp = alt_storage;
  alt.ss_size = sizeof alt_storage;
  alt.ss_flags = 0;
  ::sigaltstack(&alt, nullptr);
  for (int signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP}) InstallHostHandler(signal);
  // SIGPIPE is generated by the kernel when a pipe or socket is closed under
  // us; the guest sees it as a guest signal instead of losing the host process.
  struct sigaction ignore {};
  ignore.sa_handler = SIG_IGN;
  ::sigaction(SIGPIPE, &ignore, nullptr);
}

// ---------------------------------------------------------------------------
// Signal syscalls

namespace {

// Reads the guest's 8-byte sigset (arm64 rt_sigset_t) and converts to a mask.
bool ReadMask(uint64_t addr, uint64_t& out) {
  out = 0;
  if (!addr) return true;
  return GuestReadObj(addr, out);
}

bool WriteMask(uint64_t addr, uint64_t mask) {
  if (!addr) return true;
  return GuestWriteObj(addr, mask);
}

int64_t SysSigaction(const uint64_t* a) {
  const int signal = static_cast<int>(a[0]);
  if (signal < 1 || signal >= NSIG_) return -EINVAL_;
  if (signal == SIGKILL_ || signal == SIGSTOP_) return -EINVAL_;
  {
    std::lock_guard<std::mutex> held(Table().lock);
    SigEntry& entry = Table().entries[signal];
    if (a[2]) {
      ksigaction old = entry.action;
      old.mask &= ~(SigBit(SIGKILL_) | SigBit(SIGSTOP_));
      if (!GuestWriteObj(a[2], old)) return -EFAULT_;
    }
    if (a[1]) {
      ksigaction action{};
      if (!GuestReadObj(a[1], action)) return -EFAULT_;
      action.mask &= ~(SigBit(SIGKILL_) | SigBit(SIGSTOP_));
      entry.action = action;
      entry.queue.clear();
    }
  }
  return 0;
}

int64_t SysSigprocmask(GuestThread& thread, const uint64_t* a) {
  const int how = static_cast<int>(a[0]);
  uint64_t set = 0;
  if (!ReadMask(a[1], set)) return -EFAULT_;
  const uint64_t previous = thread.sigmask;
  if (a[1]) {
    switch (how) {
      case SIG_BLOCK_: thread.sigmask |= set; break;
      case SIG_UNBLOCK_: thread.sigmask &= ~set; break;
      case SIG_SETMASK_: thread.sigmask = set; break;
      default: return -EINVAL_;
    }
    thread.sigmask &= ~(SigBit(SIGKILL_) | SigBit(SIGSTOP_));
  }
  if (!WriteMask(a[2], previous)) return -EFAULT_;
  return 0;
}

// Restores the interrupted context from the frame at sp.
int64_t SysSigreturn(GuestThread& thread) {
  const uint64_t frame = thread.cpu.sp;
  uint8_t buffer[kFrameSize];
  if (::getenv("PHX_DBG_SIG")) {
    std::fprintf(stderr, "[dbg] sigreturn frame=0x%llx size=%d read=%d\n",
                 (unsigned long long)frame, kFrameSize,
                 (int)vmm::GuestRead(frame, buffer, sizeof buffer));
  }
  if (!vmm::GuestRead(frame, buffer, sizeof buffer)) return -EFAULT_;
  const auto* base = buffer;
  const uint64_t sc = kUcOffset + kUcMcontext;
  auto get64 = [&](uint64_t offset, uint64_t& value) {
    std::memcpy(&value, base + offset, sizeof value);
  };
  uint64_t signal_mask = 0;
  std::memcpy(&signal_mask, base + kUcOffset + kUcSigmask, sizeof signal_mask);
  kstack_t stack{};
  std::memcpy(&stack, base + kUcOffset + kUcStack, sizeof stack);

  uint64_t pc = 0;
  uint64_t sp = 0;
  uint64_t pstate = 0;
  for (int i = 0; i < 31; ++i) {
    uint64_t value = 0;
    get64(sc + kScRegs + static_cast<uint64_t>(i) * 8, value);
    thread.cpu.x[i] = value;
  }
  get64(sc + kScSp, sp);
  get64(sc + kScPc, pc);
  get64(sc + kScPstate, pstate);
  thread.cpu.sp = sp;
  thread.cpu.pc = pc;
  thread.cpu.pstate = pstate & 0xf0000000ull;
  // FP/SIMD state, if the kernel wrote a fpsimd_context record where we expect
  // one.
  uint32_t magic = 0;
  std::memcpy(&magic, base + sc + kScReserved, sizeof magic);
  if (magic == kFpsimdMagic) {
    const uint64_t fp = sc + kScReserved;
    uint32_t fpsr = 0;
    uint32_t fpcr = 0;
    std::memcpy(&fpsr, base + fp + 8, sizeof fpsr);
    std::memcpy(&fpcr, base + fp + 12, sizeof fpcr);
    thread.cpu.fpsr = fpsr;
    thread.cpu.fpcr = fpcr;
    std::memcpy(thread.cpu.v, base + fp + 16, sizeof thread.cpu.v);
  }
  thread.sigmask = signal_mask & ~(SigBit(SIGKILL_) | SigBit(SIGSTOP_));
  if (stack.ss_flags & SS_DISABLE_) {
    g_thread_altstack.active = false;
    g_thread_altstack.flags = SS_DISABLE_;
  } else if (stack.ss_sp) {
    g_thread_altstack.sp = stack.ss_sp;
    g_thread_altstack.size = stack.ss_size;
    g_thread_altstack.active = true;
    g_thread_altstack.flags = 0;
  }
  thread.in_handler.store(false, std::memory_order_relaxed);
  // cpu.cpp resumes by writing pc = svc_pc + 4 and x0 = the return value, so a
  // whole-context replacement has to target the instruction after the caller's
  // svc (see the note in sys_internal.h).
  // cpu.cpp will clobber pc/x0 with the post-SVC values, so remember the
  // restored ones for DeliverPendingSignals to re-apply one iteration later.
  SetPendingResume(pc, thread.cpu.x[0]);
  thread.cpu.pc = pc - kResumeBias;
  return static_cast<int64_t>(thread.cpu.x[0]);
}

int64_t SysSigaltstack(GuestThread& thread, const uint64_t* a) {
  (void)thread;
  if (a[1]) {
    kstack_t current{};
    current.ss_sp = g_thread_altstack.active ? g_thread_altstack.sp : 0;
    current.ss_size = g_thread_altstack.size;
    current.ss_flags = g_thread_altstack.active ? 0 : SS_DISABLE_;
    if (!GuestWriteObj(a[1], current)) return -EFAULT_;
  }
  if (a[0]) {
    kstack_t wanted{};
    if (!GuestReadObj(a[0], wanted)) return -EFAULT_;
    if (OnAltStack(g_thread_altstack, thread.cpu.sp) && !(wanted.ss_flags & SS_DISABLE_)) return -EPERM_;
    if (wanted.ss_flags & SS_DISABLE_) {
      g_thread_altstack.active = false;
      g_thread_altstack.flags = SS_DISABLE_;
    } else {
      if (wanted.ss_size < 2048) return -ENOMEM_;
      g_thread_altstack.sp = wanted.ss_sp;
      g_thread_altstack.size = wanted.ss_size;
      g_thread_altstack.flags = 0;
      g_thread_altstack.active = true;
    }
  }
  return 0;
}

// kill/tkill/tgkill: resolve the target thread.
int64_t SysSendTo(const uint64_t* a, bool group, bool has_tgid) {
  if (has_tgid) {
    // tgkill(tgid, tid, sig): the *thread* is a[1]; a[0] is the thread group
    // leader.  bionic uses tgkill(getpid(), tid, sig) for pthread_kill(), so
    // using a[0] here would deliver every signal to the main thread.
    GuestThread* target = Process::Get().FindThread(static_cast<int>(a[1]));
    if (!target) return -ESRCH_;
    const int signal = static_cast<int>(a[2]);
    if (signal == 0) return 0;
    ksiginfo info{};
    info.si_signo = signal;
    info.si_code = SI_TKILL_;
    info.fields.kill.pid = GuestPid();
    info.fields.kill.uid = GuestUid();
    return SendSignal(*target, signal, info);
  }
  const int pid = static_cast<int>(a[0]);
  if (pid <= 0) {
    // Signals aimed at the process (or its group) go to the main thread, which
    // then delivers them the way the guest expects.
    GuestThread* main_thread = Process::Get().FindThread(GuestPid());
    if (!main_thread) return -ESRCH_;
    const int signal = static_cast<int>(has_tgid ? a[2] : a[1]);
    ksiginfo info{};
    info.si_signo = signal;
    info.si_code = SI_TKILL_;
    info.fields.kill.pid = GuestPid();
    info.fields.kill.uid = GuestUid();
    return SendSignal(*main_thread, signal, info);
  }
  GuestThread* target = Process::Get().FindThread(pid);
  if (!target) return -ESRCH_;
  const int signal = static_cast<int>(has_tgid ? a[2] : a[1]);
  ksiginfo info{};
  info.si_signo = signal;
  info.si_code = SI_TKILL_;
  info.fields.kill.pid = GuestPid();
  info.fields.kill.uid = GuestUid();
  (void)group;
  return SendSignal(*target, signal, info);
}

}  // namespace

int64_t SysSignals(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled) {
  handled = true;
  switch (nr) {
    case 134:  // rt_sigaction
      return SysSigaction(a);
    case 135:  // rt_sigprocmask
      return SysSigprocmask(thread, a);
    case 136: {  // rt_sigpending
      const uint64_t ready = thread.pending.load(std::memory_order_acquire);
      return WriteMask(a[0], ready) ? 0 : -EFAULT_;
    }
    case 139:  // rt_sigreturn
      return SysSigreturn(thread);
    case 133: {  // rt_sigsuspend
      // POSIX: the caller's mask is replaced by `set` for the duration of the
      // wait, and the call returns EINTR as soon as a signal that is deliverable
      // under `set` is pending.  Never park without a predicate: bionic code
      // (including il2cpp's GC suspend handler) relies on this to be woken by a
      // *different* signal than the one it is currently handling.
      uint64_t set = 0;
      if (!ReadMask(a[0], set)) return -EFAULT_;
      const uint64_t saved = thread.sigmask;
      const uint64_t undeliverable = SigBit(SIGKILL_) | SigBit(SIGSTOP_);
      if (::getenv("PHX_TRACE_SUSPEND")) {
        static std::atomic<long long> budget{-1};
        long long left = budget.load(std::memory_order_relaxed);
        if (left < 0) {
          const char* n = ::getenv("PHX_TRACE_SUSPEND_N");
          left = n ? ::atoll(n) : 4000;
          budget.store(left, std::memory_order_relaxed);
        }
        if (left > 0) {
          budget.store(left - 1, std::memory_order_relaxed);
          std::fprintf(stderr, "[suspend] tid=%d set=0x%llx saved=0x%llx lr=0x%llx sp=0x%llx\n",
                       thread.tid, (unsigned long long)set, (unsigned long long)saved,
                       (unsigned long long)thread.cpu.x[30], (unsigned long long)thread.cpu.sp);
        }
      }
      thread.sigmask = set;
      // Some runtimes (il2cpp's GC suspend handler in particular) call
      // sigsuspend() in a loop and rely on it returning whenever a *different*
      // signal was already consumed by the enclosing handler.  Parking without
      // a timeout turns that into a permanent hang, so bound the wait: waking
      // with EINTR is harmless (the caller re-checks its own condition) while a
      // lost wakeup is fatal.
      const struct timespec now_ts = [] {
        struct timespec ts {};
        ::clock_gettime(CLOCK_MONOTONIC, &ts);
        return ts;
      }();
      const int64_t deadline_ns =
          (int64_t)now_ts.tv_sec * 1000000000LL + now_ts.tv_nsec + 2LL * 1000 * 1000;
      const int64_t verdict = BlockUntil(
          thread,
          [&]() {
            const uint64_t raw = thread.pending.load(std::memory_order_acquire);
            return (raw & ~set & ~undeliverable) != 0;
          },
          deadline_ns, "sigsuspend");
      thread.sigmask = saved;
      return verdict == -EFAULT_ ? verdict : -EINTR_;
    }
    case 137: {  // rt_sigtimedwait
      uint64_t set = 0;
      if (!ReadMask(a[0], set)) return -EFAULT_;
      int64_t deadline = kNoDeadline;
      if (int64_t e = TimeoutDeadline(a[2], /*absolute=*/false, /*realtime=*/false, deadline)) return e;
      const uint64_t saved = thread.sigmask;
      thread.sigmask &= ~set;
      const int64_t verdict = BlockUntil(
          thread,
          [&]() { return (thread.pending.load(std::memory_order_acquire) & set) != 0; }, deadline,
          "sigtimedwait");
      thread.sigmask = saved;
      if (verdict == -ETIMEDOUT_) return -EAGAIN_;
      if (verdict == -EINTR_) return verdict;
      uint64_t ready = thread.pending.load(std::memory_order_acquire) & set;
      for (int i = 1; i < NSIG_ && ready; ++i) {
        if (!(ready & SigBit(i))) continue;
        thread.pending.fetch_and(~SigBit(i), std::memory_order_release);
        ksiginfo info{};
        info.si_signo = i;
        info.si_code = SI_USER_;
        if (a[1] && !GuestWriteObj(a[1], info)) return -EFAULT_;
        return i;
      }
      return -EAGAIN_;
    }
    case 132:  // sigaltstack
      return SysSigaltstack(thread, a);
    case 129:  // kill
      return SysSendTo(a, /*group=*/true, /*has_tgid=*/false);
    case 130:  // tkill
      return SysSendTo(a, /*group=*/false, /*has_tgid=*/false);
    case 131:  // tgkill
      return SysSendTo(a, /*group=*/false, /*has_tgid=*/true);
    case 138: {  // rt_sigqueueinfo
      ksiginfo info{};
      if (!GuestReadObj(a[2], info)) return -EFAULT_;
      const int pid = static_cast<int>(a[0]);
      GuestThread* target = pid <= 0 ? Process::Get().FindThread(GuestPid()) : Process::Get().FindThread(pid);
      if (!target) return -ESRCH_;
      return SendSignal(*target, static_cast<int>(a[1]), info);
    }
    case 240: {  // rt_tgsigqueueinfo
      ksiginfo info{};
      if (!GuestReadObj(a[3], info)) return -EFAULT_;
      const int tid = static_cast<int>(a[1]);
      GuestThread* target = tid <= 0 ? Process::Get().FindThread(GuestPid()) : Process::Get().FindThread(tid);
      if (!target) return -ESRCH_;
      return SendSignal(*target, static_cast<int>(a[2]), info);
    }
    default:
      handled = false;
      return -ENOSYS_;
  }
}

}  // namespace phx
