#pragma once

// OpenFG on a Vulkan game's own swapchain without an upscaler ([FrameGen] OpenFGVulkanNative): FSRFG_Vk wraps the
// game's swapchain from its vkCreateSwapchainKHR (as with OpenFGVulkan), and at each present the frame's guides are made
// on the game's queue from the image the game presents, before final-image NR changes it (as on D3D12), then given to
// the FG output as its motion and depth. The present waits for them instead of the game's semaphores.

#include <vulkan/vulkan.h>

namespace OpenFG
{

// FSRFG_Vk::OnDeviceCreated: the game's queue the guides are recorded on
void VkNativeDevice(VkPhysicalDevice physicalDevice, VkDevice device, VkQueue gameQueue, uint32_t gameFamily);
// The FG swapchain goes (before FFX destroys its images); device: the device goes too
void VkNativeRelease(bool device);
// hkvkQueuePresentKHR, before final-image NR (afterNr false) and after it (true): this frame's guides and the FG
// output's inputs, made before NR changes the image or taken from NR's own optical flow when it shares it
void VkNativeFeed(VkQueue queue, VkPresentInfoKHR& present, bool afterNr);

} // namespace OpenFG
