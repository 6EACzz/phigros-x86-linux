// Launcher overlay renderer: one textured quad, on its own Vulkan context.
//
// The overlay is a wl_subsurface of the game's toplevel, positioned at (0,0)
// and placed above the parent, so it draws *inside* the game window and covers
// whichever part of the picture the launcher wants.  It is deliberately a
// separate Vulkan instance/device/swapchain from the game's GLES path: when
// the game's GL context is wedged the overlay still comes up -- and its "reset"
// action, which re-creates this object, stays reachable.  That is the whole
// point of not reusing the GL bridge.
//
// The caller owns the pixel source.  phx::platform::Canvas (overlay_canvas.h)
// rasterises the menu on the CPU into a premultiplied RGBA8 buffer; this file
// only uploads that buffer into a texture and draws it over a full-canvas quad,
// with a fragment shader that passes the texel through untouched (the buffer is
// already premultiplied and the swapchain's compositeAlpha mode expects that).
//
// Robustness contract: this code runs inside the game process.  A crash here
// kills the game, so every fallible call is checked, Init() either fully works
// or leaves nothing behind, and Present() degrades to "return false" instead of
// aborting.  Present() never blocks waiting for a previous frame: if one is
// still in flight it simply skips this frame.
//
// This header deliberately does not include any Vulkan header.  The two entry
// points that need one -- vulkan_loader.h's struct and the VK_USE_PLATFORM_
// WAYLAND_KHR-dependent surface factory -- stay behind the .cpp files.
#ifndef PHX_PLATFORM_OVERLAY_VULKAN_H
#define PHX_PLATFORM_OVERLAY_VULKAN_H

#include <cstdint>
#include <string>

struct wl_display;
struct wl_surface;
struct wl_subcompositor;

namespace phx {
namespace platform {

// One overlay surface.  Create it on the thread that owns the Wayland
// connection: every wl_* call made here uses the caller's wl_display.
struct OverlayVulkanDesc {
  struct wl_display* display = nullptr;
  struct wl_surface* parent_surface = nullptr;   // the game's surface
  struct wl_subcompositor* subcompositor = nullptr;
  // Optional.  A wl_surface can only be made by wl_compositor, so the overlay
  // needs one; when this is null Init binds a second registry of its own and
  // takes wl_compositor from there, which costs one roundtrip at startup.
  // Passing the caller's already-bound object avoids that roundtrip.
  struct wl_compositor* compositor = nullptr;
  int width = 0;    // logical pixels of the overlay subsurface
  int height = 0;
  int scale = 1;    // buffer scale: buffer is width*scale x height*scale
};

class OverlayVulkan {
 public:
  OverlayVulkan();
  ~OverlayVulkan();
  OverlayVulkan(const OverlayVulkan&) = delete;
  OverlayVulkan& operator=(const OverlayVulkan&) = delete;

  // Creates the Vulkan device, the wl_subsurface (with its own wl_surface) and
  // the swapchain.  Returns false with *why filled in on any failure; the
  // caller then runs the game with no overlay at all.
  bool Init(const OverlayVulkanDesc& desc, std::string* why);

  // Uploads `pixels` (premultiplied RGBA8, no row padding) if the texture is
  // dirty, then draws and presents.  `width`/`height` may be either the buffer
  // dimensions (`width()*scale()`, `height()*scale()` -- zero-copy 1:1 native
  // HiDPI pixels) or the logical canvas dimensions (`width()`, `height()`).
  // Returns false -- without crashing and without blocking -- when the overlay
  // is not initialised, when width/height disagree, when the subsurface is not
  // visible/mapped, or when a frame is still in flight.
  bool Present(const uint8_t* pixels, int width, int height);

  // Re-creates the swapchain (and, when the logical size changed, the texture)
  // for a new size.  Called on window resize and on scale change.  Safe to call
  // when not initialised (returns false).
  bool Resize(int width, int height, int scale, std::string* why);

  // Marks the canvas texture as needing a re-upload on the next Present().
  // The caller sets this whenever it rasterised new content.
  void MarkDirty();

  // Marks only the pixel sub-rectangle [x, x+w) x [y, y+h) (in canvas buffer
  // pixels) as dirty so partial HUD updates avoid copying the full window.
  void MarkDirtyRect(int x, int y, int w, int h);

  // Restricts the Vulkan draw scissor to [x, x+w) x [y, y+h) in buffer pixels;
  // passing w<=0 or h<=0 draws the full swapchain extent.
  void SetContentRect(int x, int y, int w, int h);

  // Shows or hides the overlay.  Hidden means the subsurface is unmapped, so a
  // closed menu costs nothing: no command buffer, no present.
  void SetVisible(bool visible);
  bool visible() const;

  // True once Init succeeded and nothing has torn it down since.
  bool ready() const;

  // Describes the chosen device, for the overlay's "render device" menu row.
  std::string device_name() const;
  bool is_software() const;   // true for lavapipe/llvmpipe/SwiftShader/softpipe

  // Destroys everything in reverse order.  Tolerates being called twice and
  // being called on a partially-initialised object.
  void Shutdown();

  // Diagnostics (log lines, tests).
  int width() const;
  int height() const;
  int scale() const;
  bool texture_linear() const;        // false when the staging path was used
  const std::string& last_error() const;

 private:
  struct Impl;
  Impl* impl_;
};

}  // namespace platform
}  // namespace phx

#endif  // PHX_PLATFORM_OVERLAY_VULKAN_H
