#include "pch.h"
#include "OpenFG_VkNative.h"
#include "OpenFG_Bridge.h"
#include "OpenFG_VkGuides.h"

#include <State.h>
#include <Config.h>
#include <framegen/IFGFeature_Vk.h>
#include <hooks/Vulkan_Hooks.h>
#include <dlssnr/amd/VulkanPresentExperimental.h>

namespace OpenFG
{

namespace
{

std::mutex s_mutex;
VkPhysicalDevice s_physical = VK_NULL_HANDLE;
VkDevice s_device = VK_NULL_HANDLE;
VkQueue s_queue = VK_NULL_HANDLE;
VkCommandPool s_pool = VK_NULL_HANDLE;
VkCommandBuffer s_cmd = VK_NULL_HANDLE;
VkFence s_fence = VK_NULL_HANDLE;
bool s_pending = false;
// never destroyed with the DLL: the game's device may be gone by then
VkGuides& s_guides = *new VkGuides();
uint32_t s_guidesWidth = 0, s_guidesHeight = 0;

// The FG swapchain the views and semaphores are for; VK_NULL_HANDLE after a release (FFX can hand out the same handle
// again for a new swapchain)
VkSwapchainKHR s_swapchain = VK_NULL_HANDLE;
bool s_usable = false;
std::vector<VkImage> s_images;
std::vector<VkImageView> s_views;
std::vector<VkSemaphore> s_done; // per image: what the present waits for instead of the game's semaphores
// This present's guides come from final-image NR's optical flow (AmdVkPresent::SharesGuides)
bool s_viaNr = false;

bool Formats(VkFormat format)
{
    switch (format)
    {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        return true;
    default:
        return false;
    }
}

// Caller holds s_mutex
bool Settle()
{
    if (!s_pending)
        return true;

    if (vkWaitForFences(s_device, 1, &s_fence, VK_TRUE, 4'000'000'000ull) != VK_SUCCESS)
    {
        LOG_ERROR("OpenFG Vulkan native: the guides of the last frame did not finish");
        return false;
    }

    s_pending = false;
    return true;
}

// Caller holds s_mutex
void ReleaseSwapchain()
{
    Settle();

    for (auto view : s_views)
        if (view != VK_NULL_HANDLE)
            vkDestroyImageView(s_device, view, nullptr);

    for (auto semaphore : s_done)
        if (semaphore != VK_NULL_HANDLE)
            vkDestroySemaphore(s_device, semaphore, nullptr);

    s_views.clear();
    s_done.clear();
    s_images.clear();
    s_swapchain = VK_NULL_HANDLE;
    s_usable = false;
}

// Caller holds s_mutex: views, semaphores and guides for the FG output's current swapchain
bool Setup(IFGFeature_Vk* fg, VkSwapchainKHR swapchain)
{
    ReleaseSwapchain();
    s_swapchain = swapchain;

    const auto format = fg->SwapchainFormat();
    const auto extent = fg->SwapchainExtent();

    if (!Formats(format))
    {
        LOG_WARN("OpenFG Vulkan native: swapchain VkFormat {} is not one the guides take, no frame generation",
                 (int) format);
        return false;
    }

    uint32_t count = 0;

    if (fg->GetSwapchainImages(s_device, swapchain, &count, nullptr) != VK_SUCCESS || count == 0)
        return false;

    s_images.resize(count);

    if (fg->GetSwapchainImages(s_device, swapchain, &count, s_images.data()) != VK_SUCCESS)
        return false;

    s_views.assign(count, VK_NULL_HANDLE);
    s_done.assign(count, VK_NULL_HANDLE);

    for (uint32_t i = 0; i < count; i++)
    {
        VkImageViewCreateInfo view { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = s_images[i];
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkSemaphoreCreateInfo semaphore { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };

        if (vkCreateImageView(s_device, &view, nullptr, &s_views[i]) != VK_SUCCESS ||
            vkCreateSemaphore(s_device, &semaphore, nullptr, &s_done[i]) != VK_SUCCESS)
            return false;
    }

    if (extent.width != s_guidesWidth || extent.height != s_guidesHeight)
    {
        s_guides.Destroy();
        s_guidesWidth = s_guidesHeight = 0;

        if (!s_guides.Create(s_physical, s_device, &VulkanHooks::GetDeviceProcAddr, extent.width, extent.height))
        {
            LOG_ERROR("OpenFG Vulkan native: {}", s_guides.Status());
            return false;
        }

        s_guidesWidth = extent.width;
        s_guidesHeight = extent.height;
    }

    s_usable = true;
    LOG_INFO("OpenFG Vulkan native: guides on the game's swapchain, {}x{} VkFormat {}, {} images", extent.width,
             extent.height, (int) format, count);
    return true;
}

void Barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags source,
             VkPipelineStageFlags target, VkAccessFlags targetAccess)
{
    VkImageMemoryBarrier barrier { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    barrier.dstAccessMask = targetAccess;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdPipelineBarrier(cmd, source, target, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

// Caller holds s_mutex: the guides of `index` on the game's queue after the game's semaphores; the present waits for
// them. false: no guides this frame (the present is left as it was when nothing was submitted).
bool Record(VkQueue queue, VkPresentInfoKHR& present, uint32_t index, bool& valid)
{
    valid = false;

    if (!Settle() || vkResetFences(s_device, 1, &s_fence) != VK_SUCCESS ||
        vkResetCommandBuffer(s_cmd, 0) != VK_SUCCESS)
        return false;

    VkCommandBufferBeginInfo begin { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    if (vkBeginCommandBuffer(s_cmd, &begin) != VK_SUCCESS)
        return false;

    const auto image = s_images[index];
    Barrier(s_cmd, image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    valid = s_guides.Record(s_cmd, s_views[index], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    Barrier(s_cmd, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);

    if (vkEndCommandBuffer(s_cmd) != VK_SUCCESS)
        return false;

    std::vector<VkPipelineStageFlags> stages(present.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    VkSubmitInfo submit { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submit.waitSemaphoreCount = present.waitSemaphoreCount;
    submit.pWaitSemaphores = present.pWaitSemaphores;
    submit.pWaitDstStageMask = stages.data();
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &s_cmd;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &s_done[index];

    if (vkQueueSubmit(queue, 1, &submit, s_fence) != VK_SUCCESS)
    {
        LOG_ERROR("OpenFG Vulkan native: the guides' submit failed");
        valid = false;
        return false;
    }

    s_pending = true;
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &s_done[index];
    return true;
}

void SetGuide(IFGFeature_Vk* fg, FG_ResourceType type, VkImage image, VkImageView view, VkFormat format)
{
    VkFGResource resource {};
    resource.type = type;
    resource.image = image;
    resource.view = view;
    resource.format = format;
    resource.layout = VK_IMAGE_LAYOUT_GENERAL;
    resource.imageWidth = resource.width = s_guidesWidth;
    resource.imageHeight = resource.height = s_guidesHeight;
    resource.validity = FG_ResourceValidity::UntilPresent;
    fg->SetResource(&resource);
}

} // namespace

void VkNativeDevice(VkPhysicalDevice physicalDevice, VkDevice device, VkQueue gameQueue, uint32_t gameFamily)
{
    std::lock_guard<std::mutex> lock(s_mutex);

    if (!VkNative() || device == VK_NULL_HANDLE || gameQueue == VK_NULL_HANDLE || s_device != VK_NULL_HANDLE)
        return;

    VkCommandPoolCreateInfo pool { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = gameFamily;
    VkFenceCreateInfo fence { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };

    if (vkCreateCommandPool(device, &pool, nullptr, &s_pool) != VK_SUCCESS)
        return;

    VkCommandBufferAllocateInfo allocate { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    allocate.commandPool = s_pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;

    if (vkAllocateCommandBuffers(device, &allocate, &s_cmd) != VK_SUCCESS ||
        vkCreateFence(device, &fence, nullptr, &s_fence) != VK_SUCCESS)
    {
        vkDestroyCommandPool(device, s_pool, nullptr);
        s_pool = VK_NULL_HANDLE;
        LOG_ERROR("OpenFG Vulkan native: command buffer or fence could not be made");
        return;
    }

    s_physical = physicalDevice;
    s_device = device;
    s_queue = gameQueue;
    LOG_INFO("OpenFG Vulkan native: guides on the game's queue (family {}), command buffer {:p}", gameFamily,
             (void*) s_cmd);
}

void VkNativeRelease(bool device)
{
    std::lock_guard<std::mutex> lock(s_mutex);

    if (s_device == VK_NULL_HANDLE)
        return;

    ReleaseSwapchain();

    if (!device)
        return;

    s_guides.Destroy();
    s_guidesWidth = s_guidesHeight = 0;
    vkDestroyFence(s_device, s_fence, nullptr);
    vkDestroyCommandPool(s_device, s_pool, nullptr);
    s_fence = VK_NULL_HANDLE;
    s_pool = VK_NULL_HANDLE;
    s_cmd = VK_NULL_HANDLE;
    s_queue = VK_NULL_HANDLE;
    s_device = VK_NULL_HANDLE;
}

void VkNativeFeed(VkQueue queue, VkPresentInfoKHR& present, bool afterNr)
{
    auto& state = State::Instance();
    auto fg = state.currentVkFG;

    // with an upscaler, its inputs feed the FG output as with OpenFGVulkan
    if (s_device == VK_NULL_HANDLE || fg == nullptr || state.currentFeature != nullptr || present.swapchainCount != 1 ||
        present.pImageIndices == nullptr || !fg->OwnsSwapchain(present.pSwapchains[0]))
        return;

    if (queue != s_queue)
    {
        static bool warned = false;

        if (!std::exchange(warned, true))
            LOG_WARN("OpenFG Vulkan native: the game presents from another queue than its device's first, no guides");

        return;
    }

    std::lock_guard<std::mutex> lock(s_mutex);

    if (present.pSwapchains[0] != s_swapchain && !Setup(fg, present.pSwapchains[0]))
        ReleaseSwapchain(), s_swapchain = present.pSwapchains[0];

    const bool enabled = Config::Instance()->IsFGEnabled();
    const uint32_t index = present.pImageIndices[0];
    bool valid = false;

    // NR's optical flow when it makes one for this present (after NR), else our own (before NR changes the image)
    if (!afterNr)
        s_viaNr = enabled && s_usable && AmdVkPresent::SharesGuides(present);

    if (afterNr != s_viaNr)
        return;

    VkImage motion = s_guides.Motion(), depth = s_guides.Depth();
    VkImageView motionView = s_guides.MotionView(), depthView = s_guides.DepthView();

    if (s_viaNr)
    {
        valid = AmdVkPresent::SharedGuides(motion, motionView, depth, depthView);
        static bool logged = false;

        if (valid && !std::exchange(logged, true))
            LOG_INFO("OpenFG Vulkan native: the guides are final-image NR's optical flow");
    }
    // the guides only while FG is on, as on D3D12
    else if (enabled && s_usable && index < s_images.size() && !s_guides.Failed() &&
             !Record(queue, present, index, valid))
    {
        LOG_ERROR("OpenFG Vulkan native: {}", s_guides.Failed() ? s_guides.Status() : "recording the guides failed");
        s_usable = false;
    }

    if (enabled && valid)
        fg->StartNewFrame();

    if (!valid && fg->IsActive())
        fg->Deactivate();

    if (!valid && enabled)
        return;

    const auto extent = fg->SwapchainExtent();
    FG_Constants constants {};
    constants.flags |= FG_Flags::DisplayResolutionMVs;
    constants.displayWidth = extent.width;
    constants.displayHeight = extent.height;
    fg->EvaluateState(constants);

    if (!enabled)
    {
        // with FG off nothing of OpenFG reports: the game's rate then, for a report of a slow game
        static double since = 0.0, last = 0.0;
        static uint32_t presents = 0;
        const double now = Util::MillisecondsNow();

        presents++;

        // FG was on meanwhile (or the game stood still): counted from here
        if (now - last > 1000.0)
        {
            since = now;
            presents = 0;
        }
        else if (now - since >= 5000.0)
        {
            LOG_INFO("OpenFG Vulkan native: FG off, the game presents {:.1f} frames/s",
                     presents * 1000.0 / (now - since));
            since = now;
            presents = 0;
        }

        last = now;
        return;
    }

    if (!fg->IsActive() && !fg->IsPaused())
        fg->Activate();

    // Optical flow has no camera: an identity view, a nominal projection and pixel motion at output size. OpenFG keeps
    // its history over the flow's scene cuts (as on D3D12).
    fg->SetCameraValues(0.1f, 1000.0f, 1.5707963f, float(extent.width) / float(std::max(extent.height, 1u)));
    fg->SetFrameTimeDelta(state.lastFGFrameTime);
    fg->SetMVScale(1.0f, 1.0f);
    fg->SetJitter(0.0f, 0.0f);
    fg->SetReset(0);
    fg->SetInterpolationRect(extent.width, extent.height);
    SetGuide(fg, FG_ResourceType::Velocity, motion, motionView, VK_FORMAT_R16G16_SFLOAT);
    SetGuide(fg, FG_ResourceType::Depth, depth, depthView, VK_FORMAT_R32_SFLOAT);
}

} // namespace OpenFG
