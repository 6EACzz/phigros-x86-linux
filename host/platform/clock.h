// Monotonic clock + frame pacing.
//
// The guest (Unity's player loop) needs two guarantees:
//   * every timestamp in the process — input events, audio positions, guest
//     clock_gettime(CLOCK_MONOTONIC) — comes from the same CLOCK_MONOTONIC
//     domain, so they are directly comparable and usable as futex/epoll
//     timeouts;
//   * a vsync deadline it can sleep on instead of spinning.
//
// Hostcalls (docs/HOSTCALL_ABI.md § core):
//   phx.clock.now_ns      () -> u64   CLOCK_MONOTONIC ns
//   phx.clock.vsync_ns    () -> u64   current refresh *period* in ns
//   phx.clock.vsync_deadline_ns () -> u64   next frame boundary (extra, see
//                                     below)
//
// `vsync_ns` is the period, as agreed with the guest side in
// docs/HOSTCALL_ABI.md: the guest divides its work into per-frame budgets of
// that length.  The *deadline* (the timestamp the next frame is presented at)
// is a separate hostcall so the common guest pattern
// `sleep_until(vsync_deadline_ns())` costs one call, not period arithmetic on
// a value that may have been sampled mid-frame.
//
// Vsync has two sources, in priority order:
//   1. a real Wayland frame callback, pushed in by the window layer through
//      SetVsyncSource() (host/platform/window_wayland.cpp owns that side);
//   2. a synthetic free-running tick at the compositor's nominal rate
//      (default 144 Hz), phase-locked to first use.  This is what runs on a
//      headless box, in CI, and under --headless.
//
// The synthetic tick never drifts from CLOCK_MONOTONIC: deadlines are computed
// as `origin + ceil((now - origin) / period) * period`, so a late wakeup
// yields the next boundary rather than accumulating error.
#pragma once

#include <cstdint>

namespace phx::platform {

// Default synthetic refresh period: 1/144 s in ns.
constexpr int64_t kDefaultVsyncPeriodNs = 6944444;  // 1e9 / 144

// Optional feed from a real display.  The window layer installs one once it
// knows the compositor's refresh timing; the clock does not own it.
class VsyncSource {
 public:
  virtual ~VsyncSource() = default;

  // Period between refreshes in ns (0 = unknown; the clock keeps its default).
  virtual int64_t PeriodNs() = 0;

  // Deadline of the next refresh in CLOCK_MONOTONIC ns (0 = unknown; the
  // clock falls back to its synthetic grid for that call).
  virtual int64_t NextDeadlineNs() = 0;
};

// Installs (or clears, with nullptr) the real display source.  Thread-safe and
// callable before or after the clock has been used.  The source must outlive
// the call to SetVsyncSource(nullptr).
void SetVsyncSource(VsyncSource* source);

// True when a real source is doing the pacing instead of the synthetic tick.
bool VsyncIsReal();

// Overrides the synthetic refresh rate (used by --fps and tests).  Clamped to
// 1..1000 Hz.  Ignored while a real source is installed.
void SetSyntheticRefreshHz(int32_t hz);

// CLOCK_MONOTONIC in nanoseconds.
int64_t NowNs();

// Refresh period in ns (real source when available, else synthetic).
int64_t VsyncPeriodNs();

// Next frame boundary in CLOCK_MONOTONIC ns.
int64_t VsyncDeadlineNs();

// Increments and returns the frame counter (number of vsync boundaries passed
// since process start) — lets the guest detect skipped frames.
int64_t VsyncCount();

// Sleeps until `deadline_ns` (absolute CLOCK_MONOTONIC).  Returns immediately
// when the deadline is in the past.  Used by tests and by the guest's own
// sleep path via phx.clock.sleep_until_ns.
void SleepUntilNs(int64_t deadline_ns);

// Registers the phx.clock.* hostcalls.  Idempotent.
void RegisterClockHostcalls();

}  // namespace phx::platform
