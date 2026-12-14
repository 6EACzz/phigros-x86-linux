// Launcher overlay renderer: one textured quad, on its own Vulkan context.
// See overlay_vulkan.h for the contract; this file is the implementation.
//
// Shape of a frame (single frame in flight, no blocking):
//
//   Present(pixels)
//     fence from the previous frame still unsignalled? -> skip, return false
//     acquire an image (timeout 0; skip on VK_TIMEOUT)
//     if dirty: memcpy the canvas into the texture (linear) or staging buffer
//     record: [host->vertex barrier][texture upload][clear + draw quad]
//     submit (waits on image-available, signals render-finished, fence)
//     present (waits on render-finished)
//
// The texture is 1:1 with the swapchain extent and the quad covers the whole
// viewport, so the sampler is NEAREST and blending is off: the fragment shader
// writes the canvas texel through untouched.  That is required, not a
// shortcut -- the canvas is premultiplied and the swapchain compositeAlpha is
// PRE_MULTIPLIED, so any gamma or un-premultiply here would be wrong.
#define VK_USE_PLATFORM_WAYLAND_KHR 1

#include <vulkan/vulkan.h>

#include <wayland-client.h>

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

// See vulkan_loader.cpp: vulkan_loader.h names a type Vulkan never defined, and
// vulkan_loader.h no longer needs a shim: the placeholder member is now a
// plain void(*)() declared in the header itself.

#include "vulkan_loader.h"

#include "overlay_vulkan.h"

namespace phx {
namespace platform {

// vulkan_loader.h is the fixed contract and it declares only the three public
// entry points, so the staged resolvers that vulkan_loader.cpp defines are
// declared here, where they are used.  They exist so the loader can fill in the
// device-scoped members of `struct Vulkan` exactly once, after an instance and a
// device exist -- the loader cannot know about either of those by itself.
bool ResolveInstanceFunctions(VkInstance instance);
bool ResolveDeviceFunctions(VkDevice device);
// Human-readable reason the last loader stage failed (missing symbol, dlopen
// error); used to make Init()'s message say what is actually wrong.
std::string VulkanLastError();

namespace {

// [phx] overlay: ... -- same log shape as window_wayland.cpp, which is the
// convention in this directory.
void Log(const char* fmt, ...) {
  std::fprintf(stderr, "[phx] overlay: ");
  va_list ap;
  va_start(ap, fmt);
  std::vfprintf(stderr, fmt, ap);
  va_end(ap);
  std::fputc('\n', stderr);
}

// --- shaders ---------------------------------------------------------------
//
// overlay.vert: full-canvas quad in clip space, positions and UVs supplied
// through a dynamic vertex buffer.
//     #version 450
//     layout(location = 0) in vec2 aPos;
//     layout(location = 1) in vec2 aUV;
//     layout(location = 0) out vec2 vUV;
//     void main() { vUV = aUV; gl_Position = vec4(aPos, 0.0, 1.0); }
//
// overlay.frag: pass the premultiplied canvas texel through unchanged.
//     #version 450
//     layout(location = 0) in vec2 vUV;
//     layout(location = 0) out vec4 oColor;
//     layout(binding = 0) uniform sampler2D uTex;
//     void main() { oColor = texture(uTex, vUV); }
//
// Both were assembled with glslangValidator -V (16.2.0) at build-setup time and
// are embedded so the renderer needs no shader compiler, no files and no I/O at
// runtime -- the overlay has to come up even if the working directory is not
// the one the game was launched from.
const uint32_t kVertSpirv[] = {
    0x07230203, 0x00010000, 0x0008000b, 0x0000001f, 0x00000000, 0x00020011,
    0x00000001, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e,
    0x00000000, 0x0003000e, 0x00000000, 0x00000001, 0x0009000f, 0x00000000,
    0x00000004, 0x6e69616d, 0x00000000, 0x00000009, 0x0000000b, 0x00000013,
    0x00000016, 0x00030003, 0x00000002, 0x000001c2, 0x00040005, 0x00000004,
    0x6e69616d, 0x00000000, 0x00030005, 0x00000009, 0x00565576, 0x00030005,
    0x0000000b, 0x00565561, 0x00060005, 0x00000011, 0x505f6c67, 0x65567265,
    0x78657472, 0x00000000, 0x00060006, 0x00000011, 0x00000000, 0x505f6c67,
    0x7469736f, 0x006e6f69, 0x00070006, 0x00000011, 0x00000001, 0x505f6c67,
    0x746e696f, 0x657a6953, 0x00000000, 0x00070006, 0x00000011, 0x00000002,
    0x435f6c67, 0x4470696c, 0x61747369, 0x0065636e, 0x00070006, 0x00000011,
    0x00000003, 0x435f6c67, 0x446c6c75, 0x61747369, 0x0065636e, 0x00030005,
    0x00000013, 0x00000000, 0x00040005, 0x00000016, 0x736f5061, 0x00000000,
    0x00040047, 0x00000009, 0x0000001e, 0x00000000, 0x00040047, 0x0000000b,
    0x0000001e, 0x00000001, 0x00030047, 0x00000011, 0x00000002, 0x00050048,
    0x00000011, 0x00000000, 0x0000000b, 0x00000000, 0x00050048, 0x00000011,
    0x00000001, 0x0000000b, 0x00000001, 0x00050048, 0x00000011, 0x00000002,
    0x0000000b, 0x00000003, 0x00050048, 0x00000011, 0x00000003, 0x0000000b,
    0x00000004, 0x00040047, 0x00000016, 0x0000001e, 0x00000000, 0x00020013,
    0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006,
    0x00000020, 0x00040017, 0x00000007, 0x00000006, 0x00000002, 0x00040020,
    0x00000008, 0x00000003, 0x00000007, 0x0004003b, 0x00000008, 0x00000009,
    0x00000003, 0x00040020, 0x0000000a, 0x00000001, 0x00000007, 0x0004003b,
    0x0000000a, 0x0000000b, 0x00000001, 0x00040017, 0x0000000d, 0x00000006,
    0x00000004, 0x00040015, 0x0000000e, 0x00000020, 0x00000000, 0x0004002b,
    0x0000000e, 0x0000000f, 0x00000001, 0x0004001c, 0x00000010, 0x00000006,
    0x0000000f, 0x0006001e, 0x00000011, 0x0000000d, 0x00000006, 0x00000010,
    0x00000010, 0x00040020, 0x00000012, 0x00000003, 0x00000011, 0x0004003b,
    0x00000012, 0x00000013, 0x00000003, 0x00040015, 0x00000014, 0x00000020,
    0x00000001, 0x0004002b, 0x00000014, 0x00000015, 0x00000000, 0x0004003b,
    0x0000000a, 0x00000016, 0x00000001, 0x0004002b, 0x00000006, 0x00000018,
    0x00000000, 0x0004002b, 0x00000006, 0x00000019, 0x3f800000, 0x00040020,
    0x0000001d, 0x00000003, 0x0000000d, 0x00050036, 0x00000002, 0x00000004,
    0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0004003d, 0x00000007,
    0x0000000c, 0x0000000b, 0x0003003e, 0x00000009, 0x0000000c, 0x0004003d,
    0x00000007, 0x00000017, 0x00000016, 0x00050051, 0x00000006, 0x0000001a,
    0x00000017, 0x00000000, 0x00050051, 0x00000006, 0x0000001b, 0x00000017,
    0x00000001, 0x00070050, 0x0000000d, 0x0000001c, 0x0000001a, 0x0000001b,
    0x00000018, 0x00000019, 0x00050041, 0x0000001d, 0x0000001e, 0x00000013,
    0x00000015, 0x0003003e, 0x0000001e, 0x0000001c, 0x000100fd, 0x00010038,
};

const uint32_t kFragSpirv[] = {
    0x07230203, 0x00010000, 0x0008000b, 0x00000014, 0x00000000, 0x00020011,
    0x00000001, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e,
    0x00000000, 0x0003000e, 0x00000000, 0x00000001, 0x0007000f, 0x00000004,
    0x00000004, 0x6e69616d, 0x00000000, 0x00000009, 0x00000011, 0x00030010,
    0x00000004, 0x00000007, 0x00030003, 0x00000002, 0x000001c2, 0x00040005,
    0x00000004, 0x6e69616d, 0x00000000, 0x00040005, 0x00000009, 0x6c6f436f,
    0x0000726f, 0x00040005, 0x0000000d, 0x78655475, 0x00000000, 0x00030005,
    0x00000011, 0x00565576, 0x00040047, 0x00000009, 0x0000001e, 0x00000000,
    0x00040047, 0x0000000d, 0x00000021, 0x00000000, 0x00040047, 0x0000000d,
    0x00000022, 0x00000000, 0x00040047, 0x00000011, 0x0000001e, 0x00000000,
    0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016,
    0x00000006, 0x00000020, 0x00040017, 0x00000007, 0x00000006, 0x00000004,
    0x00040020, 0x00000008, 0x00000003, 0x00000007, 0x0004003b, 0x00000008,
    0x00000009, 0x00000003, 0x00090019, 0x0000000a, 0x00000006, 0x00000001,
    0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000, 0x0003001b,
    0x0000000b, 0x0000000a, 0x00040020, 0x0000000c, 0x00000000, 0x0000000b,
    0x0004003b, 0x0000000c, 0x0000000d, 0x00000000, 0x00040017, 0x0000000f,
    0x00000006, 0x00000002, 0x00040020, 0x00000010, 0x00000001, 0x0000000f,
    0x0004003b, 0x00000010, 0x00000011, 0x00000001, 0x00050036, 0x00000002,
    0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0004003d,
    0x0000000b, 0x0000000e, 0x0000000d, 0x0004003d, 0x0000000f, 0x00000012,
    0x00000011, 0x00050057, 0x00000007, 0x00000013, 0x0000000e, 0x00000012,
    0x0003003e, 0x00000009, 0x00000013, 0x000100fd, 0x00010038,
};

// A corner of the quad: clip-space position + texture coordinate.
struct Vertex {
  float x, y;
  float u, v;
};

constexpr VkDeviceSize kVertexBufferSize = 6 * sizeof(Vertex);

// The overlay's wl_surface is a subsurface of the game's surface; the parent
// owns the frame clock, so the overlay never arms a frame callback of its own
// and never touches the parent's commit path.
constexpr int kMaxCanvasDim = 8192;

// Resolve one device- or instance-scoped entry point that the loader's fixed
// table does not carry (vkGetImageSubresourceLayout and friends).
template <typename Fn>
Fn LoadProc(PFN_vkVoidFunction raw) {
  Fn fn = nullptr;
  if (raw == nullptr) return nullptr;
  std::memcpy(&fn, &raw, sizeof(fn));
  return fn;
}

}  // namespace

// ===========================================================================
// Impl
// ===========================================================================
struct OverlayVulkan::Impl {
  std::mutex mu;

