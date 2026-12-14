// Wayland window: one xdg-shell toplevel plus its EGL surface.
//
// This is the host's replacement for Android's SurfaceFlinger/ANativeWindow.
// The guest sees only opaque tokens (0x50000000 | id); the id indexes the
// window table inside this file, so a guest can never dereference a host
// pointer and a stale token fails cleanly instead of crashing.
//
// Threading: the Wayland event queue is dispatched from the thread that
// created the window (the guest's render thread ends up here through the
// phx.window.swap hostcall).  A separate compositor thread is not used:
// Mesa's Wayland platform only needs the queue to be dispatched while it waits
// for a buffer release, and the frame callback that drives vsync arrives on the
// same queue.
#pragma once

#include <cstdint>
#include <functional>
#include <string>

struct wl_display;
struct wl_compositor;
struct wl_surface;
struct wl_callback;
struct wl_egl_window;

namespace phx {
namespace platform {

enum PhxGameAction : uint32_t {
  kPhxGameActionNone = 0,
  kPhxGameActionPause = 1,
  kPhxGameActionRetry = 2,
  kPhxGameActionBack = 3,
};

struct PhxGameTelemetry {
  uint32_t size = 0;
  int32_t build_index = -1;
  uint8_t in_level = 0;
  uint8_t is_playing = 0;
  uint8_t is_paused = 0;
  uint8_t in_collections = 0;
  uint8_t in_chapter_sel = 0;
  uint8_t has_score_rect = 0;
  uint8_t reserved0 = 0;
  uint8_t reserved1 = 0;
  int32_t perfect = 0;
  int32_t good = 0;
  int32_t bad = 0;
  int32_t miss = 0;
  int32_t combo = 0;
  int32_t max_combo = 0;
  float score = 0.0f;
  float percent = 0.0f;
  float score_right_x = 0.0f;
  float score_bottom_y = 0.0f;
  float score_height = 0.0f;
  uint32_t ack_action_seq = 0;
  char scene_name[128] = {};
};
static_assert(sizeof(PhxGameTelemetry) == 192, "PhxGameTelemetry ABI size mismatch");

// Opaque: the Wayland objects live in window_wayland.cpp so no protocol type
// leaks into any other translation unit.
struct WindowState;

// A host window.  `NativeHandle()` is what the EGL window surface is created
// from; the guest only ever sees `Token()`.
class HostWindow {
 public:
  static constexpr uint32_t kTokenBase = 0x50000000u;

  HostWindow() = default;
  ~HostWindow();
  HostWindow(const HostWindow&) = delete;
  HostWindow& operator=(const HostWindow&) = delete;

  // Creates the xdg-shell toplevel.  Returns nullptr when no compositor is
  // reachable; the caller may then fall back to surfaceless EGL + FBO.
  bool Create(uint32_t width, uint32_t height, const std::string& title);
  void Destroy();

  bool valid() const { return state_ != nullptr; }
  uint32_t id() const { return id_; }
  uint64_t Token() const { return kTokenBase | id_; }

  uint32_t width() const;
  uint32_t height() const;
  // The output scale (wl_output.scale) this window is rendering at, 1 when
  // unknown.  width()/height() are LOGICAL surface-local units, exactly as the
  // compositor's configure and its pointer/touch coordinates are; the buffer is
  // width()*BufferScale() by height()*BufferScale() device pixels.  The guest
  // has to be told the device-pixel size or Unity creates its render target at
  // the logical size and the compositor stretches it, which is what makes a
  // HiDPI screen look soft.
  uint32_t BufferScale() const;
  void SetTitle(const std::string& title);

  // Programmatic resize (the compositor may also resize us out of band through
  // xdg_toplevel.configure, which lands in the same place).  The caller must
  // recreate or resize its EGL surface afterwards; the wl_egl_window itself is
  // resized here so Mesa picks up the new buffer geometry on the next swap.
  void Resize(uint32_t width, uint32_t height);

  // Grows the *surface* without telling the guest: width()/height() keep
  // reporting the old size, so HostWindowSize is unchanged and Unity never
  // re-creates its render target.  Used while a resize drag is in flight, where
  // the window is already larger than the game buffer but the game must stay
  // frozen so the panel can draw the pre-resize rectangle inside the window.
  // The guest keeps rendering its old-size frame into the top-left corner of the
  // larger buffer.
  void ResizeSurfaceOnly(uint32_t width, uint32_t height);

  // Shared tail of Resize() and ResizeSurfaceOnly(): pushes the size into the
  // wl_egl_window (in device pixels) and refreshes the opaque region, which is a
  // surface property carrying its own size and would otherwise stay stale.
  void ApplySurfaceGeometry(uint32_t width, uint32_t height);

