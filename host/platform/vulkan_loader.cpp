// Vulkan loader: dlopen()s libvulkan at runtime and resolves the entry points
// declared by vulkan_loader.h.
//
// Why dlopen instead of a link-time dependency: a machine without any Vulkan
// ICD must still launch the game, with the overlay simply unavailable, so
// libvulkan is NOT on any link line.  This is the same shape as ResolveEgl() in
// gl_dispatch.cpp, which dlopen()s libEGL for the same reason.
//
// Resolution is staged, because the Vulkan API is staged:
//
//   LoadVulkan()                dlopen + the entry points that must exist
//                               before an instance does (vkCreateInstance,
//                               vkGetInstanceProcAddr, vkEnumerateInstance*).
//   ResolveInstanceFunctions(vkInstance)
//                               everything an instance hands out, including
//                               vkCreateDevice and vkCreateWaylandSurfaceKHR.
//   ResolveDeviceFunctions(vkDevice)
//                               everything a device hands out (all commands).
//
// Each stage is idempotent, and each records the name of the first required
// symbol that could not be resolved so the caller can print a message that
// actually says what is missing instead of a bare "Vulkan failed".
//
// Threading: VulkanAvailable() is documented to be callable from anywhere, so
// the state sits behind a mutex.  The resolvers are expected to be called from
// the startup path; they are safe to call concurrently anyway.
#include <dlfcn.h>  // dlopen / dlsym / dlerror -- linked with -ldl

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

// vkCreateWaylandSurfaceKHR and VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME only exist
// when the platform macro is defined *before* vulkan.h is pulled in -- vulkan.h
// guards its #include "vulkan_wayland.h" with it.  Define it here rather than on
// the compiler command line, so the translation unit is self-contained.
#ifndef VK_USE_PLATFORM_WAYLAND_KHR
#define VK_USE_PLATFORM_WAYLAND_KHR 1
#endif
#include <vulkan/vulkan.h>

// ---------------------------------------------------------------------------
// vulkan_loader.h used to declare a member whose type Vulkan never defined
// (PFN_vkCreateStagingBuffer).  The header now declares that slot itself as a
// plain void(*)(), so no shim is needed here any more.
// ---------------------------------------------------------------------------

#include "vulkan_loader.h"

