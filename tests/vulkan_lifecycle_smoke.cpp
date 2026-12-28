#define NOMINMAX
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <windows.h>

#include <ffx_upscale.h>
#include <vk/ffx_api_vk.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// What a Vulkan game can do with its instances, devices and swapchains while OptiScaler's frame generation, final-image
// NR and menu are on them. Run in a folder holding OptiScaler.dll with its INI ([FrameGen] OpenFGVulkanNative or FSR FG,
// [DlssNr] PresentWithoutUpscaler) and the runtimes; one case a run:
//   probe        an instance and a device made and destroyed while the game runs, then a new swapchain
//   retired      three swapchains in a row, the first two destroyed after the third is made
//   resize       eight resizes, the old swapchain destroyed after the new one is made
//   redevice     the game destroys its device and makes another
//   probefirst   a device made and destroyed before the game's
//   second       a second device made while the first has its swapchain, then a new swapchain on the first
//   quit         the device destroyed a few frames after the first present
//   ffxinput     FSR 3 upscaling through the FFX API (amd_fidelityfx_vk.dll) on a device and on the next one
//   laterext     the game's device has VK_EXT_hdr_metadata, one before it had not
// "validate": the Khronos validation layer, an error of a kind not in `known` fails the run. "strict": the same, and the
// process leaves at the first invalid handle, before the call reaches the driver. "fg": OpenFG has to generate at the end. "nr":
// final-image NR has to run at the end. The window stays behind the others and nothing is typed. Exit code: failed steps.

