// Wayland window: an xdg-shell toplevel, its wl_egl_window and the frame-clock
// plumbing the rest of the port needs.
//
// This file is deliberately the only place in the host that speaks Wayland
// protocol.  Everything above it (the GL hostcalls, the guest's libandroid)
// works in terms of a uint32 window id, so if we ever want an X11 or a
// GBM/drmLease backend only this file changes.
//
// Compositor availability.  There is no fallback requirement to open a window:
// the game must also run headless (CI, `--headless`, a box with no seat), and in
// that case Create() fails cleanly, HaveCompositor() stays false, and the GL
// side falls back to EGL_PLATFORM_SURFACELESS_MESA with an FBO.  So this file
// never aborts when $WAYLAND_DISPLAY is missing or the socket is dead.
//
// Vsync.  wl_surface.frame installs a frame callback that the compositor fires
// at the start of the next refresh.  SwapBuffers() requests a callback after
// committing (gl_swap_buffers has already queued the commit) and then blocks in
// wl_display_dispatch() until it fires, which is exactly the Android
// eglSwapBuffers contract -- the guest's render loop paces itself on our
// SwapBuffers, not on its own timer.  The period observed between callbacks is
// fed to phx::platform::VsyncSource so phx.clock.vsync_* report the true
// refresh rate instead of the 144 Hz synthetic default.
#include "window.h"
#include "input.h"

#include <poll.h>
#include <wayland-client.h>
#include <wayland-egl-core.h>

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "clock.h"
#include "input.h"

// The TAB launcher panel.  Both headers are header-only contracts; the
// implementations live in overlay_vulkan.cpp / vulkan_loader.cpp and are only
// pulled in here when the panel is actually built, so a build without them
// still compiles this file unchanged.
#include "overlay_canvas.h"
#include "overlay_vulkan.h"
#include "vulkan_loader.h"

#include "phx/hostcall.h"
#include "phx/runtime.h"
#include <EGL/egl.h>

#include "presentation-time-client-protocol.h"
#include "wp-fifo-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

// The panel shows and edits the persisted settings, so it needs the config
// module; host/src is on this target's include path.
#include "config.h"

namespace phx {
namespace platform {

// Opaque holder declared in window.h.  Keeping the Wayland objects in a struct
// defined here means no Wayland type leaks into any other translation unit.
struct WindowState {
  // Named *_surf / *_win where the protocol name collides with a C type
  // (a member called `xdg_surface` changes the meaning of the typename).
  wl_display* display = nullptr;
  wl_registry* registry = nullptr;
  wl_compositor* compositor = nullptr;
  wl_shm* shm = nullptr;
  wl_seat* seat = nullptr;
  xdg_wm_base* wm_base = nullptr;
  wl_surface* surface = nullptr;
  xdg_surface* xdg_surf = nullptr;
  xdg_toplevel* toplevel = nullptr;
  wl_egl_window* egl_window = nullptr;

  // Optional protocols.  Both are absent on some compositors, so every use is
  // guarded: the xdg-shell + frame-callback path above is the fallback that
  // always works.
  wp_presentation* presentation = nullptr;       // authoritative timestamps
  wp_fifo_manager_v1* fifo_manager = nullptr;    // explicit refresh barrier
  wp_fifo_v1* fifo = nullptr;

  // wl_subcompositor is what lets the TAB panel be a subsurface *inside* this
  // window instead of a second toplevel: the panel then moves, hides and
  // resizes with the game, and it cannot be dragged out from under it.
  wl_subcompositor* subcompositor = nullptr;

  // ---- TAB launcher panel --------------------------------------------------
  // All of this is optional and all of it degrades to "no panel": a machine
  // without Vulkan, or a compositor without wl_subcompositor, still plays the
  // game normally.  `overlay_tried` records that we already attempted the
  // one-time init so a failure is not retried every frame.
  bool overlay_tried = false;
  bool overlay_ok = false;
  bool overlay_open = false;
  std::unique_ptr<platform::Canvas> overlay_canvas;
  std::unique_ptr<platform::OverlayVulkan> overlay_vk;
  std::string overlay_error;
  // Which row the current press started on, so a release can be matched against
  // it and a drag off the row cancels.  -1 when no press is outstanding.
  int overlay_press_row = -1;

// ---- Deferred resize ----------------------------------------------------
//
// Resizing a Unity game in place is expensive and ugly: the guest has to
// re-create its render target and every cached UI layout is rebuilt, and during
// an interactive drag that happens dozens of times per second.  So a configure
// does NOT resize the game.  It records a target here, the game keeps rendering
// at its old size, and the panel draws the old rectangle as an outline so the
// user can see what is being kept.  The target is applied once the drag ends.
//
// `width`/`height` stay at the OLD size while pending: those are what
// HostWindowSize hands the guest, so leaving them alone is what stops the guest
// from resizing.  The pending_* fields are only ever read by the host.
bool resize_pending = false;
// Set by the first toplevel configure, which is the window's own startup
// handshake rather than a user resize and is therefore applied immediately.
bool startup_configure_done = false;
// True once the guest has presented its first frame.  Kept because it is the
// honest answer to "is the game running", which the startup test above cannot
// use: the first configure arrives after the first frames have already drawn.
bool first_frame_presented = false;
uint32_t pending_width = 0;
uint32_t pending_height = 0;
// Raw compositor request, kept for the panel text so the user can see what was
// asked for even when it gets clamped away.
uint32_t pending_raw_width = 0;
uint32_t pending_raw_height = 0;
// CLOCK_MONOTONIC ns of the most recent configure, and how many arrived.  The
// settle fallback needs both: a compositor that grabs the pointer for its own
// resize handle never sends us the button release, so a quiet period is the only
// signal that the drag is over.
int64_t pending_last_ns = 0;
  // Swap cadence measured from the guest's own eglSwapBuffers calls.  This is the
  // number the player actually experiences, and unlike the nominal refresh rate
  // it is available on every compositor -- including a headless one that reports
  // wl_output.mode refresh_mhz=0 and implements no wp_presentation feedback.
  //
  // An exponential moving average over ~32 frames: a plain mean would smear a
  // hitch across a second, and the last-frame delta alone flickers too much.
  int64_t swap_last_ns = 0;
  int64_t swap_period_ema_ns = 0;
  int64_t swap_worst_ns = 0;
  int64_t swap_window_start_ns = 0;
  int64_t swap_window_worst_ns = 0;
int pending_configures = 0;

  // Latest wp_presentation_feedback, in CLOCK_MONOTONIC ns.
  int64_t presented_ns = 0;
  uint32_t presented_refresh_ns = 0;
  uint32_t presented_seq = 0;
  bool presented_valid = false;

  bool fifo_enabled = true;

  // Back pointer so the toplevel-configure handler can reuse Resize().
  HostWindow* window = nullptr;

  uint32_t width = 0;
  uint32_t height = 0;
  // See ToplevelConfigure: following the compositor's configure is what keeps
  // the guest's touch coordinates and its render target in step with the window
  // the user actually sees.  Set from PHX_WINDOW_HONOUR_CONFIGURE (default on).
  bool honour_configure = true;
  // PHX_WINDOW_LOCK_ASPECT=1 pins the window to exactly 16:9 instead of the
  // allowed band, for anyone who would rather not see letterboxing at all.
  bool lock_aspect = false;

  // ---- HiDPI ---------------------------------------------------------------
  //
  // Without wl_output the window has no idea the screen is 2.0 scale, so it
  // renders 1280x720 into a 1280x720 buffer and the compositor upscales that 2x.
  // The picture is soft, and text is the worst of it.
  //
  // The fix is the standard Wayland one: learn the scale, create the buffer at
  // logical_size * scale, and tell the surface the buffer scale so the compositor
  // maps it 1:1 onto device pixels instead of stretching it.  Everything that
  // deals in LOGICAL coordinates (configure sizes, pointer and touch positions)
  // keeps using width/height; only the buffer and the opaque region are in device
  // pixels.
  //
  // scale is the wl_output integer scale.  A fractional scale (1.25, 1.5) arrives
  // as the ceiling here, which over-renders slightly rather than under-rendering
  // -- the compositor downsamples, which looks better than upsampling.
  wl_output* output = nullptr;
  // Refresh rate advertised by wl_output.mode, in Hz.  This is the display's own
  // number and is available from the first round trip, unlike the measured
  // cadence (which needs frame callbacks) and unlike wp_presentation (which
  // headless sway does not implement at all).
  int32_t output_refresh_hz = 0;
  int32_t scale = 1;
  // PHX_WINDOW_SCALE overrides the detected scale; 0 or unset means detect.
  int32_t scale_override = 0;
  // True when state->scale has been changed but wl_surface.set_buffer_scale has
  // not been sent yet.  The declaration is deliberately deferred to just before
  // the swap that allocates a buffer of the new size (see ApplyPendingBufferScale
  // and phx::platform::ApplyPendingBufferScale, called from H_eglSwapBuffers).
  //
  // set_buffer_scale is PENDING surface state applied at the next commit, so
  // sending it as soon as wl_output reports a new scale pairs it with the buffer
  // that is still attached -- "old size + new scale" -- and the compositor kills
  // the connection with "Buffer size (1276x693) is not divisible by scale (2)".
  // That took the whole game down with a SIGSEGV in the graphics worker.
  bool scale_dirty = false;
  // The buffer Mesa hands us has an alpha channel and the guest writes alpha=0
  // in the areas it has not touched (Unity clears with glClearColor(0,0,0,0)).
  // Without an opaque region the compositor treats the whole surface as
  // premultiplied-transparent, so the game looks like an empty window.  Marking
  // the surface opaque tells the compositor to ignore alpha entirely.
  bool opaque_set = false;
  bool configured = false;
  bool closed = false;
  bool shown = false;
  bool fullscreen = false;
  std::string title;

  wl_callback* frame_callback = nullptr;   // in flight
  bool frame_pending = false;
  bool frame_done = false;

  int64_t last_frame_ns = 0;
  int64_t frame_period_ns = 0;
  int32_t refresh_hz = 0;

  HostWindow::InputCallback input_callback;

  int32_t pointer_x = 0;   // wl_fixed
  int32_t pointer_y = 0;
  // A mouse that merely hovers over the window must not touch the screen: the
  // guest has no notion of a hover and would treat every motion as a contact.
  // Only motion with the left button held is forwarded.
  bool pointer_down = false;

