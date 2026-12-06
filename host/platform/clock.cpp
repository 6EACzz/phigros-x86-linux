// Monotonic clock + vsync pacing for the guest frame scheduler.
//
// See clock.h for the contract.  Everything here is lock-light: the hot paths
// (NowNs, VsyncPeriodNs) take no lock at all; the source pointer is atomic and
// the synthetic origin is a one-time initialisation.
#include "clock.h"

#include <errno.h>
#include <time.h>

#include <atomic>
#include <cerrno>
#include <cstdio>

#include "phx/hostcall.h"

namespace phx::platform {
namespace {

// Real display source, installed by the window layer.
std::atomic<VsyncSource*> g_source{nullptr};

// Synthetic pacing state.  `origin` is the CLOCK_MONOTONIC instant of frame 0,
// fixed on first use so all later deadlines land on the same grid.
std::atomic<int64_t> g_origin_ns{0};
std::atomic<int64_t> g_period_ns{kDefaultVsyncPeriodNs};
std::atomic<int64_t> g_tick_count{0};

int64_t RawNowNs() {
  struct timespec ts {};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

// Returns the grid origin, initialising it on first use.
int64_t OriginNs() {
  int64_t origin = g_origin_ns.load(std::memory_order_relaxed);
  if (origin == 0) {
    origin = RawNowNs();
    int64_t expected = 0;
    if (!g_origin_ns.compare_exchange_strong(expected, origin,
                                             std::memory_order_relaxed)) {
      origin = expected;
    }
  }
  return origin;
}

}  // namespace

void SetVsyncSource(VsyncSource* source) {
  g_source.store(source, std::memory_order_release);
  if (source) {
    // Re-phase the synthetic grid to the real source so a source installed
    // mid-run does not produce one out-of-phase frame.
    const int64_t period = source->PeriodNs();
    if (period > 0) g_period_ns.store(period, std::memory_order_relaxed);
  }
}

bool VsyncIsReal() { return g_source.load(std::memory_order_acquire) != nullptr; }

void SetSyntheticRefreshHz(int32_t hz) {
  if (hz < 1) hz = 1;
  if (hz > 1000) hz = 1000;
  g_period_ns.store(1000000000LL / hz, std::memory_order_relaxed);
}

int64_t NowNs() { return RawNowNs(); }

int64_t VsyncPeriodNs() {
  if (VsyncSource* src = g_source.load(std::memory_order_acquire)) {
    const int64_t period = src->PeriodNs();
    if (period > 0) return period;
  }
  return g_period_ns.load(std::memory_order_relaxed);
}

int64_t VsyncDeadlineNs() {
  if (VsyncSource* src = g_source.load(std::memory_order_acquire)) {
    const int64_t deadline = src->NextDeadlineNs();
    if (deadline > 0) return deadline;
  }
  const int64_t period = g_period_ns.load(std::memory_order_relaxed);
  const int64_t origin = OriginNs();
  const int64_t now = RawNowNs();
  if (period <= 0) return now;
  // Smallest grid boundary strictly after `now`.  Taking floor() and then
  // stepping exactly one period — rather than ceil()+1 — is what keeps a
  // wakeup that lands a few ns past the boundary from skipping a frame, and
  // therefore keeps N sleeps equal to N periods.
  const int64_t elapsed = now - origin;
  int64_t frames = elapsed / period;
  if (elapsed < 0 && elapsed % period != 0) --frames;  // floor, not trunc
  int64_t deadline = origin + frames * period;
  while (deadline <= now) deadline += period;
  return deadline;
}

int64_t VsyncCount() {
  const int64_t period = g_period_ns.load(std::memory_order_relaxed);
  const int64_t origin = OriginNs();
  if (period <= 0) return g_tick_count.load(std::memory_order_relaxed);
  const int64_t frames = (RawNowNs() - origin) / period;
  g_tick_count.store(frames, std::memory_order_relaxed);
  return frames;
}

void SleepUntilNs(int64_t deadline_ns) {
  for (;;) {
    const int64_t now = RawNowNs();
    const int64_t remaining = deadline_ns - now;
    if (remaining <= 0) return;
    struct timespec ts {};
    ts.tv_sec = static_cast<time_t>(remaining / 1000000000LL);
    ts.tv_nsec = static_cast<long>(remaining % 1000000000LL);
    struct timespec rem {};
    const int rc = ::nanosleep(&ts, &rem);
    if (rc == 0) return;
    if (errno != EINTR) return;
    // Interrupted (signal): loop and recompute against the absolute deadline.
  }
}

// ---------------------------------------------------------------------------
// Hostcalls.

namespace {

void HClockNowNs(uint64_t* x, Vec128*) {
  x[0] = static_cast<uint64_t>(RawNowNs());
}

void HClockVsyncNs(uint64_t* x, Vec128*) {
  x[0] = static_cast<uint64_t>(VsyncPeriodNs());
}

void HClockVsyncDeadline(uint64_t* x, Vec128*) {
  x[0] = static_cast<uint64_t>(VsyncDeadlineNs());
}

void HClockVsyncCount(uint64_t* x, Vec128*) {
  x[0] = static_cast<uint64_t>(VsyncCount());
}

void HClockSleepUntil(uint64_t* x, Vec128*) {
  SleepUntilNs(static_cast<int64_t>(x[0]));
  x[0] = 0;
}

void HClockSetRefreshHz(uint64_t* x, Vec128*) {
  SetSyntheticRefreshHz(static_cast<int32_t>(x[0]));
  x[0] = 0;
}

}  // namespace

void RegisterClockHostcalls() {
  RegisterHostFn("phx.clock.now_ns", HClockNowNs);
  RegisterHostFn("phx.clock.vsync_ns", HClockVsyncNs);
  RegisterHostFn("phx.clock.vsync_deadline_ns", HClockVsyncDeadline);
  RegisterHostFn("phx.clock.vsync_count", HClockVsyncCount);
  RegisterHostFn("phx.clock.sleep_until_ns", HClockSleepUntil);
  RegisterHostFn("phx.clock.set_refresh_hz", HClockSetRefreshHz);
}

}  // namespace phx::platform

// Registration entry points.  host/src/hostcall.cpp's weak declarations live in
// namespace phx, so both spellings are provided (see audio_alsa.cpp).
namespace phx {
void RegisterClockHostFns() { platform::RegisterClockHostcalls(); }
}  // namespace phx

void RegisterClockHostFns() { phx::platform::RegisterClockHostcalls(); }
