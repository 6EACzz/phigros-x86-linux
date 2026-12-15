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
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <wayland-client.h>
#include <wayland-egl-core.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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
#include "phx/tapsdk.h"

// posix_spawnp() needs the ambient environment; PATH is what makes "xdg-open"
// resolution work in the browser launch below.
extern char** environ;
#include <EGL/egl.h>

#include "presentation-time-client-protocol.h"
#include "wp-fifo-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

// The panel shows and edits the persisted settings, so it needs the config
// module; host/src is on this target's include path.
#include "config.h"

namespace phx {
namespace platform {

enum class HoldAction : uint8_t {
  kNone = 0,
  kQuit = 1,
  kRestart = 2,
  kRetryLevel = 3,
};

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

  // wl_data_device_manager is how the login card puts the verification URL on
  // the clipboard when no browser can be launched.  Optional like the rest: a
  // compositor without it still shows the card, the copy button just does
  // nothing.
  wl_data_device_manager* data_device_manager = nullptr;
  wl_data_device* data_device = nullptr;
  // Serial of the most recent input event.  wl_data_device.set_selection needs
  // one so the compositor can tie the request to a user action it delivered.
  uint32_t last_input_serial = 0;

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
  int overlay_slider_row = -1;  // row currently being dragged on a slider, -1 when none
  int overlay_hover_row = -1;
  bool overlay_hover_close = false;
  bool overlay_press_close = false;
  bool overlay_pointer_captured = false;
  bool overlay_dirty = true;
  bool overlay_retry_present = false;
  int overlay_retry_count = 0;
  int64_t overlay_last_perf_ns = 0;
  int last_drawn_status = -1;
  std::string cached_device_model;
  bool ctrl_left_held = false;
  bool ctrl_right_held = false;
  bool esc_suppressed_until_release = false;
  HoldAction hold_action = HoldAction::kNone;
  int64_t hold_start_ns = 0;
  int64_t quit_deadline_ns = 0;
  int64_t last_esc_cancel_ns = 0;
  HoldAction last_esc_cancel_action = HoldAction::kNone;
  int64_t last_esc_cancel_start_ns = 0;
  bool hud_only_cache_valid = false;
  int hud_cache_w = 0;
  int hud_cache_h = 0;
  int hud_prev_x = 0;
  int hud_prev_y = 0;
  int hud_prev_w = 0;
  int hud_prev_h = 0;
  int64_t last_hud_draw_ns = 0;
  int osu_bind_slot = 0;  // 0=none, 1=capturing K1, 2=capturing K2
  int overlay_hover_osu_sub = 0;  // 0=none/toggle, 1=K1, 2=K2, 3=toggle pill
  int overlay_press_osu_sub = 0;
  bool osu_cursor_inside = false;
  float osu_cursor_x = 0.5f;
  float osu_cursor_y = 0.5f;
  bool osu_slot_down[2] = {false, false};
  bool osu_cursor_cache_valid = false;
  int osu_cache_w = 0;
  int osu_cache_h = 0;
  int osu_prev_x = 0;
  int osu_prev_y = 0;
  int osu_prev_w = 0;
  int osu_prev_h = 0;
  int overlay_page = 0;  // 0=main menu, 1=more submenu
  int overlay_more_row = 0;
  bool tilde_suppressed_until_release = false;
  bool osu_dirty = false;
  int64_t last_osu_draw_ns = 0;
  PhxGameTelemetry game_telemetry{};
  bool has_game_telemetry = false;
  std::string last_perf_scene;
  std::string acc_last_text;
  bool acc_dirty = false;
  bool fs_hud_cache_valid = false;
  int fs_hud_cache_w = 0;
  int fs_hud_cache_h = 0;
  int acc_prev_x = 0;
  int acc_prev_y = 0;
  int acc_prev_w = 0;
  int acc_prev_h = 0;

  // ---- TapTap device-code login card -------------------------------------
  //
  // The helper's `S <json>` lines are cached in host/src/tapsdk.cpp; these are
  // the overlay-side timers and interaction state that turn that snapshot into
  // a card (and a transient success/failure toast).
  uint64_t login_seen_seq = 0;        // snapshot seq the timers below were set from
  uint64_t login_dismissed_seq = 0;   // seq the player closed the card on
  int64_t login_expire_ns = 0;        // CLOCK_MONOTONIC ns the code expires at, 0 = unknown
  int64_t login_notice_until_ns = 0;  // toast deadline (login finished/failed)
  int64_t login_last_draw_ns = 0;     // 1 Hz countdown repaint bookkeeping
  int64_t login_copied_until_ns = 0;  // "已复制" label lifetime
  bool login_notice_ok = true;        // toast colour: success or failure
  std::string login_notice_text;
  int overlay_hover_login_btn = 0;  // kLoginBtn*, or -1 for the card body
  int overlay_press_login_btn = 0;  // kLoginBtn*, -1 for the card body, 0 = none
  int login_prev_x = 0;             // last drawn card/toast box, for partial clears
  int login_prev_y = 0;
  int login_prev_w = 0;
  int login_prev_h = 0;

  // Dedicated host event/overlay thread so the TAB panel stays responsive and
  // can restart the game even when the guest/render thread is completely wedged.
  std::mutex wl_dispatch_mu;
  std::mutex overlay_mu;
  int wake_fd = -1;
  std::atomic<bool> stop_overlay_thread{false};
  std::thread overlay_thread;

  // Deferred wl_egl_window / wl_surface updates applied safely on the render
  // thread right before eglSwapBuffers or during Dispatch().
  std::atomic<bool> egl_resize_pending{false};
  uint32_t egl_resize_w = 0;
  uint32_t egl_resize_h = 0;
  std::atomic<int64_t> last_swap_atomic_ns{0};
  std::atomic<bool> first_frame_atomic{false};
  wl_buffer* init_shm_buffer = nullptr;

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


void WakeOverlay(WindowState* state) {
  if (!state || state->wake_fd < 0) return;
  uint64_t one = 1;
  const ssize_t r = ::write(state->wake_fd, &one, sizeof(one));
  (void)r;
}

void MarkOverlayDirty(WindowState* state) {
  if (!state) return;
  {
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    state->overlay_dirty = true;
  }
  WakeOverlay(state);
}

void ApplyOpaqueRegionFor(WindowState* state, uint32_t width, uint32_t height);
int32_t ApplyPendingBufferScale(WindowState* state);

void QueueEglResize(WindowState* state, uint32_t width, uint32_t height) {
  if (!state || width == 0 || height == 0) return;
  {
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    state->egl_resize_w = width;
    state->egl_resize_h = height;
  }
  state->egl_resize_pending.store(true, std::memory_order_release);
}

void ApplyPendingSurfaceChangesOnRenderThread(WindowState* state) {
  if (!state) return;
  const bool need_resize = state->egl_resize_pending.exchange(false, std::memory_order_acquire);
  if (!need_resize && !state->scale_dirty) return;

  uint32_t rw = 0;
  uint32_t rh = 0;
  if (need_resize) {
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    rw = state->egl_resize_w;
    rh = state->egl_resize_h;
  }

  std::lock_guard<std::mutex> wlock(state->wl_dispatch_mu);
  if (need_resize && rw > 0 && rh > 0) {
    if (state->egl_window) {
      const int32_t scale = state->scale > 0 ? state->scale : 1;
      wl_egl_window_resize(state->egl_window, static_cast<int>(rw) * scale,
                           static_cast<int>(rh) * scale, 0, 0);
    }
    ApplyOpaqueRegionFor(state, rw, rh);
  }
  if (state->scale_dirty) {
    ApplyPendingBufferScale(state);
  }
}

void InitBufRelease(void* data, wl_buffer* buffer) {
  auto* state = static_cast<WindowState*>(data);
  if (state && state->init_shm_buffer == buffer) {
    state->init_shm_buffer = nullptr;
  }
  wl_buffer_destroy(buffer);
}

const wl_buffer_listener kInitBufListener = {InitBufRelease};

void AttachInitialBlackBufferLocked(WindowState* state) {
  if (!state || !state->shm || !state->surface) return;
  if (state->init_shm_buffer != nullptr) return;
  if (state->first_frame_atomic.load(std::memory_order_relaxed)) return;
  const int32_t scale = state->scale > 0 ? state->scale : 1;
  const uint32_t w = (state->width ? state->width : 1280) * static_cast<uint32_t>(scale);
  const uint32_t h = (state->height ? state->height : 720) * static_cast<uint32_t>(scale);
  const uint32_t stride = w * 4u;
  const size_t size = static_cast<size_t>(stride) * static_cast<size_t>(h);
  if (size == 0) return;

  int fd = ::memfd_create("phx-init", MFD_CLOEXEC);
  if (fd < 0) return;
  if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
    ::close(fd);
    return;
  }
  wl_shm_pool* pool = wl_shm_create_pool(state->shm, fd, static_cast<int32_t>(size));
  ::close(fd);
  if (!pool) return;
  wl_buffer* buf = wl_shm_pool_create_buffer(pool, 0, static_cast<int32_t>(w),
                                             static_cast<int32_t>(h),
                                             static_cast<int32_t>(stride),
                                             WL_SHM_FORMAT_XRGB8888);
  wl_shm_pool_destroy(pool);
  if (!buf) return;
  wl_buffer_add_listener(buf, &kInitBufListener, state);
  state->init_shm_buffer = buf;
  wl_surface_attach(state->surface, buf, 0, 0);
  if (wl_surface_get_version(state->surface) >= 4) {
    wl_surface_damage_buffer(state->surface, 0, 0, static_cast<int32_t>(w),
                             static_cast<int32_t>(h));
  } else {
    wl_surface_damage(state->surface, 0, 0, static_cast<int32_t>(state->width),
                      static_cast<int32_t>(state->height));
  }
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
void HandleOverlayHover(WindowState* state, float norm_x, float norm_y);
void ClearOverlayHover(WindowState* state, bool clear_press = false);
void ReadLogicalSize(WindowState* state, uint32_t* w, uint32_t* h);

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

  const uint32_t scale = state->scale > 0 ? static_cast<uint32_t>(state->scale) : 1u;

  if (!state->startup_configure_done) {
    state->startup_configure_done = true;
    SnapToScale(&w, &h, scale);
    if (state->overlay_thread.joinable()) {
      {
        std::lock_guard<std::mutex> lock(state->overlay_mu);
        state->width = w;
        state->height = h;
        state->overlay_dirty = true;
      }
      QueueEglResize(state, w, h);
      WakeOverlay(state);
    } else {
      state->window->Resize(w, h);
      if (state->overlay_ok) state->window->OverlaySyncToSurface();
    }
    std::fprintf(stderr,
                 "[phx] window: initial configure %dx%d -> %ux%u (aspect %.3f)\n",
                 width, height, w, h,
                 h ? static_cast<double>(w) / static_cast<double>(h) : 0.0);
    return;
  }

  // DEFERRED: record the target and leave the game alone.
  uint32_t cur_w = 0, cur_h = 0;
  ReadLogicalSize(state, &cur_w, &cur_h);
  const bool changes = (w != cur_w) || (h != cur_h);
  bool log_configure = false;
  {
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    state->pending_raw_width = raw_w;
    state->pending_raw_height = raw_h;
    state->pending_width = w;
    state->pending_height = h;
    state->pending_last_ns = MonoNs();
    ++state->pending_configures;
    state->resize_pending = changes;
    state->overlay_dirty = true;
    log_configure = changes || state->pending_configures <= 1;
  }

  uint32_t surf_w = raw_w, surf_h = raw_h;
  SnapToScale(&surf_w, &surf_h, scale);
  if (state->overlay_thread.joinable()) {
    QueueEglResize(state, surf_w, surf_h);
    WakeOverlay(state);
  } else {
    state->window->ResizeSurfaceOnly(raw_w, raw_h);
    if (state->overlay_ok) state->window->OverlaySyncToSurface();
  }