  // wl_touch gives real multi-touch with compositor-supplied timestamps, which
  // is what a touchscreen needs and what a mouse cannot provide.  Only the id
  // -> current position is kept: wl_touch has no "get position" call, so the
  // down/motion events have to record it and the up event has to read it back.
  std::unordered_map<int32_t, std::pair<float, float>> touch_points;
};

namespace {

std::mutex g_mutex;
// Guest token -> HostWindow.  Non-owning: a window the port created through
// CreateWindow() is owned by g_owned below, while a window host code created on
// the stack (the smoke test) must still be findable by its token, because
// eglCreateWindowSurface resolves the token back to the wl_egl_window.
std::unordered_map<uint32_t, platform::HostWindow*> g_windows;
std::vector<std::unique_ptr<platform::HostWindow>> g_owned;
uint32_t g_next_id = 1;
bool g_have_compositor = false;
std::string g_socket_error;

platform::HostWindow* g_last_swapped = nullptr;

// The wl_display of the most recently created window, whether or not it went
// through the guest-visible window table.  eglGetPlatformDisplay needs it, and
// the smoke test creates its window directly.
wl_display* g_current_display = nullptr;

// How long a resize drag must stay quiet before the pending size is applied.
//
// 400 ms by default: long enough that the preview is visible while a human is
// still adjusting, short enough that a compositor which grabbed the pointer for
// its own resize handle (sway, KWin and mutter all do, so the client never sees
// the button release) does not leave the window stuck at its old size.
//
// PHX_RESIZE_SETTLE_MS overrides it.  Raising it is also the only way to look
// at the preview with an automated resize, which is a single configure rather
// than a continuous drag.
int64_t ResizeSettleNs() {
  static const int64_t ns = [] {
    const char* env = std::getenv("PHX_RESIZE_SETTLE_MS");
    if (!env || !*env) return int64_t{400} * 1000 * 1000;
    const long long ms = std::strtoll(env, nullptr, 10);
    if (ms < 0) return int64_t{400} * 1000 * 1000;
    return static_cast<int64_t>(ms) * 1000 * 1000;
  }();
  return ns;
}


int64_t MonoNs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1000000000ll + ts.tv_nsec;
}

// Environment switches that default to ON need to distinguish "unset" from
// "set to something false".  getenv returning null means the default applies;
// "0", "no" and "false" mean off; anything else means on.
bool EnvIsTrue(const char* name) {
  const char* value = std::getenv(name);
  if (!value || !*value) return false;
  return !(std::strcmp(value, "0") == 0 || std::strcmp(value, "no") == 0 ||
           std::strcmp(value, "false") == 0 || std::strcmp(value, "off") == 0);
}

// The mirror of EnvIsTrue for switches that default to ON: an UNSET variable
// must read as "not false".  Writing this as !EnvIsTrue() is wrong, because
// EnvIsTrue() is false for unset AND for "0", so it would make an unset
// variable mean "explicitly disabled" -- which silently turned every default-on
// switch off and made the window ignore all resizes.
bool EnvIsFalse(const char* name) {
  const char* value = std::getenv(name);
  if (!value || !*value) return false;
  return std::strcmp(value, "0") == 0 || std::strcmp(value, "no") == 0 ||
         std::strcmp(value, "false") == 0 || std::strcmp(value, "off") == 0;
}

// ---- xdg_wm_base ----------------------------------------------------------

void WmBasePing(void*, xdg_wm_base* wm_base, uint32_t serial) {
  xdg_wm_base_pong(wm_base, serial);
}

const xdg_wm_base_listener kWmBaseListener = {WmBasePing};

// ---- xdg_surface ----------------------------------------------------------

void XdgSurfaceConfigure(void* data, xdg_surface* surface, uint32_t serial) {
  xdg_surface_ack_configure(surface, serial);
  auto* state = static_cast<WindowState*>(data);
  state->configured = true;
}

const xdg_surface_listener kXdgSurfaceListener = {XdgSurfaceConfigure};

// ---- xdg_toplevel ---------------------------------------------------------

// Resize policy.  The window is resizable, but only inside an aspect-ratio band
// so the compositor cannot hand the guest a shape Phigros' UI cannot lay out in.
//
// The guest asks for 1280x720 (16:9) and scales its own UI to whatever surface it
// is given, so a live resize works as long as the shape stays near 16:9.  Going
// outside that band is what breaks the layout: the game's UI is anchored to the
// screen edges and the playfield is laid out from the height, so a very wide or
// very tall window leaves the playfield off-centre or clipped.
//
// Rather than rejecting a configure outright (which some compositors answer by
// giving up on the window) the proposal is snapped back into the band, so a
// user dragging the corner still gets a window that follows them.
struct ResizeLimits {
  // Aspect expressed as width/height; 16:9 = 1.7778.
  static constexpr double kMinAspect = 16.0 / 9.0 - 0.16;  // ~1.62 (about 16:10)
  static constexpr double kMaxAspect = 16.0 / 9.0 + 0.16;  // ~1.94 (about 2:1)
  static constexpr uint32_t kMinWidth = 640;
  static constexpr uint32_t kMinHeight = 360;
  static constexpr uint32_t kMaxWidth = 3840;
  static constexpr uint32_t kMaxHeight = 2160;
  // The guest's native request, used as the reference shape.
  static constexpr double kNativeAspect = 16.0 / 9.0;
};

// True when the ratio is inside the allowed band.  A zero/negative height is
// rejected rather than divided by.
bool AspectAllowed(uint32_t width, uint32_t height) {
  if (width == 0 || height == 0) return false;
  const double aspect = static_cast<double>(width) / static_cast<double>(height);
  return aspect >= ResizeLimits::kMinAspect && aspect <= ResizeLimits::kMaxAspect;
}

// Snap a compositor-proposed size into the allowed band, preserving as much of
// the user's intent as possible.  When the ratio is already fine the size is
// only clamped to the min/max box and returned unchanged, so a normal drag is
// followed exactly.  When the ratio is outside the band the width is adjusted
// (not the height) because the playfield is laid out from the height: keeping
// the height the compositor asked for means the notes keep their size and only
// the side margins change.
//
// The logical size is also forced to a multiple of the buffer scale.  The
// compositor enforces this as a FATAL protocol error ("Buffer size (1276x693) is
// not divisible by scale (2)"), and a lost connection takes the whole game down
// with a SIGSEGV inside the graphics worker -- which is exactly what happened
// with the odd 693 that a title-bar-subtracted configure produces.  Rounding
// DOWN loses at most scale-1 device pixels on the right/bottom edge, which the
// compositor simply leaves as background.
void ClampToBand(uint32_t* width, uint32_t* height) {
  if (*width == 0 || *height == 0) return;
  if (*width < ResizeLimits::kMinWidth) *width = ResizeLimits::kMinWidth;
  if (*height < ResizeLimits::kMinHeight) *height = ResizeLimits::kMinHeight;
  if (*width > ResizeLimits::kMaxWidth) *width = ResizeLimits::kMaxWidth;
  if (*height > ResizeLimits::kMaxHeight) *height = ResizeLimits::kMaxHeight;
  if (!AspectAllowed(*width, *height)) {
    const double aspect = static_cast<double>(*width) / static_cast<double>(*height);
    double wanted = aspect < ResizeLimits::kMinAspect ? ResizeLimits::kMinAspect
                                                      : ResizeLimits::kMaxAspect;
    // Round to a whole pixel and re-check, because rounding can push the ratio a
    // hair outside the band at small sizes.
    uint32_t fixed = static_cast<uint32_t>(static_cast<double>(*height) * wanted + 0.5);
    if (fixed < ResizeLimits::kMinWidth) fixed = ResizeLimits::kMinWidth;
    if (fixed > ResizeLimits::kMaxWidth) fixed = ResizeLimits::kMaxWidth;
    *width = fixed;
    if (!AspectAllowed(*width, *height)) {
      // Fall back to the exact native ratio, which is always inside the band.
      *width = static_cast<uint32_t>(static_cast<double>(*height) * ResizeLimits::kNativeAspect + 0.5);
    }
  }
}

// Round a logical size down to a multiple of the buffer scale.  Separate from
// ClampToBand because it must also apply when the scale itself changes, which is
// not a configure at all.
void SnapToScale(uint32_t* width, uint32_t* height, uint32_t scale) {
  if (scale <= 1 || *width == 0 || *height == 0) return;
  *width -= *width % scale;
  *height -= *height % scale;
  if (*width == 0) *width = scale;
  if (*height == 0) *height = scale;
}

// What the guest asked for, as opposed to what the compositor handed back.
//
// ToplevelConfigure proposes a size that excludes the window decorations, so on
// a desktop that is 1280x720 minus a title bar -- e.g. 1276x693 here.  That is
// a shape change, not a scale change, and it is inside the allowed band, so it
// is honoured: the guest's poll loop picks the new size up, republishes the
// surface, and Unity re-creates its render target at the new geometry.
//
// The old behaviour (ignore the configure entirely and keep the buffer at
// 1280x720) made the touch coordinates wrong, because the compositor then
// scaled the buffer while the guest kept dividing by 1280x720: normalised 0.814
// mapped to guest pixel 564 while the button it was aimed at sat at image row
// 587.  Following the compositor keeps the two in step, and the touch scaler
// reads the live surface size rather than the initial one for the same reason.
//
// PHX_WINDOW_HONOUR_CONFIGURE=0 restores the fixed-size behaviour, and
// PHX_WINDOW_LOCK_ASPECT=1 pins the window to exactly 16:9.
void ToplevelConfigure(void* data, xdg_toplevel*, int32_t width, int32_t height,
                       wl_array*) {
  auto* state = static_cast<WindowState*>(data);
  // 0 means "client picks": keep the size we asked for.
  if (width <= 0 || height <= 0) return;
  if (!state->honour_configure) return;

  uint32_t w = static_cast<uint32_t>(width);
  uint32_t h = static_cast<uint32_t>(height);
  const uint32_t raw_w = w, raw_h = h;
  if (state->lock_aspect) {
    // Pin the width to the native ratio and keep the compositor's height.
    w = static_cast<uint32_t>(static_cast<double>(h) * ResizeLimits::kNativeAspect + 0.5);
    if (w < ResizeLimits::kMinWidth) w = ResizeLimits::kMinWidth;
    if (w > ResizeLimits::kMaxWidth) w = ResizeLimits::kMaxWidth;
  } else {
    ClampToBand(&w, &h);
  }

  // The FIRST toplevel configure is not a resize: it is the window's own startup
  // handshake, the answer to the size Create() asked for, usually 1276x693 once
  // a title bar is subtracted.  Deferring it would flash a preview at every
  // launch and hold the game's real size back by the settle time, so it is
  // applied at once.  Every configure after it is treated as a user resize.
  //
  // Neither `configured` nor "has the guest drawn a frame" can tell them apart:
  // measured here, xdg_surface.configure has already arrived AND frames 0-4 have
  // already rendered by the time this first toplevel.configure is delivered, so
  // both are true for the startup configure too.  Only the count works.
  if (!state->startup_configure_done) {
    state->startup_configure_done = true;
    state->window->Resize(w, h);
    if (state->overlay_ok) state->window->OverlaySyncToSurface();
    std::fprintf(stderr,
                 "[phx] window: initial configure %dx%d -> %ux%u (aspect %.3f)\n",
                 width, height, state->width, state->height,
                 state->height ? static_cast<double>(state->width) /
                                     static_cast<double>(state->height)
                               : 0.0);
    return;
  }

  // DEFERRED: record the target and leave the game alone.  See the
  // "Deferred resize" note on WindowState for why.
  //
  // `state->width/height` are deliberately NOT touched here.  They are what
  // HostWindowSize reports to the guest, so leaving them at the old size is
  // precisely what stops Unity from re-creating its render target mid-drag.
  state->pending_raw_width = raw_w;
  state->pending_raw_height = raw_h;
  state->pending_width = w;
  state->pending_height = h;
  state->pending_last_ns = MonoNs();
  ++state->pending_configures;
  const bool changes = (w != state->width) || (h != state->height);
  state->resize_pending = changes;

  if (!changes) {
    // The drag came back to where it started.  Drop the pending state so a
    // release does not "apply" a no-op, and so the panel stops showing the
    // outline.
    state->resize_pending = false;
  }

  // Grow the surface (and only the surface) to the compositor's size so the
  // window is fully ours while the drag is in flight.  Without this the new
  // area belongs to the compositor: the game sits top-left on black and a
  // subsurface -- which is clipped to its parent -- has nowhere to draw the
  // pre-resize rectangle.  state->width/height are untouched, so the guest is
  // still told the old size and keeps rendering at the old size into the
  // top-left corner of the larger buffer.
  state->window->ResizeSurfaceOnly(raw_w, raw_h);
  if (state->overlay_ok) state->window->OverlaySyncToSurface();

  // Only log when the target actually moved, or the first configure of a drag.
  // A drag emits dozens of configures and the log is already the user's biggest
  // complaint.
  if (changes || state->pending_configures <= 1) {
    std::fprintf(stderr,
                 "[phx] window: configure %dx%d -> target %dx%d (aspect %.3f), "
                 "game stays %ux%u, pending=%d\n",
                 width, height, static_cast<int>(w), static_cast<int>(h),
                 h ? static_cast<double>(w) / static_cast<double>(h) : 0.0,
                 state->width, state->height, state->resize_pending ? 1 : 0);
  }
}

// Applies a pending resize, if there is one.  Called when the drag ends: from
// PointerButton on release, and from the settle timer for compositors that grab
// the pointer and never send us the release.
void CommitPendingResize(WindowState* state, const char* why) {
  if (!state || !state->resize_pending) return;
  const uint32_t w = state->pending_width;
  const uint32_t h = state->pending_height;
  state->resize_pending = false;
  state->pending_configures = 0;
  if (state->window) {
    state->window->Resize(w, h);
    // The window is back to being the game's size, so the panel goes back to
    // being a docked column instead of a full-window drag preview.
    state->window->OverlaySyncToSurface();
  } else {
    state->width = w;
    state->height = h;
  }
  std::fprintf(stderr, "[phx] window: resize applied %ux%u (%s)\n", state->width,
               state->height, why);
}

void ToplevelClose(void* data, xdg_toplevel*) {
  static_cast<WindowState*>(data)->closed = true;
}

void ToplevelBounds(void*, xdg_toplevel*, int32_t width, int32_t height) {
  // Advisory only: the compositor suggests a bounding size, we keep ours.
  (void)width;
  (void)height;
}
void ToplevelCapabilities(void*, xdg_toplevel*, wl_array*) {}

// xdg_toplevel's listener grew members over the protocol versions; a partial
// initialiser is legal C and the unused slots stay null.
// xdg-shell 1.47 generated header: configure, close, configure_bounds,
// wm_capabilities.  Slots the header does not declare are a compile error, so
// this initialiser is version-exact on purpose.
const xdg_toplevel_listener kToplevelListener = {
    ToplevelConfigure,
    ToplevelClose,
    ToplevelBounds,
    ToplevelCapabilities,
};

// ---- wl_surface frame callback -------------------------------------------

void FrameDone(void* data, wl_callback* callback, uint32_t time) {
  wl_callback_destroy(callback);
  auto* state = static_cast<WindowState*>(data);
  state->frame_callback = nullptr;
  state->frame_pending = false;
  state->frame_done = true;

  int64_t now = MonoNs();
  if (state->last_frame_ns != 0) {
    int64_t delta = now - state->last_frame_ns;
    // Refuse nonsense (compositor clock jitter, resume from suspend).
    if (delta > 1000000 && delta < 1000000000) {
      state->frame_period_ns = delta;
      int32_t hz = static_cast<int32_t>(std::lround(1e9 / double(delta)));
      if (hz > 0 && hz <= 1000) state->refresh_hz = hz;
      // wp_presentation reports the output's nominal period directly, which is
      // steadier than differencing callbacks; use it when we have it.
      if (state->presented_refresh_ns > 1000000) {
        state->frame_period_ns = int64_t(state->presented_refresh_ns);
      }
    }
  }
  state->last_frame_ns = now;
  (void)time;
}

const wl_callback_listener kFrameListener = {FrameDone};

// ---- wl_seat / pointer / touch -------------------------------------------

void DeliverMotion(WindowState* state, uint32_t time) {
  if (!state->input_callback || state->width == 0 || state->height == 0) return;
  if (!state->pointer_down) return;  // hover only -- see pointer_down
  const float x = float(wl_fixed_to_double(state->pointer_x)) / float(state->width);
  const float y = float(wl_fixed_to_double(state->pointer_y)) / float(state->height);
  state->input_callback(2 /*move*/, x, y, 0, int64_t(time) * 1000000ll);
}

void PointerEnter(void* data, wl_pointer*, uint32_t, wl_surface* surface,
                  wl_fixed_t sx, wl_fixed_t sy) {
  auto* state = static_cast<WindowState*>(data);
  state->pointer_x = sx;
  state->pointer_y = sy;
  (void)surface;
}

void PointerLeave(void* data, wl_pointer*, uint32_t, wl_surface*) {
  auto* state = static_cast<WindowState*>(data);
  state->pointer_x = 0;
  state->pointer_y = 0;
  // Leaving the surface while held would otherwise strand a contact down for
  // the rest of the session, since no further button event will arrive.
  if (state->pointer_down) {
    state->pointer_down = false;
    if (state->input_callback) {
      state->input_callback(3 /*cancel*/, 0.0f, 0.0f, 0, 0);
    }
  }
}

void PointerMotion(void* data, wl_pointer*, uint32_t time, wl_fixed_t sx, wl_fixed_t sy) {
  auto* state = static_cast<WindowState*>(data);
  state->pointer_x = sx;
  state->pointer_y = sy;
  DeliverMotion(state, time);
}

void PointerButton(void* data, wl_pointer*, uint32_t, uint32_t time, uint32_t button,
                   uint32_t state_value) {
  auto* state = static_cast<WindowState*>(data);

  // Normalise against the size the window had when the press began, i.e. BEFORE
  // committing.  Committing first would resize the window and then divide the
  // pointer position by the NEW size, so the release would be delivered to the
  // game at the wrong place -- and a release that lands off its press makes the
  // game treat the whole gesture as a cancel.  The press and the release must be
  // in the same coordinate space.
  const float old_w = state->width > 0 ? float(state->width) : 1.0f;
  const float old_h = state->height > 0 ? float(state->height) : 1.0f;
  const float x = float(wl_fixed_to_double(state->pointer_x)) / old_w;
  const float y = float(wl_fixed_to_double(state->pointer_y)) / old_h;

  // The drag is over once the button comes back up: this is the commit point for
  // a deferred resize.  It has to run even when no touch would be delivered to
  // the game, hence it sits outside the `!state->input_callback` early return.
  if (button == 0x110 /*BTN_LEFT*/ && state_value == 0) {
    CommitPendingResize(state, "pointer release");
  }

  if (!state->input_callback || state->width == 0 || state->height == 0) return;
  if (button != 0x110 /*BTN_LEFT*/) return;
  state->pointer_down = state_value != 0;
  // wl_pointer.button state: 1 = pressed, 0 = released.
  state->input_callback(state_value ? 0 : 1, x, y, 0, int64_t(time) * 1000000ll);
}
void PointerAxis(void*, wl_pointer*, uint32_t, uint32_t, wl_fixed_t) {}
void PointerFrame(void*, wl_pointer*) {}
void PointerAxisSource(void*, wl_pointer*, uint32_t) {}
void PointerAxisStop(void*, wl_pointer*, uint32_t, uint32_t) {}
void PointerAxisDiscrete(void*, wl_pointer*, uint32_t, int32_t) {}
void PointerAxisValue120(void*, wl_pointer*, uint32_t, int32_t) {}
void PointerAxisRelativeDirection(void*, wl_pointer*, uint32_t, uint32_t) {}

const wl_pointer_listener kPointerListener = {
    PointerEnter, PointerLeave, PointerMotion, PointerButton, PointerAxis,
    PointerFrame, PointerAxisSource, PointerAxisStop, PointerAxisDiscrete,
    PointerAxisValue120, PointerAxisRelativeDirection,
};

wl_pointer* g_pointer = nullptr;
wl_touch* g_touch = nullptr;

// ---- wl_touch --------------------------------------------------------------
//
// A touchscreen is the primary target for a rhythm game, and wl_touch is part of
// core wayland-client, so no extra protocol XML is needed.  Unlike wl_pointer it
// carries a per-contact id, which is exactly what Phigros needs: drag notes
// require two simultaneous fingers, and the guest already keys its pointer
// tracking by pointer_id.
//
// Timestamps come from the compositor (the `time` argument, in ms on the
// compositor's monotonic clock), so they are independent of our own event loop
// latency.  That is the property the guest relies on for hit judgement.

void DeliverTouch(WindowState* state, int32_t action, int32_t id, wl_fixed_t sx,
                  wl_fixed_t sy, uint32_t time) {
  if (!state->input_callback || state->width == 0 || state->height == 0) return;
  const float x = float(wl_fixed_to_double(sx)) / float(state->width);
  const float y = float(wl_fixed_to_double(sy)) / float(state->height);
  state->input_callback(action, x, y, id, int64_t(time) * 1000000ll);
}

void TouchDown(void* data, wl_touch*, uint32_t serial, uint32_t time,
               wl_surface* surface, int32_t id, wl_fixed_t sx, wl_fixed_t sy) {
  auto* state = static_cast<WindowState*>(data);
  (void)serial;
  (void)surface;
  state->touch_points[id] = {float(wl_fixed_to_double(sx)) / float(state->width),
                             float(wl_fixed_to_double(sy)) / float(state->height)};
  DeliverTouch(state, 0 /*down*/, id, sx, sy, time);
}

void TouchUp(void* data, wl_touch*, uint32_t serial, uint32_t time, int32_t id) {
  auto* state = static_cast<WindowState*>(data);
  (void)serial;
  // wl_touch.up carries no position, so report the last known one; Phigros
  // scores the release point, so a stale coordinate would misplace a hold end.
  // Read it BEFORE committing: the stored point was normalised against the old
  // window size, and the commit changes that size.
  auto it = state->touch_points.find(id);
  const float x = it == state->touch_points.end() ? 0.0f : it->second.first;
  const float y = it == state->touch_points.end() ? 0.0f : it->second.second;

  // A touch release also ends a resize drag (touchscreen resize handles).
  if (state->touch_points.empty() || state->touch_points.size() == 1) {
    CommitPendingResize(state, "touch release");
  }
  if (it != state->touch_points.end()) state->touch_points.erase(it);
  if (!state->input_callback) return;
  state->input_callback(1 /*up*/, x, y, id, int64_t(time) * 1000000ll);
}

void TouchMotion(void* data, wl_touch*, uint32_t time, int32_t id, wl_fixed_t sx,
                 wl_fixed_t sy) {
  auto* state = static_cast<WindowState*>(data);
  state->touch_points[id] = {float(wl_fixed_to_double(sx)) / float(state->width),
                             float(wl_fixed_to_double(sy)) / float(state->height)};
  DeliverTouch(state, 2 /*move*/, id, sx, sy, time);
}

void TouchFrame(void*, wl_touch*) {}
void TouchCancel(void* data, wl_touch*) {
  // The compositor took the sequence away (e.g. a gesture).  Every live contact
  // must be released or the guest keeps a pointer stuck down forever.
  auto* state = static_cast<WindowState*>(data);
  if (!state->input_callback) {
    state->touch_points.clear();
    return;
  }
  for (const auto& entry : state->touch_points) {
    state->input_callback(3 /*cancel*/, entry.second.first, entry.second.second,
                          entry.first, 0);
  }
  state->touch_points.clear();
}
void TouchShape(void*, wl_touch*, int32_t, wl_fixed_t, wl_fixed_t) {}
void TouchOrientation(void*, wl_touch*, int32_t, wl_fixed_t) {}

const wl_touch_listener kTouchListener = {
    TouchDown, TouchUp, TouchMotion, TouchFrame, TouchCancel,
    TouchShape, TouchOrientation,
};

// ---- wl_keyboard: the TAB hotkey -----------------------------------------
//
// The guest never sees the keyboard -- it drives a touch UI -- so nothing here
// forwards a key to the game.  The only key this process cares about is TAB,
// which toggles the launcher panel.  That is deliberately the host's business:
// the panel has to work when the game itself is wedged, which is the whole
// point of having a "reset" action.
//
// No xkb keymap is compiled: a full keymap would mean linking libxkbcommon for
// a handful of keys.  Instead the raw evdev keycode is compared against the
// constants we need.  Linux input event codes are stable ABI.
//
// Declared before SeatCapabilities, which creates the keyboard.

constexpr uint32_t kEvdevKeyEsc = 1;
constexpr uint32_t kEvdevKeyTab = 15;
constexpr uint32_t kEvdevKeyEnter = 28;
constexpr uint32_t kEvdevKeySpace = 57;
constexpr uint32_t kEvdevKeyUp = 103;
constexpr uint32_t kEvdevKeyDown = 108;

wl_keyboard* g_keyboard = nullptr;

void KeyboardKeymap(void*, wl_keyboard*, uint32_t, int32_t fd, uint32_t size) {
  // The compositor hands us a keymap fd we do not use.  It must still be closed
  // or the fd leaks once per keyboard.
  if (fd >= 0) ::close(fd);
}

void KeyboardEnter(void*, wl_keyboard*, uint32_t, wl_surface*, wl_array*) {}
void KeyboardLeave(void*, wl_keyboard*, uint32_t, wl_surface*) {}

void KeyboardKey(void* data, wl_keyboard*, uint32_t serial, uint32_t time,
                 uint32_t key, uint32_t state) {
  auto* st = static_cast<WindowState*>(data);
  if (!st || !st->window) return;
  // Only the panel's own keys are consumed here.  The guest never sees the
  // keyboard -- it drives a touch UI -- so an unconsumed key is simply dropped,
  // and deliberately not forwarded as a fake touch.
  st->window->OverlayHandleKey(key, state);
}

void KeyboardModifiers(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t,
                       uint32_t, uint32_t) {}
void KeyboardRepeatInfo(void*, wl_keyboard*, int32_t, int32_t) {}

const wl_keyboard_listener kKeyboardListener = {
    KeyboardKeymap, KeyboardEnter, KeyboardLeave, KeyboardKey,
    KeyboardModifiers, KeyboardRepeatInfo};

void SeatCapabilities(void* data, wl_seat* seat, uint32_t capabilities) {
  auto* state = static_cast<WindowState*>(data);
  const bool has_pointer = capabilities & WL_SEAT_CAPABILITY_POINTER;
  if (has_pointer && !g_pointer) {
    g_pointer = wl_seat_get_pointer(seat);
    wl_pointer_add_listener(g_pointer, &kPointerListener, state);
  } else if (!has_pointer && g_pointer) {
    wl_pointer_destroy(g_pointer);
    g_pointer = nullptr;
  }

  // wl_touch and wl_pointer are independent capabilities: a touchscreen reports
  // touch, a mouse reports pointer, and many devices report both.
  const bool has_touch = capabilities & WL_SEAT_CAPABILITY_TOUCH;
  if (has_touch && !g_touch) {
    g_touch = wl_seat_get_touch(seat);
    wl_touch_add_listener(g_touch, &kTouchListener, state);
    std::fprintf(stderr, "[phx] window: wl_touch available (multi-touch enabled)\n");
  } else if (!has_touch && g_touch) {
    wl_touch_destroy(g_touch);
    g_touch = nullptr;
  }

  // The keyboard exists only for the TAB hotkey.  A seat without a keyboard
  // (a touch-only tablet, some headless setups) simply gets no panel toggle;
  // the panel itself still initialises and can still be opened by other means.
  const bool has_keyboard = capabilities & WL_SEAT_CAPABILITY_KEYBOARD;
  if (has_keyboard && !g_keyboard) {
    g_keyboard = wl_seat_get_keyboard(seat);
    if (g_keyboard) {
      wl_keyboard_add_listener(g_keyboard, &kKeyboardListener, state);
      std::fprintf(stderr, "[phx] window: wl_keyboard available (TAB toggles the panel)\n");
    }
  } else if (!has_keyboard && g_keyboard) {
    wl_keyboard_destroy(g_keyboard);
    g_keyboard = nullptr;
  }
}

void SeatName(void*, wl_seat*, const char*) {}

const wl_seat_listener kSeatListener = {SeatCapabilities, SeatName};

// ---- wl_keyboard: the TAB hotkey -----------------------------------------
//
// The guest never sees the keyboard -- it drives a touch UI -- so nothing here
// forwards a key to the game.  The only key this process cares about is TAB,
// ---- wp_fifo_v1 -----------------------------------------------------------

// wp_fifo_v1 is the protocol-level equivalent of EGL's FIFO swap interval: an
// update carrying "set_barrier" cannot become active more than once per refresh
// cycle.  Frame callbacks already throttle us, so this is belt and braces for
// the case where the compositor latches a late frame; the request is
// double-buffered, so arming it after a completed frame covers whatever commit
// comes next -- including Mesa's own commit inside eglSwapBuffers, which we
// cannot hook from here.
//
// Every use is guarded: sway 1.11 does not advertise wp_fifo_manager_v1, so the
// frame-callback path is the one that actually runs there.  Setting
// PHX_NO_FIFO=1 disables it on compositors that do.
void ArmFifoBarrier(WindowState* state) {
  if (state->fifo && state->fifo_enabled) wp_fifo_v1_set_barrier(state->fifo);
}

// ---- wp_presentation ------------------------------------------------------

// The compositor reports the *actual* page-flip time and the output refresh
// period here, which is strictly better than differencing our own frame
// callbacks (those are sent at commit/latch time, not at scanout).  Mesa also
// consumes these timestamps for eglGetFrameTimestamps-style feedback, so the
// same data the guest's Choreographer would want is already in one place.
// NOTE: the generated header declares a *function* named
// wp_presentation_feedback() (the request), which hides the struct name in C++,
// so every mention of the type must be spelled `struct wp_presentation_feedback`.
void PresentationPresented(void* data, struct wp_presentation_feedback*,
                           uint32_t tv_sec_hi, uint32_t tv_sec_lo,
                           uint32_t tv_nsec, uint32_t refresh, uint32_t seq_hi,
                           uint32_t seq_lo, uint32_t flags) {
  auto* state = static_cast<WindowState*>(data);
  const int64_t seconds = (int64_t(tv_sec_hi) << 32) | int64_t(tv_sec_lo);
  state->presented_ns = seconds * 1000000000ll + int64_t(tv_nsec);
  state->presented_refresh_ns = refresh;
  state->presented_seq = seq_lo;
  state->presented_valid = true;
  if (refresh > 1000000 && refresh < 1000000000) {
    const int32_t hz = static_cast<int32_t>(std::lround(1e9 / double(refresh)));
    if (hz > 0 && hz <= 1000) state->refresh_hz = hz;
  }
  (void)flags;
  (void)seq_hi;
}

void PresentationSyncOutput(void*, struct wp_presentation_feedback*, wl_output*) {}

void PresentationDiscarded(void*, struct wp_presentation_feedback*) {}

// All three members: sync_output, presented, discarded.
const wp_presentation_feedback_listener kPresentationFeedbackListener = {
    PresentationSyncOutput,
    PresentationPresented,
    PresentationDiscarded,
};

// ---- wl_registry ----------------------------------------------------------

// ---- wl_output ------------------------------------------------------------
//
// The only source of the output scale.  wl_output is core Wayland, so no extra
// protocol header is needed and it is present on every compositor.  Only the
// scale is used; the geometry and mode events are ignored because the window
// already follows the compositor's configure and needs no output placement.
//
// Forward declarations: OutputScale reacts to a live scale change by re-declaring
// the buffer scale and re-creating the buffer, and both helpers live further down
// next to the surface code they belong with.
void ApplyBufferScale(WindowState* state);
void ApplyOpaqueRegion(WindowState* state);
void OutputGeometry(void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*,
                    const char*, int32_t) {}

// wl_output.mode: flags, width, height, refresh.  `refresh` is in millihertz.
// This listener used to be an empty stub, which is why the panel showed an
// unknown refresh rate: the only sources in the tree were wp_presentation
// feedback (absent on headless sway) and frame-callback differencing (never
// armed, because the guest presents through eglSwapBuffers rather than through
// phx.window.swap, so RequestFrame() is never called).
void OutputMode(void* data, wl_output*, uint32_t flags, int32_t width, int32_t height,
                int32_t refresh_mhz) {
  auto* state = static_cast<WindowState*>(data);
  if (!state) return;
  // WL_OUTPUT_MODE_CURRENT (0x1) is the mode in use; prefer it, but accept any
  // mode so a compositor that only reports one still yields a number.
  const bool current = (flags & 0x1) != 0;
  if (!current && state->output_refresh_hz > 0) return;
  if (refresh_mhz <= 0) return;
  const int32_t hz = static_cast<int32_t>(std::lround(refresh_mhz / 1000.0));
  if (hz <= 0 || hz > 1000) return;
  state->output_refresh_hz = hz;
  std::fprintf(stderr, "[phx] window: output mode %dx%d @ %d Hz%s\n", width, height, hz,
               current ? " (current)" : "");
}

void OutputDone(void*, wl_output*) {}

// wl_output v4 adds name/description.  They are unused, but the listener struct
// has to be initialised in full or the trailing members are left as null
// function pointers -- harmless only because the compositor we bind is v2, and a
// -Wmissing-field-initializers warning otherwise.
void OutputName(void*, wl_output*, const char*) {}
void OutputDescription(void*, wl_output*, const char*) {}

void OutputScale(void* data, wl_output*, int32_t factor) {
  auto* state = static_cast<WindowState*>(data);
  if (!state || factor <= 0) return;
  if (factor == state->scale) return;
  if (state->scale_override > 0) return;  // PHX_WINDOW_SCALE wins over the output
  // Only the scale in force when the window is CREATED is ever used.  Changing
  // it on a live surface cannot be made safe from the client side:
  // wl_surface.set_buffer_scale is pending state applied at the next commit, and
  // Mesa keeps its existing back buffer across a wl_egl_window_resize, so the
  // commit that first carries the new scale still attaches a buffer of the OLD
  // size.  The compositor then kills the connection with
  //   "Buffer size (1276x693) is not divisible by scale (2)"
  // and the game dies with a SIGSEGV in the graphics worker.  Deferring the
  // request to just before eglSwapBuffers does not help -- that was tried and
  // failed the same way.
  //
  // So a later change is reported and ignored: the buffer stays at
  // logical * (scale at creation), which the compositor scales as needed.  The
  // cost is a window dragged from a 2.0 screen to a 1.0 one keeps rendering at
  // 2x (oversampled, still correct); the benefit is that the window the player
  // actually opens on their 2.0 display is created at 2x and is crisp, and no
  // scale change can ever take the game down.
  if (state->window) {
    std::fprintf(stderr,
                 "[phx] window: output scale is now %d but this window keeps "
                 "buffer scale %d (a live change would pair it with the attached "
                 "buffer and kill the connection); restart to re-scale\n",
                 factor, state->scale);
    return;
  }
  state->scale = factor;
  std::fprintf(stderr, "[phx] window: output scale %d\n", factor);
}

const wl_output_listener kOutputListener = {
    OutputGeometry, OutputMode, OutputDone, OutputScale, OutputName, OutputDescription};

void RegistryGlobal(void* data, wl_registry* registry, uint32_t name,
                    const char* interface, uint32_t version) {
  auto* state = static_cast<WindowState*>(data);
  if (std::strcmp(interface, wl_compositor_interface.name) == 0) {
    state->compositor = static_cast<wl_compositor*>(
        wl_registry_bind(registry, name, &wl_compositor_interface,
                         version < 4 ? version : 4));
  } else if (std::strcmp(interface, wl_shm_interface.name) == 0) {
    state->shm = static_cast<wl_shm*>(
        wl_registry_bind(registry, name, &wl_shm_interface, 1));
  } else if (std::strcmp(interface, wl_seat_interface.name) == 0) {
    state->seat = static_cast<wl_seat*>(
        wl_registry_bind(registry, name, &wl_seat_interface, version < 7 ? version : 7));
    wl_seat_add_listener(state->seat, &kSeatListener, state);
  } else if (std::strcmp(interface, wp_presentation_interface.name) == 0) {
    state->presentation = static_cast<wp_presentation*>(
        wl_registry_bind(registry, name, &wp_presentation_interface, 1));
  } else if (std::strcmp(interface, wp_fifo_manager_v1_interface.name) == 0) {
    state->fifo_manager = static_cast<wp_fifo_manager_v1*>(
        wl_registry_bind(registry, name, &wp_fifo_manager_v1_interface, 1));
  } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0) {
    state->wm_base = static_cast<xdg_wm_base*>(
        wl_registry_bind(registry, name, &xdg_wm_base_interface, 1));
    xdg_wm_base_add_listener(state->wm_base, &kWmBaseListener, state);
  } else if (std::strcmp(interface, wl_subcompositor_interface.name) == 0) {
    // Needed only by the TAB panel.  Absent here means the game simply runs
    // without a launcher panel; it is never required to play.
    state->subcompositor = static_cast<wl_subcompositor*>(
        wl_registry_bind(registry, name, &wl_subcompositor_interface, 1));
  } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
    // Bind the first output only: the scale of one output is what the buffer
    // needs, and a second binding would only give us a scale we discard.
    if (!state->output) {
      state->output = static_cast<wl_output*>(
          wl_registry_bind(registry, name, &wl_output_interface, version < 2 ? version : 2));
      if (state->output) wl_output_add_listener(state->output, &kOutputListener, state);
    }
  }
}

