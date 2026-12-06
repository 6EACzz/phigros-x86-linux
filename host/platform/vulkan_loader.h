// Vulkan loader for the launcher overlay.
//
// The overlay is the ONE place in this project that renders with Vulkan.  The
// game itself keeps using GLES through the existing gl_dispatch bridge, because
// its shaders are GLSL ES and re-targeting them to SPIR-V is a much larger job
// than the overlay is worth.  Keeping the two separate also means the overlay
// keeps working when the game's GL context is wedged -- which is exactly the
// situation the "reset" action exists for.
//
// Nothing here links against libvulkan at build time: the loader is opened with
// dlopen() at runtime, so a machine without Vulkan still launches the game and
// simply has no overlay (the caller is told, and falls back to the host GL
// path).  This mirrors how ResolveEgl() handles libEGL in gl_dispatch.cpp.
#ifndef PHX_PLATFORM_VULKAN_LOADER_H
#define PHX_PLATFORM_VULKAN_LOADER_H

// The loader needs two Wayland-shaped entry points, so the platform extension
// has to be requested before <vulkan/vulkan.h> is read.  Defining it here (and
// not only in the two .cpp files) means every includer gets a consistent set of
// declarations; without it this header does not compile at all, because
// PFN_vkCreateWaylandSurfaceKHR and PFN_vkGetPhysicalDeviceWaylandPresentation-
// SupportKHR are only declared when VK_USE_PLATFORM_WAYLAND_KHR is set.
#ifndef VK_USE_PLATFORM_WAYLAND_KHR
#define VK_USE_PLATFORM_WAYLAND_KHR 1
#endif

#include <vulkan/vulkan.h>

#include <string>

namespace phx {
namespace platform {

// Loads libvulkan.so.1 (then .so, then the Android names) and resolves every
// entry point the overlay uses.  Idempotent; returns false with *why filled in
// when the loader or any required symbol is missing.
bool LoadVulkan(std::string* why);

// True once LoadVulkan has succeeded.
bool VulkanAvailable();

// The resolved function pointers.  Only valid after LoadVulkan returned true.
// Every member is named exactly like the Vulkan symbol it wraps, so call sites
// read like ordinary Vulkan code.
struct Vulkan {
  PFN_vkGetInstanceProcAddr GetInstanceProcAddr = nullptr;

  // Instance
  PFN_vkCreateInstance CreateInstance = nullptr;
  PFN_vkDestroyInstance DestroyInstance = nullptr;
  PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties =
      nullptr;
  PFN_vkEnumerateInstanceLayerProperties EnumerateInstanceLayerProperties = nullptr;

  // Physical device / surface
  PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices = nullptr;
  PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties = nullptr;
  PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
  PFN_vkGetPhysicalDeviceQueueFamilyProperties
      GetPhysicalDeviceQueueFamilyProperties = nullptr;
  PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties =
      nullptr;
  PFN_vkGetPhysicalDeviceSurfaceSupportKHR GetPhysicalDeviceSurfaceSupportKHR = nullptr;
  PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR
      GetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
  PFN_vkGetPhysicalDeviceSurfaceFormatsKHR GetPhysicalDeviceSurfaceFormatsKHR = nullptr;
  PFN_vkGetPhysicalDeviceSurfacePresentModesKHR
      GetPhysicalDeviceSurfacePresentModesKHR = nullptr;
  PFN_vkGetPhysicalDeviceWaylandPresentationSupportKHR
      GetPhysicalDeviceWaylandPresentationSupportKHR = nullptr;

  // Device
  PFN_vkCreateDevice CreateDevice = nullptr;
  PFN_vkDestroyDevice DestroyDevice = nullptr;
  PFN_vkGetDeviceProcAddr GetDeviceProcAddr = nullptr;

  // Queues / command buffers
  PFN_vkGetDeviceQueue GetDeviceQueue = nullptr;
  PFN_vkQueueSubmit QueueSubmit = nullptr;
  PFN_vkQueuePresentKHR QueuePresentKHR = nullptr;
  PFN_vkQueueWaitIdle QueueWaitIdle = nullptr;
  PFN_vkDeviceWaitIdle DeviceWaitIdle = nullptr;
  PFN_vkCreateCommandPool CreateCommandPool = nullptr;
  PFN_vkDestroyCommandPool DestroyCommandPool = nullptr;
  PFN_vkAllocateCommandBuffers AllocateCommandBuffers = nullptr;
  PFN_vkFreeCommandBuffers FreeCommandBuffers = nullptr;
  PFN_vkBeginCommandBuffer BeginCommandBuffer = nullptr;
  PFN_vkEndCommandBuffer EndCommandBuffer = nullptr;
  PFN_vkResetCommandBuffer ResetCommandBuffer = nullptr;