namespace phx {
namespace platform {
namespace {

// dlopen() candidates, in the order the header's comment asks for.  The extra
// names exist so this still works on a machine that only ships a version-pinned
// soname.
const char* const kLoaderNames[] = {
    "libvulkan.so.1",
    "libvulkan.so",
    "libvulkan.so.1.4",
    "libvulkan.so.1.3",
};

// One table entry per resolved symbol.  `off` is offsetof() of the matching
// Vulkan member, so the tables stay pure data and one loop fills them all.
struct Sym {
  std::size_t off;
  const char* name;
  bool required;
};

#define PHX_SYM(field, required_) \
  { offsetof(::phx::platform::Vulkan, field), "vk" #field, required_ }

// Entry points that exist without any instance, resolved straight off the
// dlopen() handle.
const Sym kLoaderSyms[] = {
    PHX_SYM(CreateInstance, true),
    PHX_SYM(DestroyInstance, true),
    PHX_SYM(EnumerateInstanceExtensionProperties, true),
    PHX_SYM(EnumerateInstanceLayerProperties, false),
};

// Instance-level entry points, resolved through vkGetInstanceProcAddr().
const Sym kInstanceSyms[] = {
    PHX_SYM(EnumeratePhysicalDevices, true),
    PHX_SYM(GetPhysicalDeviceProperties, true),
    PHX_SYM(GetPhysicalDeviceMemoryProperties, true),
    PHX_SYM(GetPhysicalDeviceQueueFamilyProperties, true),
    PHX_SYM(EnumerateDeviceExtensionProperties, true),
    PHX_SYM(GetPhysicalDeviceSurfaceSupportKHR, true),
    PHX_SYM(GetPhysicalDeviceSurfaceCapabilitiesKHR, true),
    PHX_SYM(GetPhysicalDeviceSurfaceFormatsKHR, true),
    PHX_SYM(GetPhysicalDeviceSurfacePresentModesKHR, true),
    PHX_SYM(GetPhysicalDeviceWaylandPresentationSupportKHR, true),
    PHX_SYM(CreateDevice, true),
    PHX_SYM(DestroyDevice, true),
    PHX_SYM(GetDeviceProcAddr, true),
    PHX_SYM(DestroySurfaceKHR, true),
    PHX_SYM(CreateWaylandSurfaceKHR, true),
};

// Device-level entry points, resolved through vkGetDeviceProcAddr().
const Sym kDeviceSyms[] = {
    PHX_SYM(GetDeviceQueue, true),
    PHX_SYM(QueueSubmit, true),
    PHX_SYM(QueuePresentKHR, true),
    PHX_SYM(QueueWaitIdle, false),
    PHX_SYM(DeviceWaitIdle, true),
    PHX_SYM(CreateCommandPool, true),
    PHX_SYM(DestroyCommandPool, true),
    PHX_SYM(AllocateCommandBuffers, true),
    PHX_SYM(FreeCommandBuffers, false),
    PHX_SYM(BeginCommandBuffer, true),
    PHX_SYM(EndCommandBuffer, true),
    PHX_SYM(ResetCommandBuffer, false),

    PHX_SYM(CreateSwapchainKHR, true),
    PHX_SYM(DestroySwapchainKHR, true),
    PHX_SYM(GetSwapchainImagesKHR, true),
    PHX_SYM(AcquireNextImageKHR, true),

    PHX_SYM(CreateFence, true),
    PHX_SYM(DestroyFence, true),
    PHX_SYM(WaitForFences, true),
    PHX_SYM(ResetFences, true),
    PHX_SYM(CreateSemaphore, true),
    PHX_SYM(DestroySemaphore, true),

    PHX_SYM(AllocateMemory, true),
    PHX_SYM(FreeMemory, true),
    PHX_SYM(MapMemory, true),
    PHX_SYM(UnmapMemory, true),
    PHX_SYM(CreateBuffer, true),
    PHX_SYM(DestroyBuffer, true),
    PHX_SYM(GetBufferMemoryRequirements, true),
    PHX_SYM(BindBufferMemory, true),
    PHX_SYM(CreateImage, true),
    PHX_SYM(DestroyImage, true),
    PHX_SYM(GetImageMemoryRequirements, true),
    PHX_SYM(BindImageMemory, true),
    PHX_SYM(CreateImageView, true),
    PHX_SYM(DestroyImageView, true),
    PHX_SYM(CreateSampler, true),
    PHX_SYM(DestroySampler, true),

    PHX_SYM(CreateDescriptorPool, true),
    PHX_SYM(DestroyDescriptorPool, true),
    PHX_SYM(AllocateDescriptorSets, true),
    PHX_SYM(UpdateDescriptorSets, true),
    PHX_SYM(CreateDescriptorSetLayout, true),
    PHX_SYM(DestroyDescriptorSetLayout, true),

    PHX_SYM(CreateShaderModule, true),
    PHX_SYM(DestroyShaderModule, true),
    PHX_SYM(CreatePipelineLayout, true),
    PHX_SYM(DestroyPipelineLayout, true),
    PHX_SYM(CreateGraphicsPipelines, true),
    PHX_SYM(DestroyPipeline, true),
    PHX_SYM(CreatePipelineCache, false),
    PHX_SYM(DestroyPipelineCache, false),
    PHX_SYM(CreateRenderPass, true),
    PHX_SYM(DestroyRenderPass, true),
    PHX_SYM(CreateFramebuffer, true),
    PHX_SYM(DestroyFramebuffer, true),

    PHX_SYM(CmdBeginRenderPass, true),
    PHX_SYM(CmdEndRenderPass, true),
    PHX_SYM(CmdBindPipeline, true),
    PHX_SYM(CmdBindDescriptorSets, true),
    PHX_SYM(CmdBindVertexBuffers, true),
    PHX_SYM(CmdBindIndexBuffer, false),
    PHX_SYM(CmdDraw, true),
    PHX_SYM(CmdDrawIndexed, false),
    PHX_SYM(CmdPushConstants, false),
    PHX_SYM(CmdSetViewport, true),
    PHX_SYM(CmdSetScissor, true),
    PHX_SYM(CmdPipelineBarrier, true),
    PHX_SYM(CmdCopyBuffer, false),
    PHX_SYM(CmdCopyBufferToImage, true),
    PHX_SYM(CmdClearAttachments, false),
};

#undef PHX_SYM

constexpr std::size_t kLoaderSymCount = sizeof(kLoaderSyms) / sizeof(kLoaderSyms[0]);
constexpr std::size_t kInstanceSymCount = sizeof(kInstanceSyms) / sizeof(kInstanceSyms[0]);
constexpr std::size_t kDeviceSymCount = sizeof(kDeviceSyms) / sizeof(kDeviceSyms[0]);

struct State {
  std::mutex mu;
  Vulkan vk;
  void* lib = nullptr;
  VkInstance instance = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  bool loaded = false;       // LoadVulkan() succeeded
  bool instance_ok = false;  // ResolveInstanceFunctions() succeeded
  bool device_ok = false;    // ResolveDeviceFunctions() succeeded
  std::string error;         // last failure, for VulkanLastError()
};

State g_state;

// Fill one table.  `getter` resolves a name to an address (returning null when
// it cannot); the dlsym() handle is tried as a second source, which covers
// loaders that do not hand out every command through the proc-addr chain.
template <typename Getter>
bool ResolveTable(State* st, char* base, const Sym* syms, std::size_t count,
                  Getter getter) {
  for (std::size_t i = 0; i < count; ++i) {
    void* p = getter(syms[i].name);
    if (p == nullptr && st->lib != nullptr) p = dlsym(st->lib, syms[i].name);
    if (p == nullptr) {
      if (syms[i].required) {
        st->error = std::string("missing required Vulkan symbol: ") + syms[i].name;
        return false;
      }
      continue;
    }
    // Every Vulkan member is a function pointer of pointer size; memcpy avoids
    // casting one function pointer type to another (which -Wcast-function-type
    // would flag) and keeps the offset arithmetic honest.
    std::memcpy(base + syms[i].off, &p, sizeof(p));
  }
  return true;
}

int CountResolved(const Vulkan& vk) {
  const char* base = reinterpret_cast<const char*>(&vk);
  int n = vk.GetInstanceProcAddr != nullptr ? 1 : 0;
  auto count = [&](const Sym* syms, std::size_t c) {
    for (std::size_t i = 0; i < c; ++i) {
      void* p = nullptr;
      std::memcpy(&p, base + syms[i].off, sizeof(p));
      if (p != nullptr) ++n;
    }
  };
  count(kLoaderSyms, kLoaderSymCount);
  count(kInstanceSyms, kInstanceSymCount);
  count(kDeviceSyms, kDeviceSymCount);
  return n;
}

}  // namespace

// ---------------------------------------------------------------------------
// Stage 1
// ---------------------------------------------------------------------------
bool LoadVulkan(std::string* why) {
  std::lock_guard<std::mutex> lock(g_state.mu);
  State& st = g_state;
  if (st.loaded) return true;  // idempotent

  // Test hook: one explicit path to dlopen() instead of the search order.
  // Pointing it at something that cannot be opened is how the "machine without
  // Vulkan" path is exercised without touching the system search path.
  const char* override_path = std::getenv("PHX_VULKAN_LOADER_PATH");
  const char* const* names = kLoaderNames;
  std::size_t name_count = sizeof(kLoaderNames) / sizeof(kLoaderNames[0]);
  const char* single[1];
  if (override_path != nullptr && override_path[0] != '\0') {
    single[0] = override_path;
    names = single;
    name_count = 1;
  }

  std::string tried;
  for (std::size_t i = 0; i < name_count; ++i) {
    // RTLD_NOW: fail at load time rather than on the first call deep inside a
    // render pass.  RTLD_LOCAL: the GL bridge's own dlopen()ed symbols must not
    // collide with these.
    void* lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (lib != nullptr) {
      st.lib = lib;
      break;
    }
    const char* e = dlerror();
    if (!tried.empty()) tried += "; ";
    tried += names[i];
    tried += ": ";
    tried += (e != nullptr ? e : "unknown dlopen error");
  }
  if (st.lib == nullptr) {
    st.error = "no Vulkan loader library found (" + tried + ")";
    if (why != nullptr) *why = st.error;
    return false;
  }

  // vkGetInstanceProcAddr is the root of everything else, so it is required
  // before any other lookup is attempted.
  void* gipa = dlsym(st.lib, "vkGetInstanceProcAddr");
  if (gipa == nullptr) {
    st.error = "missing required Vulkan symbol: vkGetInstanceProcAddr";
    if (why != nullptr) *why = st.error;
    dlclose(st.lib);
    st.lib = nullptr;
    return false;
  }
  std::memcpy(&st.vk.GetInstanceProcAddr, &gipa, sizeof(gipa));

  for (std::size_t i = 0; i < kLoaderSymCount; ++i) {
    void* p = dlsym(st.lib, kLoaderSyms[i].name);
    if (p == nullptr) {
      if (kLoaderSyms[i].required) {
        st.error = std::string("missing required Vulkan symbol: ") + kLoaderSyms[i].name;
        if (why != nullptr) *why = st.error;
        st.vk = Vulkan{};  // every member is a null function pointer again
        dlclose(st.lib);
        st.lib = nullptr;
        return false;
      }
      continue;
    }
    std::memcpy(reinterpret_cast<char*>(&st.vk) + kLoaderSyms[i].off, &p, sizeof(p));
  }

  // vkGetDeviceProcAddr is normally available from the loader object too; the
  // instance stage resolves it definitively once an instance exists.
  {
    void* p = dlsym(st.lib, "vkGetDeviceProcAddr");
    if (p != nullptr) {
      std::memcpy(reinterpret_cast<char*>(&st.vk) + offsetof(Vulkan, GetDeviceProcAddr),
                  &p, sizeof(p));
    }
  }

  st.loaded = true;
  st.error.clear();
  return true;
}

// ---------------------------------------------------------------------------
// Stage 2: called by the renderer immediately after vkCreateInstance().
// ---------------------------------------------------------------------------
bool ResolveInstanceFunctions(VkInstance instance) {
  std::lock_guard<std::mutex> lock(g_state.mu);
  State& st = g_state;
  if (instance == VK_NULL_HANDLE) {
    st.error = "ResolveInstanceFunctions: null VkInstance";
    return false;
  }
  if (st.instance_ok && st.instance == instance) return true;
  if (st.vk.GetInstanceProcAddr == nullptr) {
    st.error = "ResolveInstanceFunctions: vkGetInstanceProcAddr not loaded "
               "(call LoadVulkan first)";
    return false;
  }

  st.instance = instance;
  st.instance_ok = false;
  st.device = VK_NULL_HANDLE;
  st.device_ok = false;

  PFN_vkGetInstanceProcAddr gipa = st.vk.GetInstanceProcAddr;
  auto getter = [gipa, instance](const char* name) -> void* {
    return reinterpret_cast<void*>(gipa(instance, name));
  };
  if (!ResolveTable(&st, reinterpret_cast<char*>(&st.vk), kInstanceSyms,
                    kInstanceSymCount, getter)) {
    return false;
  }
  if (st.vk.GetDeviceProcAddr == nullptr) {
    st.error = "missing required Vulkan symbol: vkGetDeviceProcAddr";
    return false;
  }
  st.instance_ok = true;
  st.error.clear();
  return true;
}

// ---------------------------------------------------------------------------
// Stage 3: called by the renderer immediately after vkCreateDevice().
// ---------------------------------------------------------------------------
bool ResolveDeviceFunctions(VkDevice device) {
  std::lock_guard<std::mutex> lock(g_state.mu);
  State& st = g_state;
  if (device == VK_NULL_HANDLE) {
    st.error = "ResolveDeviceFunctions: null VkDevice";
    return false;
  }
  if (st.device_ok && st.device == device) return true;
  if (!st.instance_ok) {
    st.error = "ResolveDeviceFunctions: no instance resolved "
               "(call ResolveInstanceFunctions first)";
    return false;
  }

  PFN_vkGetDeviceProcAddr gdpa = st.vk.GetDeviceProcAddr;
  auto getter = [gdpa, device](const char* name) -> void* {
    return gdpa != nullptr ? reinterpret_cast<void*>(gdpa(device, name)) : nullptr;
  };
  if (!ResolveTable(&st, reinterpret_cast<char*>(&st.vk), kDeviceSyms, kDeviceSymCount,
                    getter)) {
    return false;
  }
  st.device = device;
  st.device_ok = true;
  st.error.clear();
  return true;
}

bool VulkanAvailable() {
  std::lock_guard<std::mutex> lock(g_state.mu);
  return g_state.loaded && g_state.instance_ok && g_state.device_ok;
}

// Not part of the header's fixed contract (the header is read-only here), but
// the renderer and the tests need to know why a stage failed.  Returns a copy:
// the caller formats it into a message long after the lock is released.
std::string VulkanLastError() {
  std::lock_guard<std::mutex> lock(g_state.mu);
  return g_state.error;
}

// How many entry points are currently non-null, for diagnostics and tests.
int ResolvedFunctionCount() {
  std::lock_guard<std::mutex> lock(g_state.mu);
  return CountResolved(g_state.vk);
}

void* VulkanLoaderHandle() {
  std::lock_guard<std::mutex> lock(g_state.mu);
  return g_state.lib;
}

const Vulkan& Vk() { return g_state.vk; }

}  // namespace platform
}  // namespace phx