void RegistryGlobalRemove(void*, wl_registry*, uint32_t) {}

const wl_registry_listener kRegistryListener = {RegistryGlobal, RegistryGlobalRemove};

// ---- vsync source ---------------------------------------------------------

// Bridges the window's measured frame period into phx::platform::VsyncSource.
// The clock polls it on every phx.clock.vsync_* hostcall, so it must not block
// or dispatch the Wayland queue.
class WindowVsyncSource final : public platform::VsyncSource {
 public:
  int64_t PeriodNs() override {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_last_swapped) {
      int64_t period = g_last_swapped->LastFramePeriodNs();
      if (period > 0) return period;
    }
    return 0;
  }

  int64_t NextDeadlineNs() override {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_last_swapped) return 0;
    return g_last_swapped->NextDeadlineNs();
  }
};

WindowVsyncSource g_vsync_source;
bool g_vsync_installed = false;

}  // namespace

// ---------------------------------------------------------------------------
// HostWindow

namespace {

// Marks the whole surface opaque.  Mesa's wl_egl implementation hands the
// compositor an ARGB buffer and Unity clears to (0,0,0,0), so every pixel the
// game does not paint is premultiplied-transparent.  An opaque region makes the
// compositor drop the alpha channel for this surface, which is what the 鸿蒙
// adapter got for free from HarmonyOS's window compositor.
void ApplyOpaqueRegion(WindowState* state) {
  if (!state || !state->surface || !state->compositor) return;
  if (state->width == 0 || state->height == 0) return;
  wl_region* region = wl_compositor_create_region(state->compositor);
  if (!region) return;
  // The opaque region is expressed in buffer (device) pixels, not surface-local
  // logical ones: wl_surface.set_opaque_region takes coordinates in the same
  // space as the attached buffer, which is scaled.  Using the logical size here
  // would leave the bottom-right corner of a HiDPI buffer marked transparent,
  // and the guest writes alpha=0 where it has not drawn.
  const int32_t scale = state->scale > 0 ? state->scale : 1;
  wl_region_add(region, 0, 0, static_cast<int32_t>(state->width) * scale,
                static_cast<int32_t>(state->height) * scale);
  wl_surface_set_opaque_region(state->surface, region);
  wl_region_destroy(region);
  state->opaque_set = true;
}

// Declare the buffer scale to the compositor.  Without this a buffer that is
// already in device pixels gets stretched a further `scale` times, so the game
// would appear at 2x its intended size on a 2.0 screen - the mirror image of the
// blur we are fixing.  Requires wl_surface version 3 or later; every compositor
// that supports xdg-shell provides it, but the call is still guarded because
// sending an unsupported request is a fatal protocol error.
//
// This function only RECORDS the intent (state->scale_dirty); the request is
// sent by ApplyPendingBufferScale immediately before the swap that allocates a
// buffer at the new size.  Sending it here would commit the old buffer with the
// new scale, which is fatal -- see the scale_dirty comment.
void ApplyBufferScale(WindowState* state) {
  if (!state || !state->surface) return;
  const int32_t scale = state->scale > 0 ? state->scale : 1;
  if (wl_surface_get_version(state->surface) < 3) {
    if (scale != 1) {
      std::fprintf(stderr,
                   "[phx] window: wl_surface v%u cannot set a buffer scale; "
                   "rendering at 1x (window will look soft)\n",
                   static_cast<unsigned>(wl_surface_get_version(state->surface)));
      state->scale = 1;
      state->scale_dirty = false;
    }
    return;
  }
  if (wl_surface_get_version(state->surface) >= 6) {
    // v6 carries the preferred scale in the configure; set_buffer_scale still
    // has to be sent by the client for the buffer we actually attach.
  }
  state->scale_dirty = true;
}

// Send wl_surface.set_buffer_scale when one is pending.  Called immediately
// before eglSwapBuffers, i.e. after Mesa has been told the new buffer size by
// wl_egl_window_resize but before it allocates and attaches the buffer.  That
// ordering is what keeps every commit legal: the buffer attached by the swap
// that follows is always the new-size one, and set_buffer_scale is never paired
// with a stale buffer.
//
// Returns the scale now in effect (1 when the surface cannot carry one).
int32_t ApplyPendingBufferScale(WindowState* state) {
  if (!state || !state->surface || !state->scale_dirty) {
    return state && state->scale > 0 ? state->scale : 1;
  }
  state->scale_dirty = false;
  const int32_t scale = state->scale > 0 ? state->scale : 1;
  if (wl_surface_get_version(state->surface) < 3) {
    state->scale = 1;
    return 1;
  }
  wl_surface_set_buffer_scale(state->surface, scale);
  std::fprintf(stderr, "[phx] window: buffer scale declared %d (logical %ux%u -> buffer %ux%u)\n",
               scale, state->width, state->height,
               state->width * static_cast<uint32_t>(scale),
               state->height * static_cast<uint32_t>(scale));
  return scale;
}

}  // namespace

