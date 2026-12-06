// Threads, time and blocking.
//
// One guest thread is one host pthread and one Engine (see docs/DESIGN.md).
// This file owns the pieces every other syscall file depends on: the thread
// registry, interruptible sleeps, futexes and clone(2).
//
// Ported from axrb/direct/src/threads.cpp (Windows: CreateThread with a
// suspended-start trick, WaitForSingleObject based block_until, hand-built
// futex buckets) to POSIX.  What changed: a host pthread starts immediately in
// the child context, blocking is a std::condition_variable on the waiting
// thread, and thread exit runs the same robust-list/clear_child_tid bookkeeping
// after which the pthread leaves through pthread_exit.

#include "sys_internal.h"

#include <pthread.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include "guest_describe.h"
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "phx/cpu.h"
#include "phx/linux_abi_raw.h"

namespace phx {
namespace {

using namespace phx::abi;

// The guest's identity.  Android gives a package its own uid; nothing in the
// system image depends on the exact value, only on it being stable.
constexpr uint32_t kGuestUid = 10123;
constexpr uint32_t kGuestGid = 10123;
constexpr int kGuestCpuCount = 6;
constexpr int kMainTid = 1000;

thread_local GuestThread* g_current = nullptr;

// Threads that removed themselves from the registry: the object must outlive
// the pthread that is still running on it, so it is parked here until exit.
std::mutex& RetiredLock() {
  static std::mutex lock;
  return lock;
}
std::vector<std::unique_ptr<GuestThread>>& Retired() {
  static std::vector<std::unique_ptr<GuestThread>> retired;
  return retired;
}

int64_t ClockNs(clockid_t clock) {
  struct timespec ts {};
  if (::clock_gettime(clock, &ts) != 0) return 0;
  return static_cast<int64_t>(ts.tv_sec) * 1000000000ll + ts.tv_nsec;
}

std::chrono::nanoseconds ToDuration(int64_t ns) { return std::chrono::nanoseconds(ns); }

// Wakes whatever is blocked on `thread`.  Callers must not hold a state lock
// here: the waiting thread runs its predicate while holding wait_lock.
void WakeThread(GuestThread* thread) {
  if (!thread) return;
  {
    // Pairing with the waiter's wait_lock makes the wakeup impossible to miss
    // even if it lands between the predicate check and the sleep.
    std::lock_guard<std::mutex> sync(thread->wait_lock);
  }
  thread->wait_cv.notify_all();
}

// Unlocks one futex word the way the kernel's robust-list exit does.
void UnlockRobustFutex(uint64_t address) {
  uint32_t value = 0;
  if (!GuestRead(address, &value, sizeof value)) return;
  if ((value & FUTEX_TID_MASK_) == 0) return;
  const uint32_t dead = FUTEX_OWNER_DIED_ | FUTEX_WAITERS_;
  GuestWrite(address, &dead, sizeof dead);
  FutexWake(address, 1, 0xffffffffu);
}

}  // namespace

// ---------------------------------------------------------------------------
// Time

int64_t MonotonicNs() { return ClockNs(CLOCK_MONOTONIC); }
int64_t RealtimeNs() { return ClockNs(CLOCK_REALTIME); }

// ---------------------------------------------------------------------------
// GuestThread

void GuestThread::Interrupt() {
  interrupt.store(true);
  WakeThread(this);
}

void GuestThread::ClearInterrupt() { interrupt.store(false); }

// ---------------------------------------------------------------------------
// Blocking

bool SignalReady(GuestThread& thread) {
  const uint64_t pending = thread.pending.load(std::memory_order_acquire);
  if ((pending & ~thread.sigmask) != 0) return true;
  // PHX_FORCE_SUSPEND_SIG: see DeliverPendingSignals().  A thread parked with
  // the collector signal masked must still be woken, otherwise the
  // stop-the-world handshake never completes and the whole process hangs.
  static const bool force = ::getenv("PHX_FORCE_SUSPEND_SIG") != nullptr;
  constexpr uint64_t kCollectorBits = (1ull << (SIGPWR_ - 1)) | (1ull << (SIGXCPU_ - 1));
  return force && (pending & kCollectorBits) != 0;
}

int64_t BlockUntil(GuestThread& thread, const std::function<bool()>& ready, int64_t deadline_ns,
                   const char* why) {
  std::unique_lock<std::mutex> held(thread.wait_lock);
  thread.blocked_in.store(why, std::memory_order_relaxed);
  int64_t verdict = 0;
  for (;;) {
    if (ready()) break;
    if (thread.interrupt.load(std::memory_order_relaxed) || SignalReady(thread)) {
      verdict = -EINTR_;
      break;
    }
    if (deadline_ns == kPollOnly) {
      verdict = -ETIMEDOUT_;
      break;
    }
    if (deadline_ns > 0) {
      const int64_t now = MonotonicNs();
      if (now >= deadline_ns) {
        verdict = -ETIMEDOUT_;
        break;
      }
      thread.wait_cv.wait_for(held, ToDuration(deadline_ns - now));
    } else {
      thread.wait_cv.wait(held);
    }
  }
  thread.blocked_in.store(nullptr, std::memory_order_relaxed);
  return verdict;
}

void WaitQueue::Add(GuestThread* thread) {
  if (!thread) return;
  std::lock_guard<std::mutex> held(lock_);
  for (GuestThread* existing : waiters_)
    if (existing == thread) return;
  waiters_.push_back(thread);
}

void WaitQueue::Remove(GuestThread* thread) {
  std::lock_guard<std::mutex> held(lock_);
  waiters_.erase(std::remove(waiters_.begin(), waiters_.end(), thread), waiters_.end());
}

void WaitQueue::WakeAll() {
  std::vector<GuestThread*> wake;
  {
    std::lock_guard<std::mutex> held(lock_);
    wake.swap(waiters_);
  }
  for (GuestThread* thread : wake) WakeThread(thread);
}

void WaitQueue::WakeOne() {
  GuestThread* one = nullptr;
  {
    std::lock_guard<std::mutex> held(lock_);
    if (waiters_.empty()) return;
    one = waiters_.front();
    waiters_.erase(waiters_.begin());
  }
  WakeThread(one);
}

// ---------------------------------------------------------------------------
// Futexes

namespace {

struct FutexWaiter {
  uint64_t address = 0;
  uint32_t bitset = 0;
  GuestThread* thread = nullptr;
  std::atomic<bool> woken{false};
};

struct FutexBucket {
  std::mutex lock;
  std::vector<FutexWaiter*> waiters;
};

constexpr int kFutexBuckets = 1024;
FutexBucket g_buckets[kFutexBuckets];

FutexBucket& BucketFor(uint64_t address) { return g_buckets[(address >> 2) % kFutexBuckets]; }

int64_t FutexWakeLocked(FutexBucket& bucket, uint64_t address, int count, uint32_t bitset,
                        std::vector<GuestThread*>& wake) {
  int woken = 0;
  for (auto it = bucket.waiters.begin(); it != bucket.waiters.end() && (count == 0 || woken < count);) {
    FutexWaiter* waiter = *it;
    const bool matches = waiter->address == address && (bitset == 0 || (waiter->bitset & bitset) != 0);
    if (!matches) {
      ++it;
      continue;
    }
    waiter->woken.store(true, std::memory_order_release);
    wake.push_back(waiter->thread);
    it = bucket.waiters.erase(it);
    ++woken;
  }
  return woken;
}

}  // namespace

int64_t FutexWake(uint64_t address, int count, uint32_t bitset) {
  if (address & 3) return -EINVAL_;
  FutexBucket& bucket = BucketFor(address);
  std::vector<GuestThread*> wake;
  int woken = 0;
  {
    std::lock_guard<std::mutex> held(bucket.lock);
    woken = static_cast<int>(FutexWakeLocked(bucket, address, count, bitset, wake));
  }
  for (GuestThread* thread : wake) WakeThread(thread);
  return woken;
}

int64_t TimeoutDeadline(uint64_t timespec_uaddr, bool absolute, bool realtime, int64_t& deadline_ns) {
  deadline_ns = 0;
  if (!timespec_uaddr) return 0;
  ktimespec spec {};
  if (!GuestRead(timespec_uaddr, &spec, sizeof spec)) return -EFAULT_;
  if (spec.tv_nsec < 0 || spec.tv_nsec >= 1000000000ll) return -EINVAL_;
  if (spec.tv_sec < 0) return -EINVAL_;
  const int64_t ticks = spec.tv_sec * 1000000000ll + spec.tv_nsec;
  const int64_t now = realtime ? RealtimeNs() : MonotonicNs();
  if (absolute) {
    const int64_t remaining = ticks - now;
    // A deadline already in the past is a poll, not a sleep.
    deadline_ns = remaining > 0 ? now + remaining : kPollOnly;
  } else {
    deadline_ns = ticks > 0 ? now + ticks : kPollOnly;
  }
  return 0;
}

namespace {

int64_t FutexWaitCommon(GuestThread& thread, uint64_t uaddr, uint32_t expected, uint32_t bitset,
                        int64_t deadline_ns, bool compare) {
  if (uaddr & 3) return -EINVAL_;
  FutexBucket& bucket = BucketFor(uaddr);
  FutexWaiter waiter;
  waiter.address = uaddr;
  waiter.bitset = bitset;
  waiter.thread = &thread;
  {
    std::lock_guard<std::mutex> held(bucket.lock);
    if (compare) {
      uint32_t actual = 0;
      if (!GuestRead(uaddr, &actual, sizeof actual)) return -EFAULT_;
      if (actual != expected) return -EAGAIN_;
    }
    uint32_t recheck = 0;
    if (!GuestRead(uaddr, &recheck, sizeof recheck)) return -EFAULT_;
    if (compare && recheck != expected) return -EAGAIN_;
    bucket.waiters.push_back(&waiter);
  }
  const int64_t verdict = BlockUntil(thread, [&] { return waiter.woken.load(std::memory_order_acquire); },
                                     deadline_ns, "futex");
  {
    std::lock_guard<std::mutex> held(bucket.lock);
    auto& waiters = bucket.waiters;
    waiters.erase(std::remove(waiters.begin(), waiters.end(), &waiter), waiters.end());
  }
  return verdict;
}

int64_t FutexLockPi(GuestThread& thread, uint64_t uaddr, bool try_only) {
  if (uaddr & 3) return -EINVAL_;
  const uint32_t self = static_cast<uint32_t>(thread.tid) & FUTEX_TID_MASK_;
  for (;;) {
    uint32_t value = 0;
    if (!GuestRead(uaddr, &value, sizeof value)) return -EFAULT_;
    const uint32_t owner = value & FUTEX_TID_MASK_;
    if (owner == self) return -EDEADLK_;
    if (owner == 0) {
      // Free (possibly with stale FUTEX_WAITERS): take it.
      const uint32_t desired = self;
      if (__atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(uaddr), &value, desired, false,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 0;
      continue;
    }
    if (value & FUTEX_OWNER_DIED_) {
      // The previous owner died while holding the lock: take it and tell the
      // caller to run its consistency checks (pthread_mutex_consistent).
      const uint32_t desired = self;
      if (__atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(uaddr), &value, desired, false,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return FUTEX_OWNER_DIED_;
      continue;
    }
    if (try_only) return -EAGAIN_;
    // Advertise a waiter and sleep until the word changes.
    const uint32_t with_waiters = value | FUTEX_WAITERS_;
    if (value != with_waiters) {
      __atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(uaddr), &value, with_waiters, false,
                                  __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    const int64_t verdict = FutexWaitCommon(thread, uaddr, 0, 0xffffffffu, 0, /*compare=*/false);
    if (verdict < 0) return verdict;
  }
}

int64_t FutexUnlockPi(GuestThread& thread, uint64_t uaddr) {
  if (uaddr & 3) return -EINVAL_;
  const uint32_t self = static_cast<uint32_t>(thread.tid) & FUTEX_TID_MASK_;
  uint32_t value = 0;
  if (!GuestRead(uaddr, &value, sizeof value)) return -EFAULT_;
  if ((value & FUTEX_TID_MASK_) != self) return -EPERM_;
  const bool has_waiters = (value & FUTEX_WAITERS_) != 0;
  const uint32_t released = has_waiters ? FUTEX_WAITERS_ : 0;
  if (!__atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(uaddr), &value, released, false,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    return -EAGAIN_;
  if (has_waiters) FutexWake(uaddr, 1, 0xffffffffu);
  return 0;
}

}  // namespace

int64_t DoFutex(GuestThread& thread, uint64_t uaddr, int op, uint32_t val, uint64_t timeout_uaddr,
                uint64_t uaddr2, uint32_t val3) {
  const bool realtime = (op & FUTEX_CLOCK_REALTIME_) != 0;
  const int cmd = op & 0x7f;
  static std::atomic<long long> trace_budget{-1};
  if (trace_budget.load(std::memory_order_relaxed) < 0 && std::getenv("PHX_TRACE_FUTEX")) {
    const char* cap = std::getenv("PHX_TRACE_FUTEX_N");
    trace_budget.store(cap ? std::strtoll(cap, nullptr, 10) : 4000, std::memory_order_relaxed);
  }
  auto ftrace = [&](const char* what, uint64_t extra) {
    if (trace_budget.load(std::memory_order_relaxed) <= 0) return;
    if (trace_budget.fetch_sub(1, std::memory_order_relaxed) <= 0) return;
    uint32_t cur = 0;
    const bool ok = GuestRead(uaddr, &cur, sizeof cur);
    std::fprintf(stderr,
                 "[futex] %s tid=%d uaddr=0x%llx cur=%s%u want=%u extra=0x%llx lr=0x%llx sp=0x%llx\n",
                 what, (int)thread.tid, (unsigned long long)uaddr, ok ? "" : "?", ok ? cur : 0u,
                 val, (unsigned long long)extra, (unsigned long long)thread.cpu.x[30],
                 (unsigned long long)thread.cpu.sp);
    std::fprintf(stderr, "[futex-lr] lr_map=%s\n", DescribeGuestAddress(thread.cpu.x[30]).c_str());
  };
  if (cmd == FUTEX_WAIT_ || cmd == FUTEX_WAIT_BITSET_ || cmd == FUTEX_LOCK_PI_ ||
      cmd == FUTEX_LOCK_PI2_ || cmd == FUTEX_WAIT_REQUEUE_PI_) ftrace("WAIT", uaddr);
  if (cmd == FUTEX_WAKE_ || cmd == FUTEX_WAKE_BITSET_) ftrace("WAKE", uaddr);
  if (cmd == FUTEX_REQUEUE_ || cmd == FUTEX_CMP_REQUEUE_) ftrace("REQ", uaddr);
  // Optional guest-memory dump around a contended word, so a blocked heap object
  // can be identified from the log alone (pthread_mutex_t / sem_t / job slot).
  if (std::getenv("PHX_TRACE_FUTEX_DUMP") &&
      (cmd == FUTEX_WAIT_ || cmd == FUTEX_WAIT_BITSET_)) {
    static std::atomic<long long> dump_budget{-1};
    if (dump_budget.load(std::memory_order_relaxed) < 0)
      dump_budget.store(3000, std::memory_order_relaxed);
    if (dump_budget.fetch_sub(1, std::memory_order_relaxed) > 0) {
      uint8_t blob[48];
      if (GuestRead(uaddr, blob, sizeof blob)) {
        std::fprintf(stderr, "[futex-mem] tid=%d uaddr=0x%llx", (int)thread.tid,
                     (unsigned long long)uaddr);
        for (size_t i = 0; i < sizeof blob; i++) std::fprintf(stderr, " %02x", blob[i]);
        std::fprintf(stderr, "\n");
      }
    }
  }
  int64_t deadline_ns = 0;
  switch (cmd) {
    case FUTEX_WAIT_: {
      if (int64_t err = TimeoutDeadline(timeout_uaddr, /*absolute=*/false, realtime, deadline_ns)) return err;
      return FutexWaitCommon(thread, uaddr, val, 0xffffffffu, deadline_ns, /*compare=*/true);
    }
    case FUTEX_WAIT_BITSET_: {
      if (val3 == 0) return -EINVAL_;
      // WAIT_BITSET's timeout is absolute in the selected clock.
      if (int64_t err = TimeoutDeadline(timeout_uaddr, /*absolute=*/true, realtime, deadline_ns)) return err;
      return FutexWaitCommon(thread, uaddr, val, val3, deadline_ns, /*compare=*/true);
    }
    case FUTEX_WAKE_:
      return FutexWake(uaddr, static_cast<int>(val), 0xffffffffu);
    case FUTEX_WAKE_BITSET_:
      if (val3 == 0) return -EINVAL_;
      return FutexWake(uaddr, static_cast<int>(val), val3);
    case FUTEX_REQUEUE_:
    case FUTEX_CMP_REQUEUE_: {
      if (uaddr2 & 3) return -EINVAL_;
      if (cmd == FUTEX_CMP_REQUEUE_) {
        uint32_t actual = 0;
        if (!GuestRead(uaddr, &actual, sizeof actual)) return -EFAULT_;
        if (actual != val3) return -EAGAIN_;
      }
      FutexBucket& first = BucketFor(uaddr);
      FutexBucket& second = BucketFor(uaddr2);
      std::vector<GuestThread*> wake;
      int woken = 0;
      int requeued = 0;
      const int wake_count = static_cast<int>(val);
      const int requeue_count = static_cast<int>(val3);
      (void)requeue_count;
      auto move = [&](int budget) {
        // Wake up to `budget` waiters, then move the rest of `val3` worth.
        FutexBucket* locks[2] = {&first, &second};
        if (first.lock.try_lock() == false) return;
        if (second.lock.try_lock() == false) {
          first.lock.unlock();
          return;
        }
        (void)locks;
        woken = static_cast<int>(FutexWakeLocked(first, uaddr, budget, 0xffffffffu, wake));
        const int want = requeue_count > 0 ? requeue_count : 0;
        for (auto it = first.waiters.begin(); it != first.waiters.end() && requeued < want;) {
          FutexWaiter* waiter = *it;
          if (waiter->address != uaddr) {
            ++it;
            continue;
          }
          waiter->address = uaddr2;
          second.waiters.push_back(waiter);
          it = first.waiters.erase(it);
          ++requeued;
        }
        second.lock.unlock();
        first.lock.unlock();
      };
      move(wake_count);
      for (GuestThread* t : wake) WakeThread(t);
      return woken + requeued;
    }
    case FUTEX_WAKE_OP_: {
      if (uaddr2 & 3) return -EINVAL_;
      const uint32_t encoded = static_cast<uint32_t>(val3);
      const int op_kind = static_cast<int>((encoded >> 28) & 0xf);
      const int cmp_kind = static_cast<int>((encoded >> 24) & 0xf);
      const uint32_t op_arg = (encoded >> 12) & 0xfff;
      const uint32_t cmp_arg = encoded & 0xfff;
      uint32_t old_value = 0;
      if (!GuestRead(uaddr2, &old_value, sizeof old_value)) return -EFAULT_;
      const uint32_t old_compare = old_value;
      uint32_t new_value = old_value;
      switch (op_kind) {
        case 0: new_value = old_value + op_arg; break;   // FUTEX_OP_SET
        case 1: new_value = op_arg; break;               // FUTEX_OP_ADD
        case 2: new_value = old_value | op_arg; break;    // FUTEX_OP_OR
        case 3: new_value = old_value & ~op_arg; break;   // FUTEX_OP_ANDN
        case 4: new_value = old_value ^ op_arg; break;    // FUTEX_OP_XOR
        default: return -ENOSYS_;
      }
      GuestWrite(uaddr2, &new_value, sizeof new_value);
      bool condition = false;
      switch (cmp_kind) {
        case 0: condition = old_compare == cmp_arg; break;   // FUTEX_OP_CMP_EQ
        case 1: condition = old_compare != cmp_arg; break;   // FUTEX_OP_CMP_NE
        case 2: condition = old_compare < cmp_arg; break;    // FUTEX_OP_CMP_LT
        case 3: condition = old_compare <= cmp_arg; break;   // FUTEX_OP_CMP_LE
        case 4: condition = old_compare > cmp_arg; break;    // FUTEX_OP_CMP_GT
        case 5: condition = old_compare >= cmp_arg; break;   // FUTEX_OP_CMP_GE
        default: return -ENOSYS_;
      }
      int64_t woken = FutexWake(uaddr, static_cast<int>(val), 0xffffffffu);
      if (condition) woken += FutexWake(uaddr2, static_cast<int>(val), 0xffffffffu);
      return woken;
    }
    case FUTEX_LOCK_PI_:
    case FUTEX_LOCK_PI2_:
      return FutexLockPi(thread, uaddr, /*try_only=*/false);
    case FUTEX_TRYLOCK_PI_:
      return FutexLockPi(thread, uaddr, /*try_only=*/true);
    case FUTEX_UNLOCK_PI_:
      return FutexUnlockPi(thread, uaddr);
    case FUTEX_WAIT_REQUEUE_PI_:
      // Fall back to a plain wait: the guest only uses this for priority
      // inheritance on a contended mutex, and a plain wait/requeue pair still
      // gets the wakeups right.
      return FutexWaitCommon(thread, uaddr, val, 0xffffffffu, 0, /*compare=*/true);
    case FUTEX_CMP_REQUEUE_PI_:
      return DoFutex(thread, uaddr, FUTEX_CMP_REQUEUE_, val, 0, uaddr2, val3);
    case FUTEX_FD_:
      return -ENOSYS_;
    default:
      return -ENOSYS_;
  }
}

// ---------------------------------------------------------------------------
// Process / thread registry

GuestThread* CurrentThread() { return g_current; }

Process& Process::Get() {
  static Process process;
  return process;
}

// Threads created by clone(2) are not the process's "current" thread, and the
// Process object offers no registration hook of its own for them, so threads
// this file creates live in their own registry; FindThread()/Threads()/
// RemoveThread() look at it as well as at Process's own map.
namespace {

struct Registry {
  std::mutex lock;
  std::map<int, std::unique_ptr<GuestThread>> by_tid;
  int next_tid = 1001;
};

Registry& R() {
  static Registry registry;
  return registry;
}

}  // namespace

int AllocateGuestTid() {
  std::lock_guard<std::mutex> held(R().lock);
  return R().next_tid++;
}

bool RegisterGuestThread(std::unique_ptr<GuestThread> thread) {
  std::lock_guard<std::mutex> held(R().lock);
  const int tid = thread->tid;
  if (tid <= 0) return false;
  R().by_tid[tid] = std::move(thread);
  return true;
}

GuestThread* Process::RegisterCurrentThread(const std::string& name) {
  // A host thread registers once; a second call is the same guest thread.
  if (g_current) return g_current;
  auto thread = std::make_unique<GuestThread>();
  thread->name = name;
  // A freshly exec'd process starts with an empty signal mask; the
  // GuestThread default (~0ull) only makes sense once a guest has run
  // rt_sigprocmask at least once.
  thread->sigmask = 0;
  GuestThread* raw = thread.get();
  {
    std::lock_guard<std::mutex> held(threads_lock_);
    thread->tid = next_tid_++;
    threads_[thread->tid] = std::move(thread);
  }
  g_current = raw;
  return raw;
}

GuestThread* Process::FindThread(int tid) {
  {
    std::lock_guard<std::mutex> held(threads_lock_);
    auto it = threads_.find(tid);
    if (it != threads_.end()) return it->second.get();
  }
  std::lock_guard<std::mutex> held(R().lock);
  auto it = R().by_tid.find(tid);
  return it == R().by_tid.end() ? nullptr : it->second.get();
}

std::vector<GuestThread*> Process::Threads() {
  std::vector<GuestThread*> out;
  {
    std::lock_guard<std::mutex> held(threads_lock_);
    for (auto& entry : threads_) out.push_back(entry.second.get());
  }
  std::lock_guard<std::mutex> held(R().lock);
  for (auto& entry : R().by_tid) out.push_back(entry.second.get());
  return out;
}

void Process::RemoveThread(int tid) {
  {
    std::lock_guard<std::mutex> held(threads_lock_);
    auto it = threads_.find(tid);
    if (it != threads_.end()) {
      if (it->second.get() == g_current) {
        // The thread running on this object: keep the memory alive instead of
        // freeing it under our own feet (the pthread outlives this call).
        std::lock_guard<std::mutex> parked(RetiredLock());
        Retired().push_back(std::move(it->second));
      }
      threads_.erase(it);
      return;
    }
  }
  std::lock_guard<std::mutex> held(R().lock);
  auto it = R().by_tid.find(tid);
  if (it == R().by_tid.end()) return;
  if (it->second.get() == g_current) {
    // Same for a clone(2) child: park it until the process exits.
    std::lock_guard<std::mutex> parked(RetiredLock());
    Retired().push_back(std::move(it->second));
  }
  R().by_tid.erase(it);
}

uint32_t GuestUid() { return kGuestUid; }
uint32_t GuestGid() { return kGuestGid; }
int GuestPid() { return kMainTid; }
int GuestCpuCount() { return kGuestCpuCount; }

// ---------------------------------------------------------------------------
// clone(2)

namespace {

struct ThreadStart {
  GuestThread* thread = nullptr;
};

void* GuestThreadEntry(void* raw) {
  auto* start = static_cast<ThreadStart*>(raw);
  GuestThread* thread = start->thread;
  delete start;
  g_current = thread;
  // A fresh thread starts with the caller's signal mask already installed in
  // its GuestThread, and no pending work.
  thread->interrupt.store(false);
  RunGuestThread(*thread);
  // RunGuestThread only returns if the engine gave up; still leave cleanly.
  GuestThreadExit(*thread, 0);
  return nullptr;
}

}  // namespace

int CreateGuestThread(GuestThread& parent, uint64_t flags, uint64_t newsp, uint64_t ptid, uint64_t tls,
                      uint64_t ctid) {
  if (!(flags & CLONE_VM_) || (flags & CLONE_VFORK_)) {
    // Only thread creation is supported: a real fork would need a second
    // address space, which this runtime deliberately does not have.
    return -ENOSYS_;
  }
  if (!newsp) newsp = parent.cpu.sp;

  auto thread = std::make_unique<GuestThread>();
  GuestThread* child = thread.get();
  child->name = parent.name;
  child->sigmask = parent.sigmask;
  child->cpu = parent.cpu;
  child->cpu.x[0] = 0;  // clone returns 0 in the child
  child->cpu.sp = newsp;
  child->cpu.pc = parent.cpu.pc + kResumeBias;
  if (flags & CLONE_SETTLS_) child->cpu.tpidr = tls;
  if (flags & CLONE_CHILD_CLEARTID_) child->clear_child_tid = ctid;

  child->tid = AllocateGuestTid();
  const int tid = child->tid;
  if (flags & CLONE_PARENT_SETTID_) {
    const uint32_t value = static_cast<uint32_t>(tid);
    GuestWrite(ptid, &value, sizeof value);
  }
  if (flags & CLONE_CHILD_SETTID_) {
    const uint32_t value = static_cast<uint32_t>(tid);
    GuestWrite(ctid, &value, sizeof value);
  }
  // Register before the child runs so the parent can act on it immediately
  // (and so a signal aimed at the new tid finds a thread).
  if (!RegisterGuestThread(std::move(thread))) return -EAGAIN_;
  GuestThread* registered = Process::Get().FindThread(tid);
  if (!registered) return -EAGAIN_;

  auto* start = new ThreadStart{registered};
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 8ull << 20);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_t handle;
  const int rc = pthread_create(&handle, &attr, GuestThreadEntry, start);
  pthread_attr_destroy(&attr);
  if (rc != 0) {
    Process::Get().RemoveThread(tid);
    delete start;
    return -EAGAIN_;
  }
  char name[16];
  std::snprintf(name, sizeof name, "guest-%d", tid);
  pthread_setname_np(handle, name);
  return tid;
}

void FinishThread(GuestThread& thread) {
  // Robust futexes: any lock this thread held is released with OWNER_DIED so
  // the next lock attempt reports EOWNERDEAD instead of hanging forever.
  if (thread.robust_list) {
    uint64_t head[3] = {0, 0, 0};  // {next, futex_offset, list_op_pending}
    if (GuestRead(thread.robust_list, head, sizeof head)) {
      if (head[2]) UnlockRobustFutex(static_cast<uint64_t>(static_cast<int64_t>(head[2]) + static_cast<int64_t>(head[1])));
      uint64_t entry = head[0];
      for (int guard = 0; entry && entry != thread.robust_list && guard < 2048; ++guard) {
        uint64_t next = 0;
        if (!GuestRead(entry, &next, sizeof next)) break;
        UnlockRobustFutex(static_cast<uint64_t>(static_cast<int64_t>(entry) + static_cast<int64_t>(head[1])));
        entry = next;
      }
    }
  }
  // CLONE_CHILD_CLEARTID: clearing the word *is* the thread-exit signal.
  if (thread.clear_child_tid) {
    uint32_t zero = 0;
    GuestWrite(thread.clear_child_tid, &zero, sizeof zero);
    FutexWake(thread.clear_child_tid, 1 << 30, 0xffffffffu);
  }
}

// ---------------------------------------------------------------------------
// Thread syscalls

namespace {

int64_t SysClone(GuestThread& thread, const uint64_t* a, uint64_t nr) {
  uint64_t flags = a[0];
  uint64_t newsp = a[1];
  uint64_t ptid = a[2];
  uint64_t tls = a[3];
  uint64_t ctid = a[4];
  if (nr == 435) {  // clone3: a[0] is a struct clone_args
    uint64_t args[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    if (!GuestRead(a[0], args, sizeof args)) return -EFAULT_;
    flags = args[0];
    ptid = args[3];
    ctid = args[2];
    tls = args[7];
    const uint64_t stack = args[5];
    const uint64_t stack_size = args[6];
    newsp = stack ? stack + stack_size : 0;
  }
  return CreateGuestThread(thread, flags, newsp, ptid, tls, ctid);
}

// A clone child's first instruction is the caller's pc, which points just past
// the svc; the parent's saved pc is the same place (cpu.cpp bumps pc by 4 after
// the syscall), so CreateGuestThread seeds the child from parent.cpu.pc.

int64_t SysFutex(GuestThread& thread, const uint64_t* a) {
  return DoFutex(thread, a[0], static_cast<int>(a[1]), static_cast<uint32_t>(a[2]), a[3], a[4],
                 static_cast<uint32_t>(a[5]));
}

int64_t SysSleep(GuestThread& thread, uint64_t request, uint64_t remaining, bool absolute, int clock) {
  int64_t deadline = 0;
  const int64_t err = TimeoutDeadline(request, absolute, clock == abi::CLOCK_REALTIME_, deadline);
  if (err < 0) return err;
  const int64_t started = MonotonicNs();
  const int64_t verdict = BlockUntil(thread, [] { return false; }, deadline, "nanosleep");
  if (verdict == -EINTR_ && remaining && !absolute) {
    // Report the time left, like Linux does for the restartable case.
    int64_t left = 0;
    if (deadline > 0) left = deadline - MonotonicNs();
    if (left < 0) left = 0;
    ktimespec rest{};
    rest.tv_sec = left / 1000000000ll;
    rest.tv_nsec = left % 1000000000ll;
    GuestWrite(remaining, &rest, sizeof rest);
  }
  (void)started;
  return verdict == -EINTR_ ? -EINTR_ : 0;
}

int64_t SysAffinity(uint64_t mask, uint64_t size) {
  if (size < 8) return -EINVAL_;
  uint64_t bits = 0;
  for (int i = 0; i < GuestCpuCount(); ++i) bits |= 1ull << i;
  if (!GuestWriteObj(mask, bits)) return -EFAULT_;
  return 8;
}

}  // namespace

int64_t SysThreads(GuestThread& thread, uint64_t nr, const uint64_t* a, bool& handled) {
  handled = true;
  switch (nr) {
    case 98:  // futex
      return SysFutex(thread, a);
    case 220:  // clone
    case 435:  // clone3
      return SysClone(thread, a, nr);
    case 96: {  // set_tid_address
      thread.clear_child_tid = a[0];
      return thread.tid;
    }
    case 99:  // set_robust_list
      thread.robust_list = a[0];
      thread.robust_list_len = a[1];
      return 0;
    case 100: {  // get_robust_list
      uint32_t tid = static_cast<uint32_t>(a[0]);
      GuestThread* target = tid == 0 ? &thread : Process::Get().FindThread(static_cast<int>(tid));
      if (!target) return -ESRCH_;
      uint64_t head = target->robust_list;
      uint64_t len = target->robust_list_len;
      if (!GuestWriteObj(a[1], head)) return -EFAULT_;
      if (!GuestWriteObj(a[2], len)) return -EFAULT_;
      return 0;
    }
    case 93:  // exit
      FinishThread(thread);
      GuestThreadExit(thread, static_cast<int>(a[0]) & 0xff);
      return 0;  // not reached
    case 94: {  // exit_group
      // The whole process stops: let the last thread flush and leave.
      const int code = static_cast<int>(a[0]) & 0xff;
      std::fflush(nullptr);
      Process::Get().RemoveThread(thread.tid);
      _exit(code);
    }
    case 178:  // gettid
      return thread.tid;
    case 172:  // getpid
      return GuestPid();
    case 173:  // getppid
      return 1;
    case 124:  // sched_yield
      std::this_thread::yield();
      return 0;
    case 122:  // sched_setaffinity
      return 0;
    case 123:  // sched_getaffinity(pid, cpusetsize, mask)
      if (a[0] != 0 && (int)a[0] != GuestPid()) return -ESRCH_;
      return SysAffinity(a[2], a[1]);
    case 125:  // sched_get_priority_max
      return 0;
    case 126:  // sched_get_priority_min
      return 0;
    case 118:  // sched_setparam
    case 119:  // sched_setscheduler
    case 120:  // sched_getscheduler
    case 121: {  // sched_getparam
      if (nr == 120) return 0;  // SCHED_OTHER
      if (nr == 121) {
        int32_t param = 0;  // sched_param on arm64 is a single int
        if (!GuestWriteObj(a[1], param)) return -EFAULT_;
      }
      return 0;
    }
    case 140:    // setpriority
    case 141: {  // getpriority
      if (nr == 141) return 20;  // the default nice value
      return 0;
    }
    case 101:  // nanosleep
      return SysSleep(thread, a[0], a[1], /*absolute=*/false, abi::CLOCK_MONOTONIC_);
    case 115: {  // clock_nanosleep
      const int clock = static_cast<int>(a[0]);
      const bool absolute = (a[1] & abi::TIMER_ABSTIME_) != 0;
      return SysSleep(thread, a[2], a[3], absolute, clock);
    }
    case 168: {  // getcpu
      uint32_t zero = 0;
      if (a[0]) GuestWriteObj(a[0], zero);
      if (a[1]) GuestWriteObj(a[1], zero);
      return 0;
    }
    case 102:  // getitimer
    case 103: {  // setitimer
      kitimerspec zero{};
      if (nr == 102 && a[1] && !GuestWriteObj(a[1], zero)) return -EFAULT_;
      return 0;
    }
    case 128:  // restart_syscall
      return -ENOSYS_;
    default:
      handled = false;
      return -ENOSYS_;
  }
}

}  // namespace phx