  // Makes the toplevel visible / fullscreen.  Called by the guest's
  // ANativeWindow_show and by the smoke test.
  void Show();
  void SetFullscreen(bool fullscreen);

  // Vsync pacing, split so the frame callback is armed *before* the commit
  // that presents the frame (a callback armed afterwards would belong to the
  // next frame):
  //
  //   RequestFrame();      // arms wl_surface.frame
  //   eglSwapBuffers(...); // Mesa commits the new buffer
  //   WaitForFrame();      // blocks until the compositor showed it
  //
  // RequestFrame() is a no-op when a callback is already in flight.
  void RequestFrame();
  // Waits for the armed callback.  Returns 0 when a frame was presented, -1 on
  // a lost compositor connection or when nothing arrives within the timeout
  // (the timeout exists so a wedged compositor degrades to a slow loop instead
  // of deadlocking the guest's render thread).
  int WaitForFrame(int64_t timeout_ns = 1000000000);

  // Convenience for presenters that already committed their buffer: arms,
  // commits an empty frame and waits.
  int SwapBuffers();

  // Commit the buffer Mesa just rendered into and wait for the compositor.
  // Separate from SwapBuffers() so callers that have already committed (e.g. an
  // EGL implementation that commits inside eglSwapBuffers) can wait without
  // committing a second, empty frame.
  int Present();

  // The compositor's advertised refresh rate, and the measured period of the
  // most recent frames.  Fed into phx::platform::SetVsyncSource.
  int32_t RefreshHz() const;
  // Refresh rate to show a user: wp_presentation's nominal period when the
  // compositor provides it, otherwise the cadence measured from frame callbacks,
  // otherwise 0 (which the panel renders as "unknown" rather than as 0 Hz).
  int32_t DisplayedRefreshHz() const;
  // Frame cadence actually produced by the guest, as an EMA over ~32 frames, and
  // the worst single frame in the last second.  Measured from eglSwapBuffers, so
  // they work on every compositor -- including headless ones that advertise no
  // refresh rate at all.
  int32_t MeasuredFps() const;
  int32_t WorstFrameMs() const;
  int64_t LastFramePeriodNs() const;

  // wp_presentation feedback: the compositor's page-flip timestamp (in the
  // compositor's clock domain, reported as given) and the nominal output period
  // it advertised.  Zero when the compositor has no wp_presentation global or
  // has not answered yet.
  int64_t LastPresentedNs() const;
  uint32_t PresentedRefreshNs() const;

  // CLOCK_MONOTONIC ns of the next refresh boundary predicted from the measured
  // period (0 when nothing has been presented yet).  This is what
  // phx.clock.vsync_deadline_ns reports once the window is up.
  int64_t NextDeadlineNs() const;

  // Pointer/touch input, delivered from the wl_seat listeners.  The callback
  // gets (action, x, y, pointer_id, time_ns) with action 0=down 1=up 2=move.
  using InputCallback = std::function<void(int32_t action, float x, float y,
                                           int32_t pointer_id, int64_t time_ns)>;
  void SetInputCallback(InputCallback callback);

  // The EGLNativeWindowType (i.e. wl_egl_window*) to hand to
  // eglCreateWindowSurface, resized to the current toplevel size.
  void* NativeHandle();

  // The wl_display* behind this window (for EGL_PLATFORM_WAYLAND_KHR).
  void* WaylandDisplay();

  // WindowState is opaque to every other translation unit, so the swap path
  // (gl_dispatch.cpp) cannot reach it without this accessor.  Only the scale
  // declaration uses it; it returns nullptr for a destroyed window.
  WindowState* MutableState() { return state_; }

  // Pump the Wayland queue once without blocking.  The window layer calls this
  // from SwapBuffers; tests call it to let configuration events land.
  void Dispatch();
  bool IsClosed() const;

  // ---- TAB launcher panel --------------------------------------------------
  // The panel is a wl_subsurface inside this window, drawn with its own Vulkan
  // device so it keeps working when the game's GL context is wedged -- which is
  // what makes its "reset the game" action usable at all.  Everything here is
  // best-effort: any failure leaves the game running with no panel.
  //
  // Initialises the panel once, on first call.  `font_path` is the CJK .ttc the
  // menu needs; an empty path or a missing file yields a text-less menu rather
  // than a failure, because the game must still start.
  void OverlayInitOnce(const char* font_path);

  // Called once per guest frame, from the eglSwapBuffers hook, after the frame
  // was really presented.  The first call is the signal that the game is running,
  // which is what separates the window's startup configure from a user resize.
  void NoteFramePresented();