namespace
{
bool validate = false, strict = false;
int failures = 0;
std::atomic<int> validationErrors { 0 };

// Not OptiScaler's: FFX's composition and debug-lines pipelines, its first signal and the semaphores it leaves, OpenFG's
// shared memory above what this driver reports, a driver struct newer than the layer
constexpr const char* known[] = { "pDynamicStates-00749", "vkCmdDraw-None-09600", "pSignalSemaphores-00067",
                                  "vkDestroyDevice-device-05137", "Workgroup-06530", "VkDeviceCreateInfo-pNext-pNext" };
HWND window = nullptr;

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

void Gui(HANDLE ready)
{
    WNDCLASSW type {};
    type.lpfnWndProc = [](HWND w, UINT message, WPARAM wparam, LPARAM lparam) -> LRESULT
    {
        if (message == WM_APP)
        {
            DestroyWindow(w);
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(w, message, wparam, lparam);
    };
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = L"OptiVulkanLifecycleSmoke";
    RegisterClassW(&type);
    window = CreateWindowExW(WS_EX_NOACTIVATE, type.lpszClassName, L"Opti Vulkan lifecycle smoke", WS_POPUP, 40, 40,
                             1280, 720, nullptr, nullptr, type.hInstance, nullptr);
    SetWindowPos(window, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetEvent(ready);
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0)
        DispatchMessageW(&message);
}

#define VK_CHECK(call)                                                                                                 \
    do                                                                                                                 \
    {                                                                                                                  \
        const VkResult checked = (call);                                                                               \
        if (checked != VK_SUCCESS)                                                                                     \
        {                                                                                                              \
            Print("%s returned %d", #call, (int) checked);                                                             \
            return false;                                                                                              \
        }                                                                                                              \
    } while (false)

struct Game
{
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT made = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = UINT32_MAX;
    VkSwapchainKHR chain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D extent {};
    std::vector<VkImage> images;
    std::vector<VkSemaphore> acquired, rendered;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    uint32_t slot = 0;
    uint64_t presentId = 0;

    bool MakeInstance()
    {
        const char* extensions[] { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
                                   VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME, VK_EXT_DEBUG_UTILS_EXTENSION_NAME };
        const char* layer = "VK_LAYER_KHRONOS_validation";
        VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO };
        app.apiVersion = VK_API_VERSION_1_2;
        VkInstanceCreateInfo info { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
        info.pApplicationInfo = &app;
        info.enabledExtensionCount = validate ? 4 : 3;
        info.ppEnabledExtensionNames = extensions;
        info.enabledLayerCount = validate ? 1 : 0;
        info.ppEnabledLayerNames = &layer;
        VK_CHECK(vkCreateInstance(&info, nullptr, &instance));
        if (validate)
        {
            VkDebugUtilsMessengerCreateInfoEXT messenger { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
            messenger.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            messenger.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
            messenger.pfnUserCallback = [](VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT,
                                           const VkDebugUtilsMessengerCallbackDataEXT* data, void*) -> VkBool32
            {
                static std::mutex mutex;
                static std::vector<std::string> seen;
                const std::string kind = data->pMessageIdName ? data->pMessageIdName : "";
                if (std::none_of(std::begin(known), std::end(known), [&](const char* k) { return kind.find(k) != std::string::npos; }))
                    ++validationErrors;
                std::lock_guard lock(mutex);
                if (std::find(seen.begin(), seen.end(), kind) == seen.end())
                {
                    seen.push_back(kind);
                    Print("validation [%s]: %.700s", kind.c_str(), data->pMessage);
                }
                // a dead or foreign handle: out before the call gets to the driver
                if (strict && (kind.ends_with("parameter") || kind.ends_with("parent")))
                {
                    Print("FAIL invalid handle, leaving");
                    TerminateProcess(GetCurrentProcess(), 90);
                }
                return VK_FALSE;
            };
            auto create = (PFN_vkCreateDebugUtilsMessengerEXT) vkGetInstanceProcAddr(instance,
                                                                                     "vkCreateDebugUtilsMessengerEXT");
            VK_CHECK(create(instance, &messenger, nullptr, &made));
        }
        uint32_t count = 0;
        VK_CHECK(vkEnumeratePhysicalDevices(instance, &count, nullptr));
        std::vector<VkPhysicalDevice> physicals(count);
        VK_CHECK(vkEnumeratePhysicalDevices(instance, &count, physicals.data()));
        physical = physicals.at(0);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        for (family = 0; !(families.at(family).queueFlags & VK_QUEUE_GRAPHICS_BIT); ++family)
            ;
        return true;
    }

    bool MakeSurface()
    {
        VkWin32SurfaceCreateInfoKHR info { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
        info.hinstance = GetModuleHandleW(nullptr);
        info.hwnd = window;
        VK_CHECK(vkCreateWin32SurfaceKHR(instance, &info, nullptr, &surface));
        VkBool32 present = VK_FALSE;
        VK_CHECK(vkGetPhysicalDeviceSurfaceSupportKHR(physical, family, surface, &present));
        return present;
    }

    bool MakeDevice(bool hdr = false)
    {
        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queueInfo { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
        queueInfo.queueFamilyIndex = family;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        const char* extensions[] { VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_HDR_METADATA_EXTENSION_NAME };
        VkDeviceCreateInfo info { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = &queueInfo;
        info.enabledExtensionCount = hdr ? 2 : 1;
        info.ppEnabledExtensionNames = extensions;
        VK_CHECK(vkCreateDevice(physical, &info, nullptr, &device));
        vkGetDeviceQueue(device, family, 0, &queue);
        VkCommandPoolCreateInfo poolInfo { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = family;
        VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &pool));
        VkCommandBufferAllocateInfo allocate { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        allocate.commandPool = pool;
        allocate.commandBufferCount = 1;
        VK_CHECK(vkAllocateCommandBuffers(device, &allocate, &command));
        VkFenceCreateInfo fenceInfo { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VK_CHECK(vkCreateFence(device, &fenceInfo, nullptr, &fence));
        return true;
    }

    // The swapchain made from the last one, which the caller destroys
    bool MakeChain()
    {
        VK_CHECK(vkDeviceWaitIdle(device));
        VkSurfaceCapabilitiesKHR caps {};
        VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps));
        VkSwapchainCreateInfoKHR info { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
        info.surface = surface;
        info.minImageCount = std::max(caps.minImageCount, 3u);
        info.imageFormat = format;
        info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        info.imageExtent = extent = caps.currentExtent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        info.preTransform = caps.currentTransform;
        info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        info.clipped = VK_TRUE;
        info.oldSwapchain = chain;
        VkSwapchainKHR made = VK_NULL_HANDLE;
        VK_CHECK(vkCreateSwapchainKHR(device, &info, nullptr, &made));
        chain = made;
        uint32_t count = 0;
        VK_CHECK(vkGetSwapchainImagesKHR(device, chain, &count, nullptr));
        images.resize(count);
        VK_CHECK(vkGetSwapchainImagesKHR(device, chain, &count, images.data()));
        DestroySemaphores();
        acquired.resize(count + 1);
        rendered.resize(count);
        VkSemaphoreCreateInfo semaphoreInfo { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        for (auto list : { &acquired, &rendered })
            for (auto& s : *list)
                VK_CHECK(vkCreateSemaphore(device, &semaphoreInfo, nullptr, &s));
        Print("swapchain %llx, %ux%u, %u images", (unsigned long long) chain, extent.width, extent.height, count);
        return true;
    }

    bool Recreate()
    {
        const VkSwapchainKHR old = chain;
        if (!MakeChain())
            return false;
        vkDestroySwapchainKHR(device, old, nullptr);
        return true;
    }

    bool Frames(int count, int periodMs = 8)
    {
        for (int i = 0; i < count; ++i)
        {
            VK_CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 5'000'000'000ull));
            slot = (slot + 1) % uint32_t(acquired.size());
            uint32_t index = 0;
            VkResult result =
                vkAcquireNextImageKHR(device, chain, 5'000'000'000ull, acquired[slot], VK_NULL_HANDLE, &index);
            if (result == VK_ERROR_OUT_OF_DATE_KHR)
            {
                if (!Recreate())
                    return false;
                continue;
            }
            if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
            {
                Print("acquire returned %d", (int) result);
                return false;
            }
            VK_CHECK(vkResetFences(device, 1, &fence));
            VkCommandBufferBeginInfo begin { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            VK_CHECK(vkBeginCommandBuffer(command, &begin));
            VkImageMemoryBarrier barrier { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = images[index];
            barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &barrier);
            const float shade = float(presentId % 60) / 60.0f;
            const VkClearColorValue color { { shade, 0.35f, 0.6f, 1.0f } };
            vkCmdClearColorImage(command, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1,
                                 &barrier.subresourceRange);
            barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barrier.dstAccessMask = 0;
            barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &barrier);
            VK_CHECK(vkEndCommandBuffer(command));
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
            ++presentId;
            VkPresentInfoKHR present { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
            present.waitSemaphoreCount = 1;
            present.pWaitSemaphores = &rendered[index];
            present.swapchainCount = 1;
            present.pSwapchains = &chain;
            present.pImageIndices = &index;
            result = vkQueuePresentKHR(queue, &present);
            if (result == VK_ERROR_OUT_OF_DATE_KHR)
            {
                if (!Recreate())
                    return false;
            }
            else if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
            {
                Print("present returned %d", (int) result);
                return false;
            }
            Sleep(periodMs);
        }
        return true;
    }

    bool MakeImage(VkFormat imageFormat, uint32_t width, uint32_t height, VkImage& image, VkDeviceMemory& memory)
    {
        VkImageCreateInfo info { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = imageFormat;
        info.extent = { width, height, 1 };
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VK_CHECK(vkCreateImage(device, &info, nullptr, &image));
        VkMemoryRequirements needs {};
        vkGetImageMemoryRequirements(device, image, &needs);
        VkPhysicalDeviceMemoryProperties types {};
        vkGetPhysicalDeviceMemoryProperties(physical, &types);
        VkMemoryAllocateInfo allocate { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        allocate.allocationSize = needs.size;
        while (!(needs.memoryTypeBits >> allocate.memoryTypeIndex & 1) ||
               !(types.memoryTypes[allocate.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            ++allocate.memoryTypeIndex;
        VK_CHECK(vkAllocateMemory(device, &allocate, nullptr, &memory));
        VK_CHECK(vkBindImageMemory(device, image, memory, 0));
        return true;
    }

    // An FSR 3 context of the game's, some frames upscaled with it, and its end
    bool Upscale(HMODULE ffx, int count)
    {
        const auto create = (PfnFfxCreateContext) GetProcAddress(ffx, "ffxCreateContext");
        const auto dispatch = (PfnFfxDispatch) GetProcAddress(ffx, "ffxDispatch");
        const auto destroy = (PfnFfxDestroyContext) GetProcAddress(ffx, "ffxDestroyContext");
        ffxCreateBackendVKDesc backend {};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
        backend.vkDevice = device;
        backend.vkPhysicalDevice = physical;
        backend.vkDeviceProcAddr = vkGetDeviceProcAddr;
        ffxCreateContextDescUpscale upscale {};
        upscale.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        upscale.header.pNext = &backend.header;
        upscale.flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
        upscale.maxRenderSize = { 640, 360 };
        upscale.maxUpscaleSize = { 1280, 720 };
        ffxContext context = nullptr;
        if (const auto result = create(&context, &upscale.header, nullptr); result != FFX_API_RETURN_OK)
        {
            Print("ffxCreateContext returned %u", result);
            return false;
        }
        const VkFormat formats[] { VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R16G16_SFLOAT,
                                   VK_FORMAT_R16G16B16A16_SFLOAT };
        const uint32_t ffxFormats[] { FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, FFX_API_SURFACE_FORMAT_R32_FLOAT,
                                      FFX_API_SURFACE_FORMAT_R16G16_FLOAT, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT };
        VkImage made[4] {};
        VkDeviceMemory memory[4] {};
        FfxApiResource resources[4] {};
        for (int i = 0; i < 4; ++i)
        {
            const uint32_t width = i == 3 ? 1280 : 640, height = i == 3 ? 720 : 360;
            if (!MakeImage(formats[i], width, height, made[i], memory[i]))
                return false;
            resources[i].resource = made[i];
            resources[i].description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
            resources[i].description.format = ffxFormats[i];
            resources[i].description.width = width;
            resources[i].description.height = height;
            resources[i].description.depth = resources[i].description.mipCount = 1;
            resources[i].description.usage = i == 3 ? FFX_API_RESOURCE_USAGE_UAV : FFX_API_RESOURCE_USAGE_READ_ONLY;
            resources[i].state = i == 3 ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ;
        }
        bool ok = true;
        for (int frame = 0; frame < count && ok; ++frame)
        {
            VK_CHECK(vkDeviceWaitIdle(device));
            VkCommandBufferBeginInfo begin { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            VK_CHECK(vkBeginCommandBuffer(command, &begin));
            VkImageMemoryBarrier barriers[4] {};
            for (int i = 0; i < 4; ++i)
            {
                barriers[i] = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
                barriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | (i == 3 ? VK_ACCESS_SHADER_WRITE_BIT : 0);
                barriers[i].newLayout =
                    i == 3 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                barriers[i].srcQueueFamilyIndex = barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barriers[i].image = made[i];
                barriers[i].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            }
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 4, barriers);
            ffxDispatchDescUpscale desc {};
            desc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
            desc.commandList = command;
            desc.color = resources[0];
            desc.depth = resources[1];
            desc.motionVectors = resources[2];
            desc.output = resources[3];
            desc.motionVectorScale = { 640, 360 };
            desc.renderSize = { 640, 360 };
            desc.upscaleSize = { 1280, 720 };
            desc.frameTimeDelta = 16.6f;
            desc.preExposure = 1.0f;
            desc.cameraNear = 0.1f;
            desc.cameraFar = 1000.0f;
            desc.cameraFovAngleVertical = 1.0f;
            desc.viewSpaceToMetersFactor = 1.0f;
            const auto result = dispatch(&context, &desc.header);
            if (result != FFX_API_RETURN_OK)
                Print("ffxDispatch returned %u", result);
            ok = result == FFX_API_RETURN_OK;
            VK_CHECK(vkEndCommandBuffer(command));
            VkSubmitInfo submit { VK_STRUCTURE_TYPE_SUBMIT_INFO };
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &command;
            VK_CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        }
        VK_CHECK(vkDeviceWaitIdle(device));
        destroy(&context, nullptr);
        for (int i = 0; i < 4; ++i)
        {
            vkDestroyImage(device, made[i], nullptr);
            vkFreeMemory(device, memory[i], nullptr);
        }
        Print("%d frames upscaled", count);
        return ok;
    }

    void DestroySemaphores()
    {
        for (auto list : { &acquired, &rendered })
        {
            for (auto s : *list)
                vkDestroySemaphore(device, s, nullptr);
            list->clear();
        }
    }

    void DestroyDevice()
    {
        if (!device)
            return;
        vkDeviceWaitIdle(device);
        DestroySemaphores();
        if (chain)
            vkDestroySwapchainKHR(device, chain, nullptr);
        vkDestroyFence(device, fence, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroyDevice(device, nullptr);
        chain = VK_NULL_HANDLE;
        device = VK_NULL_HANDLE;
    }

    void Destroy()
    {
        DestroyDevice();
        if (surface)
            vkDestroySurfaceKHR(instance, surface, nullptr);
        if (made)
            ((PFN_vkDestroyDebugUtilsMessengerEXT) vkGetInstanceProcAddr(
                instance, "vkDestroyDebugUtilsMessengerEXT"))(instance, made, nullptr);
        if (instance)
            vkDestroyInstance(instance, nullptr);
        *this = {};
    }

    bool Start(bool hdr = false)
    {
        return MakeInstance() && MakeSurface() && MakeDevice(hdr) && MakeChain();
    }
};

std::string Log(size_t from = 0)
{
    std::ifstream file("OptiScaler.log", std::ios::binary);
    std::stringstream text;
    text << file.rdbuf();
    const auto all = text.str();
    return all.substr(std::min(from, all.size()));
}

LONG CALLBACK Crashed(EXCEPTION_POINTERS* info)
{
    const auto code = info->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION || code == 0xC0000409 || code == 0xC0000374)
    {
        HMODULE module = nullptr;
        wchar_t name[MAX_PATH] = L"?";
        const auto address = info->ExceptionRecord->ExceptionAddress;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR) address, &module))
            GetModuleFileNameW(module, name, MAX_PATH);
        Print("exception %lx at %ls+0x%llx", code, name,
              (unsigned long long) ((BYTE*) address - (BYTE*) module));
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

bool Run(Game& game, const std::string& name)
{
    // OpenFG compiles in the background in the first seconds
    constexpr int warm = 500;

    if (name == "probe")
    {
        if (!game.Start() || !game.Frames(warm))
            return false;
        Game other;
        if (!other.MakeInstance() || !other.MakeDevice())
            return false;
        other.Destroy();
        Print("the other instance and device are gone");
        return game.Recreate() && game.Frames(warm);
    }
    if (name == "retired")
    {
        if (!game.Start() || !game.Frames(warm))
            return false;
        const auto first = game.chain;
        if (!game.MakeChain())
            return false;
        const auto second = game.chain;
        if (!game.MakeChain())
            return false;
        vkDestroySwapchainKHR(game.device, first, nullptr);
        vkDestroySwapchainKHR(game.device, second, nullptr);
        Print("the two old swapchains are destroyed");
        return game.Frames(warm);
    }
    if (name == "resize")
    {
        if (!game.Start() || !game.Frames(warm))
            return false;
        for (int i = 0; i < 8; ++i)
        {
            SetWindowPos(window, nullptr, 0, 0, i % 2 ? 1280 : 1600, i % 2 ? 720 : 900,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            if (!game.Recreate() || !game.Frames(40))
                return false;
        }
        return game.Frames(warm);
    }
    if (name == "redevice")
    {
        if (!game.Start() || !game.Frames(warm))
            return false;
        game.DestroyDevice();
        Print("the device is gone");
        return game.MakeDevice() && game.MakeChain() && game.Frames(2 * warm);
    }
    if (name == "probefirst")
    {
        Game other;
        if (!other.MakeInstance() || !other.MakeDevice())
            return false;
        other.Destroy();
        return game.Start() && game.Frames(2 * warm);
    }
    if (name == "second")
    {
        Game other;
        if (!game.Start() || !game.Frames(warm) || !other.MakeInstance() || !other.MakeDevice())
            return false;
        Print("the second device is made");
        const bool ok = game.Frames(120) && game.Recreate() && game.Frames(warm);
        other.Destroy();
        return ok && game.Frames(warm);
    }
    if (name == "quit")
        return game.Start() && game.Frames(20, 1);
    if (name == "ffxinput")
    {
        const auto ffx = LoadLibraryW(L"amd_fidelityfx_vk.dll");
        if (!ffx || !game.Start() || !game.Frames(20) || !game.Upscale(ffx, 5))
            return false;
        game.DestroyDevice();
        return game.MakeDevice() && game.MakeChain() && game.Frames(20) && game.Upscale(ffx, 5) && game.Frames(20);
    }
    if (name == "laterext")
    {
        Game other;
        if (!other.MakeInstance() || !other.MakeDevice())
            return false;
        other.DestroyDevice(); // the instance stays, the loader keeps the driver's functions
        if (!game.Start(true) || !game.Frames(warm))
            return false;
        auto hdr = (PFN_vkSetHdrMetadataEXT) vkGetDeviceProcAddr(game.device, "vkSetHdrMetadataEXT");
        VkHdrMetadataEXT metadata { VK_STRUCTURE_TYPE_HDR_METADATA_EXT };
        metadata.maxLuminance = 1000.0f;
        metadata.minLuminance = 0.001f;
        hdr(game.device, 1, &game.chain, &metadata);
        Print("vkSetHdrMetadataEXT returned");
        const bool ok = game.Frames(warm);
        other.Destroy();
        return ok;
    }
    Print("no case named %s", name.c_str());
    return false;
}
} // namespace

int main(int argc, char** argv)
{
    AddVectoredExceptionHandler(1, Crashed);
    std::string name = argc > 1 ? argv[1] : "";
    bool fg = false, nr = false;
    for (int i = 2; i < argc; ++i)
    {
        strict |= std::string(argv[i]) == "strict";
        validate |= strict || std::string(argv[i]) == "validate";
        fg |= std::string(argv[i]) == "fg" && name != "quit"; // that one has to leave early
        nr |= std::string(argv[i]) == "nr";
    }
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread gui(Gui, ready);
    WaitForSingleObject(ready, INFINITE);
    int code = 100;
    if (LoadLibraryW(L"vulkan-1.dll") && LoadLibraryW(L"OptiScaler.dll"))
    {
        Game game;
        const bool ran = Run(game, name);
        Step(name.c_str(), ran);
        const size_t before = Log().size();
        if (ran && (fg || nr))
        {
            Step("still presenting", game.Frames(1300));
            const auto log = Log(before);
            if (fg)
            {
                unsigned long long most = 0;
                const char* tag = "OpenFG Vulkan pacing: ";
                for (size_t at = log.find(tag); at != std::string::npos; at = log.find(tag, at + 1))
                {
                    int x = 0;
                    unsigned long long reals = 0, generated = 0;
                    if (sscanf_s(log.c_str() + at + strlen(tag), "%dX now, %llu real, %llu generated", &x, &reals,
                                 &generated) == 3)
                        most = std::max(most, generated);
                }
                Print("generated frames in a pacing window: %llu", most);
                Step("OpenFG generates", most > 0);
            }
            if (nr)
                Step("final-image NR kept", log.find("shared D3D12 image average") != std::string::npos);
        }
        game.Destroy();
        // what is freed late still has its turn
        Sleep(2500);
        Step("clean shutdown", true);
        if (validate)
            Step(("validation errors: " + std::to_string(validationErrors)).c_str(), validationErrors == 0);
        code = failures;
    }
    else
        Print("FAIL OptiScaler.dll did not load (%lu)", GetLastError());
    PostMessageW(window, WM_APP, 0, 0);
    gui.join();
    Print("done, %d failed", code);
    return code;
}