// Send wl_surface.set_buffer_scale for every window that has a pending one.
// Called from H_eglSwapBuffers, i.e. after wl_egl_window_resize has told Mesa
// the new buffer size and before Mesa allocates and attaches the buffer inside
// the swap.  That is the only window of time in which declaring a new scale
// cannot pair it with a stale buffer.
//
// Deliberately outside the anonymous namespace above: this is the definition of
// the declaration in window.h, so it needs external linkage.
void ApplyPendingBufferScaleForSwap() {
  std::lock_guard<std::mutex> lock(g_mutex);
  for (auto& entry : g_windows) {
    platform::HostWindow* window = entry.second;
    if (!window) continue;
    WindowState* state = window->MutableState();
    if (!state || !state->scale_dirty) continue;
    ApplyPendingBufferScale(state);
  }
}

// Defined further down with the rest of the panel code; declared here because
// PumpOverlayForSwap() sits next to the other swap-path hooks.
namespace {
std::string OverlayFontPath();
}  // namespace

// Gives every live window's panel first refusal on a normalised pointer event.
// Called from InputInject(), which is the one place every input source funnels
// through, so the gate cannot be bypassed by choosing a different backend.
bool PanelConsumeInput(int32_t action, float norm_x, float norm_y) {
  std::lock_guard<std::mutex> lock(g_mutex);
  for (auto& entry : g_windows) {
    platform::HostWindow* window = entry.second;
    if (window && window->OverlayHandlePointer(action, norm_x, norm_y)) return true;
  }
  return false;
}

// Runs the TAB panel once per presented frame.
//
// The game never calls phx.window.swap -- it presents through the proxied
// eglSwapBuffers, which is the hostcall that actually runs once per frame.  So
// the panel hangs off the swap, not off the window hostcall.
//
// Ordering is the whole point.  The guest's eglSwapBuffers has just committed
// the parent surface, and OverlayVulkan::Present() may then wait on the
// compositor's frame callback for the subsurface.  Drawing the panel *after* the
// parent's commit means the panel can never be the thing that keeps the parent
// from being committed -- the failure mode the overlay's own notes warn about.
//
// This must never be able to break rendering: every failure path inside leaves
// the panel absent and the game's frame untouched.
void PumpOverlayForSwap() {
  std::lock_guard<std::mutex> lock(g_mutex);
  for (auto& entry : g_windows) {
    platform::HostWindow* window = entry.second;
    if (!window) continue;
    window->NoteFramePresented();
    window->OverlayInitOnce(OverlayFontPath().c_str());
    window->OverlayPump();
  }
}

HostWindow::~HostWindow() {
  Destroy();
}