  // --- Wayland ---
  wl_display* display = nullptr;
  wl_surface* parent = nullptr;
  wl_compositor* compositor = nullptr;      // bound here when desc lacks it
  wl_subcompositor* subcompositor = nullptr;
  wl_surface* surface = nullptr;            // the overlay's own surface
  wl_subsurface* subsurface = nullptr;
  bool owns_compositor_binding = false;

  // --- geometry ---
  int width = 0;     // logical size the caller asked for
  int height = 0;
  int scale = 1;
  int buf_w = 0;     // swapchain / texture size = width*scale, height*scale
  int buf_h = 0;

  // --- Vulkan ---
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t queue_family = 0;
  VkSurfaceKHR surface_khr = VK_NULL_HANDLE;
  VkDebugUtilsMessengerEXT debug_messenger = VK_NULL_HANDLE;

  // Extra entry points not carried by vulkan_loader.h's table.
  PFN_vkGetPhysicalDeviceFormatProperties GetFormatProperties = nullptr;
  PFN_vkGetImageSubresourceLayout GetImageSubresourceLayout = nullptr;
  PFN_vkCreateDebugUtilsMessengerEXT CreateDebugMessenger = nullptr;
  PFN_vkDestroyDebugUtilsMessengerEXT DestroyDebugMessenger = nullptr;

  // --- swapchain ---
  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  VkFormat sc_format = VK_FORMAT_UNDEFINED;
  VkExtent2D extent{0, 0};
  std::vector<VkImage> images;
  std::vector<VkImageView> views;
  std::vector<VkFramebuffer> framebuffers;
  VkRenderPass render_pass = VK_NULL_HANDLE;

  // --- two frames in flight ---
  static constexpr uint32_t kMaxFrames = 2;
  VkCommandPool cmd_pool = VK_NULL_HANDLE;
  VkCommandBuffer cmds[kMaxFrames] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkFence fences[kMaxFrames] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  bool fence_pending[kMaxFrames] = {false, false};
  // Set when a swapchain rebuild failed: there are no images to draw into, so
  // Present() must return false without touching Vulkan at all.  Resize() (and
  // the caller's "reset" action) is what clears it.
  bool dead = false;
  VkSemaphore sem_acquire[kMaxFrames] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkSemaphore sem_render[kMaxFrames] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  uint32_t frame_slot = 0;

  // --- pipeline ---
  VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkShaderModule vert_shader = VK_NULL_HANDLE;
  VkShaderModule frag_shader = VK_NULL_HANDLE;
  VkBuffer vertex_buffer = VK_NULL_HANDLE;
  VkDeviceMemory vertex_memory = VK_NULL_HANDLE;
  void* vertex_map = nullptr;
  VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
  VkDescriptorPool dpool = VK_NULL_HANDLE;
  VkDescriptorSet dset = VK_NULL_HANDLE;

  // --- canvas texture ---
  VkImage tex = VK_NULL_HANDLE;
  VkDeviceMemory tex_memory = VK_NULL_HANDLE;
  VkImageView tex_view = VK_NULL_HANDLE;
  VkSampler sampler = VK_NULL_HANDLE;
  bool tex_linear = false;
  bool tex_host_visible = false;
  void* tex_map = nullptr;          // mapped linear image or staging buffer
  VkDeviceSize tex_row_pitch = 0;   // linear image row pitch
  std::vector<uint8_t> scaled_row_;   // scratch row for the scale-up in UploadCanvas
  VkDeviceSize staging_size = 0;
  VkBuffer staging = VK_NULL_HANDLE;
  VkDeviceMemory staging_memory = VK_NULL_HANDLE;
  VkImageLayout tex_layout = VK_IMAGE_LAYOUT_UNDEFINED;

  // --- state ---
  bool ready = false;
  bool visible = false;
  bool dirty = true;
  bool dirty_full = true;
  bool dirty_rect_valid = false;
  int dirty_x0 = 0;
  int dirty_y0 = 0;
  int dirty_x1 = 0;
  int dirty_y1 = 0;
  bool content_scissor = false;
  int scissor_x = 0;
  int scissor_y = 0;
  int scissor_w = 0;
  int scissor_h = 0;
  bool suboptimal = false;
  uint32_t acquire_timeouts = 0;
  int64_t last_recover_ns = 0;
  std::string dev_name;
  bool software = false;
  std::string err;

  void WaitPendingFences(uint64_t timeout_ns) {
    for (uint32_t i = 0; i < kMaxFrames; ++i) {
      if (fence_pending[i] && fences[i] != VK_NULL_HANDLE) {
        Vk().WaitForFences(device, 1, &fences[i], VK_TRUE, timeout_ns);
        fence_pending[i] = false;
      }
    }
  }

  static int64_t MonoNs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
  }

  // ---------------------------------------------------------------- helpers
  bool Fail(std::string* why, const std::string& msg) {
    err = msg;
    Log("%s", msg.c_str());
    if (why != nullptr) *why = msg;
    return false;
  }

  bool Check(VkResult r, const char* what, std::string* why) {
    if (r == VK_SUCCESS) return true;
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s failed (VkResult %d)", what,
                  static_cast<int>(r));
    return Fail(why, buf);
  }