  if (log_configure) {
    std::fprintf(stderr,
                 "[phx] window: configure %dx%d -> target %dx%d (aspect %.3f), "
                 "game stays %ux%u, pending=%d\n",
                 width, height, static_cast<int>(w), static_cast<int>(h),
                 h ? static_cast<double>(w) / static_cast<double>(h) : 0.0,
                 cur_w, cur_h, changes ? 1 : 0);
  }
}

// Applies a pending resize, if there is one.  Called when the drag ends: from
// PointerButton on release, and from the settle timer for compositors that grab
// the pointer and never send us the release.
void CommitPendingResize(WindowState* state, const char* why) {
  if (!state) return;
  uint32_t w = 0, h = 0;
  {
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    if (!state->resize_pending) return;
    w = state->pending_width;
    h = state->pending_height;
    const uint32_t scale = state->scale > 0 ? static_cast<uint32_t>(state->scale) : 1u;
    SnapToScale(&w, &h, scale);
    state->resize_pending = false;
    state->pending_configures = 0;
    state->width = w;
    state->height = h;
    state->overlay_dirty = true;
  }
  if (state->overlay_thread.joinable()) {
    QueueEglResize(state, w, h);
    WakeOverlay(state);
  } else if (state->window) {
    state->window->Resize(w, h);
    state->window->OverlaySyncToSurface();
  }
  std::fprintf(stderr, "[phx] window: resize applied %ux%u (%s)\n", w, h, why);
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
  uint32_t w = 0, h = 0;
  ReadLogicalSize(state, &w, &h);
  if (!state->input_callback || w == 0 || h == 0) return;
  if (!state->pointer_down) return;  // hover only -- see pointer_down
  const float x = float(wl_fixed_to_double(state->pointer_x)) / float(w);
  const float y = float(wl_fixed_to_double(state->pointer_y)) / float(h);
  state->input_callback(2 /*move*/, x, y, 0, int64_t(time) * 1000000ll);
}

void ReleaseOsuSlots(WindowState* state, int64_t time_ns) {
  if (!state) return;
  bool rel[2] = {false, false};
  float cx = 0.5f, cy = 0.5f;
  HostWindow::InputCallback cb;
  {
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    for (int i = 0; i < 2; ++i) {
      if (state->osu_slot_down[i]) {
        state->osu_slot_down[i] = false;
        rel[i] = true;
      }
    }
    if (rel[0] || rel[1]) {
      cx = state->osu_cursor_x;
      cy = state->osu_cursor_y;
      state->osu_dirty = true;
      cb = state->input_callback;
    }
  }
  if (cb) {
    for (int i = 0; i < 2; ++i) {
      if (rel[i]) cb(1 /*up*/, cx, cy, i, time_ns);
    }
  }
}

void CancelPhysicalTouchesForOsu(WindowState* state) {
  if (!state) return;
  std::vector<std::pair<int32_t, std::pair<float, float>>> active;
  for (const auto& entry : state->touch_points) {
    active.push_back(entry);
  }
  state->touch_points.clear();
  const bool was_ptr_down = state->pointer_down;
  state->pointer_down = false;
  if (!state->input_callback) return;
  for (const auto& entry : active) {
    state->input_callback(3 /*cancel*/, entry.second.first, entry.second.second,
                          entry.first, 0);
  }
  if (was_ptr_down) {
    state->input_callback(3 /*cancel*/, 0.0f, 0.0f, 0, 0);
  }
}

void PointerEnter(void* data, wl_pointer*, uint32_t, wl_surface* surface,
                  wl_fixed_t sx, wl_fixed_t sy) {
  auto* state = static_cast<WindowState*>(data);
  state->pointer_x = sx;
  state->pointer_y = sy;
  uint32_t w = 0, h = 0;
  ReadLogicalSize(state, &w, &h);
  if (w > 0 && h > 0) {
    const float nx = std::clamp(float(wl_fixed_to_double(sx)) / float(w), 0.0f, 1.0f);
    const float ny = std::clamp(float(wl_fixed_to_double(sy)) / float(h), 0.0f, 1.0f);
    bool wake_osu = false;
    {
      std::lock_guard<std::mutex> lock(state->overlay_mu);
      state->osu_cursor_inside = true;
      state->osu_cursor_x = nx;
      state->osu_cursor_y = ny;
      if (phx::GetConfig().osu_mode && !state->overlay_open) {
        state->osu_dirty = true;
        wake_osu = state->overlay_ok;
      }
    }
    if (wake_osu) WakeOverlay(state);
    HandleOverlayHover(state, nx, ny);
  }
  (void)surface;
}

void PointerLeave(void* data, wl_pointer*, uint32_t, wl_surface*) {
  auto* state = static_cast<WindowState*>(data);
  bool wake_osu = false;
  {
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    state->osu_cursor_inside = false;
    if (phx::GetConfig().osu_mode) {
      state->osu_dirty = true;
      wake_osu = state->overlay_ok;
    }
  }
  ReleaseOsuSlots(state, MonoNs());
  if (wake_osu) WakeOverlay(state);
  ClearOverlayHover(state, true);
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
  uint32_t w = 0, h = 0;
  bool panel_open = false;
  ReadLogicalSize(state, &w, &h);
  if (w > 0 && h > 0) {
    const float nx = std::clamp(float(wl_fixed_to_double(sx)) / float(w), 0.0f, 1.0f);
    const float ny = std::clamp(float(wl_fixed_to_double(sy)) / float(h), 0.0f, 1.0f);
    bool osu_on = false;
    bool open = false;
    bool slot_held[2] = {false, false};
    bool wake_osu = false;
    HostWindow::InputCallback cb;
    {
      std::lock_guard<std::mutex> lock(state->overlay_mu);
      state->osu_cursor_inside = true;
      state->osu_cursor_x = nx;
      state->osu_cursor_y = ny;
      osu_on = phx::GetConfig().osu_mode;
      open = state->overlay_open;
      panel_open = open;
      if (osu_on && !open) {
        state->osu_dirty = true;
        wake_osu = state->overlay_ok;
        for (int i = 0; i < 2; ++i) slot_held[i] = state->osu_slot_down[i];
        cb = state->input_callback;
      }
    }
    if (osu_on && !open) {
      if (cb) {
        const int64_t ts = int64_t(time) * 1000000ll;
        for (int i = 0; i < 2; ++i) {
          if (slot_held[i]) cb(2 /*move*/, nx, ny, i, ts);
        }
      }
      if (wake_osu) WakeOverlay(state);
    }
  }
  if (state->pointer_down) {
    DeliverMotion(state, time);
    return;
  }
  if (w > 0 && h > 0) {
    // The login card is hit-tested on the same normalised coordinates as the
    // panel; with the panel closed this only feeds its hover highlight.
    if (state->window && !panel_open) {
      state->window->OverlayHandlePointer(2, float(wl_fixed_to_double(sx)) / float(w),
                                          float(wl_fixed_to_double(sy)) / float(h));
    }
    HandleOverlayHover(state, float(wl_fixed_to_double(sx)) / float(w),
                       float(wl_fixed_to_double(sy)) / float(h));
  }
}

void PointerButton(void* data, wl_pointer*, uint32_t serial, uint32_t time, uint32_t button,
                   uint32_t state_value) {
  auto* state = static_cast<WindowState*>(data);
  // Needed later if the login card copies its URL: wl_data_device.set_selection
  // requires the serial of a recent input event.
  if (serial != 0) state->last_input_serial = serial;

  uint32_t cur_w = 0, cur_h = 0;
  ReadLogicalSize(state, &cur_w, &cur_h);
  const float old_w = cur_w > 0 ? float(cur_w) : 1.0f;
  const float old_h = cur_h > 0 ? float(cur_h) : 1.0f;
  const float x = float(wl_fixed_to_double(state->pointer_x)) / old_w;
  const float y = float(wl_fixed_to_double(state->pointer_y)) / old_h;

  // The drag is over once the button comes back up: this is the commit point for
  // a deferred resize.  It has to run even when no touch would be delivered to
  // the game, hence it sits outside the `!state->input_callback` early return.
  if (button == 0x110 /*BTN_LEFT*/ && state_value == 0) {
    CommitPendingResize(state, "pointer release");
  }

  if (button != 0x110 /*BTN_LEFT*/ || cur_w == 0 || cur_h == 0) return;
  if (phx::OsuTouchBlocked()) {
    if (state->window) {
      state->window->OverlayHandlePointer(state_value ? 0 : 1, x, y);
    }
    return;
  }
  if (!state->input_callback) {
    if (state->window) {
      state->window->OverlayHandlePointer(state_value ? 0 : 1, x, y);
    }
    return;
  }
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

// Defined with the login-card helpers much further down; the seat handler needs
// the forward declaration because the registry may announce wl_seat before the
// data-device manager (or not at all, on seats that never gain capabilities).
void EnsureDataDevice(WindowState* state);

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
  uint32_t w = 0, h = 0;
  ReadLogicalSize(state, &w, &h);
  if (!state->input_callback || w == 0 || h == 0) return;
  const float x = float(wl_fixed_to_double(sx)) / float(w);
  const float y = float(wl_fixed_to_double(sy)) / float(h);
  state->input_callback(action, x, y, id, int64_t(time) * 1000000ll);
}

void TouchDown(void* data, wl_touch*, uint32_t serial, uint32_t time,
               wl_surface* surface, int32_t id, wl_fixed_t sx, wl_fixed_t sy) {
  auto* state = static_cast<WindowState*>(data);
  (void)serial;
  (void)surface;
  if (phx::OsuTouchBlocked()) return;
  uint32_t w = 0, h = 0;
  ReadLogicalSize(state, &w, &h);
  if (w > 0 && h > 0) {
    state->touch_points[id] = {float(wl_fixed_to_double(sx)) / float(w),
                               float(wl_fixed_to_double(sy)) / float(h)};
  }
  DeliverTouch(state, 0 /*down*/, id, sx, sy, time);
}

void TouchUp(void* data, wl_touch*, uint32_t serial, uint32_t time, int32_t id) {
  auto* state = static_cast<WindowState*>(data);
  (void)serial;
  auto it = state->touch_points.find(id);
  const float x = it == state->touch_points.end() ? 0.0f : it->second.first;
  const float y = it == state->touch_points.end() ? 0.0f : it->second.second;

  // A touch release also ends a resize drag (touchscreen resize handles).
  if (state->touch_points.empty() || state->touch_points.size() == 1) {
    CommitPendingResize(state, "touch release");
  }
  if (it != state->touch_points.end()) state->touch_points.erase(it);
  if (phx::OsuTouchBlocked()) return;
  if (!state->input_callback) return;
  state->input_callback(1 /*up*/, x, y, id, int64_t(time) * 1000000ll);
}

void TouchMotion(void* data, wl_touch*, uint32_t time, int32_t id, wl_fixed_t sx,
                 wl_fixed_t sy) {
  auto* state = static_cast<WindowState*>(data);
  if (phx::OsuTouchBlocked()) return;
  uint32_t w = 0, h = 0;
  ReadLogicalSize(state, &w, &h);
  if (w > 0 && h > 0) {
    state->touch_points[id] = {float(wl_fixed_to_double(sx)) / float(w),
                               float(wl_fixed_to_double(sy)) / float(h)};
  }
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
constexpr uint32_t kEvdevKeyLeftCtrl = 29;
constexpr uint32_t kEvdevKeyGrave = 41;
constexpr uint32_t kEvdevKeySpace = 57;
constexpr uint32_t kEvdevKeyRightCtrl = 97;
constexpr uint32_t kEvdevKeyUp = 103;
constexpr uint32_t kEvdevKeyLeft = 105;
constexpr uint32_t kEvdevKeyRight = 106;
constexpr uint32_t kEvdevKeyDown = 108;

wl_keyboard* g_keyboard = nullptr;

void KeyboardKeymap(void*, wl_keyboard*, uint32_t, int32_t fd, uint32_t size) {
  // The compositor hands us a keymap fd we do not use.  It must still be closed
  // or the fd leaks once per keyboard.
  if (fd >= 0) ::close(fd);
}

void KeyboardEnter(void* data, wl_keyboard*, uint32_t, wl_surface*, wl_array* keys) {
  auto* st = static_cast<WindowState*>(data);
  if (!st) return;
  bool left_ctrl = false;
  bool right_ctrl = false;
  bool esc_held = false;
  if (keys && keys->data) {
    const auto* k = static_cast<const uint32_t*>(keys->data);
    const size_t n = keys->size / sizeof(uint32_t);
    for (size_t i = 0; i < n; ++i) {
      if (k[i] == kEvdevKeyLeftCtrl) left_ctrl = true;
      if (k[i] == kEvdevKeyRightCtrl) right_ctrl = true;
      if (k[i] == kEvdevKeyEsc) esc_held = true;
    }
  }
  bool wake = false;
  {
    std::lock_guard<std::mutex> lock(st->overlay_mu);
    st->ctrl_left_held = left_ctrl;
    st->ctrl_right_held = right_ctrl;
    st->esc_suppressed_until_release = false;
    if (esc_held && st->hold_action == HoldAction::kNone &&
        st->last_esc_cancel_action != HoldAction::kNone) {
      const int64_t now = MonoNs();
      const HoldAction want =
          (left_ctrl || right_ctrl) ? HoldAction::kRestart : HoldAction::kQuit;
      if (st->last_esc_cancel_action == want && st->last_esc_cancel_start_ns != 0 &&
          (now - st->last_esc_cancel_ns) <= 80000000LL) {
        st->hold_action = want;
        st->hold_start_ns = st->last_esc_cancel_start_ns;
        st->last_esc_cancel_action = HoldAction::kNone;
        st->overlay_dirty = true;
        wake = st->overlay_ok;
      }
    }
  }
  if (wake) WakeOverlay(st);
}

void KeyboardLeave(void* data, wl_keyboard*, uint32_t, wl_surface*) {
  auto* st = static_cast<WindowState*>(data);
  if (!st) return;
  bool wake = false;
  {
    std::lock_guard<std::mutex> lock(st->overlay_mu);
    st->ctrl_left_held = false;
    st->ctrl_right_held = false;
    st->esc_suppressed_until_release = false;
    st->tilde_suppressed_until_release = false;
    if (st->osu_bind_slot != 0) {
      st->osu_bind_slot = 0;
      st->overlay_dirty = true;
      wake = st->overlay_ok;
    }
    if (st->hold_action != HoldAction::kNone) {
      st->last_esc_cancel_ns = MonoNs();
      st->last_esc_cancel_action = st->hold_action;
      st->last_esc_cancel_start_ns = st->hold_start_ns;
      st->hold_action = HoldAction::kNone;
      st->hold_start_ns = 0;
      st->overlay_dirty = true;
      wake = true;
    }
  }
  ReleaseOsuSlots(st, MonoNs());
  if (wake) WakeOverlay(st);
}

void KeyboardKey(void* data, wl_keyboard*, uint32_t serial, uint32_t time,
                 uint32_t key, uint32_t state) {
  auto* st = static_cast<WindowState*>(data);
  if (!st || !st->window) return;
  // Clipboard ownership requests are only honoured with a serial the compositor
  // just delivered for an input event.
  if (serial != 0) st->last_input_serial = serial;
  // Only the panel's own keys are consumed here.  The guest never sees the
  // keyboard -- it drives a touch UI -- so an unconsumed key is simply dropped,
  // and deliberately not forwarded as a fake touch.
  st->window->OverlayHandleKey(key, state);
}

void KeyboardModifiers(void* data, wl_keyboard*, uint32_t, uint32_t mods_depressed,
                       uint32_t, uint32_t, uint32_t) {
  auto* st = static_cast<WindowState*>(data);
  if (!st) return;
  if (mods_depressed == 0) {
    std::lock_guard<std::mutex> lock(st->overlay_mu);
    // Only clear stale Ctrl when not actively holding Ctrl+Esc; IME/XWayland can
    // emit transient modifiers(0) packets while physical Ctrl remains depressed.
    if (st->hold_action != HoldAction::kRestart) {
      st->ctrl_left_held = false;
      st->ctrl_right_held = false;
    }
  }
}
void KeyboardRepeatInfo(void*, wl_keyboard*, int32_t, int32_t) {}

const wl_keyboard_listener kKeyboardListener = {
    KeyboardKeymap, KeyboardEnter, KeyboardLeave, KeyboardKey,
    KeyboardModifiers, KeyboardRepeatInfo};

void SeatCapabilities(void* data, wl_seat* seat, uint32_t capabilities) {
  auto* state = static_cast<WindowState*>(data);
  // Binding the seat can arrive after wl_data_device_manager, and the manager's
  // own callback has nothing to attach to until a seat exists.
  EnsureDataDevice(state);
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

// Defined with the login card further down; forward-declared because the
// wl_data_device_manager global may bind before or after the seat does.
void EnsureDataDevice(WindowState* state);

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
    EnsureDataDevice(state);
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
  } else if (std::strcmp(interface, wl_data_device_manager_interface.name) == 0) {
    // Only the login card needs the clipboard; without this global the copy
    // button is simply a no-op and login still works through the browser.
    state->data_device_manager = static_cast<wl_data_device_manager*>(
        wl_registry_bind(registry, name, &wl_data_device_manager_interface, 1));
    EnsureDataDevice(state);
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
void ApplyOpaqueRegionFor(WindowState* state, uint32_t width, uint32_t height) {
  if (!state || !state->surface || !state->compositor) return;
  if (width == 0 || height == 0) return;
  wl_region* region = wl_compositor_create_region(state->compositor);
  if (!region) return;
  const int32_t scale = state->scale > 0 ? state->scale : 1;
  wl_region_add(region, 0, 0, static_cast<int32_t>(width) * scale,
                static_cast<int32_t>(height) * scale);
  wl_surface_set_opaque_region(state->surface, region);
  wl_region_destroy(region);
  state->opaque_set = true;
}

void ApplyOpaqueRegion(WindowState* state) {
  if (!state) return;
  ApplyOpaqueRegionFor(state, state->width, state->height);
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
namespace {

std::mutex g_game_mu;
PhxGameTelemetry g_game_telemetry{};
bool g_game_telemetry_valid = false;
uint32_t g_pending_action_seq = 0;
uint32_t g_pending_action_code = kPhxGameActionNone;
int64_t g_pending_action_ns = 0;

void QueueGameAction(PhxGameAction action) {
  std::lock_guard<std::mutex> lock(g_game_mu);
  ++g_pending_action_seq;
  if (g_pending_action_seq == 0) g_pending_action_seq = 1;
  g_pending_action_code = static_cast<uint32_t>(action);
  g_pending_action_ns = MonoNs();
}

std::string FormatAccuracyText(const PhxGameTelemetry& t) {
  const int64_t total = static_cast<int64_t>(t.perfect) + static_cast<int64_t>(t.good) +
                        static_cast<int64_t>(t.bad) + static_cast<int64_t>(t.miss);
  const double acc =
      total > 0 ? (100.0 * (static_cast<double>(t.perfect) + 0.65 * static_cast<double>(t.good)) /
                   static_cast<double>(total))
                : 100.0;
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.2f%%", acc);
  return std::string(buf);
}

std::vector<platform::HostWindow*> SnapshotWindows() {
  std::lock_guard<std::mutex> lock(g_mutex);
  std::vector<platform::HostWindow*> out;
  out.reserve(g_windows.size());
  for (const auto& entry : g_windows) {
    if (entry.second) out.push_back(entry.second);
  }
  return out;
}

}  // namespace

void ApplyPendingBufferScaleForSwap() {
  for (platform::HostWindow* window : SnapshotWindows()) {
    WindowState* state = window->MutableState();
    if (state) ApplyPendingSurfaceChangesOnRenderThread(state);
  }
}

// Defined further down with the rest of the panel code; declared here because
// PumpOverlayForSwap() sits next to the other swap-path hooks.
namespace {
std::string OverlayFontPath();
std::string OverlayDisplayFontPath();
void OverlayThreadMain(WindowState* state);
}  // namespace

// Gives every live window's panel first refusal on a normalised pointer event.
// Called from InputInject(), which is the one place every input source funnels
// through, so the gate cannot be bypassed by choosing a different backend.
bool PanelConsumeInput(int32_t action, float norm_x, float norm_y) {
  for (platform::HostWindow* window : SnapshotWindows()) {
    if (window->OverlayHandlePointer(action, norm_x, norm_y)) return true;
  }
  return false;
}

// Runs the TAB panel once per presented frame.
//
// With the dedicated overlay thread owning rendering & input, this swap hook
// only updates frame timing stats (zero CPU rasterization or Vulkan work on
// the game's render thread).
void PumpOverlayForSwap() {
  for (platform::HostWindow* window : SnapshotWindows()) {
    WindowState* st = window->MutableState();
    const bool was_first = st && st->first_frame_atomic.load(std::memory_order_relaxed);
    window->NoteFramePresented();
    if (st && !was_first && st->first_frame_atomic.load(std::memory_order_relaxed)) {
      MarkOverlayDirty(st);
    }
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
  // Initialise the Vulkan TAB overlay immediately and start its dedicated
  // thread so the menu can be opened and Reset Game can run at any time, even
  // if the guest freezes before presenting its first frame.
  OverlayInitOnce(OverlayFontPath().c_str());
  state_->wake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  state_->stop_overlay_thread.store(false, std::memory_order_release);
  state_->overlay_thread = std::thread(OverlayThreadMain, state_);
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

  state->stop_overlay_thread.store(true, std::memory_order_release);
  WakeOverlay(state);
  if (state->overlay_thread.joinable()) state->overlay_thread.join();
  if (state->wake_fd >= 0) {
    ::close(state->wake_fd);
    state->wake_fd = -1;
  }
  if (state->init_shm_buffer) {
    wl_buffer_destroy(state->init_shm_buffer);
    state->init_shm_buffer = nullptr;
  }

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
  if (state->data_device) wl_data_device_destroy(state->data_device);
  if (state->seat) wl_seat_destroy(state->seat);
  if (state->shm) wl_shm_destroy(state->shm);
  if (state->subcompositor) wl_subcompositor_destroy(state->subcompositor);
  if (state->wm_base) xdg_wm_base_destroy(state->wm_base);
  if (state->data_device_manager) wl_data_device_manager_destroy(state->data_device_manager);
  if (state->compositor) wl_compositor_destroy(state->compositor);
  if (state->output) wl_output_destroy(state->output);
  if (state->registry) wl_registry_destroy(state->registry);
  if (state->display) {
    wl_display_flush(state->display);
    wl_display_disconnect(state->display);
  }
  delete state;
}

uint32_t HostWindow::width() const {
  if (!state_) return 0;
  std::lock_guard<std::mutex> lock(state_->overlay_mu);
  return state_->width;
}
uint32_t HostWindow::height() const {
  if (!state_) return 0;
  std::lock_guard<std::mutex> lock(state_->overlay_mu);
  return state_->height;
}
bool HostWindow::IsClosed() const { return !state_ || state_->closed; }
uint32_t HostWindow::BufferScale() const {
  if (!state_ || state_->scale < 1) return 1;
  return static_cast<uint32_t>(state_->scale);
}

void HostWindow::SetTitle(const std::string& title) {
  if (!state_) return;
  std::lock_guard<std::mutex> lock(state_->wl_dispatch_mu);
  state_->title = title;
  if (state_->toplevel) xdg_toplevel_set_title(state_->toplevel, title.c_str());
}

void HostWindow::Resize(uint32_t width, uint32_t height) {
  if (!state_ || width == 0 || height == 0) return;
  SnapToScale(&width, &height, BufferScale());
  {
    std::lock_guard<std::mutex> lock(state_->overlay_mu);
    state_->width = width;
    state_->height = height;
    state_->overlay_dirty = true;
  }
  ApplySurfaceGeometry(width, height);
  WakeOverlay(state_);
}

void HostWindow::ResizeSurfaceOnly(uint32_t width, uint32_t height) {
  if (!state_ || width == 0 || height == 0) return;
  SnapToScale(&width, &height, BufferScale());
  ApplySurfaceGeometry(width, height);
}

void HostWindow::ApplySurfaceGeometry(uint32_t width, uint32_t height) {
  std::lock_guard<std::mutex> lock(state_->wl_dispatch_mu);
  if (state_->egl_window) {
    const int32_t scale = state_->scale > 0 ? state_->scale : 1;
    wl_egl_window_resize(state_->egl_window, static_cast<int>(width) * scale,
                         static_cast<int>(height) * scale, 0, 0);
  }
  ApplyOpaqueRegionFor(state_, width, height);
}

void HostWindow::Show() {
  if (!state_ || state_->shown) return;
  {
    std::lock_guard<std::mutex> lock(state_->wl_dispatch_mu);
    if (state_->shown) return;
    state_->shown = true;
    ApplyPendingBufferScale(state_);
    AttachInitialBlackBufferLocked(state_);
    wl_surface_commit(state_->surface);
    wl_display_flush(state_->display);
  }
  MarkOverlayDirty(state_);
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
std::string FindOverlayAsset(const char* env_name, const char* file_name) {
  if (const char* env = std::getenv(env_name)) {
    if (*env && ::access(env, R_OK) == 0) return env;
  }
  const std::string asset = std::string("overlay_assets/") + file_name;
  const std::string host_asset = std::string("host/platform/overlay_assets/") + file_name;
  const std::string exe_rel[] = {
      "/host/platform/overlay_assets/" + std::string(file_name),
      "/../host/platform/overlay_assets/" + std::string(file_name),
      "/overlay_assets/" + std::string(file_name),
      "/../overlay_assets/" + std::string(file_name),
  };
  char exe[4096];
  const ssize_t n = ::readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (n > 0) {
    exe[n] = '\0';
    std::string dir(exe);
    const size_t slash = dir.find_last_of('/');
    if (slash != std::string::npos) {
      dir.resize(slash);
      for (const std::string& rel : exe_rel) {
        const std::string p = dir + rel;
        if (::access(p.c_str(), R_OK) == 0) return p;
      }
    }
  }
  for (const std::string& rel : {host_asset, asset}) {
    if (::access(rel.c_str(), R_OK) == 0) return rel;
  }
  return std::string();
}

std::string OverlayFontPath() {
  return FindOverlayAsset("PHX_OVERLAY_FONT", "NotoSansCJK-Regular.ttc");
}

std::string OverlayDisplayFontPath() {
  return FindOverlayAsset("PHX_OVERLAY_DISPLAY_FONT", "Saira-Regular.ttf");
}

// The panel covers roughly the left third of the window, scaling cleanly with
// window height while staying capped below half the window width.
int PanelWidthFor(uint32_t window_width, uint32_t window_height) {
  const int pct = phx::GetConfig().overlay_width_percent;
  const int by_pct = static_cast<int>(window_width) * (pct > 0 ? pct : 34) / 100;
  const int by_height =
      static_cast<int>(std::lround(448.0 * static_cast<double>(window_height ? window_height : 720) / 720.0));
  int w = std::max(by_pct, by_height);
  const int max_w = std::min(880, std::max(320, static_cast<int>(window_width) * 48 / 100));
  if (w < 320) w = 320;
  if (w > max_w) w = max_w;
  if (window_width > 0 && w > static_cast<int>(window_width)) {
    w = static_cast<int>(window_width);
  }
  return w;
}

// Menu rows.  `kind` drives what the value pill shows and what a tap does.
enum class RowKind {
  kFlipMode,
  kPerfInfo,
  kLogLevel,
  kRenderDevice,
  kLanguage,
  kMoreMenu,
  kReset,
  kBackToMain,
  kOsuMode,
  kShowAccuracy,
  kAccuracyX,
  kAccuracyY,
  kAccuracyFont,
  kEscPause,
  kTildeRetry,
  kEscBack,
};

struct MenuRow {
  RowKind kind;
  const char* title;
  const char* subtitle;
};

constexpr MenuRow kMainRows[] = {
    {RowKind::kFlipMode, "翻转画面", "Ctrl+Tab 切换 180°"},
    {RowKind::kPerfInfo, "性能信息", "帧率、窗口和渲染设备"},
    {RowKind::kLogLevel, "日志级别", "运行时日志输出"},
    {RowKind::kRenderDevice, "渲染设备", "下次启动生效"},
    {RowKind::kLanguage, "游戏语言", "下次启动生效"},
    {RowKind::kMoreMenu, "更多设置", "准度、按键与 osu! 模式"},
    {RowKind::kReset, "重启游戏", "点击重启，卡住时按住 Ctrl+Esc"},
};

constexpr MenuRow kMoreRows[] = {
    {RowKind::kBackToMain, "返回", "回到主菜单"},
    {RowKind::kShowAccuracy, "显示准度", "游戏中在右上角显示准度"},
    {RowKind::kAccuracyX, "准度横向位置", "右上角对齐，水平比例"},
    {RowKind::kAccuracyY, "准度纵向位置", "右上角对齐，垂直比例"},
    {RowKind::kAccuracyFont, "准度字号", "720p 基准，随窗口缩放"},
    {RowKind::kEscPause, "Esc 暂停", "游戏中按 Esc 暂停"},
    {RowKind::kTildeRetry, "~ 重玩", "游戏中长按 ~ 0.75 秒重开"},
    {RowKind::kEscBack, "Esc 返回", "菜单中按 Esc 返回上一级"},
    {RowKind::kOsuMode, "osu! 模式", "鼠标定位，双键游玩；暂停时仍可触控"},
};

constexpr int kMainRowCount = static_cast<int>(sizeof(kMainRows) / sizeof(kMainRows[0]));
constexpr int kMoreRowCount = static_cast<int>(sizeof(kMoreRows) / sizeof(kMoreRows[0]));
constexpr int kOsuRowIndex = kMoreRowCount - 1;  // osu row sits at the bottom of kMoreRows

const MenuRow* RowsForPage(int page, int* count_out) {
  if (page == 1) {
    if (count_out) *count_out = kMoreRowCount;
    return kMoreRows;
  }
  if (count_out) *count_out = kMainRowCount;
  return kMainRows;
}

int RowCountForPage(int page) {
  return page == 1 ? kMoreRowCount : kMainRowCount;
}

// Colours, matching Phigros's signature palette: deep translucent slate-navy,
// luminous cyan accent, crisp white text, and warm coral for restart.
constexpr Rgba kPanelBody = kRgba(10, 14, 22, 238);
constexpr Rgba kPanelEdge = kRgba(56, 214, 240, 255);
constexpr Rgba kPanelEdgeSoft = kRgba(56, 214, 240, 180);
constexpr Rgba kCardIdle = kRgba(20, 26, 38, 232);
constexpr Rgba kCardHover = kRgba(28, 38, 56, 245);
constexpr Rgba kCardSelected = kRgba(26, 48, 68, 255);
constexpr Rgba kCardPressed = kRgba(36, 64, 88, 255);
constexpr Rgba kCardResetIdle = kRgba(44, 24, 28, 235);
constexpr Rgba kCardResetHover = kRgba(60, 32, 36, 248);
constexpr Rgba kCardResetSelected = kRgba(72, 36, 40, 255);
constexpr Rgba kCardBorderIdle = kRgba(42, 54, 74, 180);
constexpr Rgba kTextPrimary = kRgba(240, 246, 252, 255);
constexpr Rgba kTextDim = kRgba(148, 163, 184, 255);
constexpr Rgba kTextAccent = kRgba(86, 224, 246, 255);
constexpr Rgba kOk = kRgba(72, 224, 156, 255);
constexpr Rgba kWarn = kRgba(246, 178, 68, 255);
constexpr Rgba kDanger = kRgba(248, 96, 102, 255);

// Supported UI locales.  zh-CN and zh-SG work when guest g_networkType != 0.
constexpr const char* kLanguages[] = {"auto", "zh-CN", "zh-TW", "zh-HK", "en-US", "ja-JP", "ko-KR"};
constexpr int kLanguageCount =
    static_cast<int>(sizeof(kLanguages) / sizeof(kLanguages[0]));

// ---- Panel layout (in canvas pixels, i.e. native device pixels) -----------
//
// Both rendering and pointer hit testing read this exact same struct so button
// hits never drift from what is drawn.
struct PanelLayout {
  float s = 1.0f;         // canvas pixel scale relative to 720p baseline
  int width = 0;          // full canvas width (body_w + shadow_w)
  int height = 0;         // canvas height
  int shadow_w = 12;      // soft drop shadow strip on the right edge
  int body_w = 0;         // interactive panel width
  int pad = 20;
  int close_x = 0;
  int close_y = 0;
  int close_sz = 28;
  int header_div_y = 0;
  int rows_top = 0;
  int row_h = 58;
  int row_gap = 8;
  int row_w = 0;
  int perf_y = 0;
  int perf_h = 0;
  bool show_perf_card = false;
  int footer_y = 0;
};

PanelLayout LayoutFor(int cv_w, int cv_h, bool show_perf, int row_count) {
  PanelLayout l;
  l.width = cv_w;
  l.height = cv_h;
  l.s = std::clamp(static_cast<float>(cv_h) / 720.0f, 0.55f, 4.0f);
  const float s = l.s;

  l.shadow_w = 0;
  l.body_w = std::max(1, cv_w - l.shadow_w);
  l.pad = std::max(8, static_cast<int>(std::lround(20.0f * s)));
  l.row_w = std::max(1, l.body_w - 2 * l.pad);

  l.close_sz = std::max(18, static_cast<int>(std::lround(30.0f * s)));
  l.close_x = l.body_w - l.pad - l.close_sz;
  l.close_y = l.pad;

  const int header_h = std::max(40, static_cast<int>(std::lround(60.0f * s)));
  l.header_div_y = l.pad + header_h;
  l.rows_top = l.header_div_y + std::max(8, static_cast<int>(std::lround(14.0f * s)));

  const int footer_h = std::max(24, static_cast<int>(std::lround(40.0f * s)));
  l.footer_y = cv_h - footer_h;

  l.row_gap = std::max(4, static_cast<int>(std::lround(8.0f * s)));
  const int desired_row_h = static_cast<int>(std::lround(58.0f * s));
  const int perf_want_h = static_cast<int>(std::lround(154.0f * s));
  const int perf_gap = std::max(6, static_cast<int>(std::lround(12.0f * s)));

  const int rows_n = std::max(1, row_count);
  const int total_avail = std::max(60, l.footer_y - l.rows_top - perf_gap);
  if (show_perf && total_avail >= rows_n * static_cast<int>(std::lround(40.0f * s)) +
                                        (rows_n - 1) * l.row_gap + perf_want_h + perf_gap) {
    l.show_perf_card = true;
    l.perf_h = perf_want_h;
    const int avail_rows = total_avail - l.perf_h - perf_gap;
    l.row_h = std::min(desired_row_h,
                       std::max(28, (avail_rows - (rows_n - 1) * l.row_gap) / rows_n));
    const int rows_bottom = l.rows_top + rows_n * l.row_h + (rows_n - 1) * l.row_gap;
    l.perf_y = rows_bottom + perf_gap;
  } else {
    l.show_perf_card = false;
    l.perf_h = 0;
    l.perf_y = l.footer_y;
    l.row_h = std::min(desired_row_h,
                       std::max(24, (total_avail - (rows_n - 1) * l.row_gap) / rows_n));
  }
  return l;
}

int RowAt(const PanelLayout& l, int row_count, int px, int py) {
  if (px < l.pad || px >= l.pad + l.row_w) return -1;
  for (int i = 0; i < row_count; ++i) {
    const int ry = l.rows_top + i * (l.row_h + l.row_gap);
    if (py >= ry && py < ry + l.row_h) return i;
  }
  return -1;
}

bool CloseButtonHit(const PanelLayout& l, int px, int py) {
  return px >= l.close_x && px < l.close_x + l.close_sz &&
         py >= l.close_y && py < l.close_y + l.close_sz;
}

struct OsuPillRect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

struct OsuRowPills {
  OsuPillRect k1;
  OsuPillRect k2;
  OsuPillRect toggle;
  int left_edge = 0;
};

OsuRowPills ComputeOsuRowPills(const PanelLayout& l, int row_index) {
  OsuRowPills out;
  const float s = l.s;
  const int ry = l.rows_top + row_index * (l.row_h + l.row_gap);
  const int right_pad = static_cast<int>(std::lround(14.0f * s));
  const int pill_h = std::max(22, static_cast<int>(std::lround(30.0f * s)));
  const int pill_y = ry + (l.row_h - pill_h) / 2;
  const int gap_key = std::max(4, static_cast<int>(std::lround(5.0f * s)));
  const int gap_tog = std::max(5, static_cast<int>(std::lround(7.0f * s)));
  const int key_w = std::max(28, static_cast<int>(std::lround(36.0f * s)));
  const int tog_w = std::max(44, static_cast<int>(std::lround(56.0f * s)));
  const int right_x = l.pad + l.row_w - right_pad;

  out.toggle = {right_x - tog_w, pill_y, tog_w, pill_h};
  out.k2 = {out.toggle.x - gap_tog - key_w, pill_y, key_w, pill_h};
  out.k1 = {out.k2.x - gap_key - key_w, pill_y, key_w, pill_h};
  out.left_edge = out.k1.x;
  return out;
}

int OsuSubHit(const PanelLayout& l, int page, int row_index, int px, int py) {
  if (page != 1 || row_index != kOsuRowIndex) return 0;
  const OsuRowPills p = ComputeOsuRowPills(l, row_index);
  auto in = [&](const OsuPillRect& r) {
    return px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h;
  };
  if (in(p.k1)) return 1;
  if (in(p.k2)) return 2;
  if (in(p.toggle)) return 3;
  return 0;
}

// ---- Slider rows (accuracy position and font size) ------------------------

bool IsSliderRow(RowKind kind) {
  return kind == RowKind::kAccuracyX || kind == RowKind::kAccuracyY ||
         kind == RowKind::kAccuracyFont;
}

struct SliderSpec {
  int value = 0;
  int min = 0;
  int max = 100;
  int step = 1;
};

SliderSpec SliderSpecFor(const phx::Config& cfg, RowKind kind) {
  SliderSpec sp;
  switch (kind) {
    case RowKind::kAccuracyX:
      sp.value = cfg.accuracy_x;
      sp.min = 0;
      sp.max = 1000;
      sp.step = 10;
      break;
    case RowKind::kAccuracyY:
      sp.value = cfg.accuracy_y;
      sp.min = 0;
      sp.max = 1000;
      sp.step = 10;
      break;
    case RowKind::kAccuracyFont:
      sp.value = cfg.accuracy_font_size;
      sp.min = 8;
      sp.max = 64;
      sp.step = 1;
      break;
    default:
      break;
  }
  return sp;
}

void SetSliderConfig(phx::Config& cfg, RowKind kind, int value) {
  switch (kind) {
    case RowKind::kAccuracyX: cfg.accuracy_x = value; break;
    case RowKind::kAccuracyY: cfg.accuracy_y = value; break;
    case RowKind::kAccuracyFont: cfg.accuracy_font_size = value; break;
    default: break;
  }
}

struct SliderGeom {
  int x = 0;            // track left
  int w = 0;            // track width
  int cy = 0;           // track centre y
  int track_h = 6;
  int thumb_r = 7;
  int hit_x0 = 0;       // generous horizontal hit band (thumb + slack)
  int hit_x1 = 0;
  int value_top = 0;    // top of the right-aligned numeric value
};

SliderGeom ComputeSliderGeom(const PanelLayout& l, int row_index) {
  SliderGeom g;
  const float s = l.s;
  const int ry = l.rows_top + row_index * (l.row_h + l.row_gap);
  const int right_pad = static_cast<int>(std::lround(14.0f * s));
  g.w = std::clamp(static_cast<int>(std::lround(150.0f * s)), 84,
                   std::max(84, l.row_w * 44 / 100));
  g.x = l.pad + l.row_w - right_pad - g.w;
  g.track_h = std::max(4, static_cast<int>(std::lround(6.0f * s)));
  g.thumb_r = std::max(5, static_cast<int>(std::lround(7.0f * s)));
  g.cy = ry + l.row_h - std::max(static_cast<int>(std::lround(16.0f * s)), g.thumb_r + 3);
  const int slack = std::max(4, static_cast<int>(std::lround(6.0f * s)));
  g.hit_x0 = g.x - g.thumb_r - slack;
  g.hit_x1 = g.x + g.w + g.thumb_r + slack;
  g.value_top = ry + std::max(2, static_cast<int>(std::lround(4.0f * s)));
  return g;
}

int SliderValueFromPx(const SliderGeom& g, const SliderSpec& sp, int px) {
  const float t =
      std::clamp(static_cast<float>(px - g.x) / static_cast<float>(std::max(1, g.w)), 0.0f, 1.0f);
  const int span = sp.max - sp.min;
  const int step = std::max(1, sp.step);
  const int value =
      sp.min + static_cast<int>(std::lround(t * static_cast<float>(span) / step)) * step;
  return std::clamp(value, sp.min, sp.max);
}

// ---- Row actions ----------------------------------------------------------

[[noreturn]] void ResetGame() {
  char exe[4096];
  const ssize_t n = ::readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (n <= 0) {
    std::fprintf(stderr, "[phx] overlay: reset cannot resolve /proc/self/exe\n");
    ::_exit(70);
  }
  exe[n] = '\0';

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

// Activates the row at `index` (caller holds overlay_mu or runs single-threaded).
bool ActivateRowLocked(WindowState* state, int index, int dir = 1) {
  const int page = state ? state->overlay_page : 0;
  int row_count = 0;
  const MenuRow* rows = RowsForPage(page, &row_count);
  if (index < 0 || index >= row_count) return false;
  phx::Config& cfg = phx::GetConfig();
  const MenuRow& row = rows[index];

  switch (row.kind) {
    case RowKind::kFlipMode: {
      cfg.flip_mode = (cfg.flip_mode == phx::FlipMode::kRotate180) ? phx::FlipMode::kNone
                                                                   : phx::FlipMode::kRotate180;
      phx::SetActiveFlipMode(cfg.flip_mode);
      break;
    }

    case RowKind::kMoreMenu:
      if (state) {
        state->overlay_page = 1;
        state->overlay_hover_row = -1;
        state->overlay_press_row = -1;
        state->overlay_hover_osu_sub = 0;
        state->overlay_press_osu_sub = 0;
        state->overlay_slider_row = -1;
        state->osu_bind_slot = 0;
      }
      return false;

    case RowKind::kBackToMain:
      if (state) {
        state->overlay_page = 0;
        state->overlay_hover_row = -1;
        state->overlay_press_row = -1;
        state->overlay_hover_osu_sub = 0;
        state->overlay_press_osu_sub = 0;
        state->overlay_slider_row = -1;
        state->osu_bind_slot = 0;
      }
      return false;

    case RowKind::kOsuMode: {
      if (state) state->osu_bind_slot = 0;
      cfg.osu_mode = !cfg.osu_mode;
      phx::SetActiveOsuMode(cfg.osu_mode);
      if (state) {
        state->osu_dirty = true;
        if (cfg.osu_mode && state->has_game_telemetry) {
          const PhxGameTelemetry& t = state->game_telemetry;
          phx::SetOsuTouchBlocked(t.in_level != 0 && t.is_playing != 0 && t.is_paused == 0);
        } else {
          phx::SetOsuTouchBlocked(false);
        }
      }
      break;
    }

    case RowKind::kShowAccuracy:
      cfg.show_accuracy = !cfg.show_accuracy;
      if (state) state->acc_dirty = true;
      break;

    case RowKind::kAccuracyX:
    case RowKind::kAccuracyY:
    case RowKind::kAccuracyFont: {
      const SliderSpec sp = SliderSpecFor(cfg, row.kind);
      const int delta = (dir >= 0 ? sp.step : -sp.step);
      const int next = std::clamp(sp.value + delta, sp.min, sp.max);
      if (next != sp.value) {
        SetSliderConfig(cfg, row.kind, next);
        if (state) state->acc_dirty = true;
      }
      break;
    }

    case RowKind::kEscPause:
      cfg.esc_pause_in_game = !cfg.esc_pause_in_game;
      break;

    case RowKind::kTildeRetry:
      cfg.tilde_retry_in_game = !cfg.tilde_retry_in_game;
      break;

    case RowKind::kEscBack:
      cfg.esc_back_nav = !cfg.esc_back_nav;
      break;

    case RowKind::kPerfInfo:
      cfg.show_perf = !cfg.show_perf;
      break;

    case RowKind::kLogLevel:
      cfg.log_level = (cfg.log_level + (dir >= 0 ? 1 : 3)) % 4;
      break;

    case RowKind::kRenderDevice: {
      const std::vector<std::string> devices = phx::ListDriDevices();
      const int dri_count = static_cast<int>(devices.size());
      if (dir >= 0) {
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
        } else {
          if (cfg.render_dri_index + 1 < dri_count) {
            ++cfg.render_dri_index;
          } else {
            cfg.render_device = phx::RenderDevice::kAuto;
            cfg.render_dri_index = -1;
          }
        }
      } else {
        if (cfg.render_device == phx::RenderDevice::kAuto) {
          if (dri_count > 0) {
            cfg.render_device = phx::RenderDevice::kDriIndex;
            cfg.render_dri_index = dri_count - 1;
          } else {
            cfg.render_device = phx::RenderDevice::kCpu;
          }
        } else if (cfg.render_device == phx::RenderDevice::kDriIndex) {
          if (cfg.render_dri_index > 0) {
            --cfg.render_dri_index;
          } else {
            cfg.render_device = phx::RenderDevice::kCpu;
            cfg.render_dri_index = -1;
          }
        } else if (cfg.render_device == phx::RenderDevice::kCpu) {
          cfg.render_device = phx::RenderDevice::kGpu;
        } else {
          cfg.render_device = phx::RenderDevice::kAuto;
        }
      }
      break;
    }

    case RowKind::kLanguage: {
      int at = 0;
      for (int i = 0; i < kLanguageCount; ++i) {
        if (cfg.language == kLanguages[i]) {
          at = i;
          break;
        }
      }
      const int step = dir >= 0 ? 1 : (kLanguageCount - 1);
      cfg.language = kLanguages[(at + step) % kLanguageCount];
      break;
    }

    case RowKind::kReset: {
      std::string why;
      if (!phx::SaveConfig(&why)) {
        std::fprintf(stderr, "[phx] overlay: could not save before reset: %s\n",
                     why.c_str());
      }
      ResetGame();
    }
  }

  std::string why;
  if (!phx::SaveConfig(&why)) {
    std::fprintf(stderr, "[phx] overlay: could not save settings: %s\n", why.c_str());
  }
  return true;
}

void ReadLogicalSize(WindowState* state, uint32_t* w, uint32_t* h) {
  if (!state) {
    if (w) *w = 0;
    if (h) *h = 0;
    return;
  }
  std::lock_guard<std::mutex> lock(state->overlay_mu);
  if (w) *w = state->width;
  if (h) *h = state->height;
}

void HandleOverlayHover(WindowState* state, float norm_x, float norm_y) {
  if (!state) return;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    if (!state->overlay_ok || !state->overlay_open || state->width == 0 || state->height == 0) {
      return;
    }
    const int scale = state->scale > 0 ? state->scale : 1;
    const int panel_log_w = PanelWidthFor(state->width, state->height);
    const int page = state->overlay_page;
    const int row_count = RowCountForPage(page);
    const PanelLayout l = LayoutFor(panel_log_w * scale, static_cast<int>(state->height) * scale,
                                    phx::GetConfig().show_perf, row_count);
    const int px = static_cast<int>(norm_x * static_cast<float>(state->width * scale));
    const int py = static_cast<int>(norm_y * static_cast<float>(state->height * scale));
    int new_hover = -1;
    bool new_hover_close = false;
    int new_hover_osu_sub = 0;
    if (px >= 0 && px < l.body_w) {
      new_hover_close = CloseButtonHit(l, px, py);
      if (!new_hover_close) {
        new_hover = RowAt(l, row_count, px, py);
        new_hover_osu_sub = OsuSubHit(l, page, new_hover, px, py);
      }
    }
    if (new_hover != state->overlay_hover_row || new_hover_close != state->overlay_hover_close ||
        new_hover_osu_sub != state->overlay_hover_osu_sub) {
      state->overlay_hover_row = new_hover;
      state->overlay_hover_close = new_hover_close;
      state->overlay_hover_osu_sub = new_hover_osu_sub;
      state->overlay_dirty = true;
      changed = true;
    }
  }
  if (changed) WakeOverlay(state);
}

void ClearOverlayHover(WindowState* state, bool clear_press) {
  if (!state) return;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    if (state->overlay_hover_row != -1 || state->overlay_hover_close ||
        state->overlay_hover_osu_sub != 0 ||
        (clear_press && (state->overlay_press_row != -1 || state->overlay_press_close ||
                         state->overlay_press_osu_sub != 0 || state->overlay_pointer_captured ||
                         state->overlay_slider_row != -1))) {
      state->overlay_hover_row = -1;
      state->overlay_hover_close = false;
      state->overlay_hover_osu_sub = 0;
      if (clear_press) {
        const bool had_slider_drag = state->overlay_slider_row >= 0;
        state->overlay_press_row = -1;
        state->overlay_press_close = false;
        state->overlay_press_osu_sub = 0;
        state->overlay_pointer_captured = false;
        state->overlay_slider_row = -1;
        if (had_slider_drag) {
          std::string why;
          if (!phx::SaveConfig(&why)) {
            std::fprintf(stderr, "[phx] overlay: could not save accuracy layout: %s\n",
                         why.c_str());
          }
        }
      }
      state->overlay_dirty = true;
      changed = true;
    }
  }
  if (changed) WakeOverlay(state);
}

}  // namespace

void HostWindow::OverlayInitOnce(const char* font_path) {
  if (!state_ || state_->overlay_tried) return;
  state_->overlay_tried = true;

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
  std::string font_why;
  const bool font_ok = canvas->Init(font_path ? font_path : "", &font_why);
  if (!font_ok) {
    std::fprintf(stderr, "[phx] overlay: no text (%s)\n", font_why.c_str());
  }
  const std::string display_path = OverlayDisplayFontPath();
  std::string display_why;
  if (display_path.empty() ||
      !canvas->InitDisplayFont(display_path.c_str(), &display_why)) {
    std::fprintf(stderr, "[phx] overlay: display font unavailable (%s)\n",
                 display_why.empty() ? "not found" : display_why.c_str());
  }

  auto vk = std::make_unique<platform::OverlayVulkan>();
  platform::OverlayVulkanDesc desc;
  desc.display = state_->display;
  desc.parent_surface = state_->surface;
  desc.subcompositor = state_->subcompositor;
  desc.compositor = state_->compositor;
  desc.width = PanelWidthFor(state_->width, state_->height);
  desc.height = static_cast<int>(state_->height);
  desc.scale = static_cast<int>(BufferScale());
  if (!vk->Init(desc, &why)) {
    state_->overlay_error = why;
    std::fprintf(stderr, "[phx] overlay: disabled (%s)\n", why.c_str());
    return;
  }

  canvas->Resize(desc.width * desc.scale, desc.height * desc.scale);
  state_->overlay_canvas = std::move(canvas);
  state_->overlay_vk = std::move(vk);
  state_->cached_device_model = phx::EffectiveDeviceModel();
  state_->overlay_ok = true;
  state_->overlay_open = phx::GetConfig().overlay_open;
  state_->overlay_dirty = true;
  if (state_->overlay_open) state_->overlay_vk->SetVisible(true);
  std::fprintf(stderr,
               "[phx] overlay: ready (%dx%d logical, %dx%d buffer, scale %d, device '%s'%s, font %s)\n",
               desc.width, desc.height, desc.width * desc.scale, desc.height * desc.scale,
               desc.scale, state_->overlay_vk->device_name().c_str(),
               state_->overlay_vk->is_software() ? " SOFTWARE" : "", font_ok ? "ok" : "missing");
}

void HostWindow::NoteFramePresented() {
  if (!state_) return;
  state_->first_frame_presented = true;
  state_->first_frame_atomic.store(true, std::memory_order_release);

  const int64_t now = MonoNs();
  state_->last_swap_atomic_ns.store(now, std::memory_order_release);

  std::lock_guard<std::mutex> lock(state_->overlay_mu);
  if (state_->swap_last_ns != 0) {
    const int64_t delta = now - state_->swap_last_ns;
    if (delta > 500000 && delta < 1000000000) {
      if (state_->swap_period_ema_ns == 0) {
        state_->swap_period_ema_ns = delta;
      } else {
        state_->swap_period_ema_ns = (state_->swap_period_ema_ns * 31 + delta) / 32;
      }
      if (delta > state_->swap_window_worst_ns) state_->swap_window_worst_ns = delta;
    }
  }
  state_->swap_last_ns = now;

  if (state_->swap_window_start_ns == 0) state_->swap_window_start_ns = now;
  if (now - state_->swap_window_start_ns >= 1000000000) {
    state_->swap_worst_ns = state_->swap_window_worst_ns;
    state_->swap_window_worst_ns = 0;
    state_->swap_window_start_ns = now;
  }
}

namespace {

void DispatchWaylandLocked(WindowState* state) {
  if (!state || !state->display) return;
  std::lock_guard<std::mutex> lock(state->wl_dispatch_mu);
  while (wl_display_prepare_read(state->display) != -1) {
    struct pollfd pfd = {wl_display_get_fd(state->display), POLLIN, 0};
    const int ready = ::poll(&pfd, 1, 0);
    if (ready > 0 && (pfd.revents & POLLIN)) {
      if (wl_display_read_events(state->display) < 0) {
        std::fprintf(stderr, "[phx] window: lost the compositor connection\n");
        return;
      }
    } else {
      wl_display_cancel_read(state->display);
      break;
    }
    wl_display_dispatch_pending(state->display);
  }
  wl_display_dispatch_pending(state->display);
  wl_display_flush(state->display);
}

void CheckResizeSettle(WindowState* state) {
  if (!state) return;
  bool should_commit = false;
  {
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    if (state->resize_pending && state->pending_last_ns != 0) {
      const int64_t quiet_ns = MonoNs() - state->pending_last_ns;
      if (quiet_ns >= ResizeSettleNs()) should_commit = true;
    }
  }
  if (should_commit) {
    char why[64];
    std::snprintf(why, sizeof why, "settled after %lld ms",
                  static_cast<long long>(ResizeSettleNs() / 1000000));
    CommitPendingResize(state, why);
  }
}

void DrawResizePreviewOnOverlay(WindowState* state) {
  if (!state || !state->overlay_canvas || !state->overlay_vk) return;
  platform::Canvas& cv = *state->overlay_canvas;
  const int w = cv.width();
  const int h = cv.height();
  if (w <= 0 || h <= 0) return;

  uint32_t cur_w = 0, cur_h = 0, pend_w = 0, pend_h = 0, raw_w = 0, raw_h = 0;
  int scale = 1;
  {
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    cur_w = state->width;
    cur_h = state->height;
    pend_w = state->pending_width;
    pend_h = state->pending_height;
    raw_w = state->pending_raw_width;
    raw_h = state->pending_raw_height;
    scale = state->scale > 0 ? state->scale : 1;
  }

  const int gw = static_cast<int>(cur_w) * scale;
  const int gh = static_cast<int>(cur_h) * scale;
  const int sw = w;
  const int sh = h;
  const int tw = static_cast<int>(pend_w) * scale;
  const int th = static_cast<int>(pend_h) * scale;
  const bool clamped = pend_w != raw_w || pend_h != raw_h;

  cv.Clear(kRgba(0, 0, 0, 0));

  const Rgba veil = kRgba(4, 8, 14, 165);
  if (gh < sh) cv.FillRect(0, gh, sw, sh - gh, veil);
  if (gw < sw) cv.FillRect(gw, 0, sw - gw, gh < sh ? gh : sh, veil);

  const int stroke = std::max(2, 2 * scale);
  if (gw > 0 && gh > 0) {
    cv.StrokeRect(0, 0, gw, gh, stroke, kPanelEdge);
  }

  if (clamped && tw > 0 && th > 0) {
    const int dash = 10 * scale;
    const int step = 18 * scale;
    for (int x = 0; x < tw; x += step) {
      cv.FillRect(x, 0, dash, stroke, kWarn);
      cv.FillRect(x, th - stroke, dash, stroke, kWarn);
    }
    for (int y = 0; y < th; y += step) {
      cv.FillRect(0, y, stroke, dash, kWarn);
      cv.FillRect(tw - stroke, y, stroke, dash, kWarn);
    }
  }

  const float s = std::clamp(static_cast<float>(sh) / 720.0f, 0.65f, 4.0f);
  const int pad = static_cast<int>(std::lround(24.0f * s));
  const int box_w = std::min(std::max(180, gw - 2 * pad), static_cast<int>(std::lround(420.0f * s)));
  const int box_h = static_cast<int>(std::lround((clamped ? 186.0f : 156.0f) * s));
  cv.FillRect(pad, pad, box_w, box_h, kRgba(10, 14, 22, 224));
  cv.StrokeRect(pad, pad, box_w, box_h,
                std::max(1, static_cast<int>(std::lround(1.5f * s))), kPanelEdgeSoft);

  const int ip = static_cast<int>(std::lround(16.0f * s));
  int y = pad + ip;
  char line[160];

  const int f_title = static_cast<int>(std::lround(22.0f * s));
  const int f_body = static_cast<int>(std::lround(17.0f * s));
  const int f_dim = static_cast<int>(std::lround(14.0f * s));

  std::snprintf(line, sizeof line, "调整窗口");
  cv.DrawText(pad + ip, y + cv.Ascent(f_title), line, kTextAccent, f_title);
  y += cv.LineHeight(f_title) + static_cast<int>(std::lround(8.0f * s));

  std::snprintf(line, sizeof line, "当前  %ux%u", cur_w, cur_h);
  cv.DrawText(pad + ip, y + cv.Ascent(f_body), line, kTextPrimary, f_body);
  y += cv.LineHeight(f_body) + static_cast<int>(std::lround(5.0f * s));

  std::snprintf(line, sizeof line, "目标  %ux%u  (%.3f)", pend_w, pend_h,
                pend_h ? static_cast<double>(pend_w) / static_cast<double>(pend_h) : 0.0);
  cv.DrawText(pad + ip, y + cv.Ascent(f_body), line, clamped ? kWarn : kTextAccent, f_body);
  y += cv.LineHeight(f_body) + static_cast<int>(std::lround(5.0f * s));

  std::snprintf(line, sizeof line, "拖动  %ux%u", raw_w, raw_h);
  cv.DrawText(pad + ip, y + cv.Ascent(f_dim), line, kTextDim, f_dim);
  y += cv.LineHeight(f_dim) + static_cast<int>(std::lround(6.0f * s));

  if (clamped) {
    cv.DrawText(pad + ip, y + cv.Ascent(f_dim), "比例已限制", kWarn, f_dim);
    y += cv.LineHeight(f_dim) + static_cast<int>(std::lround(4.0f * s));
  }
  cv.DrawText(pad + ip, y + cv.Ascent(f_dim), "松开后生效", kTextDim, f_dim);
}

void DrawTextEllipsis(platform::Canvas& cv, int x, int y, int max_w, const char* utf8,
                      Rgba color, int size_px) {
  if (!utf8 || max_w <= 0) return;
  if (cv.MeasureText(utf8, size_px) <= max_w) {
    cv.DrawText(x, y, utf8, color, size_px);
    return;
  }
  std::string s(utf8);
  while (!s.empty()) {
    // Pop one UTF-8 codepoint from the end.
    while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0u) == 0x80u) {
      s.pop_back();
    }
    if (!s.empty()) s.pop_back();
    const std::string cand = s + "...";
    if (cv.MeasureText(cand.c_str(), size_px) <= max_w) {
      cv.DrawText(x, y, cand.c_str(), color, size_px);
      return;
    }
  }
}

void DrawMenuOnOverlay(WindowState* state) {
  if (!state || !state->overlay_canvas || !state->overlay_vk) return;
  platform::Canvas& cv = *state->overlay_canvas;
  const int w = cv.width();
  const int h = cv.height();
  if (w <= 0 || h <= 0) return;

  phx::Config cfg;
  uint32_t win_w = 0, win_h = 0;
  int hover_row = -1, press_row = -1, scale = 1;
  int slider_row = -1;
  int page = 0, more_row = 0;
  bool hover_close = false, press_close = false;
  int osu_bind_slot = 0, hover_osu_sub = 0, press_osu_sub = 0;
  int64_t period_ema = 0, worst_ns = 0;
  bool has_telemetry = false;
  PhxGameTelemetry telemetry{};
  {
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    cfg = phx::GetConfig();
    win_w = state->width;
    win_h = state->height;
    hover_row = state->overlay_hover_row;
    press_row = state->overlay_press_row;
    slider_row = state->overlay_slider_row;
    page = state->overlay_page;
    more_row = state->overlay_more_row;
    hover_close = state->overlay_hover_close;
    press_close = state->overlay_press_close;
    osu_bind_slot = state->osu_bind_slot;
    hover_osu_sub = state->overlay_hover_osu_sub;
    press_osu_sub = state->overlay_press_osu_sub;
    scale = state->scale > 0 ? state->scale : 1;
    period_ema = state->swap_period_ema_ns;
    worst_ns = state->swap_worst_ns;
    has_telemetry = state->has_game_telemetry;
    telemetry = state->game_telemetry;
  }

  int row_count = 0;
  const MenuRow* menu_rows = RowsForPage(page, &row_count);
  const int64_t now_ns = MonoNs();
  const bool first_frame = state->first_frame_atomic.load(std::memory_order_acquire);
  const int64_t last_swap = state->last_swap_atomic_ns.load(std::memory_order_acquire);
  const bool stalled = first_frame && last_swap > 0 && (now_ns - last_swap > 1500000000LL);

  const uint32_t eff_w = win_w ? win_w : static_cast<uint32_t>(w / std::max(1, scale));
  const uint32_t eff_h = win_h ? win_h : static_cast<uint32_t>(h / std::max(1, scale));
  const int panel_w = std::min(w, PanelWidthFor(eff_w, eff_h) * std::max(1, scale));
  const PanelLayout lay = LayoutFor(panel_w, h, cfg.show_perf, row_count);
  const float s = lay.s;
  const int pad = lay.pad;
  const int body_w = lay.body_w;

  cv.Clear(kRgba(0, 0, 0, 0));

  // Flat rectangular panel: solid body, top accent strip, right border.
  cv.FillRect(0, 0, body_w, h, kPanelBody);
  cv.FillRect(0, 0, body_w, std::max(2, static_cast<int>(std::lround(3.0f * s))), kPanelEdge);
  const int edge_w = std::max(1, static_cast<int>(std::lround(2.0f * s)));
  cv.FillRect(body_w - edge_w, 0, edge_w, h, kPanelEdgeSoft);

  // ---- Header ----
  const int f_brand = std::max(14, static_cast<int>(std::lround(26.0f * s)));
  const int f_sub = std::max(10, static_cast<int>(std::lround(13.5f * s)));
  const int f_badge = std::max(10, static_cast<int>(std::lround(13.0f * s)));

  const int brand_end_x =
      cv.DrawText(pad, pad + cv.Ascent(f_brand), "PHIGROS", kTextAccent, f_brand);

  // Status badge next to brand wordmark.
  const char* status_text = !first_frame ? "启动中" : (stalled ? "已卡死!" : "运行中");
  const Rgba status_fg = !first_frame ? kWarn : (stalled ? kDanger : kOk);
  const Rgba status_bg =
      !first_frame ? kRgba(60, 44, 16, 220)
                   : (stalled ? kRgba(72, 22, 26, 235) : kRgba(18, 52, 42, 220));
  const int sb_pad_x = std::max(6, static_cast<int>(std::lround(9.0f * s)));
  const int sb_h = std::max(16, static_cast<int>(std::lround(22.0f * s)));
  const int sb_dot = std::max(3, static_cast<int>(std::lround(3.5f * s)));
  const int sb_text_w = cv.MeasureText(status_text, f_badge);
  const int sb_w = sb_pad_x * 2 + sb_dot * 2 + static_cast<int>(std::lround(6.0f * s)) + sb_text_w;
  const int sb_x = brand_end_x + static_cast<int>(std::lround(12.0f * s));
  const int sb_y = pad + std::max(0, (cv.LineHeight(f_brand) - sb_h) / 2);
  if (sb_x + sb_w + static_cast<int>(std::lround(8.0f * s)) < lay.close_x) {
    cv.FillRect(sb_x, sb_y, sb_w, sb_h, status_bg);
    cv.FillRect(sb_x + sb_pad_x, sb_y + (sb_h - sb_dot) / 2, sb_dot * 2, sb_dot * 2, status_fg);
    const int ty = sb_y + (sb_h - cv.LineHeight(f_badge)) / 2 + cv.Ascent(f_badge);
    cv.DrawText(sb_x + sb_pad_x + sb_dot * 2 + static_cast<int>(std::lround(6.0f * s)), ty,
                status_text, status_fg, f_badge);
  }

  // Subtitle below brand.
  const int sub_y = pad + cv.LineHeight(f_brand) + static_cast<int>(std::lround(2.0f * s));
  cv.DrawText(pad, sub_y + cv.Ascent(f_sub),
              page == 1 ? "更多设置" : "设置", kTextDim, f_sub);

  // Close [×] button in header top-right.
  const Rgba close_bg = press_close ? kRgba(70, 90, 115, 255)
                                    : (hover_close ? kRgba(45, 62, 84, 255) : kRgba(24, 32, 46, 230));
  cv.FillRect(lay.close_x, lay.close_y, lay.close_sz, lay.close_sz, close_bg);
  cv.StrokeRect(lay.close_x, lay.close_y, lay.close_sz, lay.close_sz,
                std::max(1, static_cast<int>(std::lround(1.0f * s))),
                hover_close ? kPanelEdge : kCardBorderIdle);
  const int f_close = std::max(12, static_cast<int>(std::lround(18.0f * s)));
  const int x_w = cv.MeasureText("×", f_close);
  cv.DrawText(lay.close_x + (lay.close_sz - x_w) / 2,
              lay.close_y + (lay.close_sz - cv.LineHeight(f_close)) / 2 + cv.Ascent(f_close) -
                  static_cast<int>(std::lround(1.5f * s)),
              "×", hover_close ? kTextPrimary : kTextDim, f_close);

  cv.FillRect(pad, lay.header_div_y, lay.row_w,
              std::max(1, static_cast<int>(std::lround(1.5f * s))), kCardBorderIdle);

  // ---- Menu Cards ----
  const int row_h = lay.row_h;
  const int f_label = std::max(12, static_cast<int>(std::lround(18.0f * s)));
  const int f_row_sub = std::max(9, static_cast<int>(std::lround(12.5f * s)));
  const int f_pill = std::max(11, static_cast<int>(std::lround(15.0f * s)));
  const int selected_raw = (page == 1) ? more_row : cfg.overlay_row;
  const int selected_row = ((selected_raw % row_count) + row_count) % row_count;

  for (int i = 0; i < row_count; ++i) {
    const MenuRow& row = menu_rows[i];
    const int ry = lay.rows_top + i * (row_h + lay.row_gap);
    const bool selected = (selected_row == i);
    const bool hovered = (hover_row == i);
    const bool pressed = (press_row == i);
    const bool is_reset = (row.kind == RowKind::kReset);

    Rgba card_bg = is_reset ? kCardResetIdle : kCardIdle;
    if (pressed) {
      card_bg = is_reset ? kRgba(92, 42, 48, 255) : kCardPressed;
    } else if (selected) {
      card_bg = is_reset ? kCardResetSelected : kCardSelected;
    } else if (hovered) {
      card_bg = is_reset ? kCardResetHover : kCardHover;
    }

    cv.FillRect(pad, ry, lay.row_w, row_h, card_bg);
    const Rgba border_col =
        selected ? (is_reset ? kDanger : kPanelEdge)
                 : (hovered ? (is_reset ? kWarn : kPanelEdgeSoft) : kCardBorderIdle);
    const int border_t = std::max(1, static_cast<int>(std::lround((selected ? 1.8f : 1.0f) * s)));
    cv.StrokeRect(pad, ry, lay.row_w, row_h, border_t, border_col);

    // Left luminous accent bar on selected row.
    if (selected) {
      const int bar_w = std::max(3, static_cast<int>(std::lround(4.0f * s)));
      const int bar_pad = std::max(6, static_cast<int>(std::lround(10.0f * s)));
      cv.FillRect(pad + std::max(2, static_cast<int>(std::lround(3.0f * s))), ry + bar_pad,
                  bar_w, std::max(8, row_h - 2 * bar_pad), is_reset ? kDanger : kPanelEdge);
    }

    const int text_x = pad + static_cast<int>(std::lround(16.0f * s));
    const int right_pad = static_cast<int>(std::lround(14.0f * s));
    const int lh_label = cv.LineHeight(f_label);
    const int lh_sub = cv.LineHeight(f_row_sub);
    const bool show_sub = row_h >= lh_label + lh_sub + static_cast<int>(std::lround(10.0f * s));
    std::string dynamic_sub;
    const char* sub_text = row.subtitle;
    Rgba sub_color = is_reset && stalled ? kWarn : kTextDim;
    int title_max_w = std::max(40, lay.row_w - right_pad - static_cast<int>(std::lround(80.0f * s)));
    if (IsSliderRow(row.kind)) {
      const SliderGeom sg = ComputeSliderGeom(lay, i);
      title_max_w = std::max(40, sg.hit_x0 - text_x - static_cast<int>(std::lround(8.0f * s)));
    }
    if (row.kind == RowKind::kOsuMode) {
      const OsuRowPills pills = ComputeOsuRowPills(lay, i);
      title_max_w = std::max(40, pills.left_edge - text_x - static_cast<int>(std::lround(8.0f * s)));
      if (osu_bind_slot == 1) {
        dynamic_sub = "按 A-Z 或 0-9 设置按键 1，Esc 取消";
        sub_color = kWarn;
      } else if (osu_bind_slot == 2) {
        dynamic_sub = "按 A-Z 或 0-9 设置按键 2，Esc 取消";
        sub_color = kWarn;
      } else {
        const std::string k1 = phx::OsuKeyName(cfg.osu_key1);
        const std::string k2 = phx::OsuKeyName(cfg.osu_key2);
        dynamic_sub = cfg.osu_mode
                          ? ("已开启，键位 " + k1 + " / " + k2)
                          : ("键位 " + k1 + " / " + k2);
        if (cfg.osu_mode) sub_color = kRgba(255, 162, 208, 255);
      }
      sub_text = dynamic_sub.c_str();
    }
    if (show_sub) {
      const int block_h = lh_label + lh_sub + static_cast<int>(std::lround(2.0f * s));
      const int top_y = ry + (row_h - block_h) / 2;
      DrawTextEllipsis(cv, text_x, top_y + cv.Ascent(f_label), title_max_w, row.title,
                       kTextPrimary, f_label);
      DrawTextEllipsis(
          cv, text_x,
          top_y + lh_label + static_cast<int>(std::lround(2.0f * s)) + cv.Ascent(f_row_sub),
          title_max_w, sub_text, sub_color, f_row_sub);
    } else {
      DrawTextEllipsis(cv, text_x, ry + (row_h - lh_label) / 2 + cv.Ascent(f_label), title_max_w,
                       row.title, kTextPrimary, f_label);
    }

    // Right-aligned control (toggle switch, osu dual-slot pills, or value pill).
    auto is_toggle_row = [&](RowKind kind, bool* val) {
      switch (kind) {
        case RowKind::kPerfInfo: *val = cfg.show_perf; return true;
        case RowKind::kShowAccuracy: *val = cfg.show_accuracy; return true;
        case RowKind::kEscPause: *val = cfg.esc_pause_in_game; return true;
        case RowKind::kTildeRetry: *val = cfg.tilde_retry_in_game; return true;
        case RowKind::kEscBack: *val = cfg.esc_back_nav; return true;
        default: return false;
      }
    };
    bool toggle_val = false;
    if (IsSliderRow(row.kind)) {
      const SliderSpec sp = SliderSpecFor(cfg, row.kind);
      const SliderGeom sg = ComputeSliderGeom(lay, i);
      const int f_val = std::max(11, static_cast<int>(std::lround(14.0f * s)));
      const float t = sp.max > sp.min
                          ? static_cast<float>(sp.value - sp.min) /
                                static_cast<float>(sp.max - sp.min)
                          : 0.0f;
      const float tn = std::clamp(t, 0.0f, 1.0f);
      char val_buf[32];
      if (row.kind == RowKind::kAccuracyFont) {
        std::snprintf(val_buf, sizeof val_buf, "%d px", sp.value);
      } else {
        std::snprintf(val_buf, sizeof val_buf, "%.1f%%", static_cast<double>(sp.value) / 10.0);
      }
      const bool active = hovered || pressed || slider_row == i;
      const int vw = cv.MeasureText(val_buf, f_val);
      cv.DrawText(sg.x + sg.w - vw, sg.value_top + cv.Ascent(f_val), val_buf,
                  active ? kTextAccent : kTextPrimary, f_val);
      const int track_y = sg.cy - sg.track_h / 2;
      cv.FillRect(sg.x, track_y, sg.w, sg.track_h, kRgba(40, 52, 70, 255));
      const int fill_w =
          std::max(0, static_cast<int>(std::lround(static_cast<float>(sg.w) * tn)));
      if (fill_w > 0) {
        cv.FillRect(sg.x, track_y, fill_w, sg.track_h, kRgba(34, 152, 180, 255));
      }
      const int thumb_cx = sg.x + static_cast<int>(std::lround(static_cast<float>(sg.w) * tn));
      cv.FillRect(thumb_cx - sg.thumb_r, sg.cy - sg.thumb_r, sg.thumb_r * 2, sg.thumb_r * 2,
                  active ? kTextAccent : kTextPrimary);
    } else if (is_toggle_row(row.kind, &toggle_val)) {
      const int sw_w = std::max(34, static_cast<int>(std::lround(48.0f * s)));
      const int sw_h = std::max(18, static_cast<int>(std::lround(26.0f * s)));
      const int sw_x = pad + lay.row_w - right_pad - sw_w;
      const int sw_y = ry + (row_h - sw_h) / 2;
      const Rgba track = toggle_val ? kRgba(34, 152, 180, 255) : kRgba(44, 54, 70, 255);
      cv.FillRect(sw_x, sw_y, sw_w, sw_h, track);
      cv.StrokeRect(sw_x, sw_y, sw_w, sw_h,
                    std::max(1, static_cast<int>(std::lround(1.0f * s))),
                    toggle_val ? kPanelEdge : kCardBorderIdle);
      const int knob_w = sw_h - std::max(2, static_cast<int>(std::lround(6.0f * s)));
      const int knob_x = toggle_val ? (sw_x + sw_w - knob_w - 2) : (sw_x + 2);
      cv.FillRect(knob_x, sw_y + 2, knob_w, sw_h - 4,
                  toggle_val ? kTextPrimary : kRgba(175, 188, 204, 255));
    } else if (row.kind == RowKind::kOsuMode) {
      const OsuRowPills pills = ComputeOsuRowPills(lay, i);
      const int stroke_w = std::max(1, static_cast<int>(std::lround(1.0f * s)));
      auto draw_mini_pill = [&](const OsuPillRect& pr, const std::string& label, Rgba bg, Rgba fg,
                                Rgba bd) {
        cv.FillRect(pr.x, pr.y, pr.w, pr.h, bg);
        cv.StrokeRect(pr.x, pr.y, pr.w, pr.h, stroke_w, bd);
        const int tw = cv.MeasureText(label.c_str(), f_pill);
        cv.DrawText(pr.x + std::max(0, (pr.w - tw) / 2),
                    pr.y + (pr.h - cv.LineHeight(f_pill)) / 2 + cv.Ascent(f_pill),
                    label.c_str(), fg, f_pill);
      };
      const bool k1_wait = (osu_bind_slot == 1);
      const bool k2_wait = (osu_bind_slot == 2);
      const bool k1_hov = (hovered && hover_osu_sub == 1) || (pressed && press_osu_sub == 1);
      const bool k2_hov = (hovered && hover_osu_sub == 2) || (pressed && press_osu_sub == 2);
      const bool tog_hov = (hovered && hover_osu_sub == 3) || (pressed && press_osu_sub == 3);
      const Rgba kOsuPink = kRgba(255, 102, 170, 255);
      draw_mini_pill(
          pills.k1, k1_wait ? "..." : phx::OsuKeyName(cfg.osu_key1),
          k1_wait ? kRgba(92, 58, 20, 255) : (k1_hov ? kRgba(48, 62, 86, 255) : kRgba(26, 36, 52, 240)),
          k1_wait ? kWarn : (cfg.osu_mode ? kRgba(255, 185, 222, 255) : kTextAccent),
          k1_wait ? kWarn : (k1_hov ? kPanelEdge : kCardBorderIdle));
      draw_mini_pill(
          pills.k2, k2_wait ? "..." : phx::OsuKeyName(cfg.osu_key2),
          k2_wait ? kRgba(92, 58, 20, 255) : (k2_hov ? kRgba(48, 62, 86, 255) : kRgba(26, 36, 52, 240)),
          k2_wait ? kWarn : (cfg.osu_mode ? kRgba(255, 185, 222, 255) : kTextAccent),
          k2_wait ? kWarn : (k2_hov ? kPanelEdge : kCardBorderIdle));
      draw_mini_pill(
          pills.toggle, cfg.osu_mode ? "ON" : "OFF",
          cfg.osu_mode ? kRgba(158, 42, 98, 255) : (tog_hov ? kRgba(48, 62, 86, 255) : kRgba(30, 40, 56, 240)),
          cfg.osu_mode ? kTextPrimary : kTextDim,
          cfg.osu_mode ? kOsuPink : (tog_hov ? kPanelEdge : kCardBorderIdle));
    } else {
      std::string pill_text;
      Rgba pill_bg = kRgba(30, 40, 56, 240);
      Rgba pill_fg = kTextAccent;
      Rgba pill_border = kCardBorderIdle;

      switch (row.kind) {
        case RowKind::kFlipMode:
          if (cfg.flip_mode == phx::FlipMode::kRotate180) {
            pill_text = "180° 翻转";
            pill_bg = kRgba(22, 86, 108, 255);
            pill_fg = kTextPrimary;
            pill_border = kPanelEdge;
          } else {
            pill_text = "关闭";
            pill_fg = kTextDim;
          }
          break;
        case RowKind::kLogLevel:
          pill_text = phx::LogLevelName(cfg.log_level);
          break;
        case RowKind::kRenderDevice:
          pill_text = phx::RenderDeviceName(cfg.render_device);
          if (cfg.render_device == phx::RenderDevice::kDriIndex) {
            pill_text += " #" + std::to_string(cfg.render_dri_index);
          }
          break;
        case RowKind::kLanguage:
          pill_text = cfg.language == "auto" ? ("auto (" + phx::EffectiveLanguage() + ")")
                                             : phx::EffectiveLanguage();
          break;
        case RowKind::kMoreMenu:
          pill_text = "打开 ›";
          pill_bg = kRgba(26, 46, 68, 240);
          pill_border = kPanelEdgeSoft;
          break;
        case RowKind::kBackToMain:
          pill_text = "返回";
          pill_fg = kTextPrimary;
          pill_border = kPanelEdgeSoft;
          break;
        case RowKind::kReset:
          pill_text = "立即重启 ▶";
          pill_bg = kRgba(136, 46, 52, 245);
          pill_fg = kTextPrimary;
          pill_border = kDanger;
          break;
        case RowKind::kPerfInfo:
        case RowKind::kOsuMode:
        case RowKind::kShowAccuracy:
        case RowKind::kAccuracyX:
        case RowKind::kAccuracyY:
        case RowKind::kAccuracyFont:
        case RowKind::kEscPause:
        case RowKind::kTildeRetry:
        case RowKind::kEscBack:
          break;
      }

      const int px_pad = std::max(8, static_cast<int>(std::lround(12.0f * s)));
      const int pill_h = std::max(22, static_cast<int>(std::lround(30.0f * s)));
      const int tw = cv.MeasureText(pill_text.c_str(), f_pill);
      const int pill_w = tw + 2 * px_pad;
      const int pill_x = pad + lay.row_w - right_pad - pill_w;
      const int pill_y = ry + (row_h - pill_h) / 2;
      cv.FillRect(pill_x, pill_y, pill_w, pill_h, pill_bg);
      cv.StrokeRect(pill_x, pill_y, pill_w, pill_h,
                    std::max(1, static_cast<int>(std::lround(1.0f * s))), pill_border);
      cv.DrawText(pill_x + px_pad,
                  pill_y + (pill_h - cv.LineHeight(f_pill)) / 2 + cv.Ascent(f_pill),
                  pill_text.c_str(), pill_fg, f_pill);
    }
  }

  // ---- Performance Card ----
  if (lay.show_perf_card) {
    const int py = lay.perf_y;
    const int ph = lay.perf_h;
    cv.FillRect(pad, py, lay.row_w, ph, kRgba(14, 19, 30, 228));
    cv.StrokeRect(pad, py, lay.row_w, ph,
                  std::max(1, static_cast<int>(std::lround(1.0f * s))), kCardBorderIdle);

    const int f_perf = std::max(10, static_cast<int>(std::lround(14.5f * s)));
    const int lh = cv.LineHeight(f_perf);
    const int p_pad_x = static_cast<int>(std::lround(14.0f * s));
    const int p_pad_y = static_cast<int>(std::lround(10.0f * s));
    int my = py + p_pad_y;

    const int32_t hz = state->window ? state->window->DisplayedRefreshHz() : 0;
    const int32_t fps =
        period_ema > 0 ? static_cast<int32_t>(std::min<int64_t>(1000, 1000000000LL / period_ema))
                       : 0;
    const int32_t worst =
        worst_ns > 0 ? static_cast<int32_t>(worst_ns / 1000000LL) : 0;

    char buf1[160], buf2[160];
    if (stalled) {
      std::snprintf(buf1, sizeof buf1, "画面已卡住 %.1fs",
                    static_cast<double>(now_ns - last_swap) / 1e9);
      cv.DrawText(pad + p_pad_x, my + cv.Ascent(f_perf), buf1, kDanger, f_perf);
    } else if (fps > 0) {
      std::snprintf(buf1, sizeof buf1, "帧率  %d FPS   最慢 %dms", fps, worst);
      cv.DrawText(pad + p_pad_x, my + cv.Ascent(f_perf), buf1, fps < 50 ? kWarn : kOk, f_perf);
    } else {
      cv.DrawText(pad + p_pad_x, my + cv.Ascent(f_perf), "帧率  等待首帧", kTextDim, f_perf);
    }
    if (hz > 0) {
      std::snprintf(buf2, sizeof buf2, "刷新率  %d Hz", hz);
    } else {
      std::snprintf(buf2, sizeof buf2, "刷新率  未知");
    }
    const int hz_w = cv.MeasureText(buf2, f_perf);
    cv.DrawText(pad + lay.row_w - p_pad_x - hz_w, my + cv.Ascent(f_perf), buf2, kTextDim, f_perf);
    my += lh + static_cast<int>(std::lround(4.0f * s));

    std::snprintf(buf1, sizeof buf1, "窗口  %ux%u @%dx", win_w, win_h, scale);
    cv.DrawText(pad + p_pad_x, my + cv.Ascent(f_perf), buf1, kTextPrimary, f_perf);
    std::snprintf(buf2, sizeof buf2, "翻转  %s", phx::FlipModeName(cfg.flip_mode));
    const int flip_w = cv.MeasureText(buf2, f_perf);
    cv.DrawText(pad + lay.row_w - p_pad_x - flip_w, my + cv.Ascent(f_perf), buf2,
                cfg.flip_mode == phx::FlipMode::kNone ? kTextDim : kTextAccent, f_perf);
    my += lh + static_cast<int>(std::lround(4.0f * s));

    const int max_line_w = std::max(40, lay.row_w - 2 * p_pad_x);
    std::snprintf(buf1, sizeof buf1, "GPU  %s", state->overlay_vk->device_name().c_str());
    DrawTextEllipsis(cv, pad + p_pad_x, my + cv.Ascent(f_perf), max_line_w, buf1,
                     state->overlay_vk->is_software() ? kWarn : kTextDim, f_perf);
    my += lh + static_cast<int>(std::lround(5.0f * s));

    const std::string& model = state->cached_device_model.empty()
                                   ? phx::EffectiveDeviceModel()
                                   : state->cached_device_model;
    std::snprintf(buf1, sizeof buf1, "机型  %s", model.c_str());
    DrawTextEllipsis(cv, pad + p_pad_x, my + cv.Ascent(f_perf), max_line_w, buf1, kTextDim,
                     f_perf);
    my += lh + static_cast<int>(std::lround(5.0f * s));

    const char* scene_str = (has_telemetry && telemetry.scene_name[0] != '\0')
                                ? telemetry.scene_name
                                : (has_telemetry ? "启动中..." : "等待引擎...");
    std::snprintf(buf1, sizeof buf1, "页面  %s", scene_str);
    DrawTextEllipsis(cv, pad + p_pad_x, my + cv.Ascent(f_perf), max_line_w, buf1,
                     (has_telemetry && telemetry.in_level) ? kOk : kTextAccent, f_perf);
  }

  // ---- Footer ----
  const int f_foot = std::max(10, static_cast<int>(std::lround(12.5f * s)));
  cv.FillRect(pad, lay.footer_y, lay.row_w, 1, kRgba(42, 54, 74, 180));
  const int fy = lay.footer_y + (h - lay.footer_y - cv.LineHeight(f_foot)) / 2 + cv.Ascent(f_foot);
  DrawTextEllipsis(cv, pad, fy, lay.row_w,
                   "Ctrl+Tab 翻转  Esc 退出  Ctrl+Esc 重启", kTextDim, f_foot);
}

// ---------------------------------------------------------------------------
// TapTap device-code login card
// ---------------------------------------------------------------------------
//
// The game logs in through the TapTap SDK, whose helper (tools/tapsdk_helper.py)
// runs an OAuth device-code flow: it prints a verification URL and a short code,
// and the player types the code on that page.  Printing to stderr is useless
// when the game is started from a launcher, which made login impossible for a
// packaged build.  The helper now also reports the flow as `S <json>` on its
// stdout (cached in host/src/tapsdk.cpp, contract in phx/tapsdk.h); this card is
// where that reaches the player: the URL, the code, a countdown, and buttons
// that open the browser or put the URL on the Wayland clipboard.
//
// Only drawn while the launcher panel is closed, in which case the overlay
// surface covers the whole window and the card sits in the middle of it.  A
// press outside the card is not consumed -- the game keeps running behind the
// card and must keep receiving its input.

constexpr int64_t kLoginCountdownTickNs = 1000000000LL;  // 1 Hz repaint for the countdown
constexpr int64_t kLoginNoticeNs = 4000000000LL;         // success/failure toast lifetime
constexpr int64_t kLoginCopiedNs = 2000000000LL;         // "已复制" label lifetime
constexpr int kLoginCardBody = -1;                       // press started on the card body

enum LoginCardButton : int {
  kLoginBtnNone = 0,
  kLoginBtnOpen = 1,
  kLoginBtnCopy = 2,
  kLoginBtnClose = 3,
};

// Everything drawing and hit-testing need.  Computed from the canvas size and
// the login snapshot alone, so the render path and the input path agree on where
// the buttons are without sharing mutable state.
struct LoginCardLayout {
  float s = 1.0f;
  int card_x = 0;
  int card_y = 0;
  int card_w = 0;
  int card_h = 0;
  int pad = 0;
  int inner_w = 0;
  int font_title = 0;
  int font_body = 0;
  int font_url = 0;
  int font_code = 0;
  int font_note = 0;
  int font_btn = 0;
  int font_close = 0;
  int lh_url = 0;
  int title_y = 0;
  int sub_y = 0;
  int url_y = 0;
  int code_label_y = 0;
  int code_box_x = 0;
  int code_box_y = 0;
  int code_box_w = 0;
  int code_box_h = 0;
  int code_y = 0;
  int note_y = 0;
  int btn_open_x = 0;
  int btn_open_y = 0;
  int btn_open_w = 0;
  int btn_open_h = 0;
  int btn_copy_x = 0;
  int btn_copy_y = 0;
  int btn_copy_w = 0;
  int btn_copy_h = 0;
  int close_x = 0;
  int close_y = 0;
  int close_sz = 0;
  int hint_y = 0;
  std::vector<std::string> url_lines;
  bool have_url = false;
  bool have_code = false;
};

// One frame's worth of card state, resolved from the snapshot plus the per
// window timers.
struct LoginCardView {
  phx::TapLoginStatus st;
  bool reported = false;
  bool card = false;    // the code card itself
  bool notice = false;  // transient success/failure toast
  bool notice_ok = true;
  int64_t remaining_s = -1;  // seconds left on the code; -1 when not known
  std::string notice_text;
};

struct LoginToastLayout {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
  int font = 0;
  int text_y = 0;
};

std::string TruncateUtf8(std::string s, size_t max_bytes) {
  if (s.size() <= max_bytes) return s;
  size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) --cut;
  s.resize(cut);
  s += "…";
  return s;
}

// Character-level wrap.  URLs have no word boundaries to respect, so this wraps
// on codepoint boundaries; anything still too wide on a single line is left to
// DrawTextEllipsis at draw time.
std::vector<std::string> WrapUtf8Lines(const platform::Canvas& cv, const std::string& text,
                                       int max_w, int size_px, size_t max_lines) {
  std::vector<std::string> lines;
  if (text.empty() || max_w <= 0 || max_lines == 0) return lines;
  std::string cur;
  for (size_t i = 0; i < text.size();) {
    const unsigned char b = static_cast<unsigned char>(text[i]);
    size_t n = 1;
    if ((b & 0xE0u) == 0xC0u) {
      n = 2;
    } else if ((b & 0xF0u) == 0xE0u) {
      n = 3;
    } else if ((b & 0xF8u) == 0xF0u) {
      n = 4;
    }
    if (i + n > text.size()) n = 1;
    const std::string cp = text.substr(i, n);
    i += n;
    if (!cur.empty() && cv.MeasureText((cur + cp).c_str(), size_px) > max_w) {
      lines.push_back(cur);
      cur.clear();
      if (lines.size() >= max_lines) {
        lines.back() += "…";
        return lines;
      }
    }
    cur += cp;
  }
  if (!cur.empty() && lines.size() < max_lines) lines.push_back(cur);
  return lines;
}

std::string LoginFailureText(const std::string& error) {
  if (error == "code_expired") return "授权码已过期，请重新点击 TapTap 登录";
  if (error.empty()) return "TapTap 登录失败，详情见终端日志";
  return "TapTap 登录失败：" + TruncateUtf8(error, 40) + "（详情见终端日志）";
}

LoginCardLayout ComputeLoginCardLayout(const platform::Canvas& cv, const phx::TapLoginStatus& st) {
  LoginCardLayout l;
  const int W = cv.width();
  const int H = cv.height();
  if (W <= 0 || H <= 0) return l;

  l.s = std::clamp(static_cast<float>(H) / 720.0f, 0.55f, 4.0f);
  const float s = l.s;
  const auto px = [s](float v) { return std::max(1, static_cast<int>(std::lround(v * s))); };

  l.font_title = px(22.0f);
  l.font_body = px(14.0f);
  l.font_url = px(14.0f);
  l.font_code = px(28.0f);
  l.font_note = px(13.0f);
  l.font_btn = px(15.0f);
  l.font_close = px(20.0f);

  l.pad = px(26.0f);
  const int margin = px(24.0f);
  l.card_w = std::min(std::max(px(320.0f), W - 2 * margin), px(660.0f));
  l.inner_w = std::max(1, l.card_w - 2 * l.pad);

  l.have_url = !st.url.empty();
  l.have_code = !st.code.empty();
  if (l.have_url) l.url_lines = WrapUtf8Lines(cv, st.url, l.inner_w, l.font_url, 3);

  const int lh_title = cv.LineHeight(l.font_title);
  const int lh_body = cv.LineHeight(l.font_body);
  l.lh_url = cv.LineHeight(l.font_url);
  const int lh_code = cv.LineHeight(l.font_code);
  const int lh_note = cv.LineHeight(l.font_note);
  const int lh_btn = cv.LineHeight(l.font_btn);

  const int url_h = l.have_url ? static_cast<int>(l.url_lines.size()) * l.lh_url : lh_body;
  const int code_box_h = lh_code + px(18.0f);
  const int btn_h = std::max(px(38.0f), lh_btn + px(16.0f));

  int content_h = l.pad;
  content_h += lh_title + px(4.0f);
  content_h += lh_body + px(16.0f);
  content_h += url_h + px(14.0f);
  content_h += lh_note + px(4.0f);  // "授权码" label
  content_h += code_box_h + px(8.0f);
  content_h += lh_note + px(18.0f);  // countdown note
  content_h += btn_h + px(10.0f);
  content_h += lh_note;  // hint line
  content_h += l.pad;

  l.card_h = std::min(content_h, std::max(px(180.0f), H - 2 * px(12.0f)));
  l.card_x = (W - l.card_w) / 2;
  l.card_y = std::max(0, (H - l.card_h) / 2);

  const int x = l.card_x + l.pad;
  int y = l.card_y + l.pad;
  l.title_y = y + cv.Ascent(l.font_title);
  y += lh_title + px(4.0f);
  l.sub_y = y + cv.Ascent(l.font_body);
  y += lh_body + px(16.0f);
  l.url_y = y + cv.Ascent(l.have_url ? l.font_url : l.font_body);
  y += url_h + px(14.0f);
  l.code_label_y = y + cv.Ascent(l.font_note);
  y += lh_note + px(4.0f);
  l.code_box_x = x;
  l.code_box_y = y;
  l.code_box_w = l.inner_w;
  l.code_box_h = code_box_h;
  l.code_y = y + (code_box_h - lh_code) / 2 + cv.Ascent(l.font_code);
  y += code_box_h + px(8.0f);
  l.note_y = y + cv.Ascent(l.font_note);
  y += lh_note + px(18.0f);
  const int btn_gap = px(12.0f);
  const int btn_w = std::max(1, (l.inner_w - btn_gap) / 2);
  l.btn_open_x = x;
  l.btn_open_y = y;
  l.btn_open_w = btn_w;
  l.btn_open_h = btn_h;
  l.btn_copy_x = x + btn_w + btn_gap;
  l.btn_copy_y = y;
  l.btn_copy_w = btn_w;
  l.btn_copy_h = btn_h;
  y += btn_h + px(10.0f);
  l.hint_y = y + cv.Ascent(l.font_note);

  l.close_sz = px(28.0f);
  l.close_x = l.card_x + l.card_w - l.pad - l.close_sz + px(6.0f);
  l.close_y = l.card_y + px(10.0f);
  return l;
}

void DrawLoginButton(platform::Canvas& cv, int x, int y, int w, int h, const char* label,
                     int font_px, bool enabled, bool hovered, bool pressed, bool highlight,
                     float s) {
  const int radius = std::max(4, static_cast<int>(std::lround(8.0f * s)));
  const Rgba fill = pressed ? kCardPressed : (hovered ? kCardHover : kCardIdle);
  cv.FillRoundedRect(x, y, w, h, radius, enabled ? fill : kRgba(18, 22, 30, 200));
  cv.StrokeRoundedRect(x, y, w, h, radius, std::max(1, static_cast<int>(std::lround(s))),
                       highlight ? kOk
                                 : (enabled ? (hovered ? kPanelEdge : kCardBorderIdle)
                                            : kCardBorderIdle));
  const Rgba text_color = !enabled ? kTextDim : (highlight ? kOk : kTextPrimary);
  const int tw = cv.MeasureText(label, font_px);
  const int lh = cv.LineHeight(font_px);
  cv.DrawText(x + (w - tw) / 2, y + (h - lh) / 2 + cv.Ascent(font_px), label, text_color, font_px);
}

void DrawLoginCardOnOverlay(platform::Canvas& cv, const LoginCardLayout& l, const LoginCardView& v,
                            bool copied, int hover_btn, int press_btn) {
  if (l.card_w <= 0 || l.card_h <= 0) return;
  const float s = l.s;
  const int radius = std::max(6, static_cast<int>(std::lround(14.0f * s)));
  const int edge = std::max(1, static_cast<int>(std::lround(s)));

  // A dark plate with a soft edge: enough contrast to read while the game moves
  // behind it, without the full-screen dim a modal would use.
  cv.FillRoundedRect(l.card_x - static_cast<int>(std::lround(3.0f * s)),
                     l.card_y - static_cast<int>(std::lround(3.0f * s)),
                     l.card_w + static_cast<int>(std::lround(6.0f * s)),
                     l.card_h + static_cast<int>(std::lround(6.0f * s)), radius + 2,
                     kRgba(4, 6, 10, 200));
  cv.FillRoundedRect(l.card_x, l.card_y, l.card_w, l.card_h, radius, kRgba(10, 14, 22, 248));
  cv.StrokeRoundedRect(l.card_x, l.card_y, l.card_w, l.card_h, radius, edge, kPanelEdgeSoft);
  cv.FillRect(l.card_x + radius, l.card_y + edge + 1, l.card_w - 2 * radius, edge,
              kRgba(56, 214, 240, 90));

  const int x = l.card_x + l.pad;
  cv.DrawText(x, l.title_y, "TapTap 登录", kTextPrimary, l.font_title);
  DrawTextEllipsis(cv, x, l.sub_y, l.inner_w,
                   l.have_url ? "在浏览器中打开以下链接，输入授权码即可完成登录"
                              : "正在向 TapTap 申请授权码…",
                   kTextDim, l.font_body);

  if (l.have_url) {
    int uy = l.url_y;
    for (const std::string& line : l.url_lines) {
      DrawTextEllipsis(cv, x, uy, l.inner_w, line.c_str(), kTextAccent, l.font_url);
      uy += l.lh_url;
    }
  } else {
    DrawTextEllipsis(cv, x, l.url_y, l.inner_w, "（授权码就绪后这里显示验证链接）", kTextDim,
                     l.font_body);
  }

  cv.DrawText(x, l.code_label_y, "授权码", kTextDim, l.font_note);
  const int box_radius = std::max(4, static_cast<int>(std::lround(8.0f * s)));
  cv.FillRoundedRect(l.code_box_x, l.code_box_y, l.code_box_w, l.code_box_h, box_radius,
                     kRgba(16, 22, 32, 235));
  cv.StrokeRoundedRect(l.code_box_x, l.code_box_y, l.code_box_w, l.code_box_h, box_radius, edge,
                       kCardBorderIdle);
  if (l.have_code) {
    const int tw = cv.MeasureText(v.st.code.c_str(), l.font_code);
    cv.DrawText(l.code_box_x + (l.code_box_w - tw) / 2, l.code_y, v.st.code.c_str(), kTextPrimary,
                l.font_code);
  } else {
    const char* waiting = "……";
    const int tw = cv.MeasureText(waiting, l.font_code);
    cv.DrawText(l.code_box_x + (l.code_box_w - tw) / 2, l.code_y, waiting, kTextDim, l.font_code);
  }

  std::string note;
  if (v.remaining_s > 0) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "授权码约 %lld 秒后失效",
                  static_cast<long long>(v.remaining_s));
    note = buf;
  } else if (v.remaining_s == 0) {
    note = "授权码可能已失效，请关闭后重新点击 TapTap 登录";
  } else {
    note = "授权码由 TapTap 服务器签发，只在本次登录有效";
  }
  DrawTextEllipsis(cv, x, l.note_y, l.inner_w, note.c_str(),
                   v.remaining_s == 0 ? kWarn : kTextDim, l.font_note);

  DrawLoginButton(cv, l.btn_open_x, l.btn_open_y, l.btn_open_w, l.btn_open_h,
                  l.have_url ? "打开浏览器" : "获取中…", l.font_btn, l.have_url,
                  hover_btn == kLoginBtnOpen, press_btn == kLoginBtnOpen, false, s);
  DrawLoginButton(cv, l.btn_copy_x, l.btn_copy_y, l.btn_copy_w, l.btn_copy_h,
                  copied ? "已复制" : "复制链接", l.font_btn, l.have_url,
                  hover_btn == kLoginBtnCopy, press_btn == kLoginBtnCopy, copied, s);

  DrawTextEllipsis(cv, x, l.hint_y, l.inner_w,
                   "没有可用的浏览器时，点「复制链接」粘贴到手机或其他设备打开", kTextDim,
                   l.font_note);

  // Close button: a small rounded tile with a multiplication sign.
  const bool close_hover = hover_btn == kLoginBtnClose;
  const bool close_press = press_btn == kLoginBtnClose;
  cv.FillRoundedRect(l.close_x, l.close_y, l.close_sz, l.close_sz,
                     std::max(3, static_cast<int>(std::lround(6.0f * s))),
                     close_press ? kCardPressed : (close_hover ? kCardHover : kCardIdle));
  const int glyph_w = cv.MeasureText("×", l.font_close);
  const int glyph_lh = cv.LineHeight(l.font_close);
  cv.DrawText(l.close_x + (l.close_sz - glyph_w) / 2,
              l.close_y + (l.close_sz - glyph_lh) / 2 + cv.Ascent(l.font_close), "×",
              close_hover ? kTextPrimary : kTextDim, l.font_close);
}

