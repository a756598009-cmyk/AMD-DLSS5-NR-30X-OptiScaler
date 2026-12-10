#include "pch.h"
#include "OpenFG_VkMulti.h"
#include "OpenFG_Bridge.h"

#include <Config.h>
#include <State.h>
#include <Util.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <vector>

namespace OpenFG
{

namespace
{

constexpr uint32_t kSlots = 3;                  // real frames whose extra frames can be in flight
constexpr uint32_t kMaxExtra = MaxGenerated - 1; // frames 2..5
constexpr uint32_t kRing = 16;                  // our presents in flight

struct Slot
{
    VkImage images[kMaxExtra] {};
    VkDeviceMemory memory[kMaxExtra] {};
    uint32_t count = 0;
    bool busy = false; // a job of it waits or is being presented
};

struct Job
{
    uint32_t seq = 0;
    uint32_t count = 0; // generated frames, 2..5
    uint32_t slot = 0;
};

struct RingEntry
{
    VkCommandBuffer copy = VK_NULL_HANDLE, own = VK_NULL_HANDLE;
    VkFence copyFence = VK_NULL_HANDLE, ownFence = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE, released = VK_NULL_HANDLE, done = VK_NULL_HANDLE;
};

std::mutex s_mutex;
VkPhysicalDevice s_physical = VK_NULL_HANDLE;
VkDevice s_device = VK_NULL_HANDLE;
VkQueue s_queue = VK_NULL_HANDLE;
uint32_t s_family = UINT32_MAX, s_gameFamily = UINT32_MAX;
VkCommandPool s_copyPool = VK_NULL_HANDLE, s_ownPool = VK_NULL_HANDLE;
RingEntry s_ring[kRing] {};
uint32_t s_ringNext = 0;
VkBuffer s_marker = VK_NULL_HANDLE;
VkDeviceMemory s_markerMemory = VK_NULL_HANDLE;
volatile uint32_t* s_markerValue = nullptr; // number of the last real frame whose frames the GPU finished

// swapchain
std::atomic<bool> s_on { false };
VkFormat s_format = VK_FORMAT_UNDEFINED;
VkExtent2D s_extent {};
uint32_t s_presentFamily = UINT32_MAX;
bool s_concurrent = false;
Slot s_slots[kSlots] {};
uint32_t s_nextSlot = 0;

// callback (game thread) -> presenter
std::deque<Job> s_jobs;
uint32_t s_seq = 0;
bool s_pending = false;
Job s_pendingJob {};
double s_lastBegin = 0.0;
double s_intervals[15] {};
uint32_t s_intervalCount = 0;
double s_realInterval = 0.0; // ms, median of the last callback intervals
uint32_t s_slotBusy = 0, s_noImages = 0;

// presenter thread
std::atomic<uint64_t> s_presents { 0 };
bool s_hasCurrent = false;
Job s_current {};
double s_currentStart = 0.0, s_currentStep = 0.0; // the entry's generated present, the spacing of its presents
uint32_t s_seqAtStart = 0;                        // last finished job then (catch-up without a job of its own)
uint32_t s_currentEntries[kMaxExtra] {};
uint32_t s_currentPresented = 0;
uint32_t s_entryCount = 1; // generated frames of the entry whose real frame comes next
std::atomic<uint32_t> s_lastCount { 1 }; // and of the last real frame presented
VkSwapchainKHR s_imagesOf = VK_NULL_HANDLE;
std::vector<VkImage> s_swapchainImages;

struct Counters
{
    uint64_t reals = 0, generated = 0, expected = 0, extras = 0, extraFailed = 0, catchUps = 0, skipped = 0;
    double lateSum = 0.0, lateMax = 0.0;
} s_counts;
double s_lastReport = 0.0;

bool OnPresenterThread()
{
    // FFX names its thread right after making it, before it gets its first frame
    thread_local int known = -1;

    if (known < 0)
    {
        PWSTR name = nullptr;
        known = SUCCEEDED(GetThreadDescription(GetCurrentThread(), &name)) && name != nullptr &&
                wcsstr(name, L"AMD FSR Presenter") != nullptr;

        if (name != nullptr)
            LocalFree(name);

        // FFX makes a new one each time FG is switched on: it starts with a generated present
        if (known == 1)
        {
            s_presents = 0;
            LOG_INFO("OpenFG Vulkan: FFX presenter thread {}, its presents counted from here", GetCurrentThreadId());
        }
    }

    return known == 1;
}

int32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags flags)
{
    VkPhysicalDeviceMemoryProperties properties {};
    vkGetPhysicalDeviceMemoryProperties(s_physical, &properties);

    for (uint32_t i = 0; i < properties.memoryTypeCount; i++)
    {
        if ((bits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & flags) == flags)
            return (int32_t) i;
    }

    return -1;
}

bool NewerDone(uint32_t seq) { return s_markerValue != nullptr && (int32_t) (*s_markerValue - seq) > 0; }

// Until `target` (ms) or until the GPU finished a newer real frame (true: catch up)
bool WaitUntil(double target, uint32_t seq)
{
    thread_local HANDLE timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    for (;;)
    {
        if (NewerDone(seq))
            return true;

        const double left = target - Util::MillisecondsNow();

        if (left <= 0.0)
            return false;

        if (left > 1.2 && timer != nullptr)
        {
            LARGE_INTEGER due {};
            due.QuadPart = -(LONGLONG) (std::min(left - 1.0, 1.0) * 10000.0);
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 50);
        }
        else
        {
            YieldProcessor();
        }
    }
}