  bool FailAfter(const char* stage, VkResult r, std::string* why) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s failed (VkResult %d)", stage,
                  static_cast<int>(r));
    return Fail(why, buf);
  }

  uint32_t FindMemoryType(uint32_t bits, VkMemoryPropertyFlags want) const {
    VkPhysicalDeviceMemoryProperties mp{};
    Vk().GetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
      if ((bits & (1u << i)) == 0) continue;
      if ((mp.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    return UINT32_MAX;
  }

  // Does this physical device have a queue family that can both draw and
  // present to our Wayland surface?
  bool FindQueueFamily(VkPhysicalDevice p, uint32_t* out) const {
    uint32_t count = 0;
    Vk().GetPhysicalDeviceQueueFamilyProperties(p, &count, nullptr);
    if (count == 0) return false;
    std::vector<VkQueueFamilyProperties> fams(count);
    Vk().GetPhysicalDeviceQueueFamilyProperties(p, &count, fams.data());
    bool have_wayland = Vk().GetPhysicalDeviceWaylandPresentationSupportKHR != nullptr;
    for (uint32_t i = 0; i < count; ++i) {
      if ((fams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0) continue;
      if (have_wayland &&
          Vk().GetPhysicalDeviceWaylandPresentationSupportKHR(p, i, display) == VK_FALSE) {
        continue;
      }
      VkBool32 supported = VK_FALSE;
      VkResult r = Vk().GetPhysicalDeviceSurfaceSupportKHR(p, i, surface_khr, &supported);
      if (r != VK_SUCCESS || supported == VK_FALSE) continue;
      *out = i;
      return true;
    }
    return false;
  }

  static std::string Lower(const std::string& s) {
    std::string out(s);
    for (char& c : out) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
  }

  static bool LooksSoftware(const char* name) {
    const std::string n = Lower(name != nullptr ? name : "");
    return n.find("llvmpipe") != std::string::npos ||
           n.find("lavapipe") != std::string::npos ||
           n.find("swiftshader") != std::string::npos ||
           n.find("softpipe") != std::string::npos;
  }

  // ------------------------------------------------------------ wayland bits
  bool SetupWayland(const OverlayVulkanDesc& desc, std::string* why) {
    display = desc.display;
    parent = desc.parent_surface;
    subcompositor = desc.subcompositor;
    if (display == nullptr) return Fail(why, "Init: null wl_display");
    if (parent == nullptr) return Fail(why, "Init: null parent wl_surface");
    if (subcompositor == nullptr) {
      return Fail(why, "Init: null wl_subcompositor (bind it from the registry "
                       "and pass it in OverlayVulkanDesc)");
    }

    compositor = desc.compositor;
    if (compositor == nullptr) {
      // A wl_surface can only be created by wl_compositor, which the caller
      // does not have to hand us; bind a second registry and take it from
      // there.  This is additive: an explicit desc.compositor always wins.
      struct Trampoline {
        wl_registry* reg;
        wl_compositor* compositor;
      } tp{nullptr, nullptr};
      tp.reg = wl_display_get_registry(display);
      if (tp.reg == nullptr) return Fail(why, "Init: wl_display_get_registry failed");
      static const wl_registry_listener kBinder = {
          // global
          [](void* data, wl_registry*, uint32_t name, const char* interface,
             uint32_t version) {
            auto* t = static_cast<Trampoline*>(data);
            if (t->compositor == nullptr &&
                std::strcmp(interface, wl_compositor_interface.name) == 0) {
              const uint32_t v = version < 4 ? version : 4;
              t->compositor = static_cast<wl_compositor*>(
                  wl_registry_bind(t->reg, name, &wl_compositor_interface, v));
            }
          },
          // global_remove
          [](void*, wl_registry*, uint32_t) {},
      };
      wl_registry_add_listener(tp.reg, &kBinder, &tp);
      if (wl_display_roundtrip(display) < 0) {
        wl_registry_destroy(tp.reg);
        return Fail(why, "Init: wl_display_roundtrip failed while binding wl_compositor");
      }
      wl_registry_destroy(tp.reg);
      compositor = tp.compositor;
      owns_compositor_binding = true;
      if (compositor == nullptr) {
        return Fail(why, "Init: compositor does not advertise wl_compositor");
      }
    }

    surface = wl_compositor_create_surface(compositor);
    if (surface == nullptr) return Fail(why, "Init: wl_compositor_create_surface failed");

    subsurface = wl_subcompositor_get_subsurface(subcompositor, surface, parent);
    if (subsurface == nullptr) {
      return Fail(why, "Init: wl_subcompositor_get_subsurface failed");
    }
    // Top-left of the parent's surface-local coordinates, and above the parent's
    // own content.  Both of these are cached by the compositor until the parent
    // commits -- which the game's own commit path does every frame -- so they
    // must not be followed by a commit of the parent from here.
    wl_subsurface_set_position(subsurface, 0, 0);
    wl_subsurface_place_above(subsurface, parent);
    // Desync: apply our own commits immediately instead of riding on the
    // parent's commit.  This is what lets the overlay appear without the game
    // rendering a frame, and it is the only thing the overlay surface ever
    // commits.
    wl_subsurface_set_desync(subsurface);
    // Keep pointer and touch input on the parent surface: the overlay is strictly
    // visual, while PanelConsumeInput() performs logical hit-testing.  Leaving
    // the subsurface input-opaque causes spurious wl_pointer.leave/enter events
    // and zeroes pointer coordinates whenever the menu opens or closes.
    wl_region* empty_input = wl_compositor_create_region(compositor);
    if (empty_input != nullptr) {
      wl_surface_set_input_region(surface, empty_input);
      wl_region_destroy(empty_input);
    }
    if (scale != 1 && wl_surface_get_version(surface) >= 3) {
      wl_surface_set_buffer_scale(surface, scale);
    }
    wl_display_flush(display);
    return true;
  }

  void TeardownWayland() {
    if (subsurface != nullptr) {
      wl_subsurface_destroy(subsurface);
      subsurface = nullptr;
    }
    if (surface != nullptr) {
      wl_surface_destroy(surface);
      surface = nullptr;
    }
    // Nothing to release for `parent`: the caller owns it.
    compositor = nullptr;          // never destroyed: it is the caller's object
    subcompositor = nullptr;
    display = nullptr;
    parent = nullptr;
  }

  // -------------------------------------------------------------- instance
  bool CreateInstance(std::string* why) {
    // Extensions must actually be advertised; enabling an absent one is an
    // error at vkCreateInstance time and would fail Init for no good reason.
    uint32_t ext_count = 0;
    if (Vk().EnumerateInstanceExtensionProperties == nullptr) {
      return Fail(why, "Init: vkEnumerateInstanceExtensionProperties unresolved");
    }
    if (Vk().EnumerateInstanceExtensionProperties(nullptr, &ext_count, nullptr) !=
        VK_SUCCESS) {
      return Fail(why, "Init: vkEnumerateInstanceExtensionProperties failed");
    }
    std::vector<VkExtensionProperties> exts(ext_count);
    if (Vk().EnumerateInstanceExtensionProperties(nullptr, &ext_count, exts.data()) !=
        VK_SUCCESS) {
      return Fail(why, "Init: vkEnumerateInstanceExtensionProperties failed (read)");
    }
    bool have_surface = false, have_wayland = false, have_debug = false;
    for (const VkExtensionProperties& e : exts) {
      if (std::strcmp(e.extensionName, VK_KHR_SURFACE_EXTENSION_NAME) == 0) have_surface = true;
      if (std::strcmp(e.extensionName, VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME) == 0)
        have_wayland = true;
      if (std::strcmp(e.extensionName, "VK_EXT_debug_utils") == 0) have_debug = true;
    }
    if (!have_surface || !have_wayland) {
      return Fail(why, have_surface
                          ? "Init: instance lacks VK_KHR_wayland_surface"
                          : "Init: instance lacks VK_KHR_surface");
    }

    const char* debug_env = std::getenv("PHX_VK_DEBUG");
    const bool want_debug =
        have_debug && debug_env != nullptr && debug_env[0] == '1' && debug_env[1] == '\0';

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "phigros-linux-overlay";
    app.applicationVersion = 1;
    app.pEngineName = "phx";
    app.engineVersion = 1;
    app.apiVersion = VK_API_VERSION_1_0;

    const char* extensions[3];
    uint32_t n = 0;
    extensions[n++] = VK_KHR_SURFACE_EXTENSION_NAME;
    extensions[n++] = VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME;
    if (want_debug) extensions[n++] = "VK_EXT_debug_utils";

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;
    ci.enabledExtensionCount = n;
    ci.ppEnabledExtensionNames = extensions;
    // No layers at all: validation is not installed on the target machine and
    // an unrequested layer would be a hard failure (VK_ERROR_LAYER_NOT_PRESENT).
    ci.enabledLayerCount = 0;
    ci.ppEnabledLayerNames = nullptr;

    VkResult r = Vk().CreateInstance(&ci, nullptr, &instance);
    if (r != VK_SUCCESS) return FailAfter("vkCreateInstance", r, why);

    // Instance-scoped entry points, now that the handle exists.  From here on
    // Vk() carries the surface factory, the physical-device queries and
    // vkCreateDevice.
    if (!ResolveInstanceFunctions(instance)) {
      return Fail(why, std::string("Init: ") + VulkanLastError());
    }
    if (Vk().CreateWaylandSurfaceKHR == nullptr) {
      return Fail(why, "Init: vkCreateWaylandSurfaceKHR unresolved");
    }

    if (want_debug) {
      CreateDebugMessenger = LoadProc<PFN_vkCreateDebugUtilsMessengerEXT>(
          Vk().GetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
      DestroyDebugMessenger = LoadProc<PFN_vkDestroyDebugUtilsMessengerEXT>(
          Vk().GetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
      if (CreateDebugMessenger != nullptr) {
        VkDebugUtilsMessengerCreateInfoEXT dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        dci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                              VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
        dci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        dci.pfnUserCallback = &Impl::DebugCallback;
        CreateDebugMessenger(instance, &dci, nullptr, &debug_messenger);
      }
    }
    return true;
  }

  static VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(
      VkDebugUtilsMessageSeverityFlagBitsEXT severity,
      VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data,
      void*) {
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
      Log("vk: %s", data != nullptr && data->pMessage != nullptr ? data->pMessage : "?");
    }
    return VK_FALSE;
  }

  // -------------------------------------------------------- physical device
  bool PickDevice(std::string* why) {
    VkWaylandSurfaceCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
    sci.display = display;
    sci.surface = surface;
    VkResult r = Vk().CreateWaylandSurfaceKHR(instance, &sci, nullptr, &surface_khr);
    if (r != VK_SUCCESS) return FailAfter("vkCreateWaylandSurfaceKHR", r, why);

    uint32_t count = 0;
    if (Vk().EnumeratePhysicalDevices == nullptr) {
      return Fail(why, "Init: vkEnumeratePhysicalDevices unresolved");
    }
    r = Vk().EnumeratePhysicalDevices(instance, &count, nullptr);
    if (r != VK_SUCCESS) return FailAfter("vkEnumeratePhysicalDevices", r, why);
    if (count == 0) return Fail(why, "Init: no Vulkan physical devices");
    std::vector<VkPhysicalDevice> devs(count);
    r = Vk().EnumeratePhysicalDevices(instance, &count, devs.data());
    if (r != VK_SUCCESS) return FailAfter("vkEnumeratePhysicalDevices", r, why);
    if (count == 0) return Fail(why, "Init: no Vulkan physical devices");

    VkPhysicalDevice soft_fallback = VK_NULL_HANDLE;
    uint32_t soft_family = 0;
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t family = 0;
      if (!FindQueueFamily(devs[i], &family)) continue;
      VkPhysicalDeviceProperties props{};
      Vk().GetPhysicalDeviceProperties(devs[i], &props);
      const bool soft = LooksSoftware(props.deviceName);
      if (!soft) {
        phys = devs[i];
        queue_family = family;
        break;
      }
      if (soft_fallback == VK_NULL_HANDLE) {
        soft_fallback = devs[i];
        soft_family = family;
      }
    }
    if (phys == VK_NULL_HANDLE) {
      // Only software devices are left; take one rather than failing, so a
      // machine with just lavapipe still gets an overlay.
      if (soft_fallback == VK_NULL_HANDLE) {
        return Fail(why, "Init: no physical device with a graphics queue that can "
                         "present to this Wayland surface");
      }
      phys = soft_fallback;
      queue_family = soft_family;
    }

    VkPhysicalDeviceProperties props{};
    Vk().GetPhysicalDeviceProperties(phys, &props);
    dev_name = props.deviceName;
    software = LooksSoftware(props.deviceName) ||
               props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    Log("device: %s (api %u.%u.%u, type %d, %s)", dev_name.c_str(),
        VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
        VK_API_VERSION_PATCH(props.apiVersion), static_cast<int>(props.deviceType),
        software ? "software" : "hardware");

    GetFormatProperties = LoadProc<PFN_vkGetPhysicalDeviceFormatProperties>(
        Vk().GetInstanceProcAddr(instance, "vkGetPhysicalDeviceFormatProperties"));
    return true;
  }

  bool CreateDevice(std::string* why) {
    // VK_KHR_swapchain must be offered; without it there is nothing to present.
    uint32_t count = 0;
    Vk().EnumerateDeviceExtensionProperties(phys, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> exts(count);
    if (count > 0) {
      const VkResult q = Vk().EnumerateDeviceExtensionProperties(phys, nullptr, &count,
                                                                exts.data());
      if (q != VK_SUCCESS) return FailAfter("vkEnumerateDeviceExtensionProperties", q, why);
    }
    bool have_swapchain = false;
    for (const VkExtensionProperties& e : exts) {
      if (std::strcmp(e.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) {
        have_swapchain = true;
      }
    }
    if (!have_swapchain) return Fail(why, "Init: device lacks VK_KHR_swapchain");

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;

    const char* exts_on[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = exts_on;
    dci.enabledLayerCount = 0;
    dci.pEnabledFeatures = nullptr;  // nothing beyond core 1.0 is needed

    VkResult r = Vk().CreateDevice(phys, &dci, nullptr, &device);
    if (r != VK_SUCCESS) return FailAfter("vkCreateDevice", r, why);
    if (!ResolveDeviceFunctions(device)) {
      return Fail(why, std::string("Init: ") + VulkanLastError());
    }
    Vk().GetDeviceQueue(device, queue_family, 0, &queue);
    if (queue == VK_NULL_HANDLE) return Fail(why, "Init: vkGetDeviceQueue returned null");

    GetImageSubresourceLayout = LoadProc<PFN_vkGetImageSubresourceLayout>(
        Vk().GetDeviceProcAddr(device, "vkGetImageSubresourceLayout"));
    return true;
  }

  // ------------------------------------------------------------- swapchain
  bool ChooseSurfaceFormat(VkFormat* format) {
    uint32_t count = 0;
    const VkResult q = Vk().GetPhysicalDeviceSurfaceFormatsKHR(phys, surface_khr,
                                                              &count, nullptr);
    if (q != VK_SUCCESS || count == 0) {
      // Logged rather than silently returning false: "no formats" is what a
      // lost surface looks like, and the caller needs to see which it was.
      Log("surface formats query: result=%d count=%u", static_cast<int>(q), count);
      return false;
    }
    std::vector<VkSurfaceFormatKHR> formats(count);
    const VkResult q2 = Vk().GetPhysicalDeviceSurfaceFormatsKHR(phys, surface_khr,
                                                               &count, formats.data());
    if (q2 != VK_SUCCESS) {
      Log("surface formats query (second call): result=%d", static_cast<int>(q2));
      return false;
    }

    // Preferred order: the two 8-bit UNORM formats, sRGB colour space.  The
    // canvas is already sRGB-encoded premultiplied RGBA, so an _SRGB swapchain
    // format would apply another transfer function on write -- UNORM is the
    // correct choice and the fragment shader does no conversion.
    const VkFormat want[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
    for (VkFormat f : want) {
      for (uint32_t i = 0; i < count; ++i) {
        if (formats[i].format == f &&
            formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
          *format = f;
          return true;
        }
      }
    }
    for (VkFormat f : want) {
      for (uint32_t i = 0; i < count; ++i) {
        if (formats[i].format == f) {
          *format = f;
          return true;
        }
      }
    }
    // Last resort: whatever the compositor offers first.
    *format = formats[0].format;
    return true;
  }

  VkCompositeAlphaFlagBitsKHR ChooseCompositeAlpha(
      const VkSurfaceCapabilitiesKHR& caps) const {
    // For an overlay the surface has to be *blended* with the game beneath it,
    // which is only possible with a premultiplied (or inherited) alpha mode.
    const VkCompositeAlphaFlagBitsKHR order[] = {
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
    };
    for (VkCompositeAlphaFlagBitsKHR f : order) {
      if ((caps.supportedCompositeAlpha & f) != 0) return f;
    }
    return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  }

  bool CreateSwapchain(std::string* why) {
    VkSurfaceCapabilitiesKHR caps{};
    VkResult r = Vk().GetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface_khr, &caps);
    if (r != VK_SUCCESS) return FailAfter("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", r, why);

    VkFormat format = VK_FORMAT_UNDEFINED;
    if (!ChooseSurfaceFormat(&format)) {
      return Fail(why, "no supported surface formats");
    }

    // Prefer the size the caller asked for.  A compositor that pins
    // currentExtent wins: presenting anything else would return
    // VK_ERROR_OUT_OF_DATE_KHR forever.
    VkExtent2D ext{static_cast<uint32_t>(buf_w), static_cast<uint32_t>(buf_h)};
    if (caps.currentExtent.width != UINT32_MAX && caps.currentExtent.width != 0 &&
        caps.currentExtent.height != 0) {
      ext = caps.currentExtent;
    }
    ext.width = std::max(caps.minImageExtent.width,
                         std::min(caps.maxImageExtent.width, ext.width));
    ext.height = std::max(caps.minImageExtent.height,
                          std::min(caps.maxImageExtent.height, ext.height));

    uint32_t image_count = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && image_count > caps.maxImageCount) {
      image_count = caps.maxImageCount;
    }

    VkSwapchainCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = surface_khr;
    sci.minImageCount = image_count;
    sci.imageFormat = format;
    sci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sci.imageExtent = ext;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = ChooseCompositeAlpha(caps);
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    if (Vk().GetPhysicalDeviceSurfacePresentModesKHR != nullptr) {
      uint32_t pm_count = 0;
      if (Vk().GetPhysicalDeviceSurfacePresentModesKHR(phys, surface_khr, &pm_count, nullptr) ==
              VK_SUCCESS &&
          pm_count > 0) {
        std::vector<VkPresentModeKHR> modes(pm_count);
        if (Vk().GetPhysicalDeviceSurfacePresentModesKHR(phys, surface_khr, &pm_count,
                                                         modes.data()) == VK_SUCCESS) {
          bool have_relaxed = false;
          for (VkPresentModeKHR m : modes) {
            if (m == VK_PRESENT_MODE_MAILBOX_KHR) {
              sci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
              break;
            }
            if (m == VK_PRESENT_MODE_FIFO_RELAXED_KHR) {
              have_relaxed = true;
            }
          }
          if (sci.presentMode != VK_PRESENT_MODE_MAILBOX_KHR && have_relaxed) {
            sci.presentMode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
          }
        }
      }
    }
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = swapchain;  // VK_NULL_HANDLE on the first create

    VkSwapchainKHR fresh = VK_NULL_HANDLE;
    r = Vk().CreateSwapchainKHR(device, &sci, nullptr, &fresh);
    if (r != VK_SUCCESS) return FailAfter("vkCreateSwapchainKHR", r, why);

    // Only now is it safe to drop the old one: if creation failed above we keep
    // presenting into the previous chain.
    if (swapchain != VK_NULL_HANDLE) Vk().DestroySwapchainKHR(device, swapchain, nullptr);
    swapchain = fresh;
    sc_format = format;
    extent = ext;

    uint32_t n = 0;
    r = Vk().GetSwapchainImagesKHR(device, swapchain, &n, nullptr);
    if (r != VK_SUCCESS) return FailAfter("vkGetSwapchainImagesKHR", r, why);
    if (n == 0) return Fail(why, "swapchain has no images");
    images.assign(n, VK_NULL_HANDLE);
    r = Vk().GetSwapchainImagesKHR(device, swapchain, &n, images.data());
    if (r != VK_SUCCESS) return FailAfter("vkGetSwapchainImagesKHR", r, why);
    images.resize(n);

    Log("swapchain: %ux%u, %u images, format %d, compositeAlpha 0x%x", ext.width,
        ext.height, n, static_cast<int>(format),
        static_cast<unsigned>(sci.compositeAlpha));

    // Image views.
    views.assign(images.size(), VK_NULL_HANDLE);
    for (size_t i = 0; i < images.size(); ++i) {
      VkImageViewCreateInfo vci{};
      vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
      vci.image = images[i];
      vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vci.format = sc_format;
      vci.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
      vci.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
      vci.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
      vci.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
      vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      vci.subresourceRange.levelCount = 1;
      vci.subresourceRange.layerCount = 1;
      r = Vk().CreateImageView(device, &vci, nullptr, &views[i]);
      if (r != VK_SUCCESS) return FailAfter("vkCreateImageView", r, why);
    }
    return true;
  }

  void DestroySwapchain() {
    for (VkFramebuffer fb : framebuffers) {
      if (fb != VK_NULL_HANDLE) Vk().DestroyFramebuffer(device, fb, nullptr);
    }
    framebuffers.clear();
    for (VkImageView v : views) {
      if (v != VK_NULL_HANDLE) Vk().DestroyImageView(device, v, nullptr);
    }
    views.clear();
    images.clear();
    if (swapchain != VK_NULL_HANDLE) {
      Vk().DestroySwapchainKHR(device, swapchain, nullptr);
      swapchain = VK_NULL_HANDLE;
    }
    extent = VkExtent2D{0, 0};
  }

  // ------------------------------------------------------ render pass etc.
  bool CreateRenderPass(std::string* why) {
    VkAttachmentDescription att{};
    att.format = sc_format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    // UNDEFINED as the initial layout discards whatever the image held: every
    // frame covers the whole attachment with the quad (over a transparent
    // clear), so nothing needs to survive from the previous frame.
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference ref{};
    ref.attachment = 0;
    ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;

    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rci{};
    rci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rci.attachmentCount = 1;
    rci.pAttachments = &att;
    rci.subpassCount = 1;
    rci.pSubpasses = &sub;
    rci.dependencyCount = 1;
    rci.pDependencies = &dep;
    VkResult r = Vk().CreateRenderPass(device, &rci, nullptr, &render_pass);
    return Check(r, "vkCreateRenderPass", why);
  }

  bool CreateFramebuffers(std::string* why) {
    framebuffers.assign(views.size(), VK_NULL_HANDLE);
    for (size_t i = 0; i < views.size(); ++i) {
      VkImageView attachments[] = {views[i]};
      VkFramebufferCreateInfo fci{};
      fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
      fci.renderPass = render_pass;
      fci.attachmentCount = 1;
      fci.pAttachments = attachments;
      fci.width = extent.width;
      fci.height = extent.height;
      fci.layers = 1;
      VkResult r = Vk().CreateFramebuffer(device, &fci, nullptr, &framebuffers[i]);
      if (r != VK_SUCCESS) return FailAfter("vkCreateFramebuffer", r, why);
    }
    return true;
  }

  bool CreatePipeline(std::string* why) {
    VkShaderModuleCreateInfo vsci{};
    vsci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    vsci.codeSize = sizeof(kVertSpirv);
    vsci.pCode = kVertSpirv;
    VkResult r = Vk().CreateShaderModule(device, &vsci, nullptr, &vert_shader);
    if (r != VK_SUCCESS) return FailAfter("vkCreateShaderModule(vert)", r, why);

    VkShaderModuleCreateInfo fsci = vsci;
    fsci.codeSize = sizeof(kFragSpirv);
    fsci.pCode = kFragSpirv;
    r = Vk().CreateShaderModule(device, &fsci, nullptr, &frag_shader);
    if (r != VK_SUCCESS) return FailAfter("vkCreateShaderModule(frag)", r, why);

    VkDescriptorSetLayoutBinding bind{};
    bind.binding = 0;
    bind.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bind.descriptorCount = 1;
    bind.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    VkDescriptorSetLayoutCreateInfo lci{};
    lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    lci.bindingCount = 1;
    lci.pBindings = &bind;
    r = Vk().CreateDescriptorSetLayout(device, &lci, nullptr, &dsl);
    if (r != VK_SUCCESS) return FailAfter("vkCreateDescriptorSetLayout", r, why);

    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &dsl;
    r = Vk().CreatePipelineLayout(device, &plci, nullptr, &pipeline_layout);
    if (r != VK_SUCCESS) return FailAfter("vkCreatePipelineLayout", r, why);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert_shader;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag_shader;
    stages[1].pName = "main";

    VkVertexInputBindingDescription vbind{};
    vbind.binding = 0;
    vbind.stride = sizeof(Vertex);
    vbind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription attrs[2]{};
    attrs[0].location = 0;
    attrs[0].binding = 0;
    attrs[0].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[0].offset = offsetof(Vertex, x);
    attrs[1].location = 1;
    attrs[1].binding = 0;
    attrs[1].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[1].offset = offsetof(Vertex, u);

    VkPipelineVertexInputStateCreateInfo vin{};
    vin.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vin.vertexBindingDescriptionCount = 1;
    vin.pVertexBindingDescriptions = &vbind;
    vin.vertexAttributeDescriptionCount = 2;
    vin.pVertexAttributeDescriptions = attrs;

    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rast{};
    rast.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rast.polygonMode = VK_POLYGON_MODE_FILL;
    rast.cullMode = VK_CULL_MODE_NONE;
    rast.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rast.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    // No blending: the quad covers every pixel and the canvas texel is already
    // premultiplied, so the value written *is* the surface content.
    VkPipelineColorBlendAttachmentState blend{};
    blend.blendEnable = VK_FALSE;
    blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                           VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &blend;

    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;

    VkGraphicsPipelineCreateInfo gpci{};
    gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vin;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vp;
    gpci.pRasterizationState = &rast;
    gpci.pMultisampleState = &ms;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &ds;
    gpci.layout = pipeline_layout;
    gpci.renderPass = render_pass;
    gpci.subpass = 0;
    r = Vk().CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &pipeline);
    return Check(r, "vkCreateGraphicsPipelines", why);
  }

  bool CreateVertexBuffer(std::string* why) {
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = kVertexBufferSize;
    bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult r = Vk().CreateBuffer(device, &bci, nullptr, &vertex_buffer);
    if (r != VK_SUCCESS) return FailAfter("vkCreateBuffer(vertex)", r, why);

    VkMemoryRequirements req{};
    Vk().GetBufferMemoryRequirements(device, vertex_buffer, &req);
    const uint32_t type = FindMemoryType(
        req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type == UINT32_MAX) {
      return Fail(why, "Init: no host-visible coherent memory for the vertex buffer");
    }
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    r = Vk().AllocateMemory(device, &mai, nullptr, &vertex_memory);
    if (r != VK_SUCCESS) return FailAfter("vkAllocateMemory(vertex)", r, why);
    r = Vk().BindBufferMemory(device, vertex_buffer, vertex_memory, 0);
    if (r != VK_SUCCESS) return FailAfter("vkBindBufferMemory(vertex)", r, why);
    r = Vk().MapMemory(device, vertex_memory, 0, VK_WHOLE_SIZE, 0, &vertex_map);
    if (r != VK_SUCCESS) return FailAfter("vkMapMemory(vertex)", r, why);
    WriteVertices();
    return true;
  }

  bool CreateDescriptorPool(std::string* why) {
    VkDescriptorPoolSize size{};
    size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    size.descriptorCount = 1;
    VkDescriptorPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pci.maxSets = 1;
    pci.poolSizeCount = 1;
    pci.pPoolSizes = &size;
    VkResult r = Vk().CreateDescriptorPool(device, &pci, nullptr, &dpool);
    if (r != VK_SUCCESS) return FailAfter("vkCreateDescriptorPool", r, why);

    VkDescriptorSetAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = dpool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &dsl;
    r = Vk().AllocateDescriptorSets(device, &ai, &dset);
    return Check(r, "vkAllocateDescriptorSets", why);
  }

  bool CreateSampler(std::string* why) {
    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    // 1:1 mapping with the extent, so NEAREST is exact and needs no
    // VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT support check.
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    VkResult r = Vk().CreateSampler(device, &sci, nullptr, &sampler);
    return Check(r, "vkCreateSampler", why);
  }

  // ---------------------------------------------------------- canvas texture
  void DestroyTexture() {
    if (tex_view != VK_NULL_HANDLE) {
      Vk().DestroyImageView(device, tex_view, nullptr);
      tex_view = VK_NULL_HANDLE;
    }
    if (tex_map != nullptr) {
      Vk().UnmapMemory(device, tex_linear ? tex_memory : staging_memory);
      tex_map = nullptr;
    }
    if (tex != VK_NULL_HANDLE) {
      Vk().DestroyImage(device, tex, nullptr);
      tex = VK_NULL_HANDLE;
    }
    if (tex_memory != VK_NULL_HANDLE) {
      Vk().FreeMemory(device, tex_memory, nullptr);
      tex_memory = VK_NULL_HANDLE;
    }
    if (staging != VK_NULL_HANDLE) {
      Vk().DestroyBuffer(device, staging, nullptr);
      staging = VK_NULL_HANDLE;
    }
    if (staging_memory != VK_NULL_HANDLE) {
      Vk().FreeMemory(device, staging_memory, nullptr);
      staging_memory = VK_NULL_HANDLE;
    }
    staging_size = 0;
    tex_row_pitch = 0;
    tex_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    dirty = true;
  }

  bool CreateTexture(int w, int h, std::string* why) {
    DestroyTexture();
    VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;

    // Linear tiling lets Present() upload with a plain memcpy, which is by far
    // the cheapest path on a CPU rasteriser (and on most IGP memory too).  It
    // is only legal when the implementation says the format is samplable in
    // linear tiling; otherwise the image must be OPTIMAL and the upload goes
    // through a staging buffer + vkCmdCopyBufferToImage.
    bool linear = false;
    if (GetFormatProperties != nullptr && GetImageSubresourceLayout != nullptr) {
      VkFormatProperties fp{};
      GetFormatProperties(phys, format, &fp);
      linear = (fp.linearTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    }

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent.width = static_cast<uint32_t>(w);
    ici.extent.height = static_cast<uint32_t>(h);
    ici.extent.depth = 1;
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = linear ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = Vk().CreateImage(device, &ici, nullptr, &tex);
    if (r != VK_SUCCESS) return FailAfter("vkCreateImage(canvas)", r, why);

    VkMemoryRequirements req{};
    Vk().GetImageMemoryRequirements(device, tex, &req);
    const uint32_t type = FindMemoryType(
        req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;

    if (type == UINT32_MAX) {
      // No directly writable coherent memory: fall back to OPTIMAL + staging.
      if (linear) {
        Vk().DestroyImage(device, tex, nullptr);
        tex = VK_NULL_HANDLE;
        linear = false;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        r = Vk().CreateImage(device, &ici, nullptr, &tex);
        if (r != VK_SUCCESS) return FailAfter("vkCreateImage(canvas)", r, why);
        Vk().GetImageMemoryRequirements(device, tex, &req);
        mai.allocationSize = req.size;
      }
    }

    const uint32_t picked =
        type != UINT32_MAX ? type
                           : FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (picked == UINT32_MAX) {
      return Fail(why, "Init: no usable memory type for the canvas texture");
    }
    mai.memoryTypeIndex = picked;
    r = Vk().AllocateMemory(device, &mai, nullptr, &tex_memory);
    if (r != VK_SUCCESS) return FailAfter("vkAllocateMemory(canvas)", r, why);
    r = Vk().BindImageMemory(device, tex, tex_memory, 0);
    if (r != VK_SUCCESS) return FailAfter("vkBindImageMemory(canvas)", r, why);

    if (linear) {
      VkImageSubresource sub{};
      sub.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      sub.mipLevel = 0;
      sub.arrayLayer = 0;
      VkSubresourceLayout layout{};
      GetImageSubresourceLayout(device, tex, &sub, &layout);
      tex_row_pitch = layout.rowPitch;
      tex_host_visible = true;
      r = Vk().MapMemory(device, tex_memory, 0, VK_WHOLE_SIZE, 0, &tex_map);
      if (r != VK_SUCCESS) return FailAfter("vkMapMemory(canvas)", r, why);
    } else {
      // Staging buffer: one extra copy, but it works everywhere.
      const VkDeviceSize bytes =
          static_cast<VkDeviceSize>(w) * static_cast<VkDeviceSize>(h) * 4u;
      VkBufferCreateInfo bci{};
      bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
      bci.size = bytes;
      bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
      bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      r = Vk().CreateBuffer(device, &bci, nullptr, &staging);
      if (r != VK_SUCCESS) return FailAfter("vkCreateBuffer(staging)", r, why);
      VkMemoryRequirements breq{};
      Vk().GetBufferMemoryRequirements(device, staging, &breq);
      const uint32_t btype = FindMemoryType(
          breq.memoryTypeBits,
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      if (btype == UINT32_MAX) {
        return Fail(why, "Init: no host-visible coherent memory for the staging buffer");
      }
      VkMemoryAllocateInfo smai{};
      smai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
      smai.allocationSize = breq.size;
      smai.memoryTypeIndex = btype;
      r = Vk().AllocateMemory(device, &smai, nullptr, &staging_memory);
      if (r != VK_SUCCESS) return FailAfter("vkAllocateMemory(staging)", r, why);
      r = Vk().BindBufferMemory(device, staging, staging_memory, 0);
      if (r != VK_SUCCESS) return FailAfter("vkBindBufferMemory(staging)", r, why);
      r = Vk().MapMemory(device, staging_memory, 0, VK_WHOLE_SIZE, 0, &tex_map);
      if (r != VK_SUCCESS) return FailAfter("vkMapMemory(staging)", r, why);
      staging_size = bytes;
    }

    VkImageViewCreateInfo vci{};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = tex;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = format;
    vci.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
    vci.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
    vci.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
    vci.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
    vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vci.subresourceRange.levelCount = 1;
    vci.subresourceRange.layerCount = 1;
    r = Vk().CreateImageView(device, &vci, nullptr, &tex_view);
    if (r != VK_SUCCESS) return FailAfter("vkCreateImageView(canvas)", r, why);

    tex_linear = linear;
    tex_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    dirty = true;
    dirty_full = true;
    dirty_rect_valid = false;

    // Point the descriptor at the (possibly new) view/sampler pair.  Sampler
    // objects survive texture recreation, so this is only a view swap.
    VkDescriptorImageInfo dii{};
    dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    dii.imageView = tex_view;
    dii.sampler = sampler;
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = dset;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &dii;
    Vk().UpdateDescriptorSets(device, 1, &write, 0, nullptr);

    Log("canvas texture: %dx%d, %s tiling, %s upload", w, h,
        tex_linear ? "linear" : "optimal", tex_linear ? "host memcpy" : "staging");
    return true;
  }

  // ------------------------------------------------------------- upload/draw
  // Copies `pixels` into the texture and records whatever commands that needs.
  // Called only from Present(), with the frame command buffer already open.
  bool UploadCanvas(const uint8_t* pixels, int src_w, int src_h, VkCommandBuffer cmd_buf) {
    const int w = buf_w;
    const int h = buf_h;
    if (pixels == nullptr || w <= 0 || h <= 0 || src_w <= 0 || src_h <= 0) {
      return false;
    }
    const bool native_1to1 = (src_w == w && src_h == h);
    const size_t src_row_bytes = static_cast<size_t>(src_w) * 4u;
    const size_t dst_row_bytes = static_cast<size_t>(w) * 4u;
    const bool do_partial = !dirty_full && dirty_rect_valid && native_1to1 &&
                            tex_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    int px0 = 0, py0 = 0, px1 = w, py1 = h;
    if (do_partial) {
      px0 = std::max(0, std::min(dirty_x0, w));
      py0 = std::max(0, std::min(dirty_y0, h));
      px1 = std::max(px0, std::min(dirty_x1, w));
      py1 = std::max(py0, std::min(dirty_y1, h));
      if (px0 >= px1 || py0 >= py1) return true;
    }

    auto copy_scaled_or_direct = [&](uint8_t* dst, size_t dst_pitch) {
      if (native_1to1) {
        if (do_partial) {
          const size_t span_off = static_cast<size_t>(px0) * 4u;
          const size_t span_bytes = static_cast<size_t>(px1 - px0) * 4u;
          for (int y = py0; y < py1; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * dst_pitch + span_off,
                        pixels + static_cast<size_t>(y) * src_row_bytes + span_off, span_bytes);
          }
        } else if (dst_pitch == dst_row_bytes) {
          std::memcpy(dst, pixels, dst_row_bytes * static_cast<size_t>(h));
        } else {
          for (int y = 0; y < h; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * dst_pitch,
                        pixels + static_cast<size_t>(y) * src_row_bytes, dst_row_bytes);
          }
        }
        return;
      }
      const int sx = w / src_w > 0 ? w / src_w : 1;
      const int sy = h / src_h > 0 ? h / src_h : 1;
      scaled_row_.resize(dst_row_bytes);
      uint8_t* scaled = scaled_row_.data();
      int cached_src_y = -1;
      for (int y = 0; y < h; ++y) {
        const int src_y = std::min(y / sy, src_h - 1);
        if (src_y != cached_src_y) {
          const uint8_t* src = pixels + static_cast<size_t>(src_y) * src_row_bytes;
          if (sx == 1) {
            std::memcpy(scaled, src, src_row_bytes);
          } else {
            for (int x = 0; x < w; ++x) {
              const int sxp = std::min(x / sx, src_w - 1);
              std::memcpy(scaled + static_cast<size_t>(x) * 4u,
                          src + static_cast<size_t>(sxp) * 4u, 4u);
            }
          }
          cached_src_y = src_y;
        }
        std::memcpy(dst + static_cast<size_t>(y) * dst_pitch, scaled, dst_row_bytes);
      }
    };

    if (tex_linear) {
      if (tex_map == nullptr) return false;
      auto* dst = static_cast<uint8_t*>(tex_map);
      if (tex_row_pitch < dst_row_bytes) return false;
      copy_scaled_or_direct(dst, static_cast<size_t>(tex_row_pitch));
      VkImageMemoryBarrier ib{};
      ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      ib.oldLayout = tex_layout;
      ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      ib.image = tex;
      ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      ib.subresourceRange.levelCount = 1;
      ib.subresourceRange.layerCount = 1;
      ib.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
      ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      Vk().CmdPipelineBarrier(cmd_buf, VK_PIPELINE_STAGE_HOST_BIT,
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                              nullptr, 1, &ib);
      tex_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      return true;
    }

    // Staging path.
    if (tex_map == nullptr || staging == VK_NULL_HANDLE) return false;
    const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    if (bytes > staging_size) return false;
    copy_scaled_or_direct(static_cast<uint8_t*>(tex_map), dst_row_bytes);

    VkImageMemoryBarrier to_dst{};
    to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_dst.oldLayout = tex_layout;
    to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.image = tex;
    to_dst.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    to_dst.subresourceRange.levelCount = 1;
    to_dst.subresourceRange.layerCount = 1;
    to_dst.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
    to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    Vk().CmdPipelineBarrier(cmd_buf, VK_PIPELINE_STAGE_HOST_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                            &to_dst);

    VkBufferImageCopy region{};
    region.bufferOffset = do_partial ? static_cast<VkDeviceSize>(py0) * dst_row_bytes : 0;
    region.bufferRowLength = 0;   // tightly packed: w*4 bytes per row
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageOffset = VkOffset3D{0, do_partial ? py0 : 0, 0};
    region.imageExtent = VkExtent3D{
        static_cast<uint32_t>(w), static_cast<uint32_t>(do_partial ? (py1 - py0) : h), 1};
    Vk().CmdCopyBufferToImage(cmd_buf, staging, tex,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    VkImageMemoryBarrier to_read{};
    to_read.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_read.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    to_read.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_read.image = tex;
    to_read.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    to_read.subresourceRange.levelCount = 1;
    to_read.subresourceRange.layerCount = 1;
    to_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    Vk().CmdPipelineBarrier(cmd_buf, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                            nullptr, 1, &to_read);
    tex_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return true;
  }

  void WriteVertices() {
    if (vertex_map == nullptr) return;
    // Two triangles covering the whole canvas.
    //
    // Vulkan's NDC has y pointing DOWN the screen, so clip y = -1 is the TOP row
    // of the framebuffer and y = +1 is the bottom.  The canvas is uploaded top
    // row first (v = 0), so the top of the clip space must sample v = 0 and the
    // bottom v = 1.  Getting this backwards renders the panel upside down.
    const Vertex verts[6] = {
        {-1.0f, -1.0f, 0.0f, 0.0f},
        {1.0f, -1.0f, 1.0f, 0.0f},
        {1.0f, 1.0f, 1.0f, 1.0f},
        {-1.0f, -1.0f, 0.0f, 0.0f},
        {1.0f, 1.0f, 1.0f, 1.0f},
        {-1.0f, 1.0f, 0.0f, 1.0f},
    };
    std::memcpy(vertex_map, verts, sizeof(verts));
  }

  bool RecordDraw(VkCommandBuffer cmd_buf, uint32_t image_index) {
    if (image_index >= framebuffers.size() ||
        framebuffers[image_index] == VK_NULL_HANDLE) {
      Log("draw: image index %u has no framebuffer (%zu present)", image_index,
          framebuffers.size());
      return false;
    }
    VkClearValue clear{};
    clear.color = VkClearColorValue{{0.0f, 0.0f, 0.0f, 0.0f}};

    VkRenderPassBeginInfo rpbi{};
    rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass = render_pass;
    rpbi.framebuffer = framebuffers[image_index];
    rpbi.renderArea.offset = VkOffset2D{0, 0};
    rpbi.renderArea.extent = extent;
    rpbi.clearValueCount = 1;
    rpbi.pClearValues = &clear;
    Vk().CmdBeginRenderPass(cmd_buf, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport viewport{};
    viewport.x = 0.0f;
    viewport.y = 0.0f;
    viewport.width = static_cast<float>(extent.width);
    viewport.height = static_cast<float>(extent.height);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    Vk().CmdSetViewport(cmd_buf, 0, 1, &viewport);

    VkRect2D scissor{};
    if (content_scissor && scissor_w > 0 && scissor_h > 0) {
      const int32_t sx0 = std::max<int32_t>(0, std::min<int32_t>(scissor_x, static_cast<int32_t>(extent.width)));
      const int32_t sy0 = std::max<int32_t>(0, std::min<int32_t>(scissor_y, static_cast<int32_t>(extent.height)));
      const int32_t sx1 = std::max<int32_t>(sx0, std::min<int32_t>(scissor_x + scissor_w, static_cast<int32_t>(extent.width)));
      const int32_t sy1 = std::max<int32_t>(sy0, std::min<int32_t>(scissor_y + scissor_h, static_cast<int32_t>(extent.height)));
      scissor.offset = VkOffset2D{sx0, sy0};
      scissor.extent = VkExtent2D{static_cast<uint32_t>(sx1 - sx0), static_cast<uint32_t>(sy1 - sy0)};
    } else {
      scissor.offset = VkOffset2D{0, 0};
      scissor.extent = extent;
    }
    Vk().CmdSetScissor(cmd_buf, 0, 1, &scissor);

    Vk().CmdBindPipeline(cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    VkDeviceSize offset = 0;
    Vk().CmdBindVertexBuffers(cmd_buf, 0, 1, &vertex_buffer, &offset);
    Vk().CmdBindDescriptorSets(cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0,
                               1, &dset, 0, nullptr);
    Vk().CmdDraw(cmd_buf, 6, 1, 0, 0);

    Vk().CmdEndRenderPass(cmd_buf);
    return true;
  }

  // ------------------------------------------------------------ swapchain re
  bool RecreateSwapchain(std::string* why) {
    // The old swapchain's images may still be in use by a submitted frame, so
    // any pending fence has to be retired before the images are dropped.  This
    // is the one place that blocks, and only for a frame that was already
    // submitted.
    WaitPendingFences(UINT64_MAX);
    DestroySwapchain();
    if (render_pass != VK_NULL_HANDLE) {
      Vk().DestroyRenderPass(device, render_pass, nullptr);
      render_pass = VK_NULL_HANDLE;
    }
    if (pipeline != VK_NULL_HANDLE) {
      Vk().DestroyPipeline(device, pipeline, nullptr);
      pipeline = VK_NULL_HANDLE;
    }
    if (buf_w <= 0 || buf_h <= 0) return Fail(why, "Resize: invalid size");
    suboptimal = false;
    if (!CreateSwapchain(why)) return false;
    if (!CreateRenderPass(why)) return false;
    if (!CreateFramebuffers(why)) return false;
    if (!CreatePipeline(why)) return false;
    return true;
  }

  bool RecreateSurfaceAndSwapchain(std::string* why) {
    WaitPendingFences(200000000ULL);
    if (Vk().DeviceWaitIdle != nullptr && device != VK_NULL_HANDLE) {
      Vk().DeviceWaitIdle(device);
    }
    DestroySwapchain();
    if (surface_khr != VK_NULL_HANDLE && Vk().DestroySurfaceKHR != nullptr) {
      Vk().DestroySurfaceKHR(instance, surface_khr, nullptr);
      surface_khr = VK_NULL_HANDLE;
    }
    VkWaylandSurfaceCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
    sci.display = display;
    sci.surface = surface;
    VkResult r = Vk().CreateWaylandSurfaceKHR(instance, &sci, nullptr, &surface_khr);
    if (r != VK_SUCCESS) return FailAfter("vkCreateWaylandSurfaceKHR(recover)", r, why);
    return RecreateSwapchain(why);
  }

  // ---------------------------------------------------------------- lifecycle
  bool Init(const OverlayVulkanDesc& desc, std::string* why) {
    std::lock_guard<std::mutex> lock(mu);
    if (ready) return true;  // already up; Init is idempotent
    err.clear();

    if (desc.width <= 0 || desc.height <= 0 || desc.width > kMaxCanvasDim ||
        desc.height > kMaxCanvasDim) {
      return Fail(why, "Init: invalid overlay size");
    }
    width = desc.width;
    height = desc.height;
    scale = desc.scale > 0 ? desc.scale : 1;
    buf_w = width * scale;
    buf_h = height * scale;

    // 1. The loader.  A machine with no libvulkan must simply get no overlay.
    if (!LoadVulkan(why)) {
      if (why != nullptr && why->empty()) *why = "Init: no Vulkan loader";
      return false;
    }

    // 2. Wayland objects first: the VkSurfaceKHR needs the wl_surface, and the
    //    physical-device choice needs the surface.
    if (!SetupWayland(desc, why)) {
      TeardownWayland();
      return false;
    }

    // 3. Instance, surface, device.
    if (!CreateInstance(why)) {
      TeardownWayland();
      TeardownVulkan();
      return false;
    }
    if (!PickDevice(why)) {
      TeardownWayland();
      TeardownVulkan();
      return false;
    }
    if (!CreateDevice(why)) {
      TeardownWayland();
      TeardownVulkan();
      return false;
    }

    // 4. Swapchain and everything that depends on its format/size.
    if (!CreateSwapchain(why)) {
      TeardownWayland();
      TeardownVulkan();
      return false;
    }
    if (!CreateRenderPass(why) || !CreateFramebuffers(why) || !CreateSampler(why) ||
        !CreatePipeline(why) || !CreateVertexBuffer(why) || !CreateDescriptorPool(why) ||
        !CreateTexture(buf_w, buf_h, why)) {
      TeardownWayland();
      TeardownVulkan();
      return false;
    }

    // 5. Per-frame synchronisation: two frames in flight so GPU scanout of frame N
    //    never stalls recording/presenting frame N+1 at 60 FPS.
    {
      VkCommandPoolCreateInfo pci{};
      pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
      pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
      pci.queueFamilyIndex = queue_family;
      VkResult r = Vk().CreateCommandPool(device, &pci, nullptr, &cmd_pool);
      if (r != VK_SUCCESS) {
        TeardownWayland();
        TeardownVulkan();
        return FailAfter("vkCreateCommandPool", r, why);
      }
      VkCommandBufferAllocateInfo ai{};
      ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
      ai.commandPool = cmd_pool;
      ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      ai.commandBufferCount = kMaxFrames;
      r = Vk().AllocateCommandBuffers(device, &ai, cmds);
      if (r != VK_SUCCESS) {
        TeardownWayland();
        TeardownVulkan();
        return FailAfter("vkAllocateCommandBuffers", r, why);
      }

      VkFenceCreateInfo fci{};
      fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
      // Created signalled so the very first Present() does not skip.
      fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
      VkSemaphoreCreateInfo sci{};
      sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
      for (uint32_t i = 0; i < kMaxFrames; ++i) {
        r = Vk().CreateFence(device, &fci, nullptr, &fences[i]);
        if (r != VK_SUCCESS) {
          TeardownWayland();
          TeardownVulkan();
          return FailAfter("vkCreateFence", r, why);
        }
        fence_pending[i] = false;
        r = Vk().CreateSemaphore(device, &sci, nullptr, &sem_acquire[i]);
        if (r != VK_SUCCESS) {
          TeardownWayland();
          TeardownVulkan();
          return FailAfter("vkCreateSemaphore(acquire)", r, why);
        }
        r = Vk().CreateSemaphore(device, &sci, nullptr, &sem_render[i]);
        if (r != VK_SUCCESS) {
          TeardownWayland();
          TeardownVulkan();
          return FailAfter("vkCreateSemaphore(render)", r, why);
        }
      }
      frame_slot = 0;
    }

    dirty = true;
    dirty_full = true;
    dirty_rect_valid = false;
    visible = false;
    ready = true;
    Log("ready (%dx%d logical, %dx%d buffer, scale %d); surface created, "
        "call SetVisible(true) to map it",
        width, height, buf_w, buf_h, scale);
    return true;
  }

  void TeardownVulkan() {
    if (device != VK_NULL_HANDLE) {
      // Everything below is only valid while the device lives; vkDeviceWaitIdle
      // first so the GPU is not still reading an object we are about to free.
      if (Vk().DeviceWaitIdle != nullptr) Vk().DeviceWaitIdle(device);

      for (uint32_t i = 0; i < kMaxFrames; ++i) {
        if (sem_render[i] != VK_NULL_HANDLE) {
          Vk().DestroySemaphore(device, sem_render[i], nullptr);
          sem_render[i] = VK_NULL_HANDLE;
        }
        if (sem_acquire[i] != VK_NULL_HANDLE) {
          Vk().DestroySemaphore(device, sem_acquire[i], nullptr);
          sem_acquire[i] = VK_NULL_HANDLE;
        }
        if (fences[i] != VK_NULL_HANDLE) {
          Vk().DestroyFence(device, fences[i], nullptr);
          fences[i] = VK_NULL_HANDLE;
        }
        fence_pending[i] = false;
        cmds[i] = VK_NULL_HANDLE;
      }
      if (cmd_pool != VK_NULL_HANDLE) {
        // Frees the command buffers allocated from it too.
        Vk().DestroyCommandPool(device, cmd_pool, nullptr);
        cmd_pool = VK_NULL_HANDLE;
      }

      DestroyTexture();
      if (sampler != VK_NULL_HANDLE) {
        Vk().DestroySampler(device, sampler, nullptr);
        sampler = VK_NULL_HANDLE;
      }
      if (dpool != VK_NULL_HANDLE) {
        Vk().DestroyDescriptorPool(device, dpool, nullptr);
        dpool = VK_NULL_HANDLE;
        dset = VK_NULL_HANDLE;
      }
      if (dsl != VK_NULL_HANDLE) {
        Vk().DestroyDescriptorSetLayout(device, dsl, nullptr);
        dsl = VK_NULL_HANDLE;
      }
      if (pipeline != VK_NULL_HANDLE) {
        Vk().DestroyPipeline(device, pipeline, nullptr);
        pipeline = VK_NULL_HANDLE;
      }
      if (pipeline_layout != VK_NULL_HANDLE) {
        Vk().DestroyPipelineLayout(device, pipeline_layout, nullptr);
        pipeline_layout = VK_NULL_HANDLE;
      }
      if (vert_shader != VK_NULL_HANDLE) {
        Vk().DestroyShaderModule(device, vert_shader, nullptr);
        vert_shader = VK_NULL_HANDLE;
      }
      if (frag_shader != VK_NULL_HANDLE) {
        Vk().DestroyShaderModule(device, frag_shader, nullptr);
        frag_shader = VK_NULL_HANDLE;
      }
      if (vertex_map != nullptr) {
        Vk().UnmapMemory(device, vertex_memory);
        vertex_map = nullptr;
      }
      if (vertex_buffer != VK_NULL_HANDLE) {
        Vk().DestroyBuffer(device, vertex_buffer, nullptr);
        vertex_buffer = VK_NULL_HANDLE;
      }
      if (vertex_memory != VK_NULL_HANDLE) {
        Vk().FreeMemory(device, vertex_memory, nullptr);
        vertex_memory = VK_NULL_HANDLE;
      }
      DestroySwapchain();
      if (render_pass != VK_NULL_HANDLE) {
        Vk().DestroyRenderPass(device, render_pass, nullptr);
        render_pass = VK_NULL_HANDLE;
      }
      Vk().DestroyDevice(device, nullptr);
      device = VK_NULL_HANDLE;
      queue = VK_NULL_HANDLE;
    }
    if (surface_khr != VK_NULL_HANDLE) {
      if (Vk().DestroySurfaceKHR != nullptr) {
        Vk().DestroySurfaceKHR(instance, surface_khr, nullptr);
      }
      surface_khr = VK_NULL_HANDLE;
    }
    if (debug_messenger != VK_NULL_HANDLE && DestroyDebugMessenger != nullptr) {
      DestroyDebugMessenger(instance, debug_messenger, nullptr);
      debug_messenger = VK_NULL_HANDLE;
    }
    if (instance != VK_NULL_HANDLE) {
      if (Vk().DestroyInstance != nullptr) Vk().DestroyInstance(instance, nullptr);
      instance = VK_NULL_HANDLE;
    }
    phys = VK_NULL_HANDLE;
    ready = false;
  }

};

// ===========================================================================
// OverlayVulkan -- thin forwarders
// ===========================================================================
OverlayVulkan::OverlayVulkan() : impl_(new Impl()) {}

OverlayVulkan::~OverlayVulkan() {
  Shutdown();
  delete impl_;
  impl_ = nullptr;
}

bool OverlayVulkan::Init(const OverlayVulkanDesc& desc, std::string* why) {
  return impl_->Init(desc, why);
}

bool OverlayVulkan::Present(const uint8_t* pixels, int width, int height) {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  if (!d.ready) return false;
  if (pixels == nullptr) return false;
  const bool is_buf_size = (width == d.buf_w && height == d.buf_h);
  const bool is_log_size = (width == d.width && height == d.height);
  if (!is_buf_size && !is_log_size) {
    d.err = "Present: canvas size does not match the overlay size";
    return false;
  }
  if (!d.visible) return false;
  if (d.dead || d.swapchain == VK_NULL_HANDLE || d.framebuffers.empty()) {
    const int64_t now = Impl::MonoNs();
    if (d.last_recover_ns != 0 && (now - d.last_recover_ns) < 100000000LL) {
      return false;
    }
    d.last_recover_ns = now;
    std::string why;
    if (!d.RecreateSwapchain(&why)) {
      d.dead = true;
      d.err = "Present: swapchain rebuild failed: " + why;
      Log("swapchain rebuild failed: %s", why.c_str());
      return false;
    }
    d.dead = false;
    d.dirty = true;
    d.dirty_full = true;
    d.dirty_rect_valid = false;
  }

  const uint32_t slot = d.frame_slot;
  const uint32_t prev_slot = 1u - slot;

  // Retire this slot's prior frame before touching its command buffer/semaphores.
  if (d.fence_pending[slot]) {
    VkResult r = Vk().WaitForFences(d.device, 1, &d.fences[slot], VK_TRUE, 12000000ULL);
    if (r == VK_TIMEOUT) return false;
    if (r != VK_SUCCESS) {
      d.err = "Present: vkWaitForFences failed";
      return false;
    }
    d.fence_pending[slot] = false;
  }

  // If the texture will be re-uploaded, ensure the previous slot finished reading it
  // BEFORE AcquireNextImageKHR so we never orphan an acquired swapchain image.
  if (d.dirty && d.fence_pending[prev_slot]) {
    VkResult r = Vk().WaitForFences(d.device, 1, &d.fences[prev_slot], VK_TRUE, 12000000ULL);
    if (r == VK_TIMEOUT) return false;
    if (r != VK_SUCCESS) {
      d.err = "Present: vkWaitForFences(prev) failed";
      return false;
    }
    d.fence_pending[prev_slot] = false;
  }

  uint32_t image_index = 0;
  VkResult r = Vk().AcquireNextImageKHR(d.device, d.swapchain, 12000000ULL,
                                        d.sem_acquire[slot], VK_NULL_HANDLE, &image_index);
  if (r == VK_ERROR_OUT_OF_DATE_KHR) {
    d.acquire_timeouts = 0;
    Log("acquire: VK_ERROR_OUT_OF_DATE_KHR, rebuilding the swapchain");
    std::string why;
    if (!d.RecreateSwapchain(&why)) {
      d.dead = true;
      d.err = "Present: swapchain rebuild failed: " + why;
      Log("swapchain rebuild failed: %s", why.c_str());
    } else {
      d.dirty = true;
      d.dirty_full = true;
    }
    return false;
  }
  if (r == VK_ERROR_SURFACE_LOST_KHR) {
    d.acquire_timeouts = 0;
    Log("acquire: VK_ERROR_SURFACE_LOST_KHR, recreating surface and swapchain");
    std::string why;
    if (!d.RecreateSurfaceAndSwapchain(&why)) {
      d.dead = true;
      d.err = "Present: surface rebuild failed: " + why;
      Log("surface rebuild failed: %s", why.c_str());
    } else {
      d.dirty = true;
      d.dirty_full = true;
    }
    return false;
  }
  if (r == VK_TIMEOUT) {
    ++d.acquire_timeouts;
    if (d.acquire_timeouts >= 120) {
      d.acquire_timeouts = 0;
      Log("acquire: repeated VK_TIMEOUT, rebuilding swapchain");
      std::string why;
      if (!d.RecreateSwapchain(&why)) {
        d.dead = true;
        d.err = "Present: swapchain rebuild failed: " + why;
      } else {
        d.dirty = true;
        d.dirty_full = true;
      }
    }
    return false;
  }
  d.acquire_timeouts = 0;
  if (r == VK_SUBOPTIMAL_KHR) {
    // Treated as success: the image is ours and presenting it is legal.  The
    // swapchain is rebuilt on the next explicit Resize().
    d.suboptimal = true;
  } else if (r != VK_SUCCESS) {
    d.err = "Present: vkAcquireNextImageKHR failed";
    return false;
  }

  VkResult rf = Vk().ResetFences(d.device, 1, &d.fences[slot]);
  if (rf != VK_SUCCESS) {
    // Without a reset fence the submit below can never be waited on, so bail
    // out before recording anything: the acquired image is simply not shown.
    d.err = "Present: vkResetFences failed";
    return false;
  }

  VkCommandBuffer cmd_buf = d.cmds[slot];
  if (Vk().ResetCommandBuffer != nullptr) {
    VkResult rr = Vk().ResetCommandBuffer(cmd_buf, 0);
    if (rr != VK_SUCCESS) {
      d.err = "Present: vkResetCommandBuffer failed";
      return false;
    }
  }
  VkCommandBufferBeginInfo bi{};
  bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  VkResult rr = Vk().BeginCommandBuffer(cmd_buf, &bi);
  if (rr != VK_SUCCESS) {
    d.err = "Present: vkBeginCommandBuffer failed";
    return false;
  }

  if (d.dirty) {
    if (!d.UploadCanvas(pixels, width, height, cmd_buf)) {
      d.err = "Present: canvas upload failed";
      Vk().EndCommandBuffer(cmd_buf);
      return false;
    }
    d.dirty = false;
    d.dirty_full = false;
    d.dirty_rect_valid = false;
  }

  if (!d.RecordDraw(cmd_buf, image_index)) {
    d.err = "Present: no framebuffer for the acquired image";
    Vk().EndCommandBuffer(cmd_buf);
    return false;
  }

  rr = Vk().EndCommandBuffer(cmd_buf);
  if (rr != VK_SUCCESS) {
    d.err = "Present: vkEndCommandBuffer failed";
    return false;
  }

  VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  VkSubmitInfo si{};
  si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  si.waitSemaphoreCount = 1;
  si.pWaitSemaphores = &d.sem_acquire[slot];
  si.pWaitDstStageMask = &wait_stage;
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd_buf;
  si.signalSemaphoreCount = 1;
  si.pSignalSemaphores = &d.sem_render[slot];

  rr = Vk().QueueSubmit(d.queue, 1, &si, d.fences[slot]);
  if (rr != VK_SUCCESS) {
    // The image was acquired and never presented; present a null buffer next
    // time by letting the swapchain be rebuilt, and report the failure.
    d.err = "Present: vkQueueSubmit failed";
    d.fence_pending[slot] = false;
    d.dirty = true;
    d.dirty_full = true;
    return false;
  }
  d.fence_pending[slot] = true;
  d.frame_slot = prev_slot;

  VkPresentInfoKHR pi{};
  pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
  pi.waitSemaphoreCount = 1;
  pi.pWaitSemaphores = &d.sem_render[slot];
  pi.swapchainCount = 1;
  pi.pSwapchains = &d.swapchain;
  pi.pImageIndices = &image_index;
  VkResult pr = Vk().QueuePresentKHR(d.queue, &pi);

  if (pr == VK_SUCCESS) {
    if (d.suboptimal) {
      // Logged once per transition; the rebuild itself waits for an explicit
      // Resize() so the game's frame pacing is never disturbed by it.
      Log("present: VK_SUBOPTIMAL_KHR (swapchain rebuild deferred to Resize)");
      d.suboptimal = false;
    }
    return true;
  }
  if (pr == VK_SUBOPTIMAL_KHR) {
    Log("present: VK_SUBOPTIMAL_KHR (swapchain rebuild deferred to Resize)");
    return true;
  }
  if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_ERROR_SURFACE_LOST_KHR) {
    Log("present: %s, rebuilding swapchain",
        pr == VK_ERROR_SURFACE_LOST_KHR ? "VK_ERROR_SURFACE_LOST_KHR" : "VK_ERROR_OUT_OF_DATE_KHR");
    std::string why;
    const bool ok = (pr == VK_ERROR_SURFACE_LOST_KHR) ? d.RecreateSurfaceAndSwapchain(&why)
                                                      : d.RecreateSwapchain(&why);
    if (!ok) {
      d.dead = true;
      d.err = "Present: swapchain rebuild failed: " + why;
      Log("swapchain rebuild failed: %s", why.c_str());
    } else {
      d.dirty = true;
      d.dirty_full = true;
    }
    return false;
  }
  d.err = "Present: vkQueuePresentKHR failed";
  return false;
}

bool OverlayVulkan::Resize(int width, int height, int scale, std::string* why) {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  if (!d.ready) {
    if (why != nullptr) *why = "Resize: overlay not initialised";
    return false;
  }
  if (width <= 0 || height <= 0 || width > kMaxCanvasDim || height > kMaxCanvasDim) {
    if (why != nullptr) *why = "Resize: invalid size";
    return false;
  }
  const int new_scale = scale > 0 ? scale : 1;
  const bool size_changed = width != d.width || height != d.height;
  const int new_buf_w = width * new_scale;
  const int new_buf_h = height * new_scale;
  const bool buffer_changed = new_buf_w != d.buf_w || new_buf_h != d.buf_h;

  d.width = width;
  d.height = height;
  d.scale = new_scale;
  d.buf_w = new_buf_w;
  d.buf_h = new_buf_h;
  if (d.surface != nullptr && wl_surface_get_version(d.surface) >= 3) {
    wl_surface_set_buffer_scale(d.surface, new_scale);
    wl_display_flush(d.display);
  }

  // The canvas texture tracks the buffer size, not the logical size.
  if (buffer_changed || size_changed) {
    d.WaitPendingFences(200000000ULL);
    if (!d.CreateTexture(new_buf_w, new_buf_h, why)) return false;
  }
  d.dirty = true;
  d.dirty_full = true;
  d.dirty_rect_valid = false;
  d.dead = false;
  d.acquire_timeouts = 0;
  if (!d.visible) {
    // Hidden overlay has no swapchain attached until SetVisible(true).
    d.WaitPendingFences(200000000ULL);
    d.DestroySwapchain();
    Log("resized (hidden): %dx%d logical, %dx%d buffer, scale %d", width, height, new_buf_w,
        new_buf_h, new_scale);
    return true;
  }
  // RecreateSwapchain() destroys the old images, so whatever the texture holds
  // is still valid but has never been presented at this size: force an upload.
  if (!d.RecreateSwapchain(why)) {
    d.dead = true;
    return false;
  }
  Log("resized: %dx%d logical, %dx%d buffer, scale %d", width, height, new_buf_w,
      new_buf_h, new_scale);
  return true;
}

void OverlayVulkan::MarkDirty() {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  d.dirty = true;
  d.dirty_full = true;
  d.dirty_rect_valid = false;
}

void OverlayVulkan::MarkDirtyRect(int x, int y, int w, int h) {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  d.dirty = true;
  if (d.dirty_full) return;
  const int x0 = std::max(0, x);
  const int y0 = std::max(0, y);
  const int x1 = std::max(x0, x + w);
  const int y1 = std::max(y0, y + h);
  if (!d.dirty_rect_valid) {
    d.dirty_x0 = x0;
    d.dirty_y0 = y0;
    d.dirty_x1 = x1;
    d.dirty_y1 = y1;
    d.dirty_rect_valid = true;
  } else {
    d.dirty_x0 = std::min(d.dirty_x0, x0);
    d.dirty_y0 = std::min(d.dirty_y0, y0);
    d.dirty_x1 = std::max(d.dirty_x1, x1);
    d.dirty_y1 = std::max(d.dirty_y1, y1);
  }
}

void OverlayVulkan::SetContentRect(int x, int y, int w, int h) {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  if (w > 0 && h > 0) {
    d.content_scissor = true;
    d.scissor_x = x;
    d.scissor_y = y;
    d.scissor_w = w;
    d.scissor_h = h;
  } else {
    d.content_scissor = false;
    d.scissor_x = 0;
    d.scissor_y = 0;
    d.scissor_w = 0;
    d.scissor_h = 0;
  }
}

void OverlayVulkan::SetVisible(bool visible) {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  if (!d.ready) return;
  if (d.visible == visible) return;
  d.visible = visible;
  if (!visible) {
    // Tear down the swapchain cleanly BEFORE detaching the null buffer so
    // Vulkan WSI cancels any pending frame callbacks and buffer releases on
    // d.surface before the compositor unmaps it.  Without this, toggling the
    // overlay repeatedly can exhaust swapchain images or wedge WSI on unmapped
    // wl_surface.frame callbacks.
    d.WaitPendingFences(200000000ULL);
    if (Vk().DeviceWaitIdle != nullptr && d.device != VK_NULL_HANDLE) {
      Vk().DeviceWaitIdle(d.device);
    }
    d.DestroySwapchain();
    if (d.surface != nullptr) {
      wl_surface_attach(d.surface, nullptr, 0, 0);
      wl_surface_commit(d.surface);
      wl_display_flush(d.display);
    }
    d.dirty = true;
    d.dirty_full = true;
    d.dirty_rect_valid = false;
    d.dead = false;
    d.suboptimal = false;
    d.acquire_timeouts = 0;
  } else {
    d.dirty = true;
    d.dirty_full = true;
    d.dirty_rect_valid = false;
    d.dead = false;
    d.suboptimal = false;
    d.acquire_timeouts = 0;
    d.last_recover_ns = 0;
    if (d.swapchain == VK_NULL_HANDLE) {
      std::string why;
      if (!d.RecreateSwapchain(&why)) {
        d.dead = true;
        Log("SetVisible(true): swapchain rebuild failed: %s", why.c_str());
      }
    }
  }
}

bool OverlayVulkan::visible() const {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  return d.visible;
}

bool OverlayVulkan::ready() const {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  return d.ready;
}

void OverlayVulkan::Shutdown() {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  // Calling this twice, or on an object whose Init() bailed out halfway, is
  // fine: every destroy below is guarded by its own null check, so there is
  // nothing to short-circuit here on purpose.
  d.TeardownVulkan();
  d.TeardownWayland();
  d.visible = false;
  d.dirty = true;
  d.err.clear();
}

std::string OverlayVulkan::device_name() const {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  return d.dev_name;
}

bool OverlayVulkan::is_software() const {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  return d.software;
}

int OverlayVulkan::width() const {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  return d.width;
}

int OverlayVulkan::height() const {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  return d.height;
}

int OverlayVulkan::scale() const {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  return d.scale;
}

bool OverlayVulkan::texture_linear() const {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.mu);
  return d.tex_linear;
}

const std::string& OverlayVulkan::last_error() const {
  Impl& d = *impl_;
  // No lock: last_error() is a diagnostic and is documented as such; taking the
  // mutex here would make the accessor unusable from a signal handler.
  return d.err;
}

}  // namespace platform
}  // namespace phx
