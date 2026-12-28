#pragma once
#include <State.h>

#include <vulkan/vulkan.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

// The game's live Vulkan devices a runtime's setup went into at vkCreateDevice (OpenSR, OpenRR), and why the last one
// without it did not get it.
class VkMadeDevices
{
  public:
    struct Made
    {
        VkDevice device = VK_NULL_HANDLE;
        VkPhysicalDevice physical = VK_NULL_HANDLE;
        // the runtime's queue and the instance's version, where the runtime asks for them
        uint32_t queueFamily = 0;
        uint32_t queueIndex = 0;
        uint32_t apiVersion = 0;
    };

    void Add(const Made& made)
    {
        std::lock_guard lock(_mutex);
        _made.push_back(made);
        _refusal.clear();
    }

    void Refuse(const std::string& why)
    {
        std::lock_guard lock(_mutex);
        _refusal = why;
    }

    // The device is gone, or it is a new one at an old one's address.
    void Forget(VkDevice device)
    {
        std::lock_guard lock(_mutex);
        std::erase_if(_made, [device](const Made& made) { return made.device == device; });
    }

    Made Find(VkDevice device)
    {
        std::lock_guard lock(_mutex);
        const auto it = std::ranges::find(_made, device, &Made::device);
        return it != _made.end() ? *it : Made {};
    }

    // Why this device cannot be used, empty when it was made for the runtime. A null one asks about the device the game
    // runs NGX on, before that about the last one made; physicalDevice, when not asked about, becomes the device's.
    std::string Refusal(VkDevice device, VkPhysicalDevice& physicalDevice)
    {
        const bool asked = physicalDevice != VK_NULL_HANDLE && device == VK_NULL_HANDLE;
        if (device == VK_NULL_HANDLE)
            device = State::Instance().currentVkDevice;

        std::lock_guard lock(_mutex);
        const auto it = std::ranges::find_if(_made.rbegin(), _made.rend(), [device](const Made& made)
                                             { return device == VK_NULL_HANDLE || made.device == device; });
        if (it != _made.rend())
        {
            if (!asked)
                physicalDevice = it->physical;
            return {};
        }
        if (!_refusal.empty())
            return _refusal;
        if (device != VK_NULL_HANDLE)
            return "the game's Vulkan device was not made for the runtime";
        return physicalDevice == VK_NULL_HANDLE ? "no Vulkan device yet" : "";
    }

  private:
    std::mutex _mutex;
    std::vector<Made> _made;
    std::string _refusal;
};