bool HostWindow::Create(uint32_t width, uint32_t height, const std::string& title) {
  if (state_) return true;

  auto state = std::make_unique<WindowState>();
  state->width = width ? width : 1280;
  state->height = height ? height : 720;
  state->title = title;
  // Resizing is on by default; PHX_WINDOW_HONOUR_CONFIGURE=0 restores the old
  // fixed-size behaviour, and PHX_WINDOW_LOCK_ASPECT=1 pins the ratio to 16:9.
  state->honour_configure = !EnvIsFalse("PHX_WINDOW_HONOUR_CONFIGURE");
  state->lock_aspect = EnvIsTrue("PHX_WINDOW_LOCK_ASPECT");

  state->display = wl_display_connect(nullptr);
  if (!state->display) {
    g_socket_error = std::getenv("WAYLAND_DISPLAY")
                         ? std::string("cannot connect to ") + std::getenv("WAYLAND_DISPLAY")
                         : std::string("WAYLAND_DISPLAY is not set");
    std::fprintf(stderr, "[phx] window: no compositor (%s); using surfaceless fallback\n",
                 g_socket_error.c_str());
    return false;
  }

  state->registry = wl_display_get_registry(state->display);
  wl_registry_add_listener(state->registry, &kRegistryListener, state.get());
  // Two round trips: globals, then the xdg_wm_base ping that follows binding.
  if (wl_display_roundtrip(state->display) < 0 ||
      wl_display_roundtrip(state->display) < 0) {
    std::fprintf(stderr, "[phx] window: Wayland roundtrip failed\n");
    wl_display_disconnect(state->display);
    return false;
  }

  if (!state->compositor || !state->wm_base) {
    std::fprintf(stderr,
                 "[phx] window: compositor lacks %s%s; using surfaceless fallback\n",
                 state->compositor ? "" : "wl_compositor",
                 state->wm_base ? "" : (state->compositor ? "xdg_wm_base" : " + xdg_wm_base"));
    wl_display_disconnect(state->display);
    return false;
  }

  state->surface = wl_compositor_create_surface(state->compositor);
  state->xdg_surf = xdg_wm_base_get_xdg_surface(state->wm_base, state->surface);
  xdg_surface_add_listener(state->xdg_surf, &kXdgSurfaceListener, state.get());
  state->toplevel = xdg_surface_get_toplevel(state->xdg_surf);
  xdg_toplevel_add_listener(state->toplevel, &kToplevelListener, state.get());
  xdg_toplevel_set_title(state->toplevel, state->title.c_str());
  xdg_toplevel_set_app_id(state->toplevel, "com.PigeonGames.Phigros");
  // Tell the compositor the range it may propose.  Without a minimum a user can
  // drag the window down to a few pixels, at which point the guest's render
  // target is smaller than the playfield and the notes are simply unreachable;
  // without a maximum a 4K fullscreen drag makes llvmpipe do four times the
  // fill work.  These are hints, so the band clamp in ToplevelConfigure still
  // has to run -- a compositor is free to ignore them.
  xdg_toplevel_set_min_size(state->toplevel, static_cast<int32_t>(ResizeLimits::kMinWidth),
                            static_cast<int32_t>(ResizeLimits::kMinHeight));
  xdg_toplevel_set_max_size(state->toplevel, static_cast<int32_t>(ResizeLimits::kMaxWidth),
                            static_cast<int32_t>(ResizeLimits::kMaxHeight));

  // Resolve the output scale before the first commit, so the very first buffer
  // is already the right size.  wl_output.scale is delivered as an ordinary
  // event, so it needs one more round trip; without it the first frame would be
  // 1x and then re-created, which shows up as a visible flash at startup.
  {
    const char* override_env = std::getenv("PHX_WINDOW_SCALE");
    if (override_env && *override_env) {
      int v = std::atoi(override_env);
      state->scale_override = v > 0 ? v : 0;
      if (v > 0) state->scale = v;
    }
  }
  if (state->scale_override == 0 && state->output) {
    wl_display_roundtrip(state->display);
    wl_display_roundtrip(state->display);
  }
  // An absurd scale would make llvmpipe allocate an enormous buffer; cap it.
  if (state->scale > 4) state->scale = 4;
  if (state->scale < 1) state->scale = 1;

  // The initial commit produces the first configure; the EGL window must not be
  // created before it (Mesa would use a size the compositor is about to
  // change).
  wl_surface_commit(state->surface);
  while (!state->configured && !state->closed) {
    if (wl_display_dispatch(state->display) < 0) {
      std::fprintf(stderr, "[phx] window: compositor closed during startup\n");
      wl_display_disconnect(state->display);
      return false;
    }
  }

  // Declare the buffer scale BEFORE creating the EGL window, so the first
  // allocation already matches what the compositor expects.
  ApplyBufferScale(state.get());

  state->egl_window = wl_egl_window_create(
      state->surface, static_cast<int>(state->width) * state->scale,
      static_cast<int>(state->height) * state->scale);
  if (!state->egl_window) {
    std::fprintf(stderr, "[phx] window: wl_egl_window_create failed\n");
    wl_display_disconnect(state->display);
    return false;
  }

  // One fifo object per surface (the protocol errors out on a second one), so it
  // is created once here and never per frame.
  if (state->fifo_manager && std::getenv("PHX_NO_FIFO") == nullptr) {
    state->fifo = wp_fifo_manager_v1_get_fifo(state->fifo_manager, state->surface);
  }

  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_current_display = state->display;
    id_ = g_next_id++;
    state_ = state.release();
    state_->window = this;
    g_windows[id_] = this;
    g_have_compositor = true;
  }

  // Wire Wayland pointer events into the shared input queue.  Without this the
  // window receives no desktop input at all: DeliverMotion/PointerButton are
  // fully implemented but drop every event unless state_->input_callback is
  // set, and nothing else ever sets it.  The callback therefore has to be
  // installed here, at the one place that knows both the window and the input
  // backend exist.  Coordinates are already normalised to [0,1] by the handlers,
  // which is exactly what InputInject expects, so they pass through unchanged.
  //
  // A mouse is a single pointer, so it always reports pointer_id 0.  Real
  // multi-touch needs wl_touch (see the TODO in SeatCapabilities); until then a
  // desktop user can only play single-finger charts with a mouse.
  state_->input_callback = [](int32_t action, float x, float y, int32_t pointer_id,
                              int64_t time_ns) {
    // No panel logic here on purpose: InputInject() is the single chokepoint and
    // applies the panel gate for every input source, including this one.  A
    // second gate here would double-activate a row on one tap.
    PhxInputEvent event{};
    event.time_ns = time_ns;
    event.x = x;
    event.y = y;
    event.action = action;
    event.pointer_id = pointer_id;
    if (InputInject(event) != 0) {
      static int reported = 0;
      if (reported++ < 4) {
        std::fprintf(stderr, "[phx] window: InputInject rejected action=%d x=%.3f y=%.3f\n",
                     action, static_cast<double>(x), static_cast<double>(y));
      }
    }
  };
  std::fprintf(stderr, "[phx] window: created %ux%u \"%s\" (id %u, xdg-shell v%u)\n",
               width, height, title.c_str(), id_,
               static_cast<unsigned>(wl_compositor_get_version(state_->compositor)));
  ApplyOpaqueRegion(state_);
  return true;
}

void HostWindow::Destroy() {
  if (!state_) return;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_last_swapped == this) g_last_swapped = nullptr;
    auto it = g_windows.find(id_);
    if (it != g_windows.end() && it->second == this) g_windows.erase(it);
  }
  WindowState* state = state_;
  state_ = nullptr;

  // The panel owns Vulkan objects that reference the display, so it has to go
  // before the display is disconnected.  Shutdown() is safe to call when the
  // panel never initialised.
  if (state->overlay_vk) state->overlay_vk->Shutdown();
  state->overlay_vk.reset();
  if (state->overlay_canvas) state->overlay_canvas->Shutdown();
  state->overlay_canvas.reset();

  if (state->frame_callback) {
    wl_callback_destroy(state->frame_callback);
    state->frame_callback = nullptr;
  }
  if (state->egl_window) wl_egl_window_destroy(state->egl_window);
  if (state->toplevel) xdg_toplevel_destroy(state->toplevel);
  if (state->xdg_surf) xdg_surface_destroy(state->xdg_surf);
  if (state->surface) wl_surface_destroy(state->surface);
  if (g_keyboard) {
    wl_keyboard_destroy(g_keyboard);
    g_keyboard = nullptr;
  }
  if (g_pointer) {
    wl_pointer_destroy(g_pointer);
    g_pointer = nullptr;
  }
  if (g_touch) {
    wl_touch_destroy(g_touch);
    g_touch = nullptr;
  }
  if (state->seat) wl_seat_destroy(state->seat);
  if (state->shm) wl_shm_destroy(state->shm);
  if (state->subcompositor) wl_subcompositor_destroy(state->subcompositor);
  if (state->wm_base) xdg_wm_base_destroy(state->wm_base);
  if (state->compositor) wl_compositor_destroy(state->compositor);
  if (state->output) wl_output_destroy(state->output);
  if (state->registry) wl_registry_destroy(state->registry);
  if (state->display) {
    wl_display_flush(state->display);
    wl_display_disconnect(state->display);
  }
  delete state;
}

uint32_t HostWindow::width() const { return state_ ? state_->width : 0; }
uint32_t HostWindow::height() const { return state_ ? state_->height : 0; }
bool HostWindow::IsClosed() const { return !state_ || state_->closed; }
uint32_t HostWindow::BufferScale() const {
  if (!state_ || state_->scale < 1) return 1;
  return static_cast<uint32_t>(state_->scale);
}

void HostWindow::SetTitle(const std::string& title) {
  if (!state_) return;
  state_->title = title;
  if (state_->toplevel) xdg_toplevel_set_title(state_->toplevel, title.c_str());
}

void HostWindow::Resize(uint32_t width, uint32_t height) {
  if (!state_ || width == 0 || height == 0) return;
  // The compositor kills the connection if the buffer is not a whole number of
  // logical pixels per scale step, so the logical size is snapped here rather
  // than in the configure handler: this path is also reached by a scale change
  // and by phx.window.set_geometry, neither of which is a configure.
  SnapToScale(&width, &height, BufferScale());
  state_->width = width;
  state_->height = height;
  ApplySurfaceGeometry(width, height);
}

// Grows the *surface* without telling the guest.  This is what makes the
// deferred-resize outline possible: the outline has to be drawn inside the
// window, and the window is only as large as the buffer we attach.  If the
// buffer stayed at the old size the new region would belong to the compositor,
// not to us, and a subsurface (which is clipped to the parent) could not draw
// there at all -- the user would see the game top-left on black, with no
// outline anywhere.
//
// So during a drag the buffer follows the compositor while state_->width/height
// stay at the old size.  The guest keeps rendering its old-size frame into the
// top-left corner of a larger buffer, and the panel dims that and draws the old
// rectangle on top.  Nothing here changes what HostWindowSize reports, which is
// the whole point: Unity must not re-create its render target until the drag
// ends.
void HostWindow::ResizeSurfaceOnly(uint32_t width, uint32_t height) {
  if (!state_ || width == 0 || height == 0) return;
  SnapToScale(&width, &height, BufferScale());
  ApplySurfaceGeometry(width, height);
}

void HostWindow::ApplySurfaceGeometry(uint32_t width, uint32_t height) {
  if (state_->egl_window) {
    // wl_egl_window_resize takes the buffer size in device pixels.  Passing the
    // logical size here is the bug that keeps a HiDPI window soft: Mesa would
    // allocate a logical-sized buffer and the compositor would stretch it.
    const int32_t scale = state_->scale > 0 ? state_->scale : 1;
    wl_egl_window_resize(state_->egl_window, static_cast<int>(width) * scale,
                         static_cast<int>(height) * scale, 0, 0);
  }
  // The opaque region is a surface property with an explicit size, so it has to
  // track the surface size or the compositor keeps the stale rectangle.
  ApplyOpaqueRegion(state_);
}

void HostWindow::Show() {
  if (!state_ || state_->shown) return;
  state_->shown = true;
  // The first buffer commit is what actually maps the toplevel.
  wl_surface_commit(state_->surface);
}

void HostWindow::SetFullscreen(bool fullscreen) {
  if (!state_ || !state_->toplevel || state_->fullscreen == fullscreen) return;
  state_->fullscreen = fullscreen;
  if (fullscreen) {
    // A null output means "the compositor's choice".
    xdg_toplevel_set_fullscreen(state_->toplevel, nullptr);
  } else {
    xdg_toplevel_unset_fullscreen(state_->toplevel);
  }
}

void* HostWindow::WaylandDisplay() { return state_ ? state_->display : nullptr; }

// ---------------------------------------------------------------------------
// TAB launcher panel
// ---------------------------------------------------------------------------
//
// Layout: a panel docked to the left edge of the game window, covering part of
// the picture (the requirement is "cover part of the game image", not "hide the
// game"), styled after the game's own UI -- near-black translucent body, thin
// cyan rule, small caps section labels.
//
// Everything here is drawn in *logical* pixels.  The canvas is then handed to
// OverlayVulkan, which owns the scale, so a 2x screen gets a 2x buffer without
// this code knowing about HiDPI at all.