  // Swapchain
  PFN_vkCreateWaylandSurfaceKHR CreateWaylandSurfaceKHR = nullptr;
  PFN_vkDestroySurfaceKHR DestroySurfaceKHR = nullptr;
  PFN_vkCreateSwapchainKHR CreateSwapchainKHR = nullptr;
  PFN_vkDestroySwapchainKHR DestroySwapchainKHR = nullptr;
  PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR = nullptr;
  PFN_vkAcquireNextImageKHR AcquireNextImageKHR = nullptr;

  // Sync
  PFN_vkCreateFence CreateFence = nullptr;
  PFN_vkDestroyFence DestroyFence = nullptr;
  PFN_vkWaitForFences WaitForFences = nullptr;
  PFN_vkResetFences ResetFences = nullptr;
  PFN_vkCreateSemaphore CreateSemaphore = nullptr;
  PFN_vkDestroySemaphore DestroySemaphore = nullptr;

  // Memory / buffers / images
  PFN_vkAllocateMemory AllocateMemory = nullptr;
  PFN_vkFreeMemory FreeMemory = nullptr;
  PFN_vkMapMemory MapMemory = nullptr;
  PFN_vkUnmapMemory UnmapMemory = nullptr;
  PFN_vkCreateBuffer CreateBuffer = nullptr;
  PFN_vkDestroyBuffer DestroyBuffer = nullptr;
  PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements = nullptr;
  PFN_vkBindBufferMemory BindBufferMemory = nullptr;
  PFN_vkCreateImage CreateImage = nullptr;
  PFN_vkDestroyImage DestroyImage = nullptr;
  PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements = nullptr;
  PFN_vkBindImageMemory BindImageMemory = nullptr;
  PFN_vkCreateImageView CreateImageView = nullptr;
  PFN_vkDestroyImageView DestroyImageView = nullptr;
  PFN_vkCreateSampler CreateSampler = nullptr;
  PFN_vkDestroySampler DestroySampler = nullptr;
  // Placeholder for a helper this loader never resolves and no Vulkan header
  // declares: the overlay uploads through a host-visible linear image instead
  // (see UploadCanvas), so there is no staging-buffer entry point to bind.
  // Kept as a plain void(*)() so the member cannot be mistaken for a real
  // PFN_ and so nothing can call it with a VkResult-shaped signature.
  void (*CreateStagingBuffer)() = nullptr;

  // Descriptors
  PFN_vkCreateDescriptorPool CreateDescriptorPool = nullptr;
  PFN_vkDestroyDescriptorPool DestroyDescriptorPool = nullptr;
  PFN_vkAllocateDescriptorSets AllocateDescriptorSets = nullptr;
  PFN_vkUpdateDescriptorSets UpdateDescriptorSets = nullptr;
  PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout = nullptr;
  PFN_vkDestroyDescriptorSetLayout DestroyDescriptorSetLayout = nullptr;

  // Pipeline
  PFN_vkCreateShaderModule CreateShaderModule = nullptr;
  PFN_vkDestroyShaderModule DestroyShaderModule = nullptr;
  PFN_vkCreatePipelineLayout CreatePipelineLayout = nullptr;
  PFN_vkDestroyPipelineLayout DestroyPipelineLayout = nullptr;
  PFN_vkCreateGraphicsPipelines CreateGraphicsPipelines = nullptr;
  PFN_vkDestroyPipeline DestroyPipeline = nullptr;
  PFN_vkCreatePipelineCache CreatePipelineCache = nullptr;
  PFN_vkDestroyPipelineCache DestroyPipelineCache = nullptr;
  PFN_vkCreateRenderPass CreateRenderPass = nullptr;
  PFN_vkDestroyRenderPass DestroyRenderPass = nullptr;
  PFN_vkCreateFramebuffer CreateFramebuffer = nullptr;
  PFN_vkDestroyFramebuffer DestroyFramebuffer = nullptr;

  // Commands
  PFN_vkCmdBeginRenderPass CmdBeginRenderPass = nullptr;
  PFN_vkCmdEndRenderPass CmdEndRenderPass = nullptr;
  PFN_vkCmdBindPipeline CmdBindPipeline = nullptr;
  PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets = nullptr;
  PFN_vkCmdBindVertexBuffers CmdBindVertexBuffers = nullptr;
  PFN_vkCmdBindIndexBuffer CmdBindIndexBuffer = nullptr;
  PFN_vkCmdDraw CmdDraw = nullptr;
  PFN_vkCmdDrawIndexed CmdDrawIndexed = nullptr;
  PFN_vkCmdPushConstants CmdPushConstants = nullptr;
  PFN_vkCmdSetViewport CmdSetViewport = nullptr;
  PFN_vkCmdSetScissor CmdSetScissor = nullptr;
  PFN_vkCmdPipelineBarrier CmdPipelineBarrier = nullptr;
  PFN_vkCmdCopyBuffer CmdCopyBuffer = nullptr;
  PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage = nullptr;
  PFN_vkCmdClearAttachments CmdClearAttachments = nullptr;
};

const Vulkan& Vk();

}  // namespace platform
}  // namespace phx

#endif  // PHX_PLATFORM_VULKAN_LOADER_H