void DestroySlots()
{
    for (auto& slot : s_slots)
    {
        for (uint32_t i = 0; i < slot.count; i++)
        {
            vkDestroyImage(s_device, slot.images[i], nullptr);
            vkFreeMemory(s_device, slot.memory[i], nullptr);
        }

        slot = {};
    }
}

bool GrowSlot(Slot& slot, uint32_t count)
{
    for (; slot.count < count; slot.count++)
    {
        const uint32_t families[2] = { s_gameFamily, s_family };
        VkImageCreateInfo info { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = s_format;
        info.extent = { s_extent.width, s_extent.height, 1 };
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        // as the FFX interpolation output the runtime writes frame 1 to
        info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                     VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        info.sharingMode = s_family != s_gameFamily ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
        info.queueFamilyIndexCount = s_family != s_gameFamily ? 2 : 0;
        info.pQueueFamilyIndices = families;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkImage image = VK_NULL_HANDLE;
        if (vkCreateImage(s_device, &info, nullptr, &image) != VK_SUCCESS)
            return false;

        VkMemoryRequirements requirements {};
        vkGetImageMemoryRequirements(s_device, image, &requirements);
        VkMemoryAllocateInfo allocate { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        allocate.allocationSize = requirements.size;
        const int32_t type = MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkDeviceMemory memory = VK_NULL_HANDLE;

        if (type < 0 || (allocate.memoryTypeIndex = (uint32_t) type,
                         vkAllocateMemory(s_device, &allocate, nullptr, &memory) != VK_SUCCESS) ||
            vkBindImageMemory(s_device, image, memory, 0) != VK_SUCCESS)
        {
            if (memory != VK_NULL_HANDLE)
                vkFreeMemory(s_device, memory, nullptr);

            vkDestroyImage(s_device, image, nullptr);
            return false;
        }

        slot.images[slot.count] = image;
        slot.memory[slot.count] = memory;
    }

    return true;
}

void ImageBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags srcAccess,
                  VkAccessFlags dstAccess, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
                  uint32_t srcFamily = VK_QUEUE_FAMILY_IGNORED, uint32_t dstFamily = VK_QUEUE_FAMILY_IGNORED)
{
    VkImageMemoryBarrier barrier { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = srcFamily;
    barrier.dstQueueFamilyIndex = dstFamily;
    barrier.image = image;
    barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

// Presenter thread: the copies of the current job are done, its images can be written again
void FinishCurrent()
{
    if (!s_hasCurrent)
        return;

    for (uint32_t i = 0; i < s_currentPresented; i++)
    {
        auto& entry = s_ring[s_currentEntries[i]];
        VkFence fences[2] = { entry.copyFence, entry.ownFence };
        vkWaitForFences(s_device, entry.own != VK_NULL_HANDLE ? 2 : 1, fences, VK_TRUE, 200'000'000ull);
    }

    std::lock_guard<std::mutex> lock(s_mutex);
    s_slots[s_current.slot].busy = false;
    s_hasCurrent = false;
}

// Presenter thread: one of our frames, copied into a newly acquired swapchain image and presented on FFX's queue
VkResult PresentExtra(VkQueue queue, VkSwapchainKHR swapchain, VkImage source, PFN_vkQueuePresentKHR present,
                      PFN_vkAcquireNextImageKHR acquire, PFN_vkGetSwapchainImagesKHR getImages, uint32_t& entryIndex)
{
    entryIndex = s_ringNext++ % kRing;
    auto& entry = s_ring[entryIndex];
    VkFence fences[2] = { entry.copyFence, entry.ownFence };
    const uint32_t fenceCount = entry.own != VK_NULL_HANDLE ? 2 : 1;
    vkWaitForFences(s_device, fenceCount, fences, VK_TRUE, 1'000'000'000ull);

    if (s_imagesOf != swapchain)
    {
        uint32_t count = 0;
        getImages(s_device, swapchain, &count, nullptr);
        s_swapchainImages.resize(count);
        getImages(s_device, swapchain, &count, s_swapchainImages.data());
        s_imagesOf = swapchain;
    }

    uint32_t index = 0;
    VkResult result = acquire(s_device, swapchain, UINT64_MAX, entry.acquired, VK_NULL_HANDLE, &index);

    if ((result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) || index >= s_swapchainImages.size())
        return result == VK_SUCCESS ? VK_ERROR_OUT_OF_DATE_KHR : result;

    const VkImage target = s_swapchainImages[index];
    const bool handOver = !s_concurrent && s_presentFamily != s_family && entry.own != VK_NULL_HANDLE;

    vkResetFences(s_device, fenceCount, fences);
    vkResetCommandBuffer(entry.copy, 0);
    VkCommandBufferBeginInfo begin { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(entry.copy, &begin);
    ImageBarrier(entry.copy, source, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_WRITE_BIT,
                 VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    ImageBarrier(entry.copy, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageCopy region {};
    region.srcSubresource = region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.extent = { s_extent.width, s_extent.height, 1 };
    vkCmdCopyImage(entry.copy, source, VK_IMAGE_LAYOUT_GENERAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    // released to FFX's present queue when its family differs
    ImageBarrier(entry.copy, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                 VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                 handOver ? s_family : VK_QUEUE_FAMILY_IGNORED, handOver ? s_presentFamily : VK_QUEUE_FAMILY_IGNORED);
    vkEndCommandBuffer(entry.copy);

    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &entry.acquired;
    submit.pWaitDstStageMask = &waitStage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &entry.copy;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = handOver ? &entry.released : &entry.done;

    if ((result = vkQueueSubmit(s_queue, 1, &submit, entry.copyFence)) != VK_SUCCESS)
        return result;

    if (handOver)
    {
        vkResetCommandBuffer(entry.own, 0);
        vkBeginCommandBuffer(entry.own, &begin);
        ImageBarrier(entry.own, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, 0, 0,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, s_family, s_presentFamily);
        vkEndCommandBuffer(entry.own);
        submit.pWaitSemaphores = &entry.released;
        submit.pCommandBuffers = &entry.own;
        submit.pSignalSemaphores = &entry.done;

        if ((result = vkQueueSubmit(queue, 1, &submit, entry.ownFence)) != VK_SUCCESS)
            return result;
    }

    VkPresentInfoKHR info { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    info.waitSemaphoreCount = 1;
    info.pWaitSemaphores = &entry.done;
    info.swapchainCount = 1;
    info.pSwapchains = &swapchain;
    info.pImageIndices = &index;
    return present(queue, &info);
}

void Report()
{
    auto& c = s_counts;
    const double now = Util::MillisecondsNow();

    if (now - s_lastReport < 5000.0 || c.reals == 0)
        return;

    uint32_t slotBusy, noImages;
    double interval;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        slotBusy = std::exchange(s_slotBusy, 0);
        noImages = std::exchange(s_noImages, 0);
        interval = s_realInterval;
    }

    LOG_INFO("OpenFG Vulkan pacing: {}X now, {} real, {} generated presented (expected {}: frames per real as made), "
             "{} of ours ({} failed), catch-up {}, skipped {}, real present late avg {:.2f} / max {:.2f} ms, real "
             "interval {:.2f} ms, no free set {}, no images {}",
             s_lastCount.load() + 1, c.reals, c.generated,
             c.expected, c.extras, c.extraFailed, c.catchUps, c.skipped, c.lateSum / (double) c.reals, c.lateMax,
             interval, slotBusy, noImages);
    c = {};
    s_lastReport = now;
}

} // namespace

bool VkMultiWanted()
{
    // the native route keeps the queue at 2X too: its multiplier is changed live from any start
    return VkWanted() && (Config::Instance()->OpenFGMultiplier.value_or_default() >= 3 || VkNative());
}

void VkMultiDevice(VkPhysicalDevice physicalDevice, VkDevice device, VkQueue queue, uint32_t family,
                   uint32_t gameFamily)
{
    std::lock_guard<std::mutex> lock(s_mutex);

    if (queue == VK_NULL_HANDLE || device == VK_NULL_HANDLE || !VkEnabled(device))
        return;

    s_physical = physicalDevice;
    s_device = device;
    s_family = family;
    s_gameFamily = gameFamily;

    VkCommandPoolCreateInfo pool { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = family;
    VkBufferCreateInfo buffer { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    buffer.size = 256;
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    buffer.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    bool ok = vkCreateCommandPool(device, &pool, nullptr, &s_copyPool) == VK_SUCCESS &&
              vkCreateBuffer(device, &buffer, nullptr, &s_marker) == VK_SUCCESS;

    if (ok)
    {
        VkMemoryRequirements requirements {};
        vkGetBufferMemoryRequirements(device, s_marker, &requirements);
        const int32_t type = MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkMemoryAllocateInfo allocate { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = (uint32_t) std::max(type, 0);
        void* mapped = nullptr;
        ok = type >= 0 && vkAllocateMemory(device, &allocate, nullptr, &s_markerMemory) == VK_SUCCESS &&
             vkBindBufferMemory(device, s_marker, s_markerMemory, 0) == VK_SUCCESS &&
             vkMapMemory(device, s_markerMemory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS;
        s_markerValue = (volatile uint32_t*) mapped;

        if (s_markerValue != nullptr)
            *s_markerValue = 0;
    }

    for (auto& entry : s_ring)
    {
        if (!ok)
            break;

        VkCommandBufferAllocateInfo allocate { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        allocate.commandPool = s_copyPool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 1;
        VkFenceCreateInfo fence { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VkSemaphoreCreateInfo semaphore { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };

        ok = vkAllocateCommandBuffers(device, &allocate, &entry.copy) == VK_SUCCESS &&
             vkCreateFence(device, &fence, nullptr, &entry.copyFence) == VK_SUCCESS &&
             vkCreateFence(device, &fence, nullptr, &entry.ownFence) == VK_SUCCESS &&
             vkCreateSemaphore(device, &semaphore, nullptr, &entry.acquired) == VK_SUCCESS &&
             vkCreateSemaphore(device, &semaphore, nullptr, &entry.released) == VK_SUCCESS &&
             vkCreateSemaphore(device, &semaphore, nullptr, &entry.done) == VK_SUCCESS;
    }

    if (!ok)
    {
        LOG_ERROR("OpenFG Vulkan: objects for 3X+ could not be made, 2X only");
        s_queue = VK_NULL_HANDLE;
        return;
    }

    s_queue = queue;
    LOG_INFO("OpenFG Vulkan: queue family {} for the 3X+ copies, the multiplier changes live", family);
}

void VkMultiSwapchain(VkFormat format, VkExtent2D extent, uint32_t presentFamily, bool concurrent)
{
    std::lock_guard<std::mutex> lock(s_mutex);

    if (s_queue == VK_NULL_HANDLE)
        return;

    s_format = format;
    s_extent = extent;
    s_presentFamily = presentFamily;
    s_concurrent = concurrent;
    bool ok = true;

    // the hand-over barrier runs on FFX's present queue
    if (!concurrent && presentFamily != s_family)
    {
        VkCommandPoolCreateInfo pool { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pool.queueFamilyIndex = presentFamily;
        ok = vkCreateCommandPool(s_device, &pool, nullptr, &s_ownPool) == VK_SUCCESS;

        for (auto& entry : s_ring)
        {
            VkCommandBufferAllocateInfo allocate { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
            allocate.commandPool = s_ownPool;
            allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocate.commandBufferCount = 1;
            ok = ok && vkAllocateCommandBuffers(s_device, &allocate, &entry.own) == VK_SUCCESS;
        }
    }

    s_presents = 0;
    s_on = ok;
    LOG_INFO("OpenFG Vulkan: 3X+ on this swapchain {}x{} (present queue family {}{})", extent.width, extent.height,
             presentFamily, ok ? "" : ", failed: 2X only");
}

void VkMultiRelease(bool device)
{
    s_on = false;
    std::lock_guard<std::mutex> lock(s_mutex);

    if (s_device == VK_NULL_HANDLE)
        return;

    if (s_queue != VK_NULL_HANDLE)
        vkQueueWaitIdle(s_queue);

    DestroySlots();
    s_jobs.clear();
    s_pending = false;
    s_hasCurrent = false;
    s_currentStart = 0.0;
    s_entryCount = 1;
    s_imagesOf = VK_NULL_HANDLE;
    s_swapchainImages.clear();
    s_lastBegin = 0.0;
    s_intervalCount = 0;
    s_realInterval = 0.0;

    for (auto& entry : s_ring)
        entry.own = VK_NULL_HANDLE;

    if (s_ownPool != VK_NULL_HANDLE)
        vkDestroyCommandPool(s_device, s_ownPool, nullptr);

    s_ownPool = VK_NULL_HANDLE;

    if (!device)
        return;

    for (auto& entry : s_ring)
    {
        vkDestroyFence(s_device, entry.copyFence, nullptr);
        vkDestroyFence(s_device, entry.ownFence, nullptr);
        vkDestroySemaphore(s_device, entry.acquired, nullptr);
        vkDestroySemaphore(s_device, entry.released, nullptr);
        vkDestroySemaphore(s_device, entry.done, nullptr);
        entry = {};
    }

    if (s_copyPool != VK_NULL_HANDLE)
        vkDestroyCommandPool(s_device, s_copyPool, nullptr);

    if (s_marker != VK_NULL_HANDLE)
        vkDestroyBuffer(s_device, s_marker, nullptr);

    if (s_markerMemory != VK_NULL_HANDLE)
        vkFreeMemory(s_device, s_markerMemory, nullptr);

    s_copyPool = VK_NULL_HANDLE;
    s_marker = VK_NULL_HANDLE;
    s_markerMemory = VK_NULL_HANDLE;
    s_markerValue = nullptr;
    s_queue = VK_NULL_HANDLE;
    s_device = VK_NULL_HANDLE;
}

bool VkMultiReady() { return s_queue != VK_NULL_HANDLE; }

bool VkMultiOn() { return s_on; }

uint32_t VkMultiGenerated() { return s_lastCount; }

uint32_t VkMultiBegin(VkCommandBuffer cmd, VkImage* extras)
{
    if (!s_on)
        return 1;

    std::lock_guard<std::mutex> lock(s_mutex);
    s_pending = false;

    const double now = Util::MillisecondsNow();

    if (s_lastBegin > 0.0 && now - s_lastBegin < 200.0)
    {
        s_intervals[s_intervalCount++ % std::size(s_intervals)] = now - s_lastBegin;
        double sorted[std::size(s_intervals)];
        const uint32_t n = std::min<uint32_t>(s_intervalCount, (uint32_t) std::size(s_intervals));
        std::copy_n(s_intervals, n, sorted);
        std::nth_element(sorted, sorted + n / 2, sorted + n);
        s_realInterval = sorted[n / 2];
    }

    s_lastBegin = now;

    const uint32_t count = (uint32_t) std::clamp(Config::Instance()->OpenFGMultiplier.value_or_default(), 2, 6) - 1;

    if (count < 2 || State::Instance().fgOnlyGenerated)
        return 1;

    uint32_t slot = kSlots;

    for (uint32_t i = 0; i < kSlots && slot == kSlots; i++)
    {
        if (!s_slots[(s_nextSlot + i) % kSlots].busy)
            slot = (s_nextSlot + i) % kSlots;
    }

    // all sets wait for presents FFX may never make (FG paused, entries dropped): the oldest waiting one goes
    if (slot == kSlots && !s_jobs.empty())
    {
        slot = s_jobs.front().slot;
        s_jobs.pop_front();
        s_slots[slot].busy = false;
    }

    if (slot == kSlots)
    {
        s_slotBusy++;
        return 1;
    }

    if (!GrowSlot(s_slots[slot], count - 1))
    {
        if (s_noImages++ == 0)
            LOG_WARN("OpenFG Vulkan: images for {}X could not be made, 2X this frame", count + 1);

        return 1;
    }

    s_nextSlot = (slot + 1) % kSlots;

    for (uint32_t i = 0; i < count - 1; i++)
    {
        extras[i] = s_slots[slot].images[i];
        // the copies of their last use are done (the set was free), earlier writes on this queue come first
        ImageBarrier(cmd, extras[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_WRITE_BIT,
                     VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    }

    s_pending = true;
    s_pendingJob = { 0, count, slot };
    return count;
}

void VkMultiEnd(VkCommandBuffer cmd, uint32_t generated)
{
    std::lock_guard<std::mutex> lock(s_mutex);

    if (!std::exchange(s_pending, false) || generated != s_pendingJob.count || s_marker == VK_NULL_HANDLE)
        return;

    // the frame's number once the GPU finished its generated frames
    VkMemoryBarrier barrier { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0,
                         nullptr, 0, nullptr);
    s_pendingJob.seq = ++s_seq;
    vkCmdFillBuffer(cmd, s_marker, 0, 4, s_pendingJob.seq);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr,
                         0, nullptr);

    s_slots[s_pendingJob.slot].busy = true;
    s_jobs.push_back(s_pendingJob);

    // a job FFX never presents (its entry dropped): its set frees when a newer one is picked
    while (s_jobs.size() > kSlots)
    {
        s_slots[s_jobs.front().slot].busy = false;
        s_jobs.pop_front();
    }
}

VkResult VkMultiPresent(VkQueue queue, const VkPresentInfoKHR* info, PFN_vkQueuePresentKHR present,
                        PFN_vkAcquireNextImageKHR acquire, PFN_vkGetSwapchainImagesKHR getImages,
                        uint32_t& extraPresents)
{
    extraPresents = 0;

    if (!s_on || info == nullptr || info->swapchainCount != 1 || !OnPresenterThread())
        return present(queue, info);

    auto& c = s_counts;
    // FFX presents every real frame as [generated, real] from this thread
    const bool generatedSlot = (++s_presents & 1) != 0;

    if (!generatedSlot)
    {
        // FFX's real present: after our frames, at its time (FFX itself no longer waits, VkMultiOn); 2X live too
        if (s_currentStart > 0.0)
        {
            const double target = s_currentStart + s_currentStep * s_entryCount;

            if (WaitUntil(target, s_hasCurrent ? s_current.seq : s_seqAtStart))
                c.catchUps++;

            const double late = Util::MillisecondsNow() - target;
            c.lateSum += std::max(late, 0.0);
            c.lateMax = std::max(c.lateMax, late);
            s_currentStart = 0.0;
        }

        FinishCurrent();

        c.reals++;
        s_lastCount = std::exchange(s_entryCount, 1);
        c.expected += s_lastCount.load();
        const VkResult result = present(queue, info);
        Report();
        return result;
    }

    // FFX's generated present (frame 1): now, then frames 2..N of the oldest real frame the GPU finished
    FinishCurrent();
    const double start = Util::MillisecondsNow();
    VkResult result = present(queue, info);
    c.generated++;
    s_entryCount = 1;

    {
        std::lock_guard<std::mutex> lock(s_mutex);
        const uint32_t done = s_markerValue != nullptr ? *s_markerValue : 0;
        const auto finished = std::count_if(s_jobs.begin(), s_jobs.end(),
                                            [&](const Job& job) { return (int32_t) (done - job.seq) >= 0; });

        // FFX presents real frames in order and drops one only when its presenter falls a frame behind: the oldest
        // finished job is this entry's (with vsync the presenter runs a frame behind the GPU, the next one is
        // finished too). Three finished: FFX dropped entries, the newest is taken.
        for (auto take = finished >= 3 ? finished : std::min<decltype(finished)>(finished, 1); take > 0; take--)
        {
            if (s_hasCurrent)
            {
                s_slots[s_current.slot].busy = false;
                c.skipped++;
            }

            s_current = s_jobs.front();
            s_hasCurrent = true;
            s_jobs.pop_front();
        }

        s_entryCount = s_hasCurrent ? s_current.count : 1;
        s_currentStep = 0.95 * s_realInterval / (double) (s_entryCount + 1);
        s_seqAtStart = done;
    }

    s_currentStart = start;
    s_currentPresented = 0;

    if (!s_hasCurrent)
        return result;

    for (uint32_t k = 2; k <= s_current.count; k++)
    {
        if (WaitUntil(start + s_currentStep * (k - 1), s_current.seq))
            c.catchUps++;

        uint32_t entry = 0;
        const VkResult extra = PresentExtra(queue, info->pSwapchains[0], s_slots[s_current.slot].images[k - 2],
                                            present, acquire, getImages, entry);
        s_currentEntries[s_currentPresented++] = entry;

        if (extra != VK_SUCCESS && extra != VK_SUBOPTIMAL_KHR)
        {
            c.extraFailed++;

            // the game recreates the swapchain from what FFX tells it next
            if (result == VK_SUCCESS)
                result = extra;

            break;
        }

        c.extras++;
        c.generated++;
        extraPresents++;

        if (result == VK_SUCCESS && extra == VK_SUBOPTIMAL_KHR)
            result = extra;
    }

    return result;
}

} // namespace OpenFG