LoginToastLayout DrawLoginToastOnOverlay(platform::Canvas& cv, const std::string& text, bool ok,
                                         float s) {
  LoginToastLayout t;
  const int W = cv.width();
  if (W <= 0 || text.empty()) return t;
  t.font = std::max(12, static_cast<int>(std::lround(15.0f * s)));
  const int pad_x = std::max(12, static_cast<int>(std::lround(18.0f * s)));
  const int pad_y = std::max(7, static_cast<int>(std::lround(9.0f * s)));
  const int lh = cv.LineHeight(t.font);
  const int outer = std::max(12, static_cast<int>(std::lround(24.0f * s)));
  const int max_w = std::max(120, W - 2 * outer);
  const int tw = std::min(max_w - 2 * pad_x, cv.MeasureText(text.c_str(), t.font));
  t.w = tw + 2 * pad_x;
  t.h = lh + 2 * pad_y;
  t.x = (W - t.w) / 2;
  t.y = std::max(0, static_cast<int>(std::lround(16.0f * s)));
  t.text_y = t.y + pad_y + cv.Ascent(t.font);
  const int radius = std::max(6, static_cast<int>(std::lround(10.0f * s)));
  cv.FillRoundedRect(t.x, t.y, t.w, t.h, radius, kRgba(10, 14, 22, 240));
  cv.StrokeRoundedRect(t.x, t.y, t.w, t.h, radius, std::max(1, static_cast<int>(std::lround(s))),
                       ok ? kOk : kDanger);
  DrawTextEllipsis(cv, t.x + pad_x, t.text_y, t.w - 2 * pad_x, text.c_str(),
                   ok ? kTextPrimary : kDanger, t.font);
  return t;
}