  // Re-sizes the panel subsurface to match what the window is currently doing:
  // the panel column when idle, the whole window while a resize drag is in
  // flight.  Called from the configure handler and from the commit path, so the
  // panel never has to guess the surface size.
  void OverlaySyncToSurface();

  // Draws and presents one panel frame when the panel is open.  A no-op when
  // the panel is closed, failed to initialise, or the window is gone.  Never
  // blocks and never throws: a panel that cannot present is simply not shown.
  void OverlayPump();

  // Draws the deferred-resize preview over the whole window: a veil outside the
  // game's frozen rectangle, the pre-resize outline in window pixels (so it does
  // not stretch with the window), the clamped target outline when the drag size
  // was not legal, and a size readout.  Called by OverlayPump() while a drag is
  // in flight, regardless of whether the menu is open.
  void DrawResizePreview();

  // Forces the panel open/closed from code (the TAB key does the same thing).
  void OverlaySetOpen(bool open);
  bool OverlayIsOpen() const;

  // Panel input.  Both return true when they consumed the event, which is the
  // signal the window's input callback uses to decide whether the game should
  // see the event at all: a tap that lands on the panel must not also reach the
  // game underneath it.
  //
  // OverlayHandlePointer takes normalised window coordinates, exactly like the
  // window's own input callback, so the hit test and the game's input share one
  // coordinate space.
  bool OverlayHandlePointer(int32_t action, float norm_x, float norm_y);
  // Raw evdev keycode plus wl_keyboard state (1 = pressed, 0 = released).
  bool OverlayHandleKey(uint32_t keycode, uint32_t state);

  // Why the panel is unavailable, or an empty string when it is working.
  std::string OverlayError() const;

 private:
  WindowState* state_ = nullptr;
  uint32_t id_ = 0;
};

// Creates a window and returns its guest token (0x50000000 | id), or 0 on
// failure.  This is the implementation of the `phx.window.create` hostcall.
uint64_t CreateWindow(uint32_t width, uint32_t height, const char* title);

// Looks up a window by guest token.  Returns nullptr for an unknown token.
HostWindow* WindowFromToken(uint64_t token);

// Window hostcalls: phx.window.{create,destroy,size,show,swap,hz,title}.  Wired
// into hostcall.cpp through the weak RegisterWindowHostFns hook.
void RegisterWindowHostFns();

// The wl_display* of the most recently created window, or nullptr when no
// compositor is reachable.  eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, ...)
// needs the same connection the frame callbacks arrive on.
void* CurrentWaylandDisplay();

// True when a compositor connection was established at least once; used to
// decide whether the smoke test can use a real window or must go surfaceless.
bool HaveCompositor();

// Send wl_surface.set_buffer_scale for any window whose output scale changed but
// has not been declared yet.  MUST be called immediately before eglSwapBuffers
// and nowhere else: set_buffer_scale is pending state applied at the next
// commit, so pairing it with the buffer that is still attached is a fatal
// protocol error ("Buffer size (1276x693) is not divisible by scale (2)").
// Calling it from the swap path means Mesa has already been told the new buffer
// size by wl_egl_window_resize and is about to allocate and attach the buffer
// that matches the new scale, so every commit stays legal.
//
// EGLSurface carries no back-reference to the window, so this applies the
// pending scale to every live window; in practice there is exactly one.
void ApplyPendingBufferScaleForSwap();

// Runs the TAB launcher panel for every live window, once per presented frame.
//
// Call this from the swap path, immediately AFTER eglSwapBuffers.  The game never
// calls phx.window.swap, so the swap hostcall is the only place that runs once
// per frame on the thread that owns the Wayland connection.
//
// The ordering is the point: the guest's swap has already committed the parent
// surface, and OverlayVulkan::Present() may then block on the compositor's frame
// callback for the subsurface.  Drawing the panel after the parent's commit means
// the panel can never be what keeps the parent from being committed.
//
// Must never be able to break rendering: every failure inside leaves the panel
// absent and the game's frame untouched.
void PumpOverlayForSwap();

// Gives every live window's TAB panel first refusal on a normalised pointer
// event, returning true when the panel consumed it and the game must not see it.
//
// Called from InputInject(), which is the single chokepoint every input source
// funnels through (wl_pointer, wl_touch, evdev, and the scripted socket/script
// backends), so the gate cannot be bypassed by choosing a different backend.
bool PanelConsumeInput(int32_t action, float norm_x, float norm_y);

// Composer/refresh plumbing for the clock layer: installs a VsyncSource backed
// by the frame-callback pacing of the most recently swapped window.  Safe to
// call with no window (falls back to a fixed 60 Hz).
void InstallVsyncSource();

}  // namespace platform
}  // namespace phx