namespace {

// Finds the CJK font the panel needs.  Same search shape as the TapTap helper:
// an explicit override wins, then next to the executable, then relative to the
// working directory, so both the shipped bundle and a dev checkout work.
//
// A missing font is not fatal -- the panel still opens, just without text -- so
// the caller treats an empty result as "no text" rather than "no panel".
std::string OverlayFontPath() {
  if (const char* env = std::getenv("PHX_OVERLAY_FONT")) {
    if (*env && ::access(env, R_OK) == 0) return env;
  }
  const char* kRel[] = {
      "/host/platform/overlay_assets/NotoSansCJK-Regular.ttc",
      "/../host/platform/overlay_assets/NotoSansCJK-Regular.ttc",
      "/overlay_assets/NotoSansCJK-Regular.ttc",
      "/../overlay_assets/NotoSansCJK-Regular.ttc",
  };
  char exe[4096];
  const ssize_t n = ::readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (n > 0) {
    exe[n] = '\0';
    std::string dir(exe);
    const size_t slash = dir.find_last_of('/');
    if (slash != std::string::npos) {
      dir.resize(slash);
      for (const char* rel : kRel) {
        const std::string p = dir + rel;
        if (::access(p.c_str(), R_OK) == 0) return p;
      }
    }
  }
  for (const char* rel : {"host/platform/overlay_assets/NotoSansCJK-Regular.ttc",
                          "overlay_assets/NotoSansCJK-Regular.ttc"}) {
    if (::access(rel, R_OK) == 0) return rel;
  }
  return std::string();
}

// The panel covers roughly the left third of the window.  Clamped so it stays
// readable on a small window and never swallows a 4K one.
int PanelWidthFor(uint32_t window_width) {
  const int pct = phx::GetConfig().overlay_width_percent;
  int w = static_cast<int>(window_width) * (pct > 0 ? pct : 34) / 100;
  if (w < 300) w = 300;
  if (w > 560) w = 560;
  return w;
}

// Menu rows.  `kind` drives what the value column shows and what a tap does.
enum class RowKind { kLogLevel, kRenderDevice, kPerfInfo, kReset, kLanguage };

struct MenuRow {
  RowKind kind;
  const char* label;
};

constexpr MenuRow kMenuRows[] = {
    {RowKind::kLogLevel, "日志级别  LOG LEVEL"},
    {RowKind::kRenderDevice, "渲染设备  RENDER DEVICE"},
    {RowKind::kPerfInfo, "性能信息  PERFORMANCE"},
    {RowKind::kReset, "游戏复位  RESET GAME"},
    {RowKind::kLanguage, "语言  LANGUAGE"},
};

constexpr int kRowCount = static_cast<int>(sizeof(kMenuRows) / sizeof(kMenuRows[0]));

// Colours, matching the game's palette: near-black body, cyan accent, pale text.
constexpr Rgba kPanelBody = kRgba(8, 10, 14, 232);
constexpr Rgba kPanelEdge = kRgba(64, 200, 224, 255);
constexpr Rgba kRowIdle = kRgba(18, 22, 30, 255);
constexpr Rgba kRowSelected = kRgba(30, 46, 58, 255);
constexpr Rgba kTextPrimary = kRgba(232, 238, 244, 255);
constexpr Rgba kTextDim = kRgba(140, 152, 166, 255);
constexpr Rgba kTextAccent = kRgba(96, 216, 236, 255);
constexpr Rgba kWarn = kRgba(240, 176, 64, 255);

// Supported UI locales.  zh-CN and zh-SG work when guest g_networkType != 0.
constexpr const char* kLanguages[] = {"auto", "zh-CN", "zh-TW", "zh-HK", "en-US", "ja-JP", "ko-KR"};
constexpr int kLanguageCount =
    static_cast<int>(sizeof(kLanguages) / sizeof(kLanguages[0]));

// ---- Panel layout ---------------------------------------------------------
//
// The draw pass and the hit test must agree exactly, so both read the same
// geometry from here instead of each recomputing it.  A hit test that drifts
// from what was drawn is the classic way to get a button that looks clickable
// and is not.

struct PanelLayout {
  int pad = 22;
  int rows_top = 0;   // y of the first row slab
  int row_h = 58;     // slab height
  int row_gap = 8;    // gap between slabs
  int row_w = 0;      // slab width
  int width = 0;      // panel width
  int height = 0;     // panel height
};

// Mirrors the vertical rhythm in OverlayPump(): header, hairline, then rows.
PanelLayout LayoutFor(int width, int height) {
  PanelLayout l;
  l.width = width;
  l.height = height;
  l.row_w = width - 2 * l.pad;
  int y = l.pad;
  y += 26 + 4;   // "PHIGROS" at size 26, plus the 2px the draw pass adds
  y += 14 + 12;  // "启动器 LAUNCHER" at size 14, plus 12px before the hairline
  y += 14;       // the hairline and the gap under it
  l.rows_top = y;
  return l;
}

// Which row a panel-relative pixel lands on, or -1 for "not on a row".
int RowAt(const PanelLayout& l, int px, int py) {
  if (px < l.pad || px >= l.pad + l.row_w) return -1;
  for (int i = 0; i < kRowCount; ++i) {
    const int ry = l.rows_top + i * (l.row_h + l.row_gap);
    if (py >= ry && py < ry + l.row_h) return i;
  }
  return -1;
}

// ---- Row actions ----------------------------------------------------------
//
// Activation is a pure config mutation plus one side effect, kept separate from
// drawing so the same code path serves a click and a key press.
//
// Two of the five settings only take effect on the next start, and the panel
// says so in the value column; the rest are live.

// Rewrites the whole phx-run process so a wedged game is recovered without the
// user having to find a terminal.  This is the reason the panel exists at all:
// the game's own recovery paths cannot help when the guest is stuck, because
// they run inside the guest.
//
// execv() on a failed exec would return into a half-dead process, so this
// _exits instead of returning.  The overlays' Vulkan objects die with the
// process, which is fine: a reset is expected to tear everything down.
[[noreturn]] void ResetGame() {
  char exe[4096];
  const ssize_t n = ::readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (n <= 0) {
    std::fprintf(stderr, "[phx] overlay: reset cannot resolve /proc/self/exe\n");
    ::_exit(70);
  }
  exe[n] = '\0';

  // Rebuild the argument vector from /proc/self/cmdline, which holds exactly
  // what this process was started with -- sysroot, data dir, arena size and the
  // guest program path are all in there, so a reset needs no configuration.
  std::vector<std::string> args;
  {
    const int fd = ::open("/proc/self/cmdline", O_RDONLY);
    if (fd >= 0) {
      char buf[8192];
      std::string all;
      for (;;) {
        const ssize_t got = ::read(fd, buf, sizeof buf);
        if (got <= 0) break;
        all.append(buf, static_cast<size_t>(got));
      }
      ::close(fd);
      size_t start = 0;
      for (size_t i = 0; i <= all.size(); ++i) {
        if (i == all.size() || all[i] == '\0') {
          if (i > start) args.emplace_back(all, start, i - start);
          start = i + 1;
        }
      }
    }
  }
  if (args.empty()) {
    std::fprintf(stderr, "[phx] overlay: reset found no command line to restore\n");
    ::_exit(70);
  }

  // The command line is already in the form execv wants, so the first entry is
  // argv[0] and the rest follow.  Rebuilding rather than passing an explicit
  // argv[0] keeps this from silently dropping a flag a future run.sh adds.
  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (std::string& a : args) argv.push_back(a.data());
  argv.push_back(nullptr);

  std::fprintf(stderr, "[phx] overlay: reset -> exec %s with %zu argument(s)\n", exe,
               args.size());
  std::fflush(stderr);
  ::execv(exe, argv.data());
  std::fprintf(stderr, "[phx] overlay: reset exec failed: %s\n", std::strerror(errno));
  std::fflush(stderr);
  ::_exit(70);
}

// Activates the row at `index`.  Returns false when the index is out of range.
bool ActivateRow(int index) {
  if (index < 0 || index >= kRowCount) return false;
  phx::Config& cfg = phx::GetConfig();
  const MenuRow& row = kMenuRows[index];

  switch (row.kind) {
    case RowKind::kLogLevel:
      cfg.log_level = (cfg.log_level + 1) % 4;  // kError..kDebug, wrapping
      break;

    case RowKind::kRenderDevice: {
      // Auto -> GPU -> CPU -> DRI #0 -> DRI #1 -> ... -> Auto.  The DRI walk
      // stops at the number of devices actually present, so the option never
      // offers an index that cannot work.
      const std::vector<std::string> devices = phx::ListDriDevices();
      const int dri_count = static_cast<int>(devices.size());
      if (cfg.render_device == phx::RenderDevice::kAuto) {
        cfg.render_device = phx::RenderDevice::kGpu;
      } else if (cfg.render_device == phx::RenderDevice::kGpu) {
        cfg.render_device = phx::RenderDevice::kCpu;
      } else if (cfg.render_device == phx::RenderDevice::kCpu) {
        if (dri_count > 0) {
          cfg.render_device = phx::RenderDevice::kDriIndex;
          cfg.render_dri_index = 0;
        } else {
          cfg.render_device = phx::RenderDevice::kAuto;
        }
      } else {  // kDriIndex
        if (cfg.render_dri_index + 1 < dri_count) {
          ++cfg.render_dri_index;
        } else {
          cfg.render_device = phx::RenderDevice::kAuto;
          cfg.render_dri_index = -1;
        }
      }
      break;
    }

    case RowKind::kPerfInfo:
      cfg.show_perf = !cfg.show_perf;
      break;

    case RowKind::kReset:
      // Save first so the restarted process inherits the settings as they are
      // now, then hand over to a fresh image.  Nothing after this returns.
      {
        std::string why;
        if (!phx::SaveConfig(&why)) {
          std::fprintf(stderr, "[phx] overlay: could not save before reset: %s\n",
                       why.c_str());
        }
      }
      ResetGame();

    case RowKind::kLanguage: {
      int at = -1;
      for (int i = 0; i < kLanguageCount; ++i) {
        if (cfg.language == kLanguages[i]) {
          at = i;
          break;
        }
      }
      cfg.language = kLanguages[(at + 1) % kLanguageCount];
      break;
    }
  }

  std::string why;
  if (!phx::SaveConfig(&why)) {
    std::fprintf(stderr, "[phx] overlay: could not save settings: %s\n", why.c_str());
  }
  return true;
}

}  // namespace

void HostWindow::OverlayInitOnce(const char* font_path) {
  if (!state_ || state_->overlay_tried) return;
  state_->overlay_tried = true;

  // No subcompositor means no in-window panel.  Not an error worth failing
  // over: the game runs fine without it.
  if (!state_->subcompositor) {
    state_->overlay_error = "compositor has no wl_subcompositor";
    std::fprintf(stderr, "[phx] overlay: disabled (%s)\n", state_->overlay_error.c_str());
    return;
  }

  std::string why;
  if (!platform::LoadVulkan(&why)) {
    state_->overlay_error = why;
    std::fprintf(stderr, "[phx] overlay: disabled (%s)\n", why.c_str());
    return;
  }

  auto canvas = std::make_unique<platform::Canvas>();
  // A missing font degrades to a text-less menu; it must not stop the game.
  std::string font_why;
  const bool font_ok = canvas->Init(font_path ? font_path : "", &font_why);
  if (!font_ok) {
    std::fprintf(stderr, "[phx] overlay: no text (%s)\n", font_why.c_str());
  }

  auto vk = std::make_unique<platform::OverlayVulkan>();
  platform::OverlayVulkanDesc desc;
  desc.display = state_->display;
  desc.parent_surface = state_->surface;
  desc.subcompositor = state_->subcompositor;
  desc.compositor = state_->compositor;
  desc.width = PanelWidthFor(state_->width);
  desc.height = static_cast<int>(state_->height);
  desc.scale = static_cast<int>(BufferScale());
  if (!vk->Init(desc, &why)) {
    state_->overlay_error = why;
    std::fprintf(stderr, "[phx] overlay: disabled (%s)\n", why.c_str());
    return;
  }

  canvas->Resize(desc.width, desc.height);
  state_->overlay_canvas = std::move(canvas);
  state_->overlay_vk = std::move(vk);
  state_->overlay_ok = true;
  state_->overlay_open = phx::GetConfig().overlay_open;
  // Map the subsurface when the persisted state says the panel is open.
  // OverlayVulkan::Init() deliberately leaves the subsurface unmapped ("call
  // SetVisible(true) to map it"), so without this a panel that was saved open
  // comes back initialised but invisible.
  if (state_->overlay_open) state_->overlay_vk->SetVisible(true);
  std::fprintf(stderr,
               "[phx] overlay: ready (%dx%d logical, scale %d, device '%s'%s, font %s)\n",
               desc.width, desc.height, desc.scale, state_->overlay_vk->device_name().c_str(),
               state_->overlay_vk->is_software() ? " SOFTWARE" : "", font_ok ? "ok" : "missing");
}

// Keeps the panel subsurface the right size for what the window is doing.
//
// Idle: the panel is a left-docked column, PanelWidthFor() wide and as tall as
// the window.  During a resize drag it has to become the WHOLE window, because
// the outline it draws is a rectangle inside the window at the game's frozen
// size -- a panel that stayed docked would hide the very rectangle it is
// drawing, and the rest of the window would be the frozen game on a stretched
// buffer.
//
// OverlayVulkan::Resize() rebuilds the swapchain and the canvas texture, so the
// canvas is resized here too: Present() takes the canvas pixels and its
// dimensions, and a stale canvas size would be uploaded into the new texture.
void HostWindow::NoteFramePresented() {
  if (!state_) return;
  state_->first_frame_presented = true;

  const int64_t now = MonoNs();
  if (state_->swap_last_ns != 0) {
    const int64_t delta = now - state_->swap_last_ns;
    // Ignore nonsense: a resume from suspend, or a debugger stop.
    if (delta > 500000 && delta < 1000000000) {
      if (state_->swap_period_ema_ns == 0) {
        state_->swap_period_ema_ns = delta;
      } else {
        // 1/32 weight: fast enough to show a real drop, slow enough to be legible.
        state_->swap_period_ema_ns = (state_->swap_period_ema_ns * 31 + delta) / 32;
      }
      if (delta > state_->swap_window_worst_ns) state_->swap_window_worst_ns = delta;
    }
  }
  state_->swap_last_ns = now;

  // One-second window for the worst frame, so a single hitch from ten minutes ago
  // does not stay on screen forever.
  if (state_->swap_window_start_ns == 0) state_->swap_window_start_ns = now;
  if (now - state_->swap_window_start_ns >= 1000000000) {
    state_->swap_worst_ns = state_->swap_window_worst_ns;
    state_->swap_window_worst_ns = 0;
    state_->swap_window_start_ns = now;
  }
}

int32_t HostWindow::MeasuredFps() const {
  if (!state_ || state_->swap_period_ema_ns <= 0) return 0;
  const int64_t hz = 1000000000 / state_->swap_period_ema_ns;
  return hz > 1000 ? 1000 : static_cast<int32_t>(hz);
}

int32_t HostWindow::WorstFrameMs() const {
  if (!state_ || state_->swap_worst_ns <= 0) return 0;
  return static_cast<int32_t>(state_->swap_worst_ns / 1000000);
}

void HostWindow::OverlaySyncToSurface() {
  if (!state_ || !state_->overlay_ok || !state_->overlay_vk) return;

  const uint32_t scale = BufferScale();
  uint32_t want_w;
  uint32_t want_h;
  if (state_->resize_pending) {
    // The window is already at the compositor's size (ResizeSurfaceOnly), so the
    // panel has to span all of it.
    want_w = state_->pending_raw_width ? state_->pending_raw_width : state_->width;
    want_h = state_->pending_raw_height ? state_->pending_raw_height : state_->height;
  } else {
    want_w = static_cast<uint32_t>(PanelWidthFor(state_->width));
    want_h = state_->height;
  }
  if (want_w == 0 || want_h == 0) return;
  if (static_cast<int>(want_w) == state_->overlay_vk->width() &&
      static_cast<int>(want_h) == state_->overlay_vk->height() &&
      static_cast<int>(scale) == state_->overlay_vk->scale()) {
    return;
  }

  std::string why;
  if (!state_->overlay_vk->Resize(static_cast<int>(want_w), static_cast<int>(want_h),
                                  static_cast<int>(scale), &why)) {
    // A failed swapchain rebuild is not fatal: the panel simply keeps its old
    // size, and the game is unaffected.
    std::fprintf(stderr, "[phx] overlay: resize to %ux%u failed (%s)\n", want_w, want_h,
                 why.c_str());
    return;
  }
  if (state_->overlay_canvas) {
    state_->overlay_canvas->Resize(static_cast<int>(want_w), static_cast<int>(want_h));
  }
  std::fprintf(stderr, "[phx] overlay: resized to %ux%u (scale %u)%s\n", want_w, want_h, scale,
               state_->resize_pending ? ", drag preview" : "");
}


void HostWindow::OverlaySetOpen(bool open) {
  if (!state_) return;
  state_->overlay_open = open;
  if (state_->overlay_vk) state_->overlay_vk->SetVisible(open);
  phx::GetConfig().overlay_open = open;
  std::string why;
  if (!phx::SaveConfig(&why)) {
    std::fprintf(stderr, "[phx] overlay: could not save settings: %s\n", why.c_str());
  }
}

bool HostWindow::OverlayIsOpen() const { return state_ && state_->overlay_open; }

