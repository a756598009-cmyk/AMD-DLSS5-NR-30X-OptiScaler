#pragma once

#include <vulkan/vulkan.h>

namespace AmdVkPresent
{
void Created(VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device, HWND hwnd,
             uint32_t graphicsFamily, VkSwapchainKHR swapchain, const VkSwapchainCreateInfoKHR& description);
void Destroyed(VkDevice device, VkSwapchainKHR swapchain);
// Both return false only when the device is lost. Any other failure turns NR off and the frame still presents.
bool Process(VkQueue queue, VkPresentInfoKHR& present);
// [FrameGen] OpenFGVulkanNative, before Process: NR makes this present's optical flow and shares it, so the native
// route makes none. After Process, SharedGuides gives that motion (R16G16_SFLOAT pixels) and depth (R32_SFLOAT) at the
// swapchain's size in VK_IMAGE_LAYOUT_GENERAL, false when there are none this frame.
bool SharesGuides(const VkPresentInfoKHR& present);
bool SharedGuides(VkImage& motion, VkImageView& motionView, VkImage& depth, VkImageView& depthView);
// After OptiScaler's overlay is drawn: XeFG presents that image with the generated frames.
bool PresentGenerated(VkPresentInfoKHR& present);
}