// True when the card for this snapshot should be on screen.  The pump uses this
// to decide visibility, the input path to decide who owns a press; both must
// agree, which is why it lives here instead of in either.
bool LoginCardShowing(const WindowState* state, const phx::TapLoginStatus& st, bool reported) {
  if (!state || !reported) return false;
  if (state->overlay_open || state->resize_pending) return false;
  return st.state == phx::TapLoginStatus::kPending && st.seq != state->login_dismissed_seq;
}

// Folds a new snapshot into the per-window timers.  Called with overlay_mu held
// from the pump thread; *wake is set when the change needs a repaint.
void RefreshLoginViewLocked(WindowState* state, const phx::TapLoginStatus& st, bool reported,
                            int64_t now, LoginCardView* out, bool* wake) {
  constexpr int64_t kSecondNs = 1000000000LL;
  out->st = st;
  out->reported = reported;
  if (reported && st.seq != state->login_seen_seq) {
    state->login_seen_seq = st.seq;
    switch (st.state) {
      case phx::TapLoginStatus::kPending:
        state->login_expire_ns =
            st.lifetime_seconds > 0 ? now + st.lifetime_seconds * kSecondNs : 0;
        state->login_notice_until_ns = 0;
        state->login_notice_text.clear();
        break;
      case phx::TapLoginStatus::kDone:
        state->login_expire_ns = 0;
        state->login_notice_text = "登录成功，正在同步 TapTap 账号";
        state->login_notice_ok = true;
        state->login_notice_until_ns = now + kLoginNoticeNs;
        break;
      case phx::TapLoginStatus::kFailed:
        state->login_expire_ns = 0;
        state->login_notice_text = LoginFailureText(st.error);
        state->login_notice_ok = false;
        state->login_notice_until_ns = now + kLoginNoticeNs;
        break;
      default:
        state->login_expire_ns = 0;
        state->login_notice_until_ns = 0;
        state->login_notice_text.clear();
        break;
    }
    state->overlay_dirty = true;
    if (wake) *wake = true;
  }

  out->card = LoginCardShowing(state, st, reported);
  out->notice = state->login_notice_until_ns > now && !state->login_notice_text.empty();
  out->notice_ok = state->login_notice_ok;
  out->notice_text = state->login_notice_text;
  if (!out->card) {
    out->remaining_s = -1;
  } else if (state->login_expire_ns <= 0) {
    out->remaining_s = -1;
  } else if (state->login_expire_ns > now) {
    out->remaining_s = (state->login_expire_ns - now + kSecondNs - 1) / kSecondNs;
  } else {
    out->remaining_s = 0;
  }
}

