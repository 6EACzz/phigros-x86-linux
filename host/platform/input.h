// Input platform layer — touch events from evdev, a replay script, or a socket.
//
// The guest sees exactly one event stream, regardless of where the events come
// from.  Priority order (only one source is active at a time):
//
//   1. $PHX_INPUT_SCRIPT  — replay a text script (headless tests, CI, demos).
//   2. $PHX_INPUT_SOCKET  — TCP or Unix socket; this is the low-latency
//                           injection path used by automation, and the one we
//                           use to drive the game from another process.
//   3. real evdev         — every /dev/input/event* readable by us, translated
//                           into single-pointer touch events.
//
// If none is available the input layer still works: `phx.input.poll` returns 0
// and `phx.input.wait` honours its timeout, so the guest never blocks forever.
//
// ---------------------------------------------------------------------------
// Event type (matches docs/HOSTCALL_ABI.md § input)
//
//   struct PhxInputEvent {
//     int64_t time_ns;   // CLOCK_MONOTONIC, host domain, same as phx.clock.*
//     float   x, y;      // normalised [0,1], origin top-left, window space
//     int32_t action;    // 0=down 1=up 2=move 3=cancel
//     int32_t pointer_id;// 0-based finger id, stable for the finger's lifetime
//   };
//
// Coordinates are normalised (not pixels) because the guest's Unity touch
// layer works in screen fractions and the window size can change at runtime
// (resize, fullscreen).  Phigros's note positions therefore stay correct
// without the host ever knowing the surface size.
//
// ---------------------------------------------------------------------------
// Hostcalls
//
//   phx.input.poll (void* buf, u32 cap)                     -> i32 count
//   phx.input.wait (u32 timeout_us, void* buf, u32 cap)     -> i32 count
//   phx.input.inject (const struct PhxInputEvent* ev)       -> 0
//   phx.input.source_info (void* out_InputSourceInfo)       -> 0   (diagnostics)
//
// poll: never blocks; copies up to `cap` events (cap is a byte count, so the
//   buffer holds cap / sizeof(PhxInputEvent) events) and returns how many.
// wait: blocks until at least one event is available or `timeout_us` elapses
//   (0 = return immediately, 0xffffffff = wait forever); fills the buffer the
//   same way.  Both are safe to call from several guest threads — each event is
//   delivered to exactly one caller.
//
// inject: pushes a host-side event into the same queue (used by our own tools
//   and by future guest-side test hooks).  Returns -EINVAL on a malformed event
//   (action outside 0..3, coordinates outside [-1,2]).
//
// ---------------------------------------------------------------------------
// Script format ($PHX_INPUT_SCRIPT)
//
//   # comment
//   <time_us> <x> <y> <down|up|move|cancel> [pointer_id]
//
//   * time_us is relative to the start of the replay, monotonic; a line whose
//     time is <= the previous one is stamped at `previous + 1`, so a script
//     can never go backwards in time.
//   * x and y are floats.  A value in [0,1] is taken as normalised; a value
//     > 1 is taken as pixels and divided by PHX_SCREEN_W / PHX_SCREEN_H
//     (default 1080x1920, Phigros's portrait canvas), which makes it easy to
//     record scripts from real screen coordinates.
//   * pointer_id defaults to 0.
//   * `# ` starts a comment; blank lines are ignored.  A malformed line is
//     reported once on stderr and skipped, so a typo does not kill a run.
//
// The replay is real-time: the input thread sleeps until each line's
// timestamp, so the guest experiences the same timing as a live finger.
// PHX_INPUT_SCRIPT_SPEED multiplies the rate (>1 faster), useful to compress
// a long script into a short smoke test.  At end of script the thread idles
// (it does not synthesise any further events).
//
// ---------------------------------------------------------------------------
// Socket format ($PHX_INPUT_SOCKET)
//
//   PHX_INPUT_SOCKET=tcp:127.0.0.1:4599
//   PHX_INPUT_SOCKET=unix:/run/phx-input.sock      (path form also accepted)
//
// The host listens (not connects), so the test driver can attach and detach at
// will.  Each accepted connection is read line by line with the same grammar
// as the script, except that time_us is an absolute CLOCK_MONOTONIC value in
// microseconds and may be omitted entirely — then the event is stamped on
// arrival, which is what a low-latency injector wants:
//
//   "1234567 0.51 0.42 down 0"     absolute timestamp
//   "0.51 0.42 down"               delivered immediately
//   "0.51 0.42 up 0"
//
// A single connection is served at a time; accepting a new one closes the
// previous one.  Text-only (a binary protocol can be added later without
// breaking clients).
#pragma once

#include <cstddef>
#include <cstdint>

namespace phx::platform {

// Touch actions (values match the guest-side android.view.MotionEvent mask).
enum InputAction : int32_t {
  kActionDown = 0,
  kActionUp = 1,
  kActionMove = 2,
  kActionCancel = 3,
};

struct PhxInputEvent {
  int64_t time_ns;
  float x;
  float y;
  int32_t action;
  int32_t pointer_id;
};
static_assert(sizeof(PhxInputEvent) == 24, "PhxInputEvent ABI is fixed");
static_assert(offsetof(PhxInputEvent, time_ns) == 0, "ABI");
static_assert(offsetof(PhxInputEvent, x) == 8, "ABI");
static_assert(offsetof(PhxInputEvent, y) == 12, "ABI");
static_assert(offsetof(PhxInputEvent, action) == 16, "ABI");
static_assert(offsetof(PhxInputEvent, pointer_id) == 20, "ABI");

// Which source the queue is fed from (phx.input.source_info).
enum class InputSourceKind : int32_t {
  kNone = 0,
  kScript = 1,
  kSocket = 2,
  kEvdev = 3,
  kInjectedOnly = 4,
};

struct InputSourceInfo {
  int32_t kind;          // InputSourceKind
  int32_t evdev_devices; // number of opened /dev/input/event* nodes
  int32_t queue_depth;   // events currently pending
  int32_t reserved0;
  char name[56];         // script path, socket address, or "evdev"
};
static_assert(sizeof(InputSourceInfo) == 72, "InputSourceInfo ABI is fixed");

// ---------------------------------------------------------------------------
// Host-side API.

// Starts the input backend (idempotent).  Reads the PHX_INPUT_* environment
// once, opens the chosen source and spawns the reader thread.
void InputStart();

// Stops the reader thread and closes every source (safe to call twice).
void InputStop();

// Delivers up to `max_events` events, waiting at most `timeout_us`
// microseconds (0 = do not block).  Returns the number written to `out`.
// Thread-safe: concurrent callers split the stream between them, each event
// going to exactly one caller.
int32_t InputPoll(PhxInputEvent* out, int32_t max_events, int32_t timeout_us);

// Pushes a host-side event into the queue.
int32_t InputInject(const PhxInputEvent& event);

// Current source description (for logging and phx.input.source_info).
void InputDescribe(InputSourceInfo* out);

// Registers phx.input.*.  Idempotent.
void RegisterInputHostcalls();

}  // namespace phx::platform
