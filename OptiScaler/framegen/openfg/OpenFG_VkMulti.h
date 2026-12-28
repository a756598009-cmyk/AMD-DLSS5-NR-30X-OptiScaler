#pragma once

// OpenFG 3X..6X in Vulkan games ([FrameGen] OpenFGVulkan with OpenFGMultiplier 3..6 when the game makes its device,
// then 2X..6X live). The FFX swapchain of FSRFG_Vk stays the presenter; nothing of this runs at 2X.
// - The frame generation callback makes all N generated frames of a real one at once: frame 1 into the FFX
//   interpolation output (FFX presents it, as at 2X), frames 2..N into images of ours, and then writes the frame's
//   number into a small host-visible buffer (GPU done = the frames are ready).
// - FFX's presenter thread presents each real frame as [generated, real]. Right after its generated present we present
//   frames 2..N from the same thread, spaced over the real frame interval, and its real present waits for its time
//   (FFX's own waits before a present are tuned to zero: they count from before ours and pushed the next frame late).
//   Generated or real is told by the count of that thread's presents (FFX's acquires do not reach OptiScaler's hook;
//   an acquire FFX fails skips its present and swaps the two until FG is switched on again or the swapchain is made
//   again: each starts a new presenter thread, whose count starts over).
// - Our copies into the swapchain run on a graphics queue of ours (FFX presents from another one); the image is
//   handed to FFX's present queue (queue family ownership) and presented there, so every present keeps one queue
//   and its order.
// - The game's thread never waits on any of this. A newer real frame done on the GPU skips the waits (catch-up);
//   nothing is dropped or capped: total = real x (N+1), above the refresh rate too.

#include <vulkan/vulkan.h>

#include <cstdint>

namespace OpenFG
{

// At the game's vkCreateDevice: a graphics queue is reserved for the copies (OpenFGVulkan and OpenFGMultiplier >= 3)
bool VkMultiWanted();
// After the device was made with it (queue VK_NULL_HANDLE: off for the session)
void VkMultiDevice(VkPhysicalDevice physicalDevice, VkDevice device, VkQueue queue, uint32_t family,
                   uint32_t gameFamily);
// The FFX (SDK) swapchain was made: its size and format, its present queue's family, image sharing
void VkMultiSwapchain(VkFormat format, VkExtent2D extent, uint32_t presentFamily, bool concurrent);
// The FFX swapchain is gone (FFX waited for its queues and its threads); device: the device goes too
void VkMultiRelease(bool device);
// The queue is there: the multiplier changes live (the menu)
bool VkMultiReady();
// On the current FFX swapchain: FFX's own present waits are tuned away (FSRFG_Vk), the presents are paced here
bool VkMultiOn();
// Generated frames presented with the last real frame (1 at 2X, N - 1 at NX)
uint32_t VkMultiGenerated();

// Frame generation callback, on the command buffer the generation goes to: how many frames to generate now (1..5)
// and, for frames 2..count, images in VK_IMAGE_LAYOUT_GENERAL. Then VkMultiEnd with the frames written (0: none).
uint32_t VkMultiBegin(VkCommandBuffer cmd, VkImage* extras);
void VkMultiEnd(VkCommandBuffer cmd, uint32_t generated);

// Vulkan_Hooks: a present on the FG output's queue. `extraPresents`: our presents made in this call
VkResult VkMultiPresent(VkQueue queue, const VkPresentInfoKHR* info, PFN_vkQueuePresentKHR present,
                        PFN_vkAcquireNextImageKHR acquire, PFN_vkGetSwapchainImagesKHR getImages,
                        uint32_t& extraPresents);

} // namespace OpenFG
