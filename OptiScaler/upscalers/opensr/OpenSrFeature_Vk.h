#pragma once
#include <upscalers/IFeature_Vk.h>
#include "opensr_api.h"

#include <string>

// OpenSR in Vulkan games: the runtime's kernels on the game's own device, recorded into the game's command buffer
// (Vulkan host, OsrApi2). The device has to be made for it at vkCreateDevice.
namespace OpenSr
{
// [OpenSR] Enabled, or the menu's pick saved as VulkanUpscaler=opensr
bool VkWanted();
// VkWanted when the game first came to Vulkan: a session started with OpenSR gets every device made for it, so that it can be
// picked again after another upscaler and a new device; one started without it keeps its devices as the game asked for them.
bool VkSession();
// At the game's vkCreateDevice (Vulkan_Hooks): out = the create info plus what the kernels need. False when the
// runtime does not offer it here (the reason is kept for VkUsable).
bool PrepareVkDevice(VkPhysicalDevice physicalDevice, uint32_t instanceApiVersion, const VkDeviceCreateInfo* in,
                     VkDeviceCreateInfo* out, void** setup);
// After the create, with the device (null when it failed).
void FinishVkDevice(void* setup, VkPhysicalDevice physicalDevice, VkDevice device);
// The device is gone, or it is a new one at an old one's address.
void ForgetVkDevice(VkDevice device);
// Whether this device was made for OpenSR and the runtime takes the GPU and an nvngx_dlss.dll; why not otherwise.
// A null device asks about the one the game runs NGX on (or, before the game made one, whether it would be offered).
bool VkUsable(VkDevice device, VkPhysicalDevice physicalDevice, std::string* why = nullptr);
} // namespace OpenSr

class OpenSrFeatureVk : public IFeature_Vk
{
  public:
    OpenSrFeatureVk(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters);
    ~OpenSrFeatureVk();

    feature_version Version() override { return { 0, 1, 6 }; } // OSR_RUNTIME_VERSION
    Upscaler GetUpscalerType() const override { return Upscaler::OpenSr; }
    bool IsWithDx12() final { return false; }

  protected:
    bool InitInternal(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Parameter* InParameters) override;
    bool EvaluateInternal(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Parameter* InParameters) override;

  private:
    void* _context = nullptr;
    void* _oldContext = nullptr; // Grow's, until the game's recordings with it are done
    uint64_t _oldSince = 0;
    OsrVkDevice _vkDevice {};
    OsrCreateInfo _createInfo {};
    std::wstring _dlssPath;
    bool _cannotGrow = false;
    uint32_t _maxRenderWidth = 0;
    uint32_t _maxRenderHeight = 0;
    bool _fellBack = false;
    uint32_t _preset = OSR_PRESET_K;
    // the frame's images, pointed to by the OsrFrame textures while Evaluate runs
    OsrVkImage _images[5] {};

    bool OsrAutoExposure() const;
    void Grow();
    void FallBack(const std::string& why);
};