// ---- Wayland clipboard ----------------------------------------------------
//
// The card's "复制链接" button needs wl_data_device + a wl_data_source.  Each
// copy creates a fresh source and none is ever destroyed: the compositor sends
// send()/cancelled() events whenever the receiving client asks, which can be
// long after the button was pressed, and destroying the proxy first would
// dispatch into freed memory (wl-copy leaks its sources for the same reason).
struct ClipboardSource {
  std::string text;
};

void ClipboardSourceTarget(void*, wl_data_source*, const char*) {}

void ClipboardSourceSend(void* data, wl_data_source*, const char* mime_type, int32_t fd) {
  auto* src = static_cast<ClipboardSource*>(data);
  if (fd < 0) return;
  if (!src || !mime_type) {
    ::close(fd);
    return;
  }
  const std::string mime(mime_type);
  const bool text_mime = mime == "text/plain;charset=utf-8" || mime == "text/plain" ||
                         mime == "UTF8_STRING";
  if (text_mime) {
    const char* p = src->text.data();
    size_t left = src->text.size();
    while (left > 0) {
      const ssize_t n = ::write(fd, p, left);
      if (n < 0) {
        if (errno == EINTR) continue;
        break;
      }
      p += n;
      left -= static_cast<size_t>(n);
    }
  }
  ::close(fd);
}

void ClipboardSourceCancelled(void*, wl_data_source*) {}
void ClipboardSourceDndDrop(void*, wl_data_source*) {}
void ClipboardSourceDndFinished(void*, wl_data_source*) {}
void ClipboardSourceAction(void*, wl_data_source*, uint32_t) {}

const wl_data_source_listener kClipboardSourceListener = {
    ClipboardSourceTarget,    ClipboardSourceSend,       ClipboardSourceCancelled,
    ClipboardSourceDndDrop,   ClipboardSourceDndFinished, ClipboardSourceAction};