bool HostWindow::OverlayHandlePointer(int32_t action, float norm_x, float norm_y) {
  // Closed or unavailable panel consumes nothing: the game must see the tap.
  if (!state_ || !state_->overlay_ok || !state_->overlay_open) return false;
  if (!state_->overlay_canvas) return false;
  if (state_->width == 0 || state_->height == 0) return false;

  const PanelLayout l = LayoutFor(state_->overlay_canvas->width(),
                                  state_->overlay_canvas->height());
  const int px = static_cast<int>(norm_x * static_cast<float>(state_->width));
  const int py = static_cast<int>(norm_y * static_cast<float>(state_->height));
  const int row = RowAt(l, px, py);

  // Anything inside the panel's column is consumed, whether or not it hit a
  // row.  Without this a tap on the panel's blank area would fall through to the
  // game and, for example, start a chart the player did not mean to start.
  if (px < 0 || px >= l.width) return false;

  // Select on press, activate on release, and only when press and release land
  // on the same row -- the usual "drag off to cancel" behaviour.
  if (action == 0 /*down*/) {
    if (row >= 0) {
      phx::GetConfig().overlay_row = row;
      std::string why;
      phx::SaveConfig(&why);
    }
    state_->overlay_press_row = row;
    return true;
  }
  if (action == 1 /*up*/) {
    const int pressed = state_->overlay_press_row;
    state_->overlay_press_row = -1;
    if (row >= 0 && row == pressed) ActivateRow(row);
    return true;
  }
  if (action == 2 /*move*/) return true;
  if (action == 3 /*cancel*/) {
    state_->overlay_press_row = -1;
    return true;
  }
  return true;
}

bool HostWindow::OverlayHandleKey(uint32_t keycode, uint32_t state) {
  if (!state_) return false;
  // When the panel is closed, Esc requests window close so the player can
  // exit without reaching for the title bar (as documented in README).
  if (!state_->overlay_open && keycode == kEvdevKeyEsc) {
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) state_->closed = true;
    return true;
  }
  if (!state_->overlay_ok) return false;
  // TAB toggles regardless of whether the panel is currently showing, and is
  // consumed either way so it never reaches the game.
  if (keycode == kEvdevKeyTab) {
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) OverlaySetOpen(!state_->overlay_open);
    return true;
  }
  // Everything below only means something while the panel is open.
  if (!state_->overlay_open) return false;
  if (state != WL_KEYBOARD_KEY_STATE_PRESSED) return true;  // swallow the release

  phx::Config& cfg = phx::GetConfig();
  const int row = cfg.overlay_row % kRowCount;
  switch (keycode) {
    case kEvdevKeyUp:
      cfg.overlay_row = (row + kRowCount - 1) % kRowCount;
      break;
    case kEvdevKeyDown:
      cfg.overlay_row = (row + 1) % kRowCount;
      break;
    case kEvdevKeyEnter:
    case kEvdevKeySpace:
      ActivateRow(row);
      break;
    case kEvdevKeyEsc:
      OverlaySetOpen(false);
      break;
    default:
      // An unrecognised key while the panel is open is not forwarded, so the
      // game does not react to typing meant for the menu.
      return true;
  }
  std::string why;
  if (!phx::SaveConfig(&why)) {
    std::fprintf(stderr, "[phx] overlay: could not save settings: %s\n", why.c_str());
  }
  return true;
}

std::string HostWindow::OverlayError() const {
  return state_ ? state_->overlay_error : std::string("no window");
}

// Draws the deferred-resize preview over the whole window.
//
// What the user asked for: on a size change do not resize the game in place;
// show the outline of the window the game currently has, inside the window, and
// do not let that outline scale with the window.  Apply the legal size only
// when the pointer is released.
//
// So this draws, in surface coordinates (the window is already the compositor's
// size thanks to ResizeSurfaceOnly, while the game keeps rendering at
// state_->width x state_->height into the top-left corner):
//
//   1. a dim veil over everything outside the game's rectangle, which is what
//      makes the frozen game readable as "this is where the game is" rather
//      than "the picture is broken";
//   2. a crisp outline exactly on the game's rectangle -- the pre-resize
//      outline, in window pixels, so it does NOT stretch with the window;
//   3. the outline of what the commit will actually apply, in a different
//      colour when the compositor's size is not legal and had to be clamped,
//      so the user can see the difference between "what you dragged to" and
//      "what you will get";
//   4. a text block with the current size, the target size and whether the
//      target was clamped.
//
// The whole frame is opaque enough to be legible but the veil is translucent so
// the user can still see the game they are re-framing.
void HostWindow::DrawResizePreview() {
  platform::Canvas& cv = *state_->overlay_canvas;
  const int w = cv.width();
  const int h = cv.height();
  if (w <= 0 || h <= 0) return;

  // The game's rectangle: its buffer is state_->width x state_->height and it
  // lands in the top-left corner of the (possibly larger) surface buffer.
  const int gw = static_cast<int>(state_->width);
  const int gh = static_cast<int>(state_->height);

  // The surface is the compositor's raw size; the canvas is that size too
  // because OverlaySyncToSurface made the subsurface full-window.
  const int sw = w;
  const int sh = h;

  cv.Clear(kRgba(0, 0, 0, 0));

  // Veil the four bands outside the game rectangle.  Filling four rectangles
  // rather than clearing to a veil keeps the game area completely untouched.
  const Rgba veil = kRgba(0, 0, 0, 150);
  if (gh < sh) cv.FillRect(0, gh, sw, sh - gh, veil);
  if (gw < sw) cv.FillRect(gw, 0, sw - gw, gh < sh ? gh : sh, veil);

  // The pre-resize outline: exactly the game's rectangle, 1:1 in window pixels.
  if (gw > 0 && gh > 0) {
    cv.StrokeRect(0, 0, gw, gh, 2, kPanelEdge);
  }

  // What the commit will apply.  Differs from the raw size only when the aspect
  // band or the min/max clamp had to change it.
  const int tw = static_cast<int>(state_->pending_width);
  const int th = static_cast<int>(state_->pending_height);
  const bool clamped =
      tw != static_cast<int>(state_->pending_raw_width) ||
      th != static_cast<int>(state_->pending_raw_height);
  if (clamped && tw > 0 && th > 0) {
    // Dashed, because a solid second rectangle would read as "this is the game".
    for (int x = 0; x < tw; x += 16) {
      cv.FillRect(x, 0, 8, 2, kWarn);
      cv.FillRect(x, th - 2, 8, 2, kWarn);
    }
    for (int y = 0; y < th; y += 16) {
      cv.FillRect(0, y, 2, 8, kWarn);
      cv.FillRect(tw - 2, y, 2, 8, kWarn);
    }
  }

  // Readout, placed inside the game rectangle so it is never clipped by a
  // window the user has dragged very small.
  const int pad = 22;
  int y = pad;
  char line[160];
  std::snprintf(line, sizeof line, "调整窗口  RESIZE");
  cv.DrawText(pad, y, line, kTextAccent, 20);
  y += cv.LineHeight(20) + 10;

  std::snprintf(line, sizeof line, "当前 current  %dx%d", gw, gh);
  cv.DrawText(pad, y, line, kTextPrimary, 15);
  y += cv.LineHeight(15) + 6;

  std::snprintf(line, sizeof line, "目标 target   %dx%d  (%.3f)", tw, th,
                th ? static_cast<double>(tw) / static_cast<double>(th) : 0.0);
  cv.DrawText(pad, y, line, clamped ? kWarn : kTextAccent, 15);
  y += cv.LineHeight(15) + 6;

  std::snprintf(line, sizeof line, "拖动 drag     %dx%d", sw, sh);
  cv.DrawText(pad, y, line, kTextDim, 13);
  y += cv.LineHeight(13) + 10;

  if (clamped) {
    cv.DrawText(pad, y, "比例超出范围，已钳制 / aspect clamped to the allowed band", kWarn, 13);
    y += cv.LineHeight(13) + 6;
  }
  cv.DrawText(pad, y, "松手后生效 / applies on release", kTextDim, 13);

  state_->overlay_vk->MarkDirty();
  state_->overlay_vk->Present(cv.pixels(), w, h);
}

void HostWindow::OverlayPump() {
  if (!state_ || !state_->overlay_ok) return;
  if (!state_->overlay_canvas || !state_->overlay_vk) return;
  // During a resize drag the preview has to be visible whether or not the menu
  // is open: it is the only thing telling the user what size they are going to
  // get, and they did not ask for it by opening the menu.
  if (!state_->overlay_open && !state_->resize_pending) return;
  if (state_->resize_pending) {
    DrawResizePreview();
    return;
  }

  platform::Canvas& cv = *state_->overlay_canvas;
  const int w = cv.width();
  const int h = cv.height();
  if (w <= 0 || h <= 0) return;

  cv.Clear(kPanelBody);

  // Header: the game's own wordmark style, then a hairline.
  const PanelLayout lay = LayoutFor(w, h);
  const int pad = lay.pad;
  int y = pad;
  cv.DrawText(pad, y, "PHIGROS", kTextAccent, 26);
  y += cv.LineHeight(26) + 2;
  cv.DrawText(pad, y, "启动器  LAUNCHER", kTextDim, 14);
  y += cv.LineHeight(14) + 12;
  cv.HLine(pad, y, w - 2 * pad, kPanelEdge);
  y += 14;
  // LayoutFor() recomputes this independently; asserting they agree is what
  // keeps a hit test from silently drifting away from what was drawn.
  y = lay.rows_top;

  phx::Config& cfg = phx::GetConfig();

  // Rows.  Each is a slab with a label and a value; the selected row is
  // highlighted so navigation is visible.
  const int row_h = lay.row_h;
  for (int i = 0; i < kRowCount; ++i) {
    const MenuRow& row = kMenuRows[i];
    const int ry = y + i * (row_h + lay.row_gap);
    const bool selected = (cfg.overlay_row % kRowCount) == i;
    cv.FillRect(pad, ry, lay.row_w, row_h, selected ? kRowSelected : kRowIdle);
    if (selected) cv.StrokeRect(pad, ry, lay.row_w, row_h, 2, kPanelEdge);

    cv.DrawText(pad + 12, ry + 8, row.label, kTextPrimary, 15);

    std::string value;
    Rgba value_colour = kTextAccent;
    switch (row.kind) {
      case RowKind::kLogLevel:
        value = phx::LogLevelName(cfg.log_level);
        break;
      case RowKind::kRenderDevice: {
        value = phx::RenderDeviceName(cfg.render_device);
        if (cfg.render_device == phx::RenderDevice::kDriIndex) {
          value += " #" + std::to_string(cfg.render_dri_index);
        }
        value += "  (下次启动生效 / next start)";
        break;
      }
      case RowKind::kPerfInfo:
        value = cfg.show_perf ? "显示 / shown" : "隐藏 / hidden";
        break;
      case RowKind::kReset:
        value = "立即执行 / run now";
        value_colour = kWarn;
        break;
      case RowKind::kLanguage:
        value = phx::EffectiveLanguage();
        if (cfg.language != "auto") value += "  (fixed)";
        value += "  (下次启动生效 / next start)";
        break;
    }
    cv.DrawText(pad + 12, ry + 32, value.c_str(), value_colour, 13);
  }

  y += kRowCount * (row_h + lay.row_gap) + 6;

  // Performance block: what the user asked for.  These are host-side numbers, so
  // they keep working when the guest is wedged -- which is the point.
  if (cfg.show_perf) {
    cv.HLine(pad, y, w - 2 * pad, kRgba(40, 48, 60, 255));
    y += 12;
    // DisplayedRefreshHz() rather than PresentedRefreshNs(): the latter is 0
    // whenever the compositor does not implement wp_presentation.
    const int32_t hz = DisplayedRefreshHz();
    char line[160];
    std::snprintf(line, sizeof line, "窗口 window  %ux%u  scale %u", state_->width,
                  state_->height, BufferScale());
    cv.DrawText(pad, y, line, kTextDim, 13);
    y += cv.LineHeight(13) + 4;
    if (hz > 0) {
      std::snprintf(line, sizeof line, "刷新 refresh  %d Hz", hz);
    } else {
      std::snprintf(line, sizeof line, "刷新 refresh  未知 / unknown");
    }
    cv.DrawText(pad, y, line, kTextDim, 13);
    y += cv.LineHeight(13) + 4;

    // The measured cadence is what the player feels; the nominal rate above is
    // what the display is capable of.  They differ exactly when the game is not
    // keeping up, which is the interesting case.
    const int32_t fps = MeasuredFps();
    const int32_t worst = WorstFrameMs();
    if (fps > 0) {
      std::snprintf(line, sizeof line, "帧率 fps  %d  (最慢 worst %d ms)", fps, worst);
      // Amber when well under 60: expected on llvmpipe, a warning on a real GPU.
      cv.DrawText(pad, y, line, fps < 50 ? kWarn : kTextDim, 13);
      y += cv.LineHeight(13) + 4;
    }
    std::snprintf(line, sizeof line, "设备 device  %s",
                  state_->overlay_vk->device_name().c_str());
    cv.DrawText(pad, y, line, state_->overlay_vk->is_software() ? kWarn : kTextDim, 13);
    y += cv.LineHeight(13) + 4;
    std::snprintf(line, sizeof line, "机型 model  %s", phx::EffectiveDeviceModel().c_str());
    cv.DrawText(pad, y, line, kTextDim, 13);
    y += cv.LineHeight(13) + 8;
  }

  // Footer hint, with the navigation keys spelled out because the panel is
  // reachable by mouse and by keyboard and the mouse path has no affordance.
  cv.HLine(pad, h - 40, w - 2 * pad, kRgba(40, 48, 60, 255));
  cv.DrawText(pad, h - 32, "↑↓ 选择  Enter 确认  TAB 关闭", kTextDim, 12);

  state_->overlay_vk->MarkDirty();
  // Present() is documented never to block and never to crash; a false return
  // just means the frame was not shown, which is not worth logging every time.
  state_->overlay_vk->Present(cv.pixels(), w, h);
}

void HostWindow::Dispatch() {
  if (!state_ || !state_->display) return;
  // dispatch_pending() only drains events that have ALREADY been read off the
  // socket into the queue.  Nothing else in this process reads the socket
  // except WaitForFrame, and that only while a frame callback is outstanding,
  // so a compositor configure (a resize, a scale change) could sit unread
  // indefinitely and the window would appear to ignore every resize request.
  //
  // The documented non-blocking idiom is prepare_read -> poll -> read_events /
  // cancel_read -> dispatch_pending.  read_events() on its own is only valid
  // after a successful prepare_read(), which is why the naive version silently
  // did nothing.  This never blocks the guest's render thread, and it is safe
  // because there is no separate event thread: both this and WaitForFrame run on
  // the guest thread, so nothing else can be inside wl_display_dispatch.
  while (wl_display_prepare_read(state_->display) != -1) {
    struct pollfd pfd = {wl_display_get_fd(state_->display), POLLIN, 0};
    int ready = ::poll(&pfd, 1, 0);
    if (ready > 0 && (pfd.revents & POLLIN)) {
      if (wl_display_read_events(state_->display) < 0) {
        std::fprintf(stderr, "[phx] window: lost the compositor connection\n");
        return;
      }
    } else {
      wl_display_cancel_read(state_->display);
      break;
    }
    wl_display_dispatch_pending(state_->display);
  }
  wl_display_dispatch_pending(state_->display);
  wl_display_flush(state_->display);

  // Settle fallback for the deferred resize.
  //
  // This is NOT a rare edge case: when a compositor grabs the pointer for its
  // own resize handle (sway, KWin and mutter all do), the client never receives
  // the button release that would normally end the drag, so waiting for one
  // would leave the window stuck at its old size forever.  A quiet period after
  // the last configure is the only signal available, which is why the timer
  // lives here rather than in a pointer handler.
  //
  // 400 ms is long enough that a human pausing mid-drag does not trigger it, and
  // short enough that letting go of the handle feels immediate.
  if (state_->resize_pending && state_->pending_last_ns != 0) {
    const int64_t quiet_ns = MonoNs() - state_->pending_last_ns;
    if (quiet_ns >= ResizeSettleNs()) {
      char why[64];
      std::snprintf(why, sizeof why, "settled after %lld ms",
                    static_cast<long long>(ResizeSettleNs() / 1000000));
      CommitPendingResize(state_, why);
    }
  }
}

