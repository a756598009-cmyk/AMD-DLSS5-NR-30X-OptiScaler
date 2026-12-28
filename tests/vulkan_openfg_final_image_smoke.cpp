#define NOMINMAX
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <dbghelp.h>

// OpenFG on the Vulkan final image ([FrameGen] OpenFGVulkanFinalImage). Run in a folder holding OptiScaler.dll,
// OptiScaler.ini, an NR runtime, OpenFgRuntime.dll with openfg\ and nvngx_dlssg.dll. A Vulkan window presents a
// sliding block from a thread that never pumps messages; the run goes through steady frames, a resize, a swapchain
// made again at the same size, minimize and restore, and checks that OpenFG's child window shows. The frame counts
// per real frame are in OptiScaler.log (the pacer's "presents/s" lines). No input is sent. Exit code: failed steps.
// "native" ([FrameGen] OpenFGVulkanNative): no child window; OpenFG generates on the FSR FG swapchain that took the
// game's, the pacing lines of OpenFG_VkMulti are checked (x<N>: the INI's multiplier) and "live" changes the multiplier
// through OptiScaler.pdb (6X, 2X, 3X, 4X, 5X, back). "validate": the Khronos validation layer, its errors fail the run.
// "allqueues": the device asks for every queue of every family, as Detroit: Become Human; a second thread submits on all
// of the graphics family's but the first. "failswap": FSR FG's swapchain is refused (OPENFG_TEST_SWAPCHAIN_FAIL), the
// native route must give way to the D3D12 child window (run it without "native", the INI's native key on).
// "cap<N>": the game holds itself to N real frames a second, as Detroit: Become Human does at 60. "toggle" (native):
// OpenFG switched off and on again through OptiScaler.pdb, as the menu's checkbox does; with it off the game must run as
// without FG, and as before once it is on again. "counter" (native, INI with ShowFps): the frame rates the performance
// overlay shows (MenuCommon::shownFps / shownBaseFps) against the real frames measured here and the presents of the
// pacing lines. "menu" (with toggle): OptiScaler's menu open during the switching (MenuCommon::_isVisible).
// "load<N>": N ms of GPU work a frame (buffer fills, in submits of about 2 ms), "cpu<N>": N ms of CPU work, "ahead":
// two frames in flight. "quiet": the window is shown without activating it and no key is sent.

namespace
{
HWND game = nullptr;
std::atomic<bool> stopRender { false }, recreate { false }, renderFailed { false };
std::atomic<int> frames { 0 };
// the longest time between two of the game's presents in the current phase (a stall at a switch shows there), us
std::atomic<long long> lastPresentUs { 0 }, longestUs { 0 };
// "immediate": the game presents without vsync, as Detroit: Become Human was set up
bool immediate = false;
bool native = false, live = false, validate = false, allQueues = false, failSwap = false, toggle = false,
     counter = false, menu = false, quiet = false, ahead = false;
int cap = 0, load = 0, cpu = 0;
std::atomic<int> sideSubmits { 0 };
int multiplier = 2;
int failures = 0;
std::atomic<int> validationErrors { 0 }, validationWarnings { 0 };

void Print(const char* format, auto... values)
{
    SYSTEMTIME now;
    GetLocalTime(&now);
    std::printf("%02u:%02u:%02u.%03u ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    std::printf(format, values...);
    std::printf("\n");
    std::fflush(stdout);
}

void Step(const char* name, bool ok)
{
    Print("%s %s", ok ? "PASS" : "FAIL", name);
    failures += ok ? 0 : 1;
}

// Windows hands the foreground only to the process of the last input: a bare Alt tap makes it this one. OpenFG,
// as XeFG, stops while the game window is in the background.
void Focus()
{
    if (quiet)
        return;
    keybd_event(VK_MENU, 0, 0, 0);
    keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
    SetForegroundWindow(game);
}

LRESULT CALLBACK GameProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_APP)
    {
        DestroyWindow(window);
        PostQuitMessage(0);
        return 0;
    }
    if (message == WM_CLOSE)
        return 0;
    return DefWindowProcW(window, message, wparam, lparam);
}