// The host never reads the clipboard (the guest's Android layer owns that), but
// the data_device object is required for set_selection to be legal, so it needs
// a listener.  Offers are dropped without reading them.
void DataDeviceDataOffer(void*, wl_data_device*, wl_data_offer* offer) { (void)offer; }
void DataDeviceEnter(void*, wl_data_device*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t,
                     wl_data_offer* offer) {
  (void)offer;
}
void DataDeviceLeave(void*, wl_data_device*) {}
void DataDeviceMotion(void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {}
void DataDeviceDrop(void*, wl_data_device*) {}
void DataDeviceSelection(void*, wl_data_device*, wl_data_offer* offer) { (void)offer; }

const wl_data_device_listener kDataDeviceListener = {
    DataDeviceDataOffer, DataDeviceEnter, DataDeviceLeave,
    DataDeviceMotion,    DataDeviceDrop,  DataDeviceSelection};

void EnsureDataDevice(WindowState* state) {
  if (!state || state->data_device || !state->seat || !state->data_device_manager) return;
  state->data_device =
      wl_data_device_manager_get_data_device(state->data_device_manager, state->seat);
  if (state->data_device) {
    wl_data_device_add_listener(state->data_device, &kDataDeviceListener, state);
  }
}

void SetClipboardText(WindowState* state, const std::string& text) {
  if (!state || !state->display || !state->data_device || !state->data_device_manager) return;
  if (text.empty()) return;
  auto* src = new ClipboardSource();
  src->text = text;
  wl_data_source* source = wl_data_device_manager_create_data_source(state->data_device_manager);
  if (!source) {
    delete src;
    return;
  }
  wl_data_source_add_listener(source, &kClipboardSourceListener, src);
  wl_data_source_offer(source, "text/plain;charset=utf-8");
  wl_data_source_offer(source, "text/plain");
  wl_data_source_offer(source, "UTF8_STRING");
  wl_data_device_set_selection(state->data_device, source, state->last_input_serial);
  wl_display_flush(state->display);
  std::fprintf(stderr, "[phx] overlay: login URL copied to the clipboard\n");
}

// ---- Browser launch -------------------------------------------------------
//
// posix_spawnp() rather than system(): the URL is attacker-adjacent data from
// the TapTap server, and shell quoting is exactly the kind of thing that gets
// this wrong.  The child is reaped on a detached thread so a browser that stays
// up does not leave a zombie.
bool SpawnFirstAvailable(const std::vector<std::vector<std::string>>& candidates) {
  for (const std::vector<std::string>& candidate : candidates) {
    if (candidate.empty()) continue;
    std::vector<std::string> argv = candidate;
    std::vector<char*> raw;
    raw.reserve(argv.size() + 1);
    for (std::string& a : argv) raw.push_back(const_cast<char*>(a.c_str()));
    raw.push_back(nullptr);
    pid_t pid = -1;
    const int rc = ::posix_spawnp(&pid, raw[0], nullptr, nullptr, raw.data(), environ);
    if (rc == 0 && pid > 0) {
      std::thread([pid] {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
      }).detach();
      return true;
    }
  }
  return false;
}

void OpenLoginUrlInBrowser(const std::string& url) {
  if (url.empty()) return;
  const std::vector<std::vector<std::string>> candidates = {
      {"xdg-open", url}, {"gio", "open", url}, {"sensible-browser", url}};
  if (SpawnFirstAvailable(candidates)) {
    std::fprintf(stderr, "[phx] overlay: opened the login URL in a browser\n");
  } else {
    std::fprintf(stderr, "[phx] overlay: no browser launcher found; copy the URL manually: %s\n",
                 url.c_str());
  }
}

// Hit-testing for the card.  Called with overlay_mu held.  Returns true when the
// event belongs to the card (and must not reach the game); *open_url / *copy_url
// / *dismiss ask the caller to perform the action outside the lock, because
// launching a browser or flushing the Wayland connection is not something to do
// while holding the overlay mutex.
bool LoginCardPointerLocked(WindowState* state, const phx::TapLoginStatus& st, bool reported,
                            int32_t action, float norm_x, float norm_y, bool* open_url,
                            bool* copy_url, bool* dismiss, bool* wake) {
  *open_url = false;
  *copy_url = false;
  *dismiss = false;
  *wake = false;
  if (!LoginCardShowing(state, st, reported)) return false;
  if (!state->overlay_canvas || state->width == 0 || state->height == 0) return false;
  const int scale = state->scale > 0 ? state->scale : 1;
  platform::Canvas& cv = *state->overlay_canvas;
  // The normalised pointer coordinates map onto the overlay surface, so the card
  // is only hit-testable once the surface really covers the whole window.
  if (cv.width() != static_cast<int>(state->width) * scale ||
      cv.height() != static_cast<int>(state->height) * scale) {
    return false;
  }

  const LoginCardLayout l = ComputeLoginCardLayout(cv, st);
  const int px = static_cast<int>(std::lround(norm_x * static_cast<float>(state->width) * scale));
  const int py = static_cast<int>(std::lround(norm_y * static_cast<float>(state->height) * scale));
  const bool inside = px >= l.card_x && px < l.card_x + l.card_w && py >= l.card_y &&
                      py < l.card_y + l.card_h;
  const auto in_rect = [px, py](int rx, int ry, int rw, int rh) {
    return rw > 0 && rh > 0 && px >= rx && px < rx + rw && py >= ry && py < ry + rh;
  };
  int btn = kLoginBtnNone;
  if (inside) {
    if (in_rect(l.btn_open_x, l.btn_open_y, l.btn_open_w, l.btn_open_h)) {
      btn = kLoginBtnOpen;
    } else if (in_rect(l.btn_copy_x, l.btn_copy_y, l.btn_copy_w, l.btn_copy_h)) {
      btn = kLoginBtnCopy;
    } else if (in_rect(l.close_x, l.close_y, l.close_sz, l.close_sz)) {
      btn = kLoginBtnClose;
    }
  }
  const int hit = inside ? (btn != kLoginBtnNone ? btn : kLoginCardBody) : 0;

  // Action codes match the platform's PhxInputEvent (Android MotionEvent):
  // 0 = down, 1 = up, 2 = move, 3 = cancel.
  bool consumed = false;
  if (action == 2) {  // move / hover
    const int hover = inside ? btn : 0;
    if (state->overlay_hover_login_btn != hover) {
      state->overlay_hover_login_btn = hover;
      state->overlay_dirty = true;
      *wake = true;
    }
    consumed = inside;
  } else if (action == 0) {  // down
    if (hit != 0) {
      state->overlay_press_login_btn = hit;
      state->overlay_hover_login_btn = btn;
      state->overlay_dirty = true;
      *wake = true;
      consumed = true;
    }
  } else if (action == 1) {  // up
    const int pressed = state->overlay_press_login_btn;
    state->overlay_press_login_btn = 0;
    state->overlay_hover_login_btn = inside ? btn : 0;
    state->overlay_dirty = true;
    if (pressed != 0) {
      // The press belonged to the card, so the release does too -- even when the
      // pointer has wandered off it, or the card is dismissed by an outside click.
      *wake = true;
      if (pressed == kLoginBtnClose && hit == kLoginBtnClose) {
        *dismiss = true;
        state->login_dismissed_seq = st.seq;
      } else if (pressed == kLoginBtnCopy && hit == kLoginBtnCopy) {
        *copy_url = true;
      } else if (pressed == kLoginBtnOpen && hit == kLoginBtnOpen) {
        *open_url = true;
      }
      consumed = true;
    }
  } else if (action == 3) {  // cancel
    if (state->overlay_press_login_btn != 0) {
      state->overlay_press_login_btn = 0;
      state->overlay_dirty = true;
      *wake = true;
      consumed = true;
    }
  }
  return consumed;
}

constexpr int64_t kHoldDurationNs = 3000000000LL;       // 3.0 seconds
constexpr int64_t kHoldShowDelayNs = 1000000000LL;      // 1.0s delay before showing quit/restart HUD
constexpr int64_t kRetryHoldDurationNs = 750000000LL;   // 0.75s hold for ~ retry in Level
constexpr int64_t kRetryShowDelayNs = 120000000LL;      // 120ms delay before showing retry bar
constexpr int64_t kOverlayFrameNs = 16666667LL;         // 60 FPS overlay refresh
constexpr int64_t kQuitGraceNs = 450000000LL;           // 450 ms hard-exit fallback after quit

struct HoldHudLayout {
  float s = 1.0f;
  int card_w = 0;
  int pad_x = 0;
  int pad_y = 0;
  int f_title = 14;
  int f_time = 13;
  int f_sub = 10;
  int lh_title = 0;
  int line_gap = 0;
  int box_h = 0;
  int bar_h = 0;
  int x0 = 0;
  int y0 = 0;
  int bar_y = 0;
  int sh_off = 0;
  int sh_pad = 0;
  int bound_x = 0;
  int bound_y = 0;
  int bound_w = 0;
  int bound_h = 0;
};

HoldHudLayout ComputeHoldHudLayout(const platform::Canvas& cv) {
  HoldHudLayout l;
  const int w = cv.width();
  const int h = cv.height();
  if (w <= 0 || h <= 0) return l;

  l.s = std::clamp(static_cast<float>(h) / 720.0f, 0.55f, 4.0f);
  const float s = l.s;
  const int margin_x = static_cast<int>(std::lround(36.0f * s));
  l.card_w = std::clamp(static_cast<int>(std::lround(430.0f * s)), 240,
                        std::max(240, w - margin_x));
  l.pad_x = std::max(12, static_cast<int>(std::lround(24.0f * s)));
  l.pad_y = std::max(10, static_cast<int>(std::lround(18.0f * s)));

  l.f_title = std::max(14, static_cast<int>(std::lround(23.0f * s)));
  l.f_time = std::max(13, static_cast<int>(std::lround(20.0f * s)));
  l.f_sub = std::max(10, static_cast<int>(std::lround(14.5f * s)));

  l.lh_title = cv.LineHeight(l.f_title);
  const int lh_sub = cv.LineHeight(l.f_sub);
  l.line_gap = std::max(6, static_cast<int>(std::lround(8.0f * s)));
  l.box_h = l.pad_y * 2 + l.lh_title + l.line_gap + lh_sub;
  const int bar_gap = std::max(4, static_cast<int>(std::lround(5.0f * s)));
  l.bar_h = std::max(8, static_cast<int>(std::lround(12.0f * s)));
  const int total_h = l.box_h + bar_gap + l.bar_h;

  l.x0 = (w - l.card_w) / 2;
  l.y0 = (h - total_h) / 2;
  l.bar_y = l.y0 + l.box_h + bar_gap;
  l.sh_off = std::max(2, static_cast<int>(std::lround(4.0f * s)));
  l.sh_pad = std::max(4, static_cast<int>(std::lround(8.0f * s)));

  const int bx0 = std::max(0, l.x0 - l.sh_pad);
  const int by0 = std::max(0, l.y0 - l.sh_pad);
  const int bx1 = std::min(w, l.x0 + l.card_w + l.sh_pad);
  const int by1 = std::min(h, l.y0 + total_h + l.sh_pad + l.sh_off);
  l.bound_x = bx0;
  l.bound_y = by0;
  l.bound_w = std::max(0, bx1 - bx0);
  l.bound_h = std::max(0, by1 - by0);
  return l;
}

void DrawHoldHudOnOverlay(WindowState* state, HoldAction action, int64_t elapsed_ns,
                          bool clear_canvas, const HoldHudLayout* precomputed = nullptr) {
  if (!state || !state->overlay_canvas || action == HoldAction::kNone) return;
  platform::Canvas& cv = *state->overlay_canvas;
  const int w = cv.width();
  const int h = cv.height();
  if (w <= 0 || h <= 0) return;

  if (clear_canvas) {
    cv.Clear(kRgba(0, 0, 0, 0));
  }

  const HoldHudLayout l = precomputed ? *precomputed : ComputeHoldHudLayout(cv);
  const float s = l.s;
  const int card_w = l.card_w;
  const int pad_x = l.pad_x;
  const int pad_y = l.pad_y;
  const int f_title = l.f_title;
  const int f_time = l.f_time;
  const int f_sub = l.f_sub;
  const int lh_title = l.lh_title;
  const int line_gap = l.line_gap;
  const int box_h = l.box_h;
  const int bar_h = l.bar_h;
  const int x0 = l.x0;
  const int y0 = l.y0;
  const int bar_y = l.bar_y;
  const int sh_off = l.sh_off;
  const int sh_pad = l.sh_pad;
  const int total_h = (bar_y - y0) + bar_h;

  // Rectangular drop shadow behind both the info box and the progress bar below it.
  cv.FillRect(x0 - sh_pad, y0 - sh_pad + sh_off, card_w + 2 * sh_pad,
              total_h + 2 * sh_pad, kRgba(0, 0, 0, 72));
  cv.FillRect(x0 - sh_pad / 2, y0 - sh_pad / 2 + sh_off / 2, card_w + sh_pad,
              total_h + sh_pad, kRgba(0, 0, 0, 115));

  // Main rectangular prompt box.
  cv.FillRect(x0, y0, card_w, box_h, kRgba(12, 16, 24, 244));
  const bool is_restart = (action == HoldAction::kRestart);
  const bool is_retry = (action == HoldAction::kRetryLevel);
  const int bt = std::max(1, static_cast<int>(std::lround(1.5f * s)));
  const Rgba border_c = is_retry ? kRgba(56, 214, 240, 225) : kRgba(210, 68, 76, 225);
  cv.FillRect(x0, y0, card_w, bt, border_c);
  cv.FillRect(x0, y0 + box_h - bt, card_w, bt, border_c);
  cv.FillRect(x0, y0, bt, box_h, border_c);
  cv.FillRect(x0 + card_w - bt, y0, bt, box_h, border_c);
  const int accent_w = std::max(3, static_cast<int>(std::lround(4.0f * s)));
  cv.FillRect(x0, y0, accent_w, box_h,
              is_retry ? kRgba(56, 214, 240, 255) : kRgba(244, 63, 78, 255));

  const char* title = is_retry ? "重玩当前谱面"
                               : (is_restart ? "重启游戏" : "退出游戏");
  const char* subtitle = is_retry
      ? "按住 ~ 重玩，松开取消"
      : (is_restart ? "按住 Ctrl+Esc 3 秒重启，松开取消"
                    : "按住 Esc 3 秒退出，松开取消");
  const int64_t total_hold = is_retry ? kRetryHoldDurationNs : kHoldDurationNs;
  const int64_t show_delay = is_retry ? kRetryShowDelayNs : kHoldShowDelayNs;
  const double total_lin = std::clamp(
      static_cast<double>(elapsed_ns) / static_cast<double>(total_hold), 0.0, 1.0);
  const double bar_lin = std::clamp(
      static_cast<double>(std::max<int64_t>(0, elapsed_ns - show_delay)) /
          static_cast<double>(std::max<int64_t>(1, total_hold - show_delay)),
      0.0, 1.0);
  const double rem_s = std::max(
      0.0, (static_cast<double>(total_hold) / 1e9) * (1.0 - total_lin));
  char timer_buf[32];
  std::snprintf(timer_buf, sizeof timer_buf, "%.1fs", rem_s);

  const int title_y = y0 + pad_y + cv.Ascent(f_title);
  cv.DrawText(x0 + pad_x, title_y, title, kTextPrimary, f_title);

  const int time_w = cv.MeasureText(timer_buf, f_time);
  const int time_y =
      y0 + pad_y + (lh_title - cv.LineHeight(f_time)) / 2 + cv.Ascent(f_time);
  cv.DrawText(x0 + card_w - pad_x - time_w, time_y, timer_buf,
              is_retry ? kTextAccent : kRgba(255, 110, 118, 255), f_time);

  const int sub_y = y0 + pad_y + lh_title + line_gap + cv.Ascent(f_sub);
  DrawTextEllipsis(cv, x0 + pad_x, sub_y, std::max(40, card_w - 2 * pad_x),
                   subtitle, kTextDim, f_sub);

  // Rectangular non-linear progress bar directly below the prompt box.
  cv.FillRect(x0, bar_y, card_w, bar_h,
              is_retry ? kRgba(16, 24, 34, 240) : kRgba(26, 16, 20, 240));
  const Rgba track_bd = is_retry ? kRgba(40, 108, 130, 220) : kRgba(110, 38, 44, 220);
  cv.FillRect(x0, bar_y, card_w, 1, track_bd);
  cv.FillRect(x0, bar_y + bar_h - 1, card_w, 1, track_bd);
  cv.FillRect(x0, bar_y, 1, bar_h, track_bd);
  cv.FillRect(x0 + card_w - 1, bar_y, 1, bar_h, track_bd);

  // Smooth ease-out curve (fast visible start, gradual deceleration toward 100%).
  const double eased = 1.0 - std::pow(1.0 - bar_lin, 2.4);
  const int fill_w = std::clamp(static_cast<int>(std::lround(eased * card_w)), 0, card_w);
  if (fill_w > 0) {
    cv.FillRect(x0, bar_y, fill_w, bar_h,
                is_retry ? kRgba(56, 214, 240, 255) : kRgba(244, 63, 78, 255));
    const int tip_w = std::min(fill_w, std::max(2, static_cast<int>(std::lround(3.0f * s))));
    cv.FillRect(x0 + fill_w - tip_w, bar_y, tip_w, bar_h,
                is_retry ? kRgba(210, 248, 255, 255) : kRgba(255, 180, 180, 255));
  }
}

struct AccuracyHudLayout {
  int font_px = 18;
  int text_x = 0;
  int baseline_y = 0;
  int bound_x = 0;
  int bound_y = 0;
  int bound_w = 0;
  int bound_h = 0;
};

AccuracyHudLayout ComputeAccuracyHudLayout(const platform::Canvas& cv,
                                           const PhxGameTelemetry& t,
                                           const char* acc_text) {
  AccuracyHudLayout l;
  const int w = cv.width();
  const int h = cv.height();
  if (w <= 0 || h <= 0 || !acc_text || !acc_text[0]) return l;
  (void)t;

  const phx::Config& cfg = phx::GetConfig();
  const float s = std::clamp(static_cast<float>(h) / 720.0f, 0.55f, 4.0f);
  l.font_px = std::clamp(static_cast<int>(std::lround(cfg.accuracy_font_size * s)), 8, 256);

  // The user's X/Y are a top-right anchor: the text's right edge and top edge
  // are placed at that proportion of the window, so the HUD stays right-aligned
  // as its value changes width.
  const int anchor_x =
      std::clamp(static_cast<int>(std::lround(cfg.accuracy_x * (w / 1000.0f))), 0, w);
  int top_y = std::clamp(static_cast<int>(std::lround(cfg.accuracy_y * (h / 1000.0f))), 0, h);

  const int tw = std::max(1, cv.MeasureDisplayText(acc_text, l.font_px));
  const int lh = std::max(l.font_px, cv.DisplayLineHeight(l.font_px));
  l.text_x = std::clamp(anchor_x - tw, 2, std::max(2, w - tw - 2));
  top_y = std::clamp(top_y, 2, std::max(2, h - lh - 2));
  l.baseline_y = top_y + cv.DisplayAscent(l.font_px);

  const int pad = std::max(3, static_cast<int>(std::lround(4.0f * s)));
  const int bx0 = std::max(0, l.text_x - pad);
  const int by0 = std::max(0, top_y - pad);
  const int bx1 = std::min(w, l.text_x + tw + pad + 2);
  const int by1 = std::min(h, top_y + lh + pad + 2);
  l.bound_x = bx0;
  l.bound_y = by0;
  l.bound_w = std::max(0, bx1 - bx0);
  l.bound_h = std::max(0, by1 - by0);
  return l;
}

void DrawAccuracyHudOnOverlay(platform::Canvas& cv, const AccuracyHudLayout& l,
                              const char* acc_text) {
  if (!acc_text || !acc_text[0] || l.bound_w <= 0) return;
  const int sh = std::max(1, static_cast<int>(std::lround(static_cast<float>(l.font_px) / 14.0f)));
  cv.DrawDisplayText(l.text_x + sh, l.baseline_y + sh, acc_text, kRgba(6, 10, 16, 195), l.font_px);
  cv.DrawDisplayText(l.text_x, l.baseline_y, acc_text, kRgba(238, 245, 255, 240), l.font_px);
}

struct OsuCursorLayout {
  float s = 1.0f;
  int cx = 0;
  int cy = 0;
  int r_outer = 14;
  int r_inner = 5;
  int bound_x = 0;
  int bound_y = 0;
  int bound_w = 0;
  int bound_h = 0;
};

OsuCursorLayout ComputeOsuCursorLayout(const platform::Canvas& cv, float norm_x, float norm_y,
                                      bool active) {
  OsuCursorLayout l;
  const int w = cv.width();
  const int h = cv.height();
  if (w <= 0 || h <= 0) return l;

  l.s = std::clamp(static_cast<float>(h) / 720.0f, 0.55f, 4.0f);
  const float s = l.s;
  l.cx = std::clamp(static_cast<int>(std::lround(norm_x * static_cast<float>(w))), 0, w - 1);
  l.cy = std::clamp(static_cast<int>(std::lround(norm_y * static_cast<float>(h))), 0, h - 1);
  const int base_r = std::max(10, static_cast<int>(std::lround(13.0f * s)));
  l.r_outer = active ? (base_r + std::max(2, static_cast<int>(std::lround(3.0f * s)))) : base_r;
  l.r_inner = std::max(4, static_cast<int>(std::lround((active ? 6.0f : 5.0f) * s)));

  const int pad = std::max(6, static_cast<int>(std::lround(8.0f * s)));
  const int ext = l.r_outer + pad;
  const int bx0 = std::max(0, l.cx - ext);
  const int by0 = std::max(0, l.cy - ext);
  const int bx1 = std::min(w, l.cx + ext + 1);
  const int by1 = std::min(h, l.cy + ext + 1);
  l.bound_x = bx0;
  l.bound_y = by0;
  l.bound_w = std::max(0, bx1 - bx0);
  l.bound_h = std::max(0, by1 - by0);
  return l;
}

void DrawOsuCursorOnOverlay(platform::Canvas& cv, const OsuCursorLayout& l, bool k1_down,
                            bool k2_down) {
  const bool active = k1_down || k2_down;
  const float s = l.s;
  // Soft dark shadow halo for high contrast on both bright and dark charts.
  cv.FillCircle(l.cx, l.cy, l.r_outer + std::max(2, static_cast<int>(std::lround(3.0f * s))),
                kRgba(8, 10, 16, 135));
  // Osu! pink outer ring + translucent fill.
  const Rgba ring_col = active ? kRgba(255, 162, 210, 255) : kRgba(255, 102, 170, 245);
  cv.FillCircle(l.cx, l.cy, l.r_outer, ring_col);
  const int inner_ring = std::max(l.r_inner + 2,
                                  l.r_outer - std::max(2, static_cast<int>(std::lround(3.0f * s))));
  cv.FillCircle(l.cx, l.cy, inner_ring,
                active ? kRgba(255, 102, 170, 125) : kRgba(18, 22, 34, 175));
  // Crisp white center dot.
  cv.FillCircle(l.cx, l.cy, l.r_inner, kTextPrimary);

  // Small K1/K2 activity pips at bottom-left / bottom-right of the cursor ring.
  const int pip_r = std::max(2, static_cast<int>(std::lround(3.2f * s)));
  const int pip_dx = std::max(6, static_cast<int>(std::lround((l.r_outer + 3.0f * s) * 0.72f)));
  const int pip_dy = pip_dx;
  if (k1_down) {
    cv.FillCircle(l.cx - pip_dx, l.cy + pip_dy, pip_r + 1, kRgba(8, 10, 16, 180));
    cv.FillCircle(l.cx - pip_dx, l.cy + pip_dy, pip_r, kRgba(86, 224, 246, 255));
  }
  if (k2_down) {
    cv.FillCircle(l.cx + pip_dx, l.cy + pip_dy, pip_r + 1, kRgba(8, 10, 16, 180));
    cv.FillCircle(l.cx + pip_dx, l.cy + pip_dy, pip_r, kRgba(255, 140, 195, 255));
  }
}

void PumpOverlayOnThread(WindowState* state, bool* need_quick_retry, bool* want_periodic_tick,
                         int64_t* next_tick_ms) {
  *need_quick_retry = false;
  *want_periodic_tick = false;
  *next_tick_ms = 100;
  if (!state) return;

  const int64_t now = MonoNs();
  bool open = false;
  bool resize_pending = false;
  bool dirty = false;
  bool retry = false;
  bool show_perf = false;
  bool show_accuracy = false;
  bool closed = false;
  bool osu_mode = false;
  bool osu_inside = false;
  bool osu_dirty = false;
  bool osu_k1 = false;
  bool osu_k2 = false;
  float osu_cx = 0.5f;
  float osu_cy = 0.5f;
  bool has_telemetry = false;
  PhxGameTelemetry telemetry{};
  bool acc_dirty = false;
  std::string last_perf_scene;
  HoldAction hold_action = HoldAction::kNone;
  HoldAction completed = HoldAction::kNone;
  int64_t hold_elapsed_ns = 0;
  int64_t quit_deadline_ns = 0;
  uint32_t want_w = 0, want_h = 0;
  int scale = 1;
  int64_t last_perf_ns = 0;
  int64_t last_hud_ns = 0;
  int64_t last_osu_ns = 0;
  int64_t last_login_ns = 0;
  // TapTap login card.  The snapshot is taken before overlay_mu on purpose:
  // phx::TapLoginStatusGet has its own mutex and neither lock may be held while
  // taking the other.
  phx::TapLoginStatus login_st;
  const bool login_reported = phx::TapLoginStatusGet(&login_st);
  LoginCardView login_view;
  bool login_visible = false;
  bool login_wake = false;
  {
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    open = state->overlay_open;
    resize_pending = state->resize_pending;
    dirty = state->overlay_dirty;
    retry = state->overlay_retry_present;
    const phx::Config& cfg = phx::GetConfig();
    show_perf = cfg.show_perf;
    show_accuracy = cfg.show_accuracy;
    osu_mode = cfg.osu_mode;
    osu_inside = state->osu_cursor_inside;
    osu_dirty = state->osu_dirty;
    osu_k1 = state->osu_slot_down[0];
    osu_k2 = state->osu_slot_down[1];
    osu_cx = state->osu_cursor_x;
    osu_cy = state->osu_cursor_y;
    has_telemetry = state->has_game_telemetry;
    telemetry = state->game_telemetry;
    acc_dirty = state->acc_dirty;
    last_perf_scene = state->last_perf_scene;
    scale = state->scale > 0 ? state->scale : 1;
    last_perf_ns = state->overlay_last_perf_ns;
    last_hud_ns = state->last_hud_draw_ns;
    last_osu_ns = state->last_osu_draw_ns;
    last_login_ns = state->login_last_draw_ns;
    hold_action = state->hold_action;
    quit_deadline_ns = state->quit_deadline_ns;
    closed = state->closed;
    if (hold_action != HoldAction::kNone) {
      hold_elapsed_ns = std::max<int64_t>(0, now - state->hold_start_ns);
      const int64_t threshold_ns =
          (hold_action == HoldAction::kRetryLevel) ? kRetryHoldDurationNs : kHoldDurationNs;
      if (hold_elapsed_ns >= threshold_ns) {
        completed = hold_action;
        state->hold_action = HoldAction::kNone;
        state->hold_start_ns = 0;
        state->last_esc_cancel_action = HoldAction::kNone;
        if (completed == HoldAction::kRetryLevel) {
          state->tilde_suppressed_until_release = true;
        } else if (completed == HoldAction::kQuit) {
          state->closed = true;
          if (state->quit_deadline_ns == 0) {
            state->quit_deadline_ns = now + kQuitGraceNs;
          }
          quit_deadline_ns = state->quit_deadline_ns;
          closed = true;
        }
        state->overlay_dirty = true;
        hold_action = HoldAction::kNone;
        dirty = true;
      }
    }
    RefreshLoginViewLocked(state, login_st, login_reported, now, &login_view, &login_wake);
    login_visible = !open && !resize_pending && (login_view.card || login_view.notice);
    const bool exiting_quit = closed && quit_deadline_ns != 0;
    const bool hold_visible =
        (hold_action != HoldAction::kNone &&
         hold_elapsed_ns >=
             ((hold_action == HoldAction::kRetryLevel) ? kRetryShowDelayNs : kHoldShowDelayNs)) ||
        exiting_quit;
    const bool want_osu_fs = osu_mode && osu_inside && !open;
    const bool want_acc_fs = show_accuracy && has_telemetry && telemetry.in_level;
    if (resize_pending) {
      want_w = state->pending_raw_width ? state->pending_raw_width : state->width;
      want_h = state->pending_raw_height ? state->pending_raw_height : state->height;
    } else if (hold_visible || want_osu_fs || want_acc_fs || login_visible) {
      want_w = state->width;
      want_h = state->height;
    } else {
      want_w = static_cast<uint32_t>(PanelWidthFor(state->width, state->height));
      want_h = state->height;
    }
  }

  if (login_wake) WakeOverlay(state);

  const bool exiting_quit = closed && quit_deadline_ns != 0;
  if (exiting_quit && now >= quit_deadline_ns) {
    std::fprintf(stderr, "[phx] overlay: hold-quit grace period elapsed, exiting\n");
    ::_exit(0);
  }
  if (completed == HoldAction::kRestart) {
    std::string why;
    if (!phx::SaveConfig(&why)) {
      std::fprintf(stderr, "[phx] overlay: could not save before reset: %s\n", why.c_str());
    }
    ResetGame();
  }
  if (completed == HoldAction::kRetryLevel) {
    QueueGameAction(kPhxGameActionRetry);
  }

  const bool holding = (hold_action != HoldAction::kNone);
  const int64_t hold_show_delay =
      (hold_action == HoldAction::kRetryLevel) ? kRetryShowDelayNs : kHoldShowDelayNs;
  const int64_t hold_total_dur =
      (hold_action == HoldAction::kRetryLevel) ? kRetryHoldDurationNs : kHoldDurationNs;
  const bool show_hold_hud = (holding && hold_elapsed_ns >= hold_show_delay) || exiting_quit;
  const bool show_osu_cursor = osu_mode && osu_inside && !open && !resize_pending;
  const bool show_acc_hud =
      show_accuracy && has_telemetry && telemetry.in_level && !resize_pending;
  int64_t next_target_ns = 0;

  if (holding && !show_hold_hud) {
    *want_periodic_tick = true;
    const int64_t wake_at = now + std::max<int64_t>(1000000LL, hold_show_delay - hold_elapsed_ns);
    next_target_ns = (next_target_ns == 0) ? wake_at : std::min(next_target_ns, wake_at);
  } else if (show_hold_hud) {
    *want_periodic_tick = true;
    if (exiting_quit) {
      next_target_ns = std::min<int64_t>(quit_deadline_ns, now + 50000000LL);
    }
    if (!state->overlay_ok) {
      const int64_t wait_until =
          holding ? std::min<int64_t>(now + 100000000LL,
                                      now + std::max<int64_t>(5000000LL,
                                                              hold_total_dur - hold_elapsed_ns))
                  : quit_deadline_ns;
      *next_tick_ms = std::max<int64_t>(1, (wait_until - now + 999999LL) / 1000000LL);
    }
  }

  if (!state->overlay_ok || !state->overlay_vk || !state->overlay_canvas) return;

  const bool should_be_visible =
      open || resize_pending || show_hold_hud || show_osu_cursor || show_acc_hud ||
      login_visible;
  if (!should_be_visible) {
    if (state->overlay_vk->visible()) {
      state->overlay_vk->SetVisible(false);
    }
    state->overlay_vk->SetContentRect(0, 0, 0, 0);
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    state->overlay_retry_present = false;
    state->hud_only_cache_valid = false;
    state->last_hud_draw_ns = 0;
    state->osu_cursor_cache_valid = false;
    state->last_osu_draw_ns = 0;
    state->fs_hud_cache_valid = false;
    state->hud_prev_w = state->hud_prev_h = 0;
    state->osu_prev_w = state->osu_prev_h = 0;
    state->acc_prev_w = state->acc_prev_h = 0;
    state->login_prev_w = state->login_prev_h = 0;
    state->login_last_draw_ns = 0;
    state->overlay_hover_login_btn = 0;
    state->overlay_press_login_btn = 0;
    return;
  }

  // Resize BEFORE SetVisible(true) so transitioning from hidden -> visible builds
  // the swapchain once at the target size instead of building and discarding the old size.
  if (want_w > 0 && want_h > 0 &&
      (static_cast<int>(want_w) != state->overlay_vk->width() ||
       static_cast<int>(want_h) != state->overlay_vk->height() ||
       scale != state->overlay_vk->scale())) {
    std::string why;
    if (state->overlay_vk->Resize(static_cast<int>(want_w), static_cast<int>(want_h), scale, &why)) {
      state->overlay_canvas->Resize(static_cast<int>(want_w) * scale,
                                    static_cast<int>(want_h) * scale);
      dirty = true;
      std::lock_guard<std::mutex> lock(state->overlay_mu);
      state->hud_only_cache_valid = false;
      state->last_hud_draw_ns = 0;
      last_hud_ns = 0;
      state->osu_cursor_cache_valid = false;
      state->last_osu_draw_ns = 0;
      last_osu_ns = 0;
      state->fs_hud_cache_valid = false;
      state->hud_prev_w = state->hud_prev_h = 0;
      state->osu_prev_w = state->osu_prev_h = 0;
      state->acc_prev_w = state->acc_prev_h = 0;
    }
  }
  if (!state->overlay_vk->visible()) {
    state->overlay_vk->SetVisible(true);
    dirty = true;
    std::lock_guard<std::mutex> lock(state->overlay_mu);
    state->hud_only_cache_valid = false;
    state->last_hud_draw_ns = 0;
    last_hud_ns = 0;
    state->osu_cursor_cache_valid = false;
    state->last_osu_draw_ns = 0;
    last_osu_ns = 0;
    state->fs_hud_cache_valid = false;
    state->hud_prev_w = state->hud_prev_h = 0;
    state->osu_prev_w = state->osu_prev_h = 0;
    state->acc_prev_w = state->acc_prev_h = 0;
  }

  constexpr int64_t kPerfPeriodNs = kOverlayFrameNs;  // 60 Hz overlay refresh when active
  bool perf_tick = false;
  if (open && !resize_pending) {
    const bool first_frame = state->first_frame_atomic.load(std::memory_order_acquire);
    const int64_t last_swap = state->last_swap_atomic_ns.load(std::memory_order_acquire);
    const bool stalled = first_frame && last_swap > 0 && (now - last_swap > 1500000000LL);
    const int status_code = !first_frame ? 0 : (stalled ? 2 : 1);
    if (status_code != state->last_drawn_status) {
      dirty = true;
    }
    if (show_perf) {
      if (has_telemetry && last_perf_scene != telemetry.scene_name) {
        dirty = true;
      }
      *want_periodic_tick = true;
      const int64_t elapsed = now - last_perf_ns;
      if (last_perf_ns == 0 || elapsed >= kPerfPeriodNs - 1000000LL) {
        perf_tick = true;
        const int64_t base = (last_perf_ns == 0 || elapsed >= 2 * kPerfPeriodNs)
                                 ? now
                                 : (last_perf_ns + kPerfPeriodNs);
        const int64_t target = base + kPerfPeriodNs;
        next_target_ns = (next_target_ns == 0) ? target : std::min(next_target_ns, target);
      } else {
        const int64_t target = last_perf_ns + kPerfPeriodNs;
        next_target_ns = (next_target_ns == 0) ? target : std::min(next_target_ns, target);
      }
    } else if (first_frame && !stalled) {
      // Check lazily once per 500ms if the game stalls while Perf HUD is hidden.
      *want_periodic_tick = true;
      const int64_t target = now + 500000000LL;
      next_target_ns = (next_target_ns == 0) ? target : std::min(next_target_ns, target);
    }
  }

  bool hud_tick = false;
  if (show_hold_hud) {
    const int64_t elapsed = now - last_hud_ns;
    if (last_hud_ns == 0 || elapsed >= kOverlayFrameNs - 1000000LL) {
      hud_tick = true;
      const int64_t base = (last_hud_ns == 0 || elapsed >= 2 * kOverlayFrameNs)
                               ? now
                               : (last_hud_ns + kOverlayFrameNs);
      const int64_t target = base + kOverlayFrameNs;
      next_target_ns = (next_target_ns == 0) ? target : std::min(next_target_ns, target);
    } else {
      const int64_t target = last_hud_ns + kOverlayFrameNs;
      next_target_ns = (next_target_ns == 0) ? target : std::min(next_target_ns, target);
    }
  }

  bool osu_tick = false;
  if (show_osu_cursor) {
    if (dirty || !state->osu_cursor_cache_valid) {
      osu_tick = true;
    } else if (osu_dirty) {
      const int64_t elapsed = now - last_osu_ns;
      if (last_osu_ns == 0 || elapsed >= kOverlayFrameNs - 1000000LL) {
        osu_tick = true;
      } else {
        *want_periodic_tick = true;
        const int64_t target = last_osu_ns + kOverlayFrameNs;
        next_target_ns = (next_target_ns == 0) ? target : std::min(next_target_ns, target);
      }
    }
  }

  const bool fs_hud_mode =
      !open && !resize_pending &&
      (show_hold_hud || show_osu_cursor || show_acc_hud || login_visible);
  const std::string acc_text = show_acc_hud ? FormatAccuracyText(telemetry) : std::string();
  const bool acc_changed =
      show_acc_hud &&
      (acc_dirty || state->acc_last_text != acc_text ||
       (!open && (!state->fs_hud_cache_valid || state->acc_prev_w == 0)));
  const bool login_changed = login_visible != (state->login_prev_w > 0);
  const bool vis_mismatch =
      fs_hud_mode &&
      ((show_hold_hud != (state->hud_prev_w > 0)) ||
       (show_osu_cursor != (state->osu_prev_w > 0)) ||
       (show_acc_hud != (state->acc_prev_w > 0)) || login_changed);

  // A live device code expires in tens of seconds and the card shows a
  // countdown, so repaint once a second while it is up.
  bool login_tick = false;
  if (login_visible && login_view.card) {
    const int64_t elapsed = now - last_login_ns;
    if (last_login_ns == 0 || elapsed >= kLoginCountdownTickNs - 1000000LL) {
      login_tick = true;
    }
    *want_periodic_tick = true;
    const int64_t target = (last_login_ns == 0) ? now + kLoginCountdownTickNs
                                                : last_login_ns + kLoginCountdownTickNs;
    next_target_ns = (next_target_ns == 0) ? target : std::min(next_target_ns, target);
  }

  const bool should_draw =
      dirty || perf_tick || hud_tick || osu_tick || acc_changed || vis_mismatch || login_tick;
  if (should_draw) {
    if (fs_hud_mode) {
      platform::Canvas& cv = *state->overlay_canvas;
      const HoldHudLayout hlay = show_hold_hud ? ComputeHoldHudLayout(cv) : HoldHudLayout{};
      const HoldAction hud_act = holding ? hold_action : HoldAction::kQuit;
      const int64_t hud_el = holding ? hold_elapsed_ns : kHoldDurationNs;
      const OsuCursorLayout clay =
          show_osu_cursor ? ComputeOsuCursorLayout(cv, osu_cx, osu_cy, osu_k1 || osu_k2)
                          : OsuCursorLayout{};
      const AccuracyHudLayout alay =
          show_acc_hud ? ComputeAccuracyHudLayout(cv, telemetry, acc_text.c_str())
                       : AccuracyHudLayout{};

      bool can_partial = false;
      int hpx = 0, hpy = 0, hpw = 0, hph = 0;
      int opx = 0, opy = 0, opw = 0, oph = 0;
      int apx = 0, apy = 0, apw = 0, aph = 0;
      int lpx = 0, lpy = 0, lpw = 0, lph = 0;
      int hover_login_btn = 0;
      int press_login_btn = 0;
      bool copied_recently = false;
      {
        std::lock_guard<std::mutex> lock(state->overlay_mu);
        can_partial = state->fs_hud_cache_valid &&
                      state->fs_hud_cache_w == cv.width() &&
                      state->fs_hud_cache_h == cv.height();
        hpx = state->hud_prev_x; hpy = state->hud_prev_y;
        hpw = state->hud_prev_w; hph = state->hud_prev_h;
        opx = state->osu_prev_x; opy = state->osu_prev_y;
        opw = state->osu_prev_w; oph = state->osu_prev_h;
        apx = state->acc_prev_x; apy = state->acc_prev_y;
        apw = state->acc_prev_w; aph = state->acc_prev_h;
        lpx = state->login_prev_x; lpy = state->login_prev_y;
        lpw = state->login_prev_w; lph = state->login_prev_h;
        hover_login_btn = state->overlay_hover_login_btn;
        press_login_btn = state->overlay_press_login_btn;
        copied_recently = state->login_copied_until_ns > now;
      }

      int ux0 = cv.width(), uy0 = cv.height(), ux1 = 0, uy1 = 0;
      auto accum_dirty = [&](int x, int y, int rw, int rh) {
        if (rw <= 0 || rh <= 0) return;
        ux0 = std::min(ux0, std::max(0, x));
        uy0 = std::min(uy0, std::max(0, y));
        ux1 = std::max(ux1, std::min(cv.width(), x + rw));
        uy1 = std::max(uy1, std::min(cv.height(), y + rh));
      };

      if (can_partial) {
        if (hpw > 0 && hph > 0) { cv.ClearRect(hpx, hpy, hpw, hph); accum_dirty(hpx, hpy, hpw, hph); }
        if (opw > 0 && oph > 0) { cv.ClearRect(opx, opy, opw, oph); accum_dirty(opx, opy, opw, oph); }
        if (apw > 0 && aph > 0) { cv.ClearRect(apx, apy, apw, aph); accum_dirty(apx, apy, apw, aph); }
        if (lpw > 0 && lph > 0) { cv.ClearRect(lpx, lpy, lpw, lph); accum_dirty(lpx, lpy, lpw, lph); }
      } else {
        cv.Clear(kRgba(0, 0, 0, 0));
      }

      if (show_acc_hud) {
        DrawAccuracyHudOnOverlay(cv, alay, acc_text.c_str());
        accum_dirty(alay.bound_x, alay.bound_y, alay.bound_w, alay.bound_h);
      }
      if (show_osu_cursor) {
        DrawOsuCursorOnOverlay(cv, clay, osu_k1, osu_k2);
        accum_dirty(clay.bound_x, clay.bound_y, clay.bound_w, clay.bound_h);
      }
      if (show_hold_hud) {
        DrawHoldHudOnOverlay(state, hud_act, hud_el, false, &hlay);
        accum_dirty(hlay.bound_x, hlay.bound_y, hlay.bound_w, hlay.bound_h);
      }

      // The login card and its toast are drawn last so they sit above the HUDs.
      // They are mutually exclusive (a finished login replaces the card), so one
      // box is enough to remember what has to be cleared next frame.
      int login_box_x = 0, login_box_y = 0, login_box_w = 0, login_box_h = 0;
      auto include_login_box = [&](int x, int y, int rw, int rh) {
        if (rw <= 0 || rh <= 0) return;
        const int x0 = std::max(0, x);
        const int y0 = std::max(0, y);
        const int x1 = std::min(cv.width(), x + rw);
        const int y1 = std::min(cv.height(), y + rh);
        if (login_box_w == 0) {
          login_box_x = x0;
          login_box_y = y0;
          login_box_w = x1 - x0;
          login_box_h = y1 - y0;
        } else {
          const int ux = std::min(login_box_x, x0);
          const int uy = std::min(login_box_y, y0);
          login_box_w = std::max(login_box_x + login_box_w, x1) - ux;
          login_box_h = std::max(login_box_y + login_box_h, y1) - uy;
          login_box_x = ux;
          login_box_y = uy;
        }
      };
      LoginCardLayout login_layout;
      if (login_visible && login_view.card) {
        login_layout = ComputeLoginCardLayout(cv, login_view.st);
        DrawLoginCardOnOverlay(cv, login_layout, login_view, copied_recently, hover_login_btn,
                               press_login_btn);
        const int sh = std::max(2, static_cast<int>(std::lround(6.0f * login_layout.s)));
        include_login_box(login_layout.card_x - sh, login_layout.card_y - sh,
                          login_layout.card_w + 2 * sh, login_layout.card_h + 2 * sh);
        accum_dirty(login_box_x, login_box_y, login_box_w, login_box_h);
      }
      if (login_visible && login_view.notice) {
        const float login_s =
            login_layout.s > 0.0f
                ? login_layout.s
                : std::clamp(static_cast<float>(cv.height()) / 720.0f, 0.55f, 4.0f);
        const LoginToastLayout toast =
            DrawLoginToastOnOverlay(cv, login_view.notice_text, login_view.notice_ok, login_s);
        include_login_box(toast.x, toast.y, toast.w, toast.h);
        accum_dirty(login_box_x, login_box_y, login_box_w, login_box_h);
      }

      if (can_partial && ux1 > ux0 && uy1 > uy0) {
        state->overlay_vk->MarkDirtyRect(ux0, uy0, ux1 - ux0, uy1 - uy0);
      } else {
        state->overlay_vk->MarkDirty();
      }

      // Compute active content scissor rect (union of currently visible HUD boxes).
      int cx0 = cv.width(), cy0 = cv.height(), cx1 = 0, cy1 = 0;
      auto accum_content = [&](int x, int y, int rw, int rh) {
        if (rw <= 0 || rh <= 0) return;
        cx0 = std::min(cx0, std::max(0, x));
        cy0 = std::min(cy0, std::max(0, y));
        cx1 = std::max(cx1, std::min(cv.width(), x + rw));
        cy1 = std::max(cy1, std::min(cv.height(), y + rh));
      };
      if (show_acc_hud) accum_content(alay.bound_x, alay.bound_y, alay.bound_w, alay.bound_h);
      if (show_osu_cursor) accum_content(clay.bound_x, clay.bound_y, clay.bound_w, clay.bound_h);
      if (show_hold_hud) accum_content(hlay.bound_x, hlay.bound_y, hlay.bound_w, hlay.bound_h);
      if (login_box_w > 0) accum_content(login_box_x, login_box_y, login_box_w, login_box_h);
      if (cx1 > cx0 && cy1 > cy0) {
        state->overlay_vk->SetContentRect(cx0, cy0, cx1 - cx0, cy1 - cy0);
      } else {
        state->overlay_vk->SetContentRect(0, 0, 0, 0);
      }

      std::lock_guard<std::mutex> lock(state->overlay_mu);
      state->fs_hud_cache_valid = true;
      state->fs_hud_cache_w = cv.width();
      state->fs_hud_cache_h = cv.height();
      state->hud_only_cache_valid = show_hold_hud;
      state->hud_cache_w = cv.width();
      state->hud_cache_h = cv.height();
      state->hud_prev_x = show_hold_hud ? hlay.bound_x : 0;
      state->hud_prev_y = show_hold_hud ? hlay.bound_y : 0;
      state->hud_prev_w = show_hold_hud ? hlay.bound_w : 0;
      state->hud_prev_h = show_hold_hud ? hlay.bound_h : 0;
      state->osu_cursor_cache_valid = show_osu_cursor;
      state->osu_cache_w = cv.width();
      state->osu_cache_h = cv.height();
      state->osu_prev_x = show_osu_cursor ? clay.bound_x : 0;
      state->osu_prev_y = show_osu_cursor ? clay.bound_y : 0;
      state->osu_prev_w = show_osu_cursor ? clay.bound_w : 0;
      state->osu_prev_h = show_osu_cursor ? clay.bound_h : 0;
      state->acc_prev_x = show_acc_hud ? alay.bound_x : 0;
      state->acc_prev_y = show_acc_hud ? alay.bound_y : 0;
      state->acc_prev_w = show_acc_hud ? alay.bound_w : 0;
      state->acc_prev_h = show_acc_hud ? alay.bound_h : 0;
      state->login_prev_x = login_box_w > 0 ? login_box_x : 0;
      state->login_prev_y = login_box_h > 0 ? login_box_y : 0;
      state->login_prev_w = login_box_w;
      state->login_prev_h = login_box_h;
      if (login_box_w > 0) {
        state->login_last_draw_ns =
            (last_login_ns == 0 || (now - last_login_ns) >= 2 * kLoginCountdownTickNs)
                ? now
                : (last_login_ns + kLoginCountdownTickNs);
      }
      state->acc_last_text = acc_text;
      state->acc_dirty = false;
      state->osu_dirty = false;
      if (show_osu_cursor) {
        state->last_osu_draw_ns =
            (last_osu_ns == 0 || (now - last_osu_ns) >= 2 * kOverlayFrameNs)
                ? now
                : (last_osu_ns + kOverlayFrameNs);
      }
    } else {
      {
        std::lock_guard<std::mutex> lock(state->overlay_mu);
        state->hud_only_cache_valid = false;
        state->osu_cursor_cache_valid = false;
        state->fs_hud_cache_valid = false;
        state->hud_prev_w = state->hud_prev_h = 0;
        state->osu_prev_w = state->osu_prev_h = 0;
        state->acc_prev_w = state->acc_prev_h = 0;
      }
      state->overlay_vk->SetContentRect(0, 0, 0, 0);
      if (resize_pending) {
        DrawResizePreviewOnOverlay(state);
      } else if (open) {
        DrawMenuOnOverlay(state);
      }
      if (show_acc_hud) {
        const AccuracyHudLayout alay =
            ComputeAccuracyHudLayout(*state->overlay_canvas, telemetry, acc_text.c_str());
        DrawAccuracyHudOnOverlay(*state->overlay_canvas, alay, acc_text.c_str());
      }
      if (show_hold_hud) {
        const HoldAction hud_act = holding ? hold_action : HoldAction::kQuit;
        const int64_t hud_el = holding ? hold_elapsed_ns : kHoldDurationNs;
        DrawHoldHudOnOverlay(state, hud_act, hud_el, !open && !resize_pending);
      }
      {
        std::lock_guard<std::mutex> lock(state->overlay_mu);
        state->acc_last_text = acc_text;
        state->acc_dirty = false;
      }
      state->overlay_vk->MarkDirty();
    }

    {
      std::lock_guard<std::mutex> lock(state->overlay_mu);
      state->overlay_dirty = false;
      if (dirty || perf_tick) {
        state->overlay_last_perf_ns =
            (last_perf_ns == 0 || (now - last_perf_ns) >= 2 * kPerfPeriodNs)
                ? now
                : (last_perf_ns + kPerfPeriodNs);
        if (has_telemetry) state->last_perf_scene = telemetry.scene_name;
      }
      if (hud_tick || (show_hold_hud && dirty)) {
        state->last_hud_draw_ns =
            (last_hud_ns == 0 || (now - last_hud_ns) >= 2 * kOverlayFrameNs)
                ? now
                : (last_hud_ns + kOverlayFrameNs);
      }
      const bool first_frame = state->first_frame_atomic.load(std::memory_order_acquire);
      const int64_t last_swap = state->last_swap_atomic_ns.load(std::memory_order_acquire);
      const bool stalled = first_frame && last_swap > 0 && (now - last_swap > 1500000000LL);
      state->last_drawn_status = !first_frame ? 0 : (stalled ? 2 : 1);
    }
  }

  if (should_draw || retry) {
    platform::Canvas& cv = *state->overlay_canvas;
    const bool presented = state->overlay_vk->Present(cv.pixels(), cv.width(), cv.height());
    int retry_count = 0;
    {
      std::lock_guard<std::mutex> lock(state->overlay_mu);
      state->overlay_retry_present = !presented;
      state->overlay_retry_count = presented ? 0 : (state->overlay_retry_count + 1);
      retry_count = state->overlay_retry_count;
    }
    if (!presented) {
      *need_quick_retry = true;
      if (retry_count > 5) {
        *want_periodic_tick = true;
        *next_tick_ms = 16;
        *need_quick_retry = false;
      }
      return;
    }
  }

  if (*want_periodic_tick && next_target_ns > 0) {
    const int64_t after = MonoNs();
    const int64_t diff_ns = next_target_ns - after;
    *next_tick_ms = std::clamp<int64_t>((diff_ns + 999999LL) / 1000000LL, 1, 500);
  }
}

void OverlayThreadMain(WindowState* state) {
  while (state && !state->stop_overlay_thread.load(std::memory_order_acquire)) {
    DispatchWaylandLocked(state);
    CheckResizeSettle(state);

    bool need_quick_retry = false;
    bool want_periodic_tick = false;
    int64_t next_tick_ms = 100;
    PumpOverlayOnThread(state, &need_quick_retry, &want_periodic_tick, &next_tick_ms);

    struct pollfd pfds[2];
    int nfds = 0;
    const int wl_fd = state->display ? wl_display_get_fd(state->display) : -1;
    if (wl_fd >= 0) {
      pfds[nfds].fd = wl_fd;
      pfds[nfds].events = POLLIN;
      pfds[nfds].revents = 0;
      ++nfds;
    }
    if (state->wake_fd >= 0) {
      pfds[nfds].fd = state->wake_fd;
      pfds[nfds].events = POLLIN;
      pfds[nfds].revents = 0;
      ++nfds;
    }
    const int timeout_ms =
        need_quick_retry ? 2 : (want_periodic_tick ? static_cast<int>(next_tick_ms) : 50);
    if (nfds > 0) {
      ::poll(pfds, static_cast<nfds_t>(nfds), timeout_ms);
      if (state->wake_fd >= 0) {
        uint64_t val = 0;
        while (::read(state->wake_fd, &val, sizeof(val)) > 0) {}
      }
    } else {
      struct timespec ts {
        0, static_cast<long>(timeout_ms) * 1000000L
      };
      ::nanosleep(&ts, nullptr);
    }
  }
}

}  // namespace