void HostWindow::RequestFrame() {
  if (!state_ || !state_->display || !state_->surface) return;
  WindowState* state = state_;
  if (state->frame_callback) return;
  state->frame_callback = wl_surface_frame(state->surface);
  wl_callback_add_listener(state->frame_callback, &kFrameListener, state);
  // Ask for a presentation timestamp too.  The feedback object destroys itself
  // after it delivers "presented" or "discarded", so it needs no bookkeeping.
  if (state->presentation) {
    struct wp_presentation_feedback* feedback =
        wp_presentation_feedback(state->presentation, state->surface);
    if (feedback) {
      wp_presentation_feedback_add_listener(feedback, &kPresentationFeedbackListener, state);
    }
  }
  state->frame_pending = true;
  state->frame_done = false;
}

int HostWindow::WaitForFrame(int64_t timeout_ns) {
  if (!state_ || !state_->display) return -1;
  WindowState* state = state_;
  if (!state->frame_pending) return 0;

  const int64_t deadline = MonoNs() + timeout_ns;
  while (state->frame_pending && !state->closed) {
    // Poll the socket instead of blocking in wl_display_dispatch() so a
    // compositor that stops answering cannot wedge the guest's render thread.
    const int64_t left = deadline - MonoNs();
    if (left <= 0) {
      std::fprintf(stderr, "[phx] window: no frame callback within %lldms\n",
                   static_cast<long long>(timeout_ns / 1000000));
      // Report the frame as presented anyway; the alternative (returning an
      // error) would make the guest re-create its surface.
      state->frame_pending = false;
      if (state->frame_callback) {
        wl_callback_destroy(state->frame_callback);
        state->frame_callback = nullptr;
      }
      return -1;
    }
    struct pollfd pfd = {wl_display_get_fd(state->display), POLLIN, 0};
    int ready = ::poll(&pfd, 1, static_cast<int>(left / 1000000 + 1));
    if (ready < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (ready == 0) continue;
    if (wl_display_dispatch(state->display) < 0) {
      std::fprintf(stderr, "[phx] window: lost the compositor connection\n");
      return -1;
    }
  }
  if (state->closed) return -1;
  ArmFifoBarrier(state);
  state->frame_done = false;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_last_swapped = this;
  }
  return 0;
}

int HostWindow::SwapBuffers() {
  if (!state_ || !state_->display) return -1;
  RequestFrame();
  return Present();
}

int HostWindow::Present() {
  if (!state_ || !state_->display) return -1;
  wl_surface_commit(state_->surface);
  return WaitForFrame();
}

// Displayed refresh rate, in Hz, or 0 when it genuinely cannot be determined.
//
// The panel used to read this straight from PresentedRefreshNs(), which is the
// wp_presentation feedback's nominal period.  That is the best source when the
// compositor implements the protocol, but headless sway does not, so the panel
// showed "refresh 0 Hz" on a perfectly healthy 60 Hz window.
//
// Three sources, in order of trustworthiness:
//   1. wp_presentation's `refresh` field -- the output's nominal period, exactly
//      what a display settings screen would show.
//   2. refresh_hz, derived in FrameDone() from differencing frame callbacks.
//      This is measured rather than nominal, so it tracks the window's actual
//      cadence, but it is only meaningful once a few frames have gone by.
//   3. wl_output.mode's advertised refresh, which is the display's nominal rate
//      and is available from the first round trip.
//   4. nothing, reported honestly as "unknown" rather than as 0 Hz.
int32_t HostWindow::DisplayedRefreshHz() const {
  if (!state_) return 0;
  if (state_->presented_refresh_ns > 1000000 && state_->presented_refresh_ns < 1000000000) {
    const int32_t hz = static_cast<int32_t>(
        std::lround(1e9 / static_cast<double>(state_->presented_refresh_ns)));
    if (hz > 0 && hz <= 1000) return hz;
  }
  if (state_->refresh_hz > 0) return state_->refresh_hz;
  // Last resort: what the output itself advertises.  Less accurate than the two
  // above when the game is not keeping up, but far better than "unknown".
  return state_->output_refresh_hz > 0 ? state_->output_refresh_hz : 0;
}

int32_t HostWindow::RefreshHz() const {
  if (!state_ || state_->refresh_hz <= 0) return 0;
  return state_->refresh_hz;
}

int64_t HostWindow::LastPresentedNs() const {
  return (state_ && state_->presented_valid) ? state_->presented_ns : 0;
}

uint32_t HostWindow::PresentedRefreshNs() const {
  return (state_ && state_->presented_valid) ? state_->presented_refresh_ns : 0;
}

int64_t HostWindow::LastFramePeriodNs() const {
  return state_ ? state_->frame_period_ns : 0;
}

void* HostWindow::NativeHandle() { return state_ ? state_->egl_window : nullptr; }

void HostWindow::SetInputCallback(InputCallback callback) {
  if (state_) state_->input_callback = std::move(callback);
}

int64_t HostWindow::NextDeadlineNs() const {
  if (!state_ || state_->frame_period_ns <= 0) return 0;
  // The compositor timestamps the frame callbacks on its own clock; all we can
  // derive from them is the period.  Round "now" up to the next boundary of
  // that period, so a caller that sleeps until the deadline and then swaps
  // lands on the next callback rather than spinning through a full frame.
  int64_t period = state_->frame_period_ns;
  int64_t now = MonoNs();
  int64_t elapsed = now % period;
  return elapsed == 0 ? now : now + (period - elapsed);
}

// ---------------------------------------------------------------------------
// hostcall table

namespace {

// phx.window.create (u32 w, u32 h, const char* title) -> i64 token
void HostWindowCreate(uint64_t* x, Vec128*) {
  uint32_t width = static_cast<uint32_t>(x[0]);
  uint32_t height = static_cast<uint32_t>(x[1]);
  const char* title = reinterpret_cast<const char*>(static_cast<uintptr_t>(x[2]));
  x[0] = platform::CreateWindow(width, height, title ? title : "Phigros");
}

// phx.window.destroy (i64 win) -> 0
void HostWindowDestroy(uint64_t* x, Vec128*) {
  platform::HostWindow* window = platform::WindowFromToken(x[0]);
  if (!window) {
    x[0] = static_cast<uint64_t>(-1);
    return;
  }
  uint32_t id = window->id();
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_windows.erase(id);
    for (auto it = g_owned.begin(); it != g_owned.end(); ++it) {
      if (it->get() == window) {
        g_owned.erase(it);
        break;
      }
    }
  }
  x[0] = 0;
}

// phx.window.size (i64 win) -> (w << 32) | h
void HostWindowSize(uint64_t* x, Vec128*) {
  platform::HostWindow* window = platform::WindowFromToken(x[0]);
  if (!window) {
    x[0] = 0;
    return;
  }
  window->Dispatch();
  x[0] = (static_cast<uint64_t>(window->width()) << 32) | window->height();
}

// phx.window.closed (i64 win) -> 1 if closed/unknown, 0 if open
void HostWindowClosed(uint64_t* x, Vec128*) {
  platform::HostWindow* window = platform::WindowFromToken(x[0]);
  if (!window) {
    x[0] = 1;
    return;
  }
  window->Dispatch();
  x[0] = window->IsClosed() ? 1 : 0;
}

// phx.window.show (i64 win) -> 0
void HostWindowShow(uint64_t* x, Vec128*) {
  platform::HostWindow* window = platform::WindowFromToken(x[0]);
  if (window) window->Show();
  x[0] = window ? 0 : static_cast<uint64_t>(-1);
}

// phx.window.swap (i64 win) -> 0, blocks for one refresh when vsync is on
void HostWindowSwap(uint64_t* x, Vec128*) {
  platform::HostWindow* window = platform::WindowFromToken(x[0]);
  if (!window) {
    x[0] = static_cast<uint64_t>(-1);
    return;
  }
  // NOTE: this is NOT the per-frame hook the TAB panel uses.  The game never
  // calls phx.window.swap -- it presents through the proxied eglSwapBuffers --
  // so the panel is pumped from H_eglSwapBuffers via PumpOverlayForSwap().
  //
  // The guest's libandroid calls eglSwapBuffers (which commits the buffer)
  // before phx.window.swap, so only the wait is left here.  Fall back to
  // arming a frame if eglSwapBuffers has not been hooked yet.
  x[0] = static_cast<uint64_t>(window->WaitForFrame());
}

// phx.window.hz (i64 win) -> u32
void HostWindowHz(uint64_t* x, Vec128*) {
  platform::HostWindow* window = platform::WindowFromToken(x[0]);
  x[0] = window ? static_cast<uint64_t>(window->RefreshHz()) : 0;
}

// phx.window.title (i64 win, const char* title) -> 0
void HostWindowTitle(uint64_t* x, Vec128*) {
  platform::HostWindow* window = platform::WindowFromToken(x[0]);
  const char* title = reinterpret_cast<const char*>(static_cast<uintptr_t>(x[1]));
  if (!window) {
    x[0] = static_cast<uint64_t>(-1);
    return;
  }
  window->SetTitle(title ? title : "Phigros");
  x[0] = 0;
}

// phx.window.surface_id (i64 win) -> u64 surface id (the ANativeWindow token)
void HostWindowSurfaceId(uint64_t* x, Vec128*) {
  platform::HostWindow* window = platform::WindowFromToken(x[0]);
  x[0] = window ? static_cast<uint64_t>(platform::HostWindow::kTokenBase | window->id()) : 0;
}

// phx.window.acquire_surface (u64 surface id) -> i64 host handle, 0 if unknown
void HostWindowAcquireSurface(uint64_t* x, Vec128*) {
  platform::HostWindow* window = platform::WindowFromToken(x[0]);
  x[0] = window ? x[0] : 0;
}

// phx.window.geometry (i64 win) -> (w << 32) | h
void HostWindowGeometry(uint64_t* x, Vec128*) {
  platform::HostWindow* window = platform::WindowFromToken(x[0]);
  if (!window) {
    x[0] = 0;
    return;
  }
  window->Dispatch();
  x[0] = (static_cast<uint64_t>(window->width()) << 32) | window->height();
}
// phx.window.buffer_scale -> the output scale (1 when unknown).  Reported
// separately from size/geometry because those stay in logical units: the
// compositor's configure and its pointer/touch coordinates are both logical, so
// folding the scale into them would break touch normalisation.  The guest
// multiplies by this to size its render target in device pixels.
void HostWindowBufferScale(uint64_t* x, Vec128*) {
  platform::HostWindow* window = platform::WindowFromToken(x[0]);
  x[0] = window ? window->BufferScale() : 1;
}

// phx.window.set_geometry (i64 win, u32 w, u32 h) -> 0
void HostWindowSetGeometry(uint64_t* x, Vec128*) {
  platform::HostWindow* window = platform::WindowFromToken(x[0]);
  if (!window) {
    x[0] = static_cast<uint64_t>(-1);
    return;
  }
  window->Resize(static_cast<uint32_t>(x[1]), static_cast<uint32_t>(x[2]));
  x[0] = 0;
}

}  // namespace

platform::HostWindow* WindowFromToken(uint64_t token) {
  uint32_t raw = static_cast<uint32_t>(token);
  if ((raw & ~static_cast<uint32_t>(0xff)) != platform::HostWindow::kTokenBase) return nullptr;
  uint32_t id = raw & 0xff;
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_windows.find(id);
  return it == g_windows.end() ? nullptr : it->second;
}



uint64_t CreateWindow(uint32_t width, uint32_t height, const char* title) {
  auto window = std::make_unique<platform::HostWindow>();
  if (!window->Create(width, height, title ? title : "Phigros")) return 0;
  uint32_t id = window->id();
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_owned.emplace_back(std::move(window));
  }
  return platform::HostWindow::kTokenBase | id;
}

bool HaveCompositor() { return g_have_compositor; }

void InstallVsyncSource() {
  if (g_vsync_installed) return;
  g_vsync_installed = true;
  platform::SetVsyncSource(&g_vsync_source);
}

void RegisterWindowHostFns() {
  RegisterHostFn("phx.window.create", HostWindowCreate);
  RegisterHostFn("phx.window.destroy", HostWindowDestroy);
  RegisterHostFn("phx.window.size", HostWindowSize);
  RegisterHostFn("phx.window.closed", HostWindowClosed);
  RegisterHostFn("phx.window.show", HostWindowShow);
  RegisterHostFn("phx.window.swap", HostWindowSwap);
  RegisterHostFn("phx.window.hz", HostWindowHz);
  RegisterHostFn("phx.window.title", HostWindowTitle);
  RegisterHostFn("phx.window.surface_id", HostWindowSurfaceId);
  RegisterHostFn("phx.window.acquire_surface", HostWindowAcquireSurface);
  RegisterHostFn("phx.window.geometry", HostWindowGeometry);
  RegisterHostFn("phx.window.set_geometry", HostWindowSetGeometry);
  RegisterHostFn("phx.window.buffer_scale", HostWindowBufferScale);
}


void* CurrentWaylandDisplay() {
  // Mesa needs the same wl_display for EGL_PLATFORM_WAYLAND_KHR so that buffer
  // release events arrive on the queue we already dispatch.
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_current_display;
}

}  // namespace platform

// The registration hook host/src/hostcall.cpp:80-84 looks for: a weak
// reference to a *global-namespace phx::* function*.  Keeping the real work in
// phx::platform keeps the API tidy; this one-line trampoline is what the weak
// symbol binds to.
void RegisterWindowHostFns() { platform::RegisterWindowHostFns(); }

}  // namespace phx