void Gui(HANDLE ready)
{
    WNDCLASSW type {};
    type.lpfnWndProc = GameProc;
    type.hInstance = GetModuleHandleW(nullptr);
    type.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    type.lpszClassName = L"OptiVulkanOpenFGSmoke";
    RegisterClassW(&type);
    RECT rect { 0, 0, 1280, 720 };
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    game = CreateWindowW(type.lpszClassName, L"Opti Vulkan OpenFG smoke", WS_OVERLAPPEDWINDOW, 40, 40,
                         rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, type.hInstance, nullptr);
    ShowWindow(game, quiet ? SW_SHOWNOACTIVATE : SW_SHOW);
    Focus();
    SetEvent(ready);
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

#define VK_CHECK(call)                                                                                                 \
    do                                                                                                                 \
    {                                                                                                                  \
        const VkResult checked = (call);                                                                               \
        if (checked != VK_SUCCESS)                                                                                     \
        {                                                                                                              \
            Print("render: %s returned %d", #call, (int) checked);                                                     \
            return false;                                                                                              \
        }                                                                                                              \
    } while (false)

struct Renderer
{
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = UINT32_MAX;
    VkSurfaceFormatKHR format {};
    VkSwapchainKHR chain = VK_NULL_HANDLE;
    VkExtent2D extent {};
    std::vector<VkImage> images;
    std::vector<VkSemaphore> acquired, rendered;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer commands[2] {};
    VkFence fences[2] {};
    uint32_t frameSlot = 0;
    VkBuffer heavy = VK_NULL_HANDLE;
    VkDeviceMemory heavyMemory = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> work; // load: one submit each
    VkBuffer bar = VK_NULL_HANDLE;
    VkDeviceMemory barMemory = VK_NULL_HANDLE;
    uint32_t acquireSlot = 0;
    int position = 0;
    std::vector<VkQueue> side; // allqueues: the graphics family's queues after the first

    // allqueues: empty submits with a fence, and waits for idle, on every one of `side` beside the render thread
    bool Side()
    {
        VkFenceCreateInfo fenceInfo { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkFence sideFence = VK_NULL_HANDLE;
        VK_CHECK(vkCreateFence(device, &fenceInfo, nullptr, &sideFence));
        bool ok = true;
        while (ok && !stopRender)
            for (size_t i = 0; ok && i < side.size(); ++i)
            {
                VkSubmitInfo submit { VK_STRUCTURE_TYPE_SUBMIT_INFO };
                ok = vkQueueSubmit(side[i], 1, &submit, sideFence) == VK_SUCCESS &&
                     vkWaitForFences(device, 1, &sideFence, VK_TRUE, 5'000'000'000ull) == VK_SUCCESS &&
                     vkResetFences(device, 1, &sideFence) == VK_SUCCESS &&
                     (i % 2 == 0 || vkQueueWaitIdle(side[i]) == VK_SUCCESS);
                ++sideSubmits;
                Sleep(1);
            }
        vkDestroyFence(device, sideFence, nullptr);
        if (!ok)
            Print("render: a submit on the other graphics queues failed");
        return ok;
    }

    // cap<N>: frame starts on a 1/N s grid; a frame later than a whole step starts the grid again
    void Hold()
    {
        using clock = std::chrono::steady_clock;
        static clock::time_point next = clock::now();
        static HANDLE timer =
            CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        const auto step = std::chrono::nanoseconds(1'000'000'000 / cap);
        auto now = clock::now();
        if (now > next + step)
            next = now;
        while ((now = clock::now()) < next)
        {
            const auto left = std::chrono::duration_cast<std::chrono::microseconds>(next - now).count();
            if (left > 1500 && timer)
            {
                LARGE_INTEGER due {};
                due.QuadPart = -(LONGLONG) (left - 1000) * 10;
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, 100);
            }
            else
                YieldProcessor();
        }
        next += step;
    }

    bool Init()
    {
        const char* extensions[] { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
                                   VK_EXT_DEBUG_UTILS_EXTENSION_NAME };
        const char* layer = "VK_LAYER_KHRONOS_validation";
        VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO };
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo instanceInfo { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
        instanceInfo.pApplicationInfo = &app;
        instanceInfo.enabledExtensionCount = validate ? 3 : 2;
        instanceInfo.ppEnabledExtensionNames = extensions;
        instanceInfo.enabledLayerCount = validate ? 1 : 0;
        instanceInfo.ppEnabledLayerNames = &layer;
        VK_CHECK(vkCreateInstance(&instanceInfo, nullptr, &instance));
        if (validate)
        {
            VkDebugUtilsMessengerCreateInfoEXT info { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
            info.messageSeverity =
                VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            info.pfnUserCallback = [](VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                      const VkDebugUtilsMessengerCallbackDataEXT* data, void*) -> VkBool32
            {
                const bool error = severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
                (error ? validationErrors : validationWarnings)++;
                // each kind once (its VUID, or the start of the text)
                static std::mutex seenMutex;
                static std::vector<std::string> seen;
                const std::string text = data->pMessage ? data->pMessage : "";
                const std::string kind = data->pMessageIdName ? data->pMessageIdName : text.substr(0, 60);
                std::lock_guard lock(seenMutex);
                if (std::find(seen.begin(), seen.end(), kind) == seen.end() && seen.size() < 60)
                {
                    seen.push_back(kind);
                    Print("validation %s [%s]: %.900s", error ? "ERROR" : "warning", kind.c_str(), text.c_str());
                }
                return VK_FALSE;
            };
            auto create = (PFN_vkCreateDebugUtilsMessengerEXT) vkGetInstanceProcAddr(
                instance, "vkCreateDebugUtilsMessengerEXT");
            VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
            if (!create || create(instance, &info, nullptr, &messenger) != VK_SUCCESS)
                return false;
        }
        VkWin32SurfaceCreateInfoKHR surfaceInfo { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
        surfaceInfo.hinstance = GetModuleHandleW(nullptr);
        surfaceInfo.hwnd = game;
        VK_CHECK(vkCreateWin32SurfaceKHR(instance, &surfaceInfo, nullptr, &surface));
        uint32_t count = 0;
        VK_CHECK(vkEnumeratePhysicalDevices(instance, &count, nullptr));
        std::vector<VkPhysicalDevice> physicals(count);
        VK_CHECK(vkEnumeratePhysicalDevices(instance, &count, physicals.data()));
        for (auto candidate : physicals)
        {
            uint32_t families = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, nullptr);
            std::vector<VkQueueFamilyProperties> properties(families);
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, properties.data());
            for (uint32_t i = 0; i < families && !physical; ++i)
            {
                VkBool32 present = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(candidate, i, surface, &present);
                if (present && (properties[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
                    physical = candidate, family = i;
            }
        }
        if (!physical)
            return false;
        const std::vector<float> priorities(64, 1.0f);
        std::vector<VkDeviceQueueCreateInfo> queueInfos;
        uint32_t familyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> familyProperties(familyCount);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, familyProperties.data());
        for (uint32_t i = 0; i < familyCount; ++i)
        {
            if (!allQueues && i != family)
                continue;
            VkDeviceQueueCreateInfo queueInfo { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
            queueInfo.queueFamilyIndex = i;
            queueInfo.queueCount = allQueues ? std::min<uint32_t>(familyProperties[i].queueCount, 64) : 1;
            queueInfo.pQueuePriorities = priorities.data();
            queueInfos.push_back(queueInfo);
            Print("render: family %u, flags %x, asking for %u of %u queues", i, familyProperties[i].queueFlags,
                  queueInfo.queueCount, familyProperties[i].queueCount);
        }
        const char* deviceExtensions[] { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
        VkDeviceCreateInfo deviceInfo { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
        deviceInfo.queueCreateInfoCount = uint32_t(queueInfos.size());
        deviceInfo.pQueueCreateInfos = queueInfos.data();
        deviceInfo.enabledExtensionCount = 1;
        deviceInfo.ppEnabledExtensionNames = deviceExtensions;
        VK_CHECK(vkCreateDevice(physical, &deviceInfo, nullptr, &device));
        vkGetDeviceQueue(device, family, 0, &queue);
        for (const auto& info : queueInfos)
            for (uint32_t i = 0; i < info.queueCount; ++i)
            {
                VkQueue got = VK_NULL_HANDLE;
                vkGetDeviceQueue(device, info.queueFamilyIndex, i, &got);
                if (!got)
                {
                    Print("render: no queue for family %u, index %u", info.queueFamilyIndex, i);
                    return false;
                }
                if (info.queueFamilyIndex == family && i > 0)
                    side.push_back(got);
            }
        uint32_t formats = 0;
        VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &formats, nullptr));
        std::vector<VkSurfaceFormatKHR> options(formats);
        VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &formats, options.data()));
        format = options[0];
        for (auto option : options)
            if (option.format == VK_FORMAT_B8G8R8A8_UNORM)
                format = option;
        VkCommandPoolCreateInfo poolInfo { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = family;
        VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &pool));
        VkCommandBufferAllocateInfo allocate { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        allocate.commandPool = pool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 2;
        VK_CHECK(vkAllocateCommandBuffers(device, &allocate, commands));
        VkFenceCreateInfo fenceInfo { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        for (auto& fence : fences)
            VK_CHECK(vkCreateFence(device, &fenceInfo, nullptr, &fence));
        // a white 128x128 block sliding across the frame: real motion for the optical flow
        VkBufferCreateInfo bufferInfo { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bufferInfo.size = 128 * 128 * 4;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VK_CHECK(vkCreateBuffer(device, &bufferInfo, nullptr, &bar));
        VkMemoryRequirements requirements {};
        vkGetBufferMemoryRequirements(device, bar, &requirements);
        VkPhysicalDeviceMemoryProperties memory {};
        vkGetPhysicalDeviceMemoryProperties(physical, &memory);
        VkMemoryAllocateInfo memoryInfo { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        memoryInfo.allocationSize = requirements.size;
        const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
            if ((requirements.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & host) == host)
            {
                memoryInfo.memoryTypeIndex = i;
                break;
            }
        VK_CHECK(vkAllocateMemory(device, &memoryInfo, nullptr, &barMemory));
        VK_CHECK(vkBindBufferMemory(device, bar, barMemory, 0));
        void* mapped = nullptr;
        VK_CHECK(vkMapMemory(device, barMemory, 0, bufferInfo.size, 0, &mapped));
        std::memset(mapped, 0xFF, bufferInfo.size);
        vkUnmapMemory(device, barMemory);
        return load == 0 || Load(memory);
    }

    // load<N>: fills of a 128 MB buffer, their time measured here first
    bool Load(const VkPhysicalDeviceMemoryProperties& memory)
    {
        VkBufferCreateInfo bufferInfo { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bufferInfo.size = 128ull << 20;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VK_CHECK(vkCreateBuffer(device, &bufferInfo, nullptr, &heavy));
        VkMemoryRequirements requirements {};
        vkGetBufferMemoryRequirements(device, heavy, &requirements);
        VkMemoryAllocateInfo memoryInfo { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        memoryInfo.allocationSize = requirements.size;
        for (uint32_t i = memory.memoryTypeCount; i-- > 0;)
            if ((requirements.memoryTypeBits & (1u << i)) &&
                memory.memoryTypes[i].propertyFlags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                memoryInfo.memoryTypeIndex = i;
        VK_CHECK(vkAllocateMemory(device, &memoryInfo, nullptr, &heavyMemory));
        VK_CHECK(vkBindBufferMemory(device, heavy, heavyMemory, 0));
        auto record = [&](int fills)
        {
            VkCommandBufferAllocateInfo allocate { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
            allocate.commandPool = pool;
            allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocate.commandBufferCount = 1;
            VkCommandBuffer cmd = VK_NULL_HANDLE;
            vkAllocateCommandBuffers(device, &allocate, &cmd);
            VkCommandBufferBeginInfo begin { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            begin.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
            vkBeginCommandBuffer(cmd, &begin);
            for (int i = 0; i < fills; ++i)
            {
                VkMemoryBarrier barrier { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
                barrier.srcAccessMask = barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
                                     &barrier, 0, nullptr, 0, nullptr);
                vkCmdFillBuffer(cmd, heavy, 0, VK_WHOLE_SIZE, i);
            }
            vkEndCommandBuffer(cmd);
            return cmd;
        };
        auto run = [&](VkCommandBuffer cmd)
        {
            VkSubmitInfo submit { VK_STRUCTURE_TYPE_SUBMIT_INFO };
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &cmd;
            const auto start = std::chrono::steady_clock::now();
            vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE);
            vkQueueWaitIdle(queue);
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        };
        const VkCommandBuffer probe = record(20);
        double ms = 0;
        for (int i = 0; i < 60; ++i) // the clocks go up first
            ms = run(probe);
        const int parts = std::max(load / 2, 1);
        const int fills = std::max(int(load * 20 / ms / parts + 0.5), 1);
        for (int i = 0; i < parts; ++i)
            work.push_back(record(fills));
        double total = 0;
        for (auto cmd : work)
            total += run(cmd);
        Print("render: GPU load %d submits of %d fills, %.1f ms alone", parts, fills, total);
        return true;
    }

    bool Recreate()
    {
        VkSurfaceCapabilitiesKHR caps {};
        VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps));
        if (caps.currentExtent.width == 0 || caps.currentExtent.height == 0)
            return true;
        VK_CHECK(vkDeviceWaitIdle(device));
        VkSwapchainCreateInfoKHR info { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
        info.surface = surface;
        info.minImageCount = std::max(caps.minImageCount, 3u);
        if (caps.maxImageCount)
            info.minImageCount = std::min(info.minImageCount, caps.maxImageCount);
        info.imageFormat = format.format;
        info.imageColorSpace = format.colorSpace;
        info.imageExtent = caps.currentExtent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.preTransform = caps.currentTransform;
        info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        info.presentMode = immediate ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
        info.clipped = VK_TRUE;
        info.oldSwapchain = chain;
        VkSwapchainKHR created = VK_NULL_HANDLE;
        VK_CHECK(vkCreateSwapchainKHR(device, &info, nullptr, &created));
        if (chain)
            vkDestroySwapchainKHR(device, chain, nullptr);
        chain = created;
        extent = caps.currentExtent;
        uint32_t count = 0;
        VK_CHECK(vkGetSwapchainImagesKHR(device, chain, &count, nullptr));
        images.resize(count);
        VK_CHECK(vkGetSwapchainImagesKHR(device, chain, &count, images.data()));
        for (auto s : acquired)
            vkDestroySemaphore(device, s, nullptr);
        for (auto s : rendered)
            vkDestroySemaphore(device, s, nullptr);
        acquired.assign(count + 1, VK_NULL_HANDLE);
        rendered.assign(count, VK_NULL_HANDLE);
        VkSemaphoreCreateInfo semaphoreInfo { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        for (auto& s : acquired)
            VK_CHECK(vkCreateSemaphore(device, &semaphoreInfo, nullptr, &s));
        for (auto& s : rendered)
            VK_CHECK(vkCreateSemaphore(device, &semaphoreInfo, nullptr, &s));
        Print("render: swapchain %ux%u, %u images", extent.width, extent.height, count);
        return true;
    }

    bool Frame()
    {
        VkSurfaceCapabilitiesKHR caps {};
        VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps));
        if (caps.currentExtent.width == 0 || caps.currentExtent.height == 0)
        {
            Sleep(16);
            return true;
        }
        if (!chain || recreate.exchange(false) || caps.currentExtent.width != extent.width ||
            caps.currentExtent.height != extent.height)
            return Recreate();
        const VkFence fence = fences[frameSlot];
        const VkCommandBuffer command = commands[frameSlot];
        VK_CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 5'000'000'000ull));
        if (cap > 0)
            Hold();
        for (const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(cpu);
             std::chrono::steady_clock::now() < until;)
            YieldProcessor();
        const uint32_t slot = acquireSlot++ % acquired.size();
        uint32_t index = 0;
        auto result = vkAcquireNextImageKHR(device, chain, 5'000'000'000ull, acquired[slot], VK_NULL_HANDLE, &index);
        if (result == VK_ERROR_OUT_OF_DATE_KHR)
            return Recreate();
        if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
        {
            Print("render: acquire returned %d", (int) result);
            return false;
        }
        VK_CHECK(vkResetFences(device, 1, &fence));
        VK_CHECK(vkResetCommandBuffer(command, 0));
        VkCommandBufferBeginInfo begin { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(command, &begin));
        VkImageMemoryBarrier barrier { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = images[index];
        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &barrier);
        const VkClearColorValue background { { 0.15f, 0.35f, 0.6f, 1.0f } };
        vkCmdClearColorImage(command, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &background, 1,
                             &barrier.subresourceRange);
        position = (position + 12) % (int(extent.width - 128) / 12 * 12);
        VkBufferImageCopy copy {};
        copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        copy.imageOffset = { position, int(extent.height / 2) - 64, 0 };
        copy.imageExtent = { 128, 128, 1 };
        vkCmdCopyBufferToImage(command, bar, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = 0;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &barrier);
        VK_CHECK(vkEndCommandBuffer(command));
        for (auto& cmd : work)
        {
            VkSubmitInfo submit { VK_STRUCTURE_TYPE_SUBMIT_INFO };
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &cmd;
            VK_CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        }
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo submit { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &acquired[slot];
        submit.pWaitDstStageMask = &stage;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &rendered[index];
        VK_CHECK(vkQueueSubmit(queue, 1, &submit, fence));
        if (ahead)
            frameSlot ^= 1;
        VkPresentInfoKHR present { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &rendered[index];
        present.swapchainCount = 1;
        present.pSwapchains = &chain;
        present.pImageIndices = &index;
        result = vkQueuePresentKHR(queue, &present);
        ++frames;
        const long long nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch()).count();
        if (const long long lastUs = lastPresentUs.exchange(nowUs); lastUs && nowUs - lastUs > longestUs)
            longestUs = nowUs - lastUs;
        if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR)
            return Recreate();
        if (result != VK_SUCCESS)
        {
            Print("render: present returned %d", (int) result);
            return false;
        }
        return true;
    }

    void Destroy()
    {
        if (!device)
            return;
        vkDeviceWaitIdle(device);
        for (auto s : acquired)
            vkDestroySemaphore(device, s, nullptr);
        for (auto s : rendered)
            vkDestroySemaphore(device, s, nullptr);
        if (chain)
            vkDestroySwapchainKHR(device, chain, nullptr);
        vkDestroyBuffer(device, bar, nullptr);
        vkFreeMemory(device, barMemory, nullptr);
        if (heavy)
            vkDestroyBuffer(device, heavy, nullptr), vkFreeMemory(device, heavyMemory, nullptr);
        for (auto fence : fences)
            vkDestroyFence(device, fence, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroyDevice(device, nullptr);
        vkDestroySurfaceKHR(instance, surface, nullptr);
        vkDestroyInstance(instance, nullptr);
    }
};

bool ChildShown()
{
    const HWND child = FindWindowExW(game, nullptr, L"OptiScalerVulkanXeFG", nullptr);
    return child && IsWindowVisible(child);
}

std::string ReadLog()
{
    std::ifstream file("OptiScaler.log", std::ios::binary);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

// OpenFG_VkMulti's lines: "OpenFG Vulkan pacing: <N>X now, <r> real, <g> generated presented (expected <e>: ...),
// <o> of ours (<f> failed), catch-up <c>, skipped <s>, ..."
struct Pacing
{
    int x = 0;
    unsigned long long reals = 0, generated = 0, expected = 0, ours = 0, failed = 0, catchUps = 0, skipped = 0;
};

std::vector<Pacing> PacingLines()
{
    const std::string log = ReadLog();
    std::vector<Pacing> lines;
    const char* tag = "OpenFG Vulkan pacing: ";
    for (size_t at = log.find(tag); at != std::string::npos; at = log.find(tag, at + 1))
    {
        Pacing p;
        if (sscanf_s(log.c_str() + at + strlen(tag),
                     "%dX now, %llu real, %llu generated presented (expected %llu: frames per real as made), %llu of "
                     "ours (%llu failed), catch-up %llu, skipped %llu",
                     &p.x, &p.reals, &p.generated, &p.expected, &p.ours, &p.failed, &p.catchUps, &p.skipped) == 8)
            lines.push_back(p);
    }
    return lines;
}

// The native route's pacing windows from `from` on (the first may mix the phase before): every frame made was
// presented, none of ours failed, the last one at `x` with x - 1 generated per real
bool PacingOk(size_t from, int x)
{
    const auto lines = PacingLines();
    bool ok = lines.size() > from;
    for (size_t i = from; i < lines.size(); ++i)
    {
        const auto& p = lines[i];
        Print("  pacing %dX: %llu real, %llu generated (expected %llu), %llu ours (%llu failed), catch-up %llu, skipped "
              "%llu, %.0f presents/s",
              p.x, p.reals, p.generated, p.expected, p.ours, p.failed, p.catchUps, p.skipped,
              double(p.reals + p.generated) / 5.0);
        ok &= (p.generated > p.expected ? p.generated - p.expected : p.expected - p.generated) <= 6 && p.failed == 0;
    }
    if (lines.size() > from)
    {
        const auto& last = lines.back();
        ok &= last.x == x && last.reals > 0 && double(last.generated) >= 0.9 * (x - 1) * double(last.reals);
    }
    return ok;
}

// OptiScaler through its PDB (as tests\vulkan_openfg_smoke.cpp): a global's address by name
void* Symbol(const wchar_t* name)
{
    static DWORD64 base = 0;
    const HANDLE process = GetCurrentProcess();
    if (!base)
    {
        const HMODULE opti = GetModuleHandleW(L"OptiScaler.dll");
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(opti, path, MAX_PATH);
        if (!SymInitializeW(process, nullptr, FALSE))
            return nullptr;
        base = SymLoadModuleExW(process, nullptr, path, nullptr, (DWORD64) opti, 0, nullptr, 0);
    }
    std::vector<BYTE> storage(sizeof(SYMBOL_INFOW) + MAX_SYM_NAME * sizeof(wchar_t));
    auto symbol = (SYMBOL_INFOW*) storage.data();
    symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
    symbol->MaxNameLen = MAX_SYM_NAME;
    return base && SymFromNameW(process, name, symbol) ? (void*) symbol->Address : nullptr;
}

// A Config setting (CustomOptional<T> = optional<T>: the value, then its flag)
template <class T> bool SetConfig(const wchar_t* setting, T value)
{
    const HANDLE process = GetCurrentProcess();
    auto global = (BYTE**) Symbol(L"Config::_config");
    SYMBOL_INFOW type {};
    type.SizeOfStruct = sizeof(type);
    if (!global || !*global ||
        !SymGetTypeFromNameW(process, (DWORD64) GetModuleHandleW(L"OptiScaler.dll"), L"Config", &type))
        return false;
    DWORD count = 0;
    SymGetTypeInfo(process, type.ModBase, type.TypeIndex, TI_GET_CHILDRENCOUNT, &count);
    std::vector<BYTE> list(sizeof(TI_FINDCHILDREN_PARAMS) + count * sizeof(ULONG));
    auto children = (TI_FINDCHILDREN_PARAMS*) list.data();
    children->Count = count;
    SymGetTypeInfo(process, type.ModBase, type.TypeIndex, TI_FINDCHILDREN, children);
    for (DWORD i = 0; i < count; ++i)
    {
        WCHAR* name = nullptr;
        DWORD offset = 0;
        if (!SymGetTypeInfo(process, type.ModBase, children->ChildId[i], TI_GET_SYMNAME, &name))
            continue;
        const bool found = wcscmp(name, setting) == 0 &&
                           SymGetTypeInfo(process, type.ModBase, children->ChildId[i], TI_GET_OFFSET, &offset);
        LocalFree(name);
        if (found)
        {
            BYTE* field = *global + offset;
            *(T*) field = value;
            field[sizeof(T)] = 1;
            return true;
        }
    }
    return false;
}

bool SetMultiplier(int value) { return SetConfig(L"OpenFGMultiplier", value); }

// The performance overlay's numbers (counter)
struct Shown
{
    double fps = 0, base = 0;
    int samples = 0;
};

Shown ReadShown()
{
    static auto fps = (const float*) Symbol(L"MenuCommon::shownFps");
    static auto base = (const float*) Symbol(L"MenuCommon::shownBaseFps");
    if (fps && base && *fps > 0)
        return { *fps, *base, 1 };
    return {};
}

// Runs `seconds`, then reports the real frame rate of the phase and whether OpenFG's window is up (native: that there
// is none, and the pacing of the phase when `paced`; the overlay's numbers when `counted`). Returns the real frames per
// second.
double Phase(const char* name, int seconds, bool live = true, bool paced = true, bool counted = true)
{
    const int before = frames;
    longestUs = 0;
    const size_t lines = PacingLines().size();
    const auto start = std::chrono::steady_clock::now();
    Shown shown;
    // the real frames of the half second before each sample: the overlay's window (a stall elsewhere in the phase
    // does not count against it)
    double sampledReals = 0;
    std::pair<std::chrono::steady_clock::time_point, int> last[2] = { { start, frames }, { start, frames } };
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(seconds))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        const std::pair now { std::chrono::steady_clock::now(), frames.load() };
        const auto overlay = ReadShown();
        if (overlay.samples && now.first - start > std::chrono::seconds(2))
        {
            shown = { shown.fps + overlay.fps, shown.base + overlay.base, shown.samples + 1 };
            sampledReals += (now.second - last[0].second) /
                            std::chrono::duration<double>(now.first - last[0].first).count();
        }
        last[0] = last[1];
        last[1] = now;
    }
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const double reals = (frames - before) / elapsed;
    Print("phase %s: %.1f real frames/s, longest frame %.1f ms", name, reals, longestUs / 1000.0);
    if (!native)
    {
        Step(name, !renderFailed && (!live || (frames > before && ChildShown())));
        return reals;
    }
    const bool child = ChildShown(), pacing = !live || !paced || PacingOk(lines + 1, multiplier);
    if (renderFailed || child || !pacing || (live && frames <= before))
        Print("  %s: render failed %d, child window %d, pacing ok %d, frames %d", name, (int) renderFailed.load(),
              (int) child, (int) pacing, frames - before);
    Step(name, !renderFailed && !child && (!live || frames > before) && pacing);
    if (counter && live && counted)
    {
        // presents per real frame: the phase's pacing lines with FG on, one with it off
        const auto all = PacingLines();
        double presents = 0, presented = 0;
        for (size_t i = lines + 1; paced && i < all.size(); ++i)
            presents += double(all[i].reals + all[i].generated), presented += double(all[i].reals);
        const double perReal = presented > 0 ? presents / presented : 1.0;
        const double fps = shown.samples ? shown.fps / shown.samples : 0;
        const double base = shown.samples ? shown.base / shown.samples : 0;
        const double real = shown.samples ? sampledReals / shown.samples : 0;
        Print("  counter %s: shows %.1f total / %.1f real, measured %.1f total / %.1f real (%d samples)", name, fps,
              base, real * perReal, real, shown.samples);
        auto close = [](double a, double b) { return b > 0 && a > 0.92 * b && a < 1.08 * b; };
        Step((std::string("counter ") + name).c_str(),
             shown.samples > 0 && close(fps, real * perReal) && close(base, real));
    }
    return reals;
}
} // namespace

// Access violations (first chance, up to 3): where, and a minidump beside the log
LONG CALLBACK Crashed(EXCEPTION_POINTERS* info)
{
    static std::atomic<int> dumps { 0 };
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || dumps >= 3)
        return EXCEPTION_CONTINUE_SEARCH;
    const int n = ++dumps;
    HMODULE module = nullptr;
    wchar_t name[MAX_PATH] = L"?";
    const auto address = info->ExceptionRecord->ExceptionAddress;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR) address, &module))
        GetModuleFileNameW(module, name, MAX_PATH);
    Print("access violation %d at %ls+0x%llx (thread %lu)", n, name,
          (unsigned long long) ((BYTE*) address - (BYTE*) module), GetCurrentThreadId());
    // the stack, symbols from the PDBs beside the modules
    static bool symbols = SymInitializeW(GetCurrentProcess(), nullptr, TRUE);
    CONTEXT context = *info->ContextRecord;
    STACKFRAME64 frame {};
    frame.AddrPC = { context.Rip, 0, AddrModeFlat };
    frame.AddrFrame = { context.Rbp, 0, AddrModeFlat };
    frame.AddrStack = { context.Rsp, 0, AddrModeFlat };
    for (int i = 0; i < 40 && symbols &&
                    StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), GetCurrentThread(), &frame, &context, nullptr,
                                SymFunctionTableAccess64, SymGetModuleBase64, nullptr) && frame.AddrPC.Offset;
         ++i)
    {
        char storage[sizeof(SYMBOL_INFO) + 256] {};
        auto symbol = (SYMBOL_INFO*) storage;
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 255;
        DWORD64 displacement = 0;
        HMODULE at = nullptr;
        wchar_t where[MAX_PATH] = L"?";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR) frame.AddrPC.Offset, &at))
            GetModuleFileNameW(at, where, MAX_PATH);
        IMAGEHLP_LINE64 line { sizeof(line) };
        DWORD column = 0;
        const bool named = SymFromAddr(GetCurrentProcess(), frame.AddrPC.Offset, &displacement, symbol);
        const bool lined = SymGetLineFromAddr64(GetCurrentProcess(), frame.AddrPC.Offset, &column, &line);
        Print("  #%d %ls+0x%llx %s %s:%lu", i, wcsrchr(where, L'\\') ? wcsrchr(where, L'\\') + 1 : where,
              (unsigned long long) (frame.AddrPC.Offset - (DWORD64) at), named ? symbol->Name : "",
              lined ? line.FileName : "", lined ? line.LineNumber : 0);
    }
    wchar_t file[64];
    swprintf_s(file, L"smoke-crash-%d.dmp", n);
    const HANDLE out = CreateFileW(file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (out != INVALID_HANDLE_VALUE)
    {
        MINIDUMP_EXCEPTION_INFORMATION exception { GetCurrentThreadId(), info, FALSE };
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), out,
                          MINIDUMP_TYPE(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory), &exception,
                          nullptr, nullptr);
        CloseHandle(out);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

int wmain(int argc, wchar_t** argv)
{
    AddVectoredExceptionHandler(1, Crashed);
    for (int i = 1; i < argc; ++i)
    {
        immediate |= wcscmp(argv[i], L"immediate") == 0;
        native |= wcscmp(argv[i], L"native") == 0;
        live |= wcscmp(argv[i], L"live") == 0;
        validate |= wcscmp(argv[i], L"validate") == 0;
        allQueues |= wcscmp(argv[i], L"allqueues") == 0;
        failSwap |= wcscmp(argv[i], L"failswap") == 0;
        toggle |= wcscmp(argv[i], L"toggle") == 0;
        counter |= wcscmp(argv[i], L"counter") == 0;
        menu |= wcscmp(argv[i], L"menu") == 0;
        if (wcsncmp(argv[i], L"cap", 3) == 0 && iswdigit(argv[i][3]))
            cap = _wtoi(argv[i] + 3);
        if (wcsncmp(argv[i], L"cpu", 3) == 0 && iswdigit(argv[i][3]))
            cpu = _wtoi(argv[i] + 3);
        if (wcsncmp(argv[i], L"load", 4) == 0 && iswdigit(argv[i][4]))
            load = _wtoi(argv[i] + 4);
        quiet |= wcscmp(argv[i], L"quiet") == 0;
        ahead |= wcscmp(argv[i], L"ahead") == 0;
        if (argv[i][0] == L'x' && iswdigit(argv[i][1]))
            multiplier = std::clamp(_wtoi(argv[i] + 1), 2, 6);
    }
    if (failSwap)
        SetEnvironmentVariableW(L"OPENFG_TEST_SWAPCHAIN_FAIL", L"1");
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread gui(Gui, ready);
    WaitForSingleObject(ready, INFINITE);
    if (!LoadLibraryW(L"vulkan-1.dll") || !LoadLibraryW(L"OptiScaler.dll"))
    {
        Print("FAIL OptiScaler.dll did not load (%lu)", GetLastError());
        PostMessageW(game, WM_APP, 0, 0);
        gui.join();
        return 100;
    }
    Renderer renderer;
    std::thread side;
    std::thread render(
        [&]
        {
            if (!renderer.Init())
            {
                renderFailed = true;
                return;
            }
            if (allQueues)
                side = std::thread(
                    [&]
                    {
                        if (!renderer.Side())
                            renderFailed = true;
                    });
            while (!stopRender)
                if (!renderer.Frame())
                {
                    renderFailed = true;
                    return;
                }
        });

    Phase("warm-up (OpenFG builds)", 20, true, false, false);
    const double steady = Phase("steady", 11);
    if (toggle)
    {
        // "menu": OptiScaler's menu stays open meanwhile, as when it is switched there
        const auto menuShown = menu ? (bool*) Symbol(L"MenuCommon::_isVisible") : nullptr;
        if (menu)
            Step("menu opened through OptiScaler.pdb", menuShown != nullptr);
        if (menuShown)
            *menuShown = true;
        const double reference = menuShown ? Phase("FG on, menu open", 11) : steady;
        // as in Detroit: off a while, then on; off and on again a few seconds apart
        for (int seconds : { 11, 4 })
        {
            Step("OpenFGEnabled reached through OptiScaler.pdb", SetConfig(L"OpenFGEnabled", false));
            const double off = Phase(("FG off " + std::to_string(seconds) + " s").c_str(), seconds, true, false);
            // without FG the game runs at its own rate, at least the one it had with FG on
            Step("FG off runs as without FG", off > 0.9 * reference);
            SetConfig(L"OpenFGEnabled", true);
            Step("FG on again as before", Phase("FG on again", 11) > 0.9 * reference);
        }
        if (menuShown)
            *menuShown = false;
        Step("the game's rate logged with FG off",
             ReadLog().find("OpenFG Vulkan native: FG off, the game presents") != std::string::npos);
    }
    if (live)
    {
        Step("OpenFGMultiplier reached through OptiScaler.pdb", SetMultiplier(multiplier));
        const int start = multiplier;
        for (int x : { 6, 2, 3, 4, 5, start })
        {
            SetMultiplier(multiplier = x);
            Phase((std::to_string(x) + "X live").c_str(), 11);
        }
    }
    SetWindowPos(game, nullptr, 0, 0, 1616, 939, SWP_NOMOVE | SWP_NOZORDER);
    Phase("resize 1600x900", 16);
    recreate = true;
    Phase("same-size swapchain", 11);
    ShowWindow(game, quiet ? SW_SHOWMINNOACTIVE : SW_MINIMIZE);
    Phase("minimized", 4, false);
    ShowWindow(game, quiet ? SW_SHOWNOACTIVATE : SW_RESTORE);
    Focus();
    Phase("restored", 16);

    stopRender = true;
    render.join();
    if (side.joinable())
        side.join();
    renderer.Destroy();
    Step("clean shutdown", !renderFailed);
    const std::string log = ReadLog();
    if (allQueues)
    {
        Print("allqueues: %d submits on %zu other graphics queues", sideSubmits.load(), renderer.side.size());
        Step("submits on the game's other graphics queues", sideSubmits > 0 && !renderer.side.empty());
        Step("FG took queues the game asked for", log.find("took the game's family") != std::string::npos);
        Step("the game got its own queue for those",
             log.find("went to FG, the game gets its index") != std::string::npos);
    }
    if (failSwap)
        Step("native route gave way to the D3D12 window",
             log.find("OpenFG Vulkan native: off on this device") != std::string::npos);
    if (native)
    {
        Step("the game's device made with OpenFG's additions", log.find("OpenFG Vulkan: device") != std::string::npos);
        Step("guides on the game's swapchain",
             log.find("OpenFG Vulkan native: guides on the game's swapchain") != std::string::npos);
        Step("OpenFG running and timed", log.find("OpenFG Vulkan: running") != std::string::npos &&
                                             log.find("OpenFG Vulkan timing") != std::string::npos);
        Step("no OpenFG failure", log.find("OpenFG Vulkan: generation failed") == std::string::npos &&
                                      log.find("OpenFG Vulkan: inputs failed") == std::string::npos &&
                                      log.find("OpenFG Vulkan: not running") == std::string::npos &&
                                      log.find("OpenFG Vulkan native: recording") == std::string::npos);
    }
    if (validate)
    {
        Print("validation: %d errors, %d warnings", validationErrors.load(), validationWarnings.load());
        Step("no validation errors", validationErrors == 0);
    }
    PostMessageW(game, WM_APP, 0, 0);
    gui.join();
    Print("done, %d failed", failures);
    return failures;
}