int32_t HostWindow::MeasuredFps() const {
  if (!state_) return 0;
  std::lock_guard<std::mutex> lock(state_->overlay_mu);
  if (state_->swap_period_ema_ns <= 0) return 0;
  const int64_t hz = 1000000000 / state_->swap_period_ema_ns;
  return hz > 1000 ? 1000 : static_cast<int32_t>(hz);
}

int32_t HostWindow::WorstFrameMs() const {
  if (!state_) return 0;
  std::lock_guard<std::mutex> lock(state_->overlay_mu);
  if (state_->swap_worst_ns <= 0) return 0;
  return static_cast<int32_t>(state_->swap_worst_ns / 1000000);
}

void HostWindow::OverlaySyncToSurface() {
  if (!state_ || !state_->overlay_ok || !state_->overlay_vk) return;
  MarkOverlayDirty(state_);
}

void HostWindow::OverlaySetOpen(bool open) {
  if (!state_) return;
  if (open) ReleaseOsuSlots(state_, MonoNs());
  {
    std::lock_guard<std::mutex> lock(state_->overlay_mu);
    state_->overlay_open = open;
    const bool had_slider_drag = state_->overlay_slider_row >= 0;
    state_->overlay_slider_row = -1;
    state_->overlay_press_row = -1;
    state_->overlay_press_close = false;
    state_->overlay_hover_row = -1;
    state_->overlay_hover_close = false;
    state_->overlay_hover_osu_sub = 0;
    state_->overlay_press_osu_sub = 0;
    state_->osu_bind_slot = 0;
    state_->overlay_pointer_captured = false;
    if (had_slider_drag) {
      std::string why;
      if (!phx::SaveConfig(&why)) {
        std::fprintf(stderr, "[phx] overlay: could not save accuracy layout: %s\n",
                     why.c_str());
      }
    }
    state_->overlay_dirty = true;
    state_->fs_hud_cache_valid = false;
    if (!open && phx::GetConfig().osu_mode) {
      state_->osu_dirty = true;
    }
    if (!open && phx::GetConfig().show_accuracy) {
      state_->acc_dirty = true;
    }
    phx::GetConfig().overlay_open = open;
  }
  WakeOverlay(state_);
}

bool HostWindow::OverlayIsOpen() const {
  if (!state_) return false;
  std::lock_guard<std::mutex> lock(state_->overlay_mu);
  return state_->overlay_open;
}

