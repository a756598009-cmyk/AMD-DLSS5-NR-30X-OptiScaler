#pragma once

// The guides of the D3D12 final image (AmdPresentExperimental::Context::RecordFlow) made on a Vulkan device, for
// OpenFG on Vulkan without the D3D12 window: FidelityFX Optical Flow through its Vulkan backend (the same shaders as
// SPIR-V), the same densify and held motion, synthetic depth 0.5. Nothing calls it yet outside tests.

#include <vulkan/vulkan.h>

#include <cstdint>
#include <memory>

namespace OpenFG
{

class VkGuides
{
  public:
    VkGuides();
    ~VkGuides();

    // false: Status() says why; nothing is left made
    bool Create(VkPhysicalDevice physicalDevice, VkDevice device, PFN_vkGetDeviceProcAddr getDeviceProcAddr,
                uint32_t width, uint32_t height);
    void Destroy();

    // This frame's guides from `color` (a sampled view of an 8-bit or 10-bit image the size given to Create, in
    // `layout`). The previous Record's commands must have finished on the GPU (its scene cut is read back here).
    // true: Motion() holds this frame's motion; false: zero motion (the flow warms up for 7 frames, or failed).
    bool Record(VkCommandBuffer cmd, VkImageView color, VkImageLayout layout);
    // Optical Flow called the previous frame a scene change (as ReadSceneCut on D3D12, one frame late)
    bool SceneCut() const;
    bool Failed() const;
    const char* Status() const;

    // R16G16_SFLOAT pixels of motion and R32_SFLOAT depth, left in VK_IMAGE_LAYOUT_GENERAL after Record
    VkImage Motion() const;
    VkImage Depth() const;
    VkImageView MotionView() const;
    VkImageView DepthView() const;

    struct State;

  private:
    std::unique_ptr<State> s;
};

} // namespace OpenFG