bool HostWindow::OverlayHandlePointer(int32_t action, float norm_x, float norm_y) {
  if (!state_) return false;
  bool consumed = false;
  bool should_wake = false;
  bool toggle_close = false;
  bool osu_turned_on = false;
  bool osu_turned_off = false;

  // ---- TapTap login card -------------------------------------------------
  // The card lives on the full-window surface that only exists while the
  // launcher panel is closed; when the panel is open, the block below owns the
  // pointer.  Anywhere outside the card falls through untouched, so the game
  // keeps receiving its input while the card is up.
  {
    phx::TapLoginStatus login_st;
    const bool login_reported = phx::TapLoginStatusGet(&login_st);
    bool open_url = false;
    bool copy_url = false;
    bool dismiss = false;
    bool login_wake = false;
    bool login_consumed = false;
    {
      std::lock_guard<std::mutex> lock(state_->overlay_mu);
      login_consumed =
          LoginCardPointerLocked(state_, login_st, login_reported, action, norm_x, norm_y,
                                 &open_url, &copy_url, &dismiss, &login_wake);
    }
    const std::string target = login_st.complete_url.empty() ? login_st.url : login_st.complete_url;
    if (copy_url) {
      SetClipboardText(state_, target);
      std::lock_guard<std::mutex> lock(state_->overlay_mu);
      state_->login_copied_until_ns = MonoNs() + kLoginCopiedNs;
      state_->overlay_dirty = true;
      login_wake = true;
    }
    if (open_url) OpenLoginUrlInBrowser(target);
    if (dismiss) std::fprintf(stderr, "[phx] overlay: login card dismissed by the player\n");
    if (login_wake) WakeOverlay(state_);
    if (login_consumed || open_url || copy_url || dismiss) return true;
  }

  {
    std::lock_guard<std::mutex> lock(state_->overlay_mu);
    if (!state_->overlay_ok || !state_->overlay_open) return false;
    if (!state_->overlay_canvas || state_->width == 0 || state_->height == 0) return false;

    const int scale = state_->scale > 0 ? state_->scale : 1;
    const int panel_log_w = PanelWidthFor(state_->width, state_->height);
    const int page = state_->overlay_page;
    const int row_count = RowCountForPage(page);
    const PanelLayout l = LayoutFor(panel_log_w * scale, static_cast<int>(state_->height) * scale,
                                    phx::GetConfig().show_perf, row_count);
    const int px = static_cast<int>(norm_x * static_cast<float>(state_->width * scale));
    const int py = static_cast<int>(norm_y * static_cast<float>(state_->height * scale));
    const bool inside_panel = (px >= 0 && px < l.body_w);

    if (action == 0 /*down*/ && !inside_panel) {
      state_->overlay_pointer_captured = false;
      state_->overlay_press_row = -1;
      state_->overlay_press_close = false;
      state_->overlay_press_osu_sub = 0;
      state_->overlay_slider_row = -1;
      if (state_->osu_bind_slot != 0) {
        state_->osu_bind_slot = 0;
        state_->overlay_dirty = true;
        should_wake = true;
      } else {
        return false;
      }
    }
    if (!inside_panel && !state_->overlay_pointer_captured) {
      if (should_wake) WakeOverlay(state_);
      return false;
    }
    consumed = true;

    const bool hit_close = inside_panel && CloseButtonHit(l, px, py);
    const int row = (inside_panel && !hit_close) ? RowAt(l, row_count, px, py) : -1;
    const int osu_sub = OsuSubHit(l, page, row, px, py);
    const MenuRow* page_rows = RowsForPage(page, nullptr);
    const bool row_is_slider = row >= 0 && IsSliderRow(page_rows[row].kind);
    bool slider_down_hit = false;
    if (row_is_slider) {
      const SliderGeom g = ComputeSliderGeom(l, row);
      slider_down_hit = (px >= g.hit_x0 && px <= g.hit_x1);
    }

    if (action == 0 /*down*/) {
      state_->overlay_pointer_captured = true;
      state_->overlay_press_close = hit_close;
      state_->overlay_press_row = row_is_slider ? (slider_down_hit ? row : -1) : row;
      state_->overlay_press_osu_sub = osu_sub;
      state_->overlay_hover_close = hit_close;
      state_->overlay_hover_row = row;
      state_->overlay_hover_osu_sub = osu_sub;
      state_->overlay_slider_row = -1;
      if (slider_down_hit) {
        state_->overlay_slider_row = row;
        const SliderGeom g = ComputeSliderGeom(l, row);
        phx::Config& cfg = phx::GetConfig();
        const SliderSpec sp = SliderSpecFor(cfg, page_rows[row].kind);
        const int v = SliderValueFromPx(g, sp, px);
        if (v != sp.value) {
          SetSliderConfig(cfg, page_rows[row].kind, v);
          state_->acc_dirty = true;
        }
      }
      if (row >= 0) {
        if (page == 1) state_->overlay_more_row = row;
        else phx::GetConfig().overlay_row = row;
      }
      state_->overlay_dirty = true;
      should_wake = true;
    } else if (action == 1 /*up*/) {
      const int pressed_row = state_->overlay_press_row;
      const bool pressed_close = state_->overlay_press_close;
      const int pressed_osu_sub = state_->overlay_press_osu_sub;
      const bool was_slider = state_->overlay_slider_row >= 0;
      state_->overlay_press_row = -1;
      state_->overlay_press_close = false;
      state_->overlay_press_osu_sub = 0;
      state_->overlay_pointer_captured = false;
      state_->overlay_slider_row = -1;
      state_->overlay_hover_close = hit_close;
      state_->overlay_hover_row = row;
      state_->overlay_hover_osu_sub = osu_sub;
      if (was_slider) {
        std::string why;
        if (!phx::SaveConfig(&why)) {
          std::fprintf(stderr, "[phx] overlay: could not save accuracy layout: %s\n",
                       why.c_str());
        }
      } else if (pressed_close && hit_close) {
        toggle_close = true;
      } else if (row >= 0 && row == pressed_row) {
        if (page == 1 && row == kOsuRowIndex && (osu_sub == 1 || osu_sub == 2) &&
            osu_sub == pressed_osu_sub) {
          state_->osu_bind_slot = (state_->osu_bind_slot == osu_sub) ? 0 : osu_sub;
        } else if (page == 1 && row == kOsuRowIndex &&
                   (pressed_osu_sub == 1 || pressed_osu_sub == 2)) {
          // Released off the key pill: don't accidentally toggle osu mode.
        } else {
          const bool was_osu = phx::GetConfig().osu_mode;
          ActivateRowLocked(state_, row, 1);
          const bool now_osu = phx::GetConfig().osu_mode;
          if (!was_osu && now_osu) osu_turned_on = true;
          if (was_osu && !now_osu) osu_turned_off = true;
        }
      } else {
        state_->osu_bind_slot = 0;
      }
      state_->overlay_dirty = true;
      should_wake = true;
    } else if (action == 2 /*move*/) {
      if (state_->overlay_slider_row >= 0) {
        const int sr = state_->overlay_slider_row;
        if (sr >= 0 && sr < row_count && IsSliderRow(page_rows[sr].kind)) {
          const SliderGeom g = ComputeSliderGeom(l, sr);
          phx::Config& cfg = phx::GetConfig();
          const SliderSpec sp = SliderSpecFor(cfg, page_rows[sr].kind);
          const int v = SliderValueFromPx(g, sp, px);
          if (v != sp.value) {
            SetSliderConfig(cfg, page_rows[sr].kind, v);
            state_->acc_dirty = true;
            state_->overlay_dirty = true;
            should_wake = true;
          }
        }
      } else if (state_->overlay_hover_row != row || state_->overlay_hover_close != hit_close ||
                 state_->overlay_hover_osu_sub != osu_sub) {
        state_->overlay_hover_row = row;
        state_->overlay_hover_close = hit_close;
        state_->overlay_hover_osu_sub = osu_sub;
        state_->overlay_dirty = true;
        should_wake = true;
      }
    } else if (action == 3 /*cancel*/) {
      if (state_->overlay_slider_row >= 0) {
        std::string why;
        if (!phx::SaveConfig(&why)) {
          std::fprintf(stderr, "[phx] overlay: could not save accuracy layout: %s\n",
                       why.c_str());
        }
      }
      state_->overlay_press_row = -1;
      state_->overlay_press_close = false;
      state_->overlay_press_osu_sub = 0;
      state_->overlay_pointer_captured = false;
      state_->overlay_slider_row = -1;
      state_->overlay_dirty = true;
      should_wake = true;
    }
  }

  if (osu_turned_on) CancelPhysicalTouchesForOsu(state_);
  if (osu_turned_off) ReleaseOsuSlots(state_, MonoNs());
  if (toggle_close) {
    OverlaySetOpen(false);
    return true;
  }
  if (should_wake) WakeOverlay(state_);
  return consumed;
}

bool HostWindow::OverlayHandleKey(uint32_t keycode, uint32_t state) {
  if (!state_) return false;
  const bool pressed = (state == WL_KEYBOARD_KEY_STATE_PRESSED);
  const bool released = (state == WL_KEYBOARD_KEY_STATE_RELEASED);
  const bool pressed_or_repeat = (state == 1 /*PRESSED*/ || state == 2 /*REPEAT*/);

  if (keycode == kEvdevKeyLeftCtrl || keycode == kEvdevKeyRightCtrl) {
    bool wake = false;
    {
      std::lock_guard<std::mutex> lock(state_->overlay_mu);
      if (keycode == kEvdevKeyLeftCtrl) state_->ctrl_left_held = !released;
      if (keycode == kEvdevKeyRightCtrl) state_->ctrl_right_held = !released;
      if (released && !state_->ctrl_left_held && !state_->ctrl_right_held &&
          state_->hold_action == HoldAction::kRestart) {
        state_->hold_action = HoldAction::kNone;
        state_->hold_start_ns = 0;
        state_->overlay_dirty = true;
        wake = state_->overlay_ok;
      }
    }
    if (wake) WakeOverlay(state_);
    return false;
  }

  // When capturing a keybind for !?osu!? Slot 1 or Slot 2 in the open menu,
  // accept any A-Z / 0-9 key (or Esc to cancel capture without closing the menu).
  {
    bool handled_bind = false;
    bool wake_bind = false;
    {
      std::lock_guard<std::mutex> lock(state_->overlay_mu);
      const bool ctrl = state_->ctrl_left_held || state_->ctrl_right_held;
      if (state_->overlay_open && state_->overlay_page == 1 && state_->osu_bind_slot != 0 &&
          !ctrl && keycode != kEvdevKeyTab) {
        handled_bind = true;
        if (pressed) {
          if (keycode == kEvdevKeyEsc) {
            state_->osu_bind_slot = 0;
            state_->esc_suppressed_until_release = true;
            state_->overlay_dirty = true;
            wake_bind = state_->overlay_ok;
          } else if (phx::IsOsuBindableEvdevKey(static_cast<int>(keycode))) {
            phx::Config& cfg = phx::GetConfig();
            const int k = static_cast<int>(keycode);
            if (state_->osu_bind_slot == 1) {
              if (cfg.osu_key2 == k) cfg.osu_key2 = cfg.osu_key1;
              cfg.osu_key1 = k;
            } else {
              if (cfg.osu_key1 == k) cfg.osu_key1 = cfg.osu_key2;
              cfg.osu_key2 = k;
            }
            state_->osu_bind_slot = 0;
            std::string why;
            if (!phx::SaveConfig(&why)) {
              std::fprintf(stderr, "[phx] overlay: could not save osu keybind: %s\n", why.c_str());
            }
            state_->overlay_dirty = true;
            wake_bind = state_->overlay_ok;
          }
        }
      }
    }
    if (wake_bind) WakeOverlay(state_);
    if (handled_bind) return true;
  }

  if (keycode == kEvdevKeyTab) {
    bool wake = false;
    bool consumed = false;
    bool opening_menu = false;
    if (pressed) {
      std::lock_guard<std::mutex> lock(state_->overlay_mu);
      const bool is_ok = state_->overlay_ok;
      const bool ctrl = state_->ctrl_left_held || state_->ctrl_right_held;
      if (ctrl) {
        phx::Config& cfg = phx::GetConfig();
        const phx::FlipMode next = (cfg.flip_mode == phx::FlipMode::kRotate180)
                                       ? phx::FlipMode::kNone
                                       : phx::FlipMode::kRotate180;
        cfg.flip_mode = next;
        phx::SetActiveFlipMode(next);
        std::string why;
        if (!phx::SaveConfig(&why)) {
          std::fprintf(stderr, "[phx] overlay: could not save flip mode: %s\n", why.c_str());
        }
        std::fprintf(stderr, "[phx] hotkey Ctrl+Tab: flip_mode -> %s\n",
                     phx::FlipModeName(next));
        if (is_ok && state_->overlay_open) {
          state_->overlay_dirty = true;
          wake = true;
        }
        consumed = true;
      } else if (is_ok) {
        const bool next_open = !state_->overlay_open;
        opening_menu = next_open;
        state_->overlay_open = next_open;
        const bool had_slider_drag = state_->overlay_slider_row >= 0;
        state_->overlay_slider_row = -1;
        state_->overlay_press_row = -1;
        state_->overlay_press_close = false;
        state_->overlay_hover_row = -1;
        state_->overlay_hover_close = false;
        state_->overlay_hover_osu_sub = 0;
        state_->overlay_press_osu_sub = 0;
        state_->osu_bind_slot = 0;
        state_->overlay_pointer_captured = false;
        if (had_slider_drag) {
          std::string why;
          if (!phx::SaveConfig(&why)) {
            std::fprintf(stderr, "[phx] overlay: could not save accuracy layout: %s\n",
                         why.c_str());
          }
        }
        state_->overlay_dirty = true;
        state_->fs_hud_cache_valid = false;
        if (!next_open && phx::GetConfig().osu_mode) {
          state_->osu_dirty = true;
        }
        if (!next_open && phx::GetConfig().show_accuracy) {
          state_->acc_dirty = true;
        }
        phx::GetConfig().overlay_open = next_open;
        wake = true;
        consumed = true;
      }
    } else {
      std::lock_guard<std::mutex> lock(state_->overlay_mu);
      consumed = state_->overlay_ok || state_->ctrl_left_held || state_->ctrl_right_held;
    }
    if (opening_menu) ReleaseOsuSlots(state_, MonoNs());
    if (wake) WakeOverlay(state_);
    return consumed;
  }

  if (keycode == kEvdevKeyEsc) {
    bool close_menu = false;
    bool wake = false;
    bool short_esc = false;
    bool in_level = false;
    bool in_collections = false;
    bool in_chapter_sel = false;
    int32_t build_index = -1;
    bool has_tel = false;
    bool opt_esc_pause = false;
    bool opt_esc_back = false;
    {
      std::lock_guard<std::mutex> lock(state_->overlay_mu);
      const bool ctrl = state_->ctrl_left_held || state_->ctrl_right_held;
      const bool is_open = state_->overlay_open;
      const int64_t now = MonoNs();
      if (released) {
        state_->esc_suppressed_until_release = false;
        if (state_->hold_action != HoldAction::kNone) {
          const HoldAction prev_act = state_->hold_action;
          const int64_t held_ns = std::max<int64_t>(0, now - state_->hold_start_ns);
          const int64_t show_delay =
              (prev_act == HoldAction::kRetryLevel) ? kRetryShowDelayNs : kHoldShowDelayNs;
          const bool was_shown = (held_ns >= show_delay);
          if (prev_act == HoldAction::kQuit && !ctrl && !is_open && held_ns < kHoldShowDelayNs) {
            short_esc = true;
            has_tel = state_->has_game_telemetry;
            in_level = state_->game_telemetry.in_level != 0;
            in_collections = state_->game_telemetry.in_collections != 0;
            in_chapter_sel = state_->game_telemetry.in_chapter_sel != 0;
            build_index = state_->game_telemetry.build_index;
            const phx::Config& cfg = phx::GetConfig();
            opt_esc_pause = cfg.esc_pause_in_game;
            opt_esc_back = cfg.esc_back_nav;
            state_->last_esc_cancel_action = HoldAction::kNone;
          } else {
            state_->last_esc_cancel_ns = now;
            state_->last_esc_cancel_action = prev_act;
            state_->last_esc_cancel_start_ns = state_->hold_start_ns;
          }
          state_->hold_action = HoldAction::kNone;
          state_->hold_start_ns = 0;
          if (was_shown) {
            state_->overlay_dirty = true;
            wake = state_->overlay_ok;
          }
        }
      } else if (pressed) {
        if (ctrl) {
          state_->esc_suppressed_until_release = false;
          if (state_->hold_action != HoldAction::kRestart || state_->hold_start_ns == 0) {
            const bool resume_bounce =
                (state_->last_esc_cancel_action == HoldAction::kRestart &&
                 state_->last_esc_cancel_start_ns != 0 &&
                 (now - state_->last_esc_cancel_ns) <= 60000000LL);
            state_->hold_action = HoldAction::kRestart;
            state_->hold_start_ns =
                resume_bounce ? state_->last_esc_cancel_start_ns : now;
            state_->last_esc_cancel_action = HoldAction::kNone;
            wake = state_->overlay_ok;
          }
        } else if (is_open) {
          state_->esc_suppressed_until_release = true;
          state_->hold_action = HoldAction::kNone;
          state_->hold_start_ns = 0;
          state_->last_esc_cancel_action = HoldAction::kNone;
          close_menu = true;
        } else if (!state_->esc_suppressed_until_release) {
          if (state_->hold_action != HoldAction::kQuit || state_->hold_start_ns == 0) {
            const bool resume_bounce =
                (state_->last_esc_cancel_action == HoldAction::kQuit &&
                 state_->last_esc_cancel_start_ns != 0 &&
                 (now - state_->last_esc_cancel_ns) <= 60000000LL);
            state_->hold_action = HoldAction::kQuit;
            state_->hold_start_ns =
                resume_bounce ? state_->last_esc_cancel_start_ns : now;
            state_->last_esc_cancel_action = HoldAction::kNone;
            wake = state_->overlay_ok;
          }
        }
      }
    }
    if (short_esc) {
      if (has_tel && in_level && opt_esc_pause) {
        QueueGameAction(kPhxGameActionPause);
      } else if (has_tel && opt_esc_back && !in_level && !in_collections && !in_chapter_sel &&
                 build_index >= 6 && build_index != 11 && build_index != 24) {
        QueueGameAction(kPhxGameActionBack);
      }
    }
    if (close_menu) OverlaySetOpen(false);
    if (wake) WakeOverlay(state_);
    return true;
  }

  if (keycode == kEvdevKeyGrave) {
    bool wake = false;
    bool handled_tilde = false;
    {
      std::lock_guard<std::mutex> lock(state_->overlay_mu);
      const phx::Config& cfg = phx::GetConfig();
      const bool ctrl = state_->ctrl_left_held || state_->ctrl_right_held;
      const bool in_level = state_->has_game_telemetry && state_->game_telemetry.in_level != 0;
      const int64_t now = MonoNs();
      if (released) {
        state_->tilde_suppressed_until_release = false;
        if (state_->hold_action == HoldAction::kRetryLevel) {
          const int64_t held_ns = std::max<int64_t>(0, now - state_->hold_start_ns);
          state_->hold_action = HoldAction::kNone;
          state_->hold_start_ns = 0;
          if (held_ns >= kRetryShowDelayNs) {
            state_->overlay_dirty = true;
          }
          wake = state_->overlay_ok;
          handled_tilde = true;
        }
      } else if (pressed) {
        if (!state_->overlay_open && !ctrl && !state_->resize_pending &&
            cfg.tilde_retry_in_game && in_level && !state_->tilde_suppressed_until_release) {
          if (state_->hold_action != HoldAction::kRetryLevel || state_->hold_start_ns == 0) {
            state_->hold_action = HoldAction::kRetryLevel;
            state_->hold_start_ns = now;
            wake = state_->overlay_ok;
          }
          handled_tilde = true;
        }
      } else if (state_->hold_action == HoldAction::kRetryLevel) {
        handled_tilde = true;
      }
    }
    if (wake) WakeOverlay(state_);
    if (handled_tilde) return true;
  }

  bool is_open = false;
  bool is_ok = false;
  int osu_slot_action = -1;  // 0=down, 1=up
  int osu_slot = -1;
  float osu_x = 0.5f, osu_y = 0.5f;
  InputCallback osu_cb;
  bool wake_osu = false;
  {
    std::lock_guard<std::mutex> lock(state_->overlay_mu);
    is_open = state_->overlay_open;
    is_ok = state_->overlay_ok;
    const phx::Config& cfg = phx::GetConfig();
    const bool ctrl = state_->ctrl_left_held || state_->ctrl_right_held;
    if (!is_open && cfg.osu_mode && !ctrl && !state_->resize_pending) {
      const int k = static_cast<int>(keycode);
      if (k == cfg.osu_key1) osu_slot = 0;
      else if (k == cfg.osu_key2) osu_slot = 1;
      if (osu_slot >= 0) {
        if (pressed && !state_->osu_slot_down[osu_slot]) {
          state_->osu_slot_down[osu_slot] = true;
          state_->osu_dirty = true;
          osu_slot_action = 0;
          osu_x = state_->osu_cursor_x;
          osu_y = state_->osu_cursor_y;
          osu_cb = state_->input_callback;
          wake_osu = state_->overlay_ok;
        } else if (released && state_->osu_slot_down[osu_slot]) {
          state_->osu_slot_down[osu_slot] = false;
          state_->osu_dirty = true;
          osu_slot_action = 1;
          osu_x = state_->osu_cursor_x;
          osu_y = state_->osu_cursor_y;
          osu_cb = state_->input_callback;
          wake_osu = state_->overlay_ok;
        }
      }
    }
  }

  if (osu_slot >= 0) {
    if (osu_slot_action >= 0 && osu_cb) {
      osu_cb(osu_slot_action, osu_x, osu_y, osu_slot, MonoNs());
    }
    if (wake_osu) WakeOverlay(state_);
    return true;
  }

  if (!is_ok || !is_open) return false;

  const bool is_nav = (keycode == kEvdevKeyUp || keycode == kEvdevKeyDown ||
                       keycode == kEvdevKeyLeft || keycode == kEvdevKeyRight);
  if (is_nav ? !pressed_or_repeat : !pressed) return true;

  bool osu_turned_on = false;
  bool osu_turned_off = false;
  {
    std::lock_guard<std::mutex> lock(state_->overlay_mu);
    phx::Config& cfg = phx::GetConfig();
    const int page = state_->overlay_page;
    const int row_count = RowCountForPage(page);
    int& row_ref = (page == 1) ? state_->overlay_more_row : cfg.overlay_row;
    const int row = ((row_ref % row_count) + row_count) % row_count;
    bool setting_changed = false;
    switch (keycode) {
      case kEvdevKeyUp:
        state_->osu_bind_slot = 0;
        row_ref = (row + row_count - 1) % row_count;
        break;
      case kEvdevKeyDown:
        state_->osu_bind_slot = 0;
        row_ref = (row + 1) % row_count;
        break;
      case kEvdevKeyLeft:
        if (page == 1 && row == kOsuRowIndex) {
          state_->osu_bind_slot = (state_->osu_bind_slot == 1) ? 0 : 1;
        } else {
          setting_changed = ActivateRowLocked(state_, row, -1);
        }
        break;
      case kEvdevKeyRight:
        if (page == 1 && row == kOsuRowIndex) {
          state_->osu_bind_slot = (state_->osu_bind_slot == 2) ? 0 : 2;
        } else {
          setting_changed = ActivateRowLocked(state_, row, 1);
        }
        break;
      case kEvdevKeyEnter:
      case kEvdevKeySpace: {
        const bool was_osu = cfg.osu_mode;
        setting_changed = ActivateRowLocked(state_, row, 1);
        if (!was_osu && cfg.osu_mode) osu_turned_on = true;
        if (was_osu && !cfg.osu_mode) osu_turned_off = true;
        break;
      }
      default:
        return true;
    }
    (void)setting_changed;
    state_->overlay_dirty = true;
  }
  if (osu_turned_on) CancelPhysicalTouchesForOsu(state_);
  if (osu_turned_off) ReleaseOsuSlots(state_, MonoNs());
  WakeOverlay(state_);
  return true;
}

std::string HostWindow::OverlayError() const {
  return state_ ? state_->overlay_error : std::string("no window");
}

void HostWindow::DrawResizePreview() {
  DrawResizePreviewOnOverlay(state_);
}

void HostWindow::OverlayPump() {
  bool dummy1 = false, dummy2 = false;
  int64_t dummy3 = 0;
  PumpOverlayOnThread(state_, &dummy1, &dummy2, &dummy3);
}

void HostWindow::Dispatch() {
  if (!state_ || !state_->display) return;
  DispatchWaylandLocked(state_);
  CheckResizeSettle(state_);
  ApplyPendingSurfaceChangesOnRenderThread(state_);
}

void HostWindow::RequestFrame() {
  if (!state_ || !state_->display || !state_->surface) return;
  std::lock_guard<std::mutex> lock(state_->wl_dispatch_mu);
  WindowState* state = state_;
  if (state->frame_callback) return;
  state->frame_callback = wl_surface_frame(state->surface);
  wl_callback_add_listener(state->frame_callback, &kFrameListener, state);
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
    DispatchWaylandLocked(state);
    if (!state->frame_pending || state->closed) break;
    const int64_t left = deadline - MonoNs();
    if (left <= 0) {
      std::fprintf(stderr, "[phx] window: no frame callback within %lldms\n",
                   static_cast<long long>(timeout_ns / 1000000));
      state->frame_pending = false;
      if (state->frame_callback) {
        wl_callback_destroy(state->frame_callback);
        state->frame_callback = nullptr;
      }
      return -1;
    }
    struct pollfd pfd = {wl_display_get_fd(state->display), POLLIN, 0};
    const int wait_ms = static_cast<int>(std::min<int64_t>(left / 1000000 + 1, 8));
    const int ready = ::poll(&pfd, 1, wait_ms);
    if (ready < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
  }
  if (state->closed) return -1;
  {
    std::lock_guard<std::mutex> lock(state->wl_dispatch_mu);
    ArmFifoBarrier(state);
    state->frame_done = false;
  }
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

// phx.game.telemetry (const PhxGameTelemetry* report) -> (action_seq << 32) | action_code
void HostGameTelemetry(uint64_t* x, Vec128*) {
  const auto* report =
      reinterpret_cast<const platform::PhxGameTelemetry*>(static_cast<uintptr_t>(x[0]));
  if (!report || report->size != sizeof(platform::PhxGameTelemetry)) {
    x[0] = 0;
    return;
  }

  platform::PhxGameTelemetry snap = *report;
  snap.scene_name[sizeof(snap.scene_name) - 1] = '\0';

  uint64_t packed_action = 0;
  {
    std::lock_guard<std::mutex> lock(platform::g_game_mu);
    const bool scene_switched =
        !platform::g_game_telemetry_valid ||
        (std::strcmp(platform::g_game_telemetry.scene_name, snap.scene_name) != 0);
    if (scene_switched && snap.scene_name[0] != '\0') {
      std::fprintf(stderr, "[phx] game: scene=%s (idx=%d level=%d)\n",
                   snap.scene_name, snap.build_index, static_cast<int>(snap.in_level));
    }
    platform::g_game_telemetry = snap;
    platform::g_game_telemetry_valid = true;
    if (platform::g_pending_action_code != platform::kPhxGameActionNone) {
      if (snap.ack_action_seq == platform::g_pending_action_seq ||
          (platform::MonoNs() - platform::g_pending_action_ns) > 2000000000LL) {
        platform::g_pending_action_code = platform::kPhxGameActionNone;
      } else {
        packed_action = (static_cast<uint64_t>(platform::g_pending_action_seq) << 32) |
                        static_cast<uint64_t>(platform::g_pending_action_code);
      }
    }
  }

  for (platform::HostWindow* window : platform::SnapshotWindows()) {
    platform::WindowState* st = window->MutableState();
    if (!st) continue;
    bool wake = false;
    {
      std::lock_guard<std::mutex> lock(st->overlay_mu);
      const bool level_changed =
          !st->has_game_telemetry || (st->game_telemetry.in_level != snap.in_level);
      const bool scene_changed =
          !st->has_game_telemetry ||
          (std::strcmp(st->game_telemetry.scene_name, snap.scene_name) != 0);
      const bool score_changed =
          !st->has_game_telemetry ||
          st->game_telemetry.perfect != snap.perfect ||
          st->game_telemetry.good != snap.good ||
          st->game_telemetry.bad != snap.bad ||
          st->game_telemetry.miss != snap.miss ||
          st->game_telemetry.has_score_rect != snap.has_score_rect ||
          (std::abs(st->game_telemetry.score_right_x - snap.score_right_x) > 0.001f) ||
          (std::abs(st->game_telemetry.score_bottom_y - snap.score_bottom_y) > 0.001f);
      st->game_telemetry = snap;
      st->has_game_telemetry = true;
      const phx::Config& cfg = phx::GetConfig();
      phx::SetOsuTouchBlocked(cfg.osu_mode && snap.in_level != 0 && snap.is_playing != 0 &&
                              snap.is_paused == 0);
      if (st->overlay_ok) {
        if (st->overlay_open && cfg.show_perf && scene_changed) {
          st->overlay_dirty = true;
          wake = true;
        }
        if (cfg.show_accuracy && (level_changed || (snap.in_level && score_changed))) {
          st->acc_dirty = true;
          wake = true;
        }
      }
    }
    if (wake) platform::WakeOverlay(st);
  }
  x[0] = packed_action;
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
  RegisterHostFn("phx.game.telemetry", HostGameTelemetry);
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
