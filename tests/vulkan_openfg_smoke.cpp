#define NOMINMAX
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <windows.h>
#include <dbghelp.h>

#include <nvsdk_ngx_vk.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

// OpenFG on the FSR FG swapchain of a Vulkan game ([FrameGen] OpenFGVulkan). Run in a folder holding OptiScaler.dll,
// OptiScaler.ini (FGInput=upscaler, FGOutput=openfg, VulkanUpscaler=fsr22), OpenFgRuntime.dll with its openfg\ folder,
// amd_fidelityfx_vk.dll and nvngx_dlssg.dll (tools\test-vulkan-openfg.cmd prepares two: OpenFGVulkan on and off).
// A small Vulkan game: a window and its swapchain (FSR FG's, through OptiScaler), an upscaler evaluate every frame
// through OptiScaler's NGX Vulkan exports with depth and motion vectors of a moving picture, the upscaled frame blitted
// to the swapchain image and presented. Then a window resize (the swapchain made again, OpenFG rebuilt at the new size)
// and more frames. Checks: no device lost, OpenFG running and generating (its timing line) with the key on, nothing of
// it with the key off, and FSR FG going on either way.
// 3X+ (OpenFGMultiplier >= 3 in the ini, the multiplier given here too): OpenFG_VkMulti on the swapchain, its pacing
// lines with every generated frame presented (generated = frames per real as made) and N per real, then a third
// phase changing the multiplier live (6X, 2X, 3X, the multiplier) through OptiScaler's settings (OptiScaler.pdb
// beside the DLL, as tests\dx11_final_image_smoke.cpp does). Present mode and a real frame cap: presents above the
// refresh rate without the game being held (immediate, 60 real frames at 4X = 240 presents a second; the AMD driver
// offers no mailbox on Windows).
//   vulkan_openfg_smoke on|off [seconds per phase] [multiplier 2..6] [fifo|mailbox|immediate] [real fps cap]
// OFG_SMOKE_PROFILE=rdr2: a game made like Red Dead Redemption 2's Vulkan renderer: a 1.1 instance (raised to 1.3 by
// OptiScaler), timeline semaphores through VK_KHR_timeline_semaphore and its own feature structure, acquires through
// vkAcquireNextImage2KHR, depth in D32_SFLOAT_S8_UINT, its names (the AMD driver compiles under its profile for them:
// OpenFG's kernels have to come from the runtime's own device).
// OFG_SMOKE_PROFILE=rgb10 / srgb: an A2B10G10R10 / B8G8R8A8_SRGB swapchain in SDR (with the 8-bit UNORM ones, all the
// driver offers for an SDR surface on an RX 9070 XT; A2R10G10B10 is not offered, FFX's swapchain fails on it).
// Exit code: the number of failed checks.

namespace
{
constexpr uint32_t kRenderW = 960, kRenderH = 540, kOutW = 1280, kOutH = 720;
int failures = 0;
std::string profile;
bool Rdr2() { return profile == "rdr2"; }
VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
double fpsCap = 0.0;

void Print(const char* format, ...)
{
    char text[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    std::printf("%s\n", text);
    std::fflush(stdout);
}

void Check(bool ok, const std::string& what)
{
    Print("%s %s", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok)
        ++failures;
}

std::string ReadLog()
{
    std::ifstream file("OptiScaler.log", std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

size_t Count(const std::string& text, const char* needle)
{
    size_t n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1))
        ++n;
    return n;
}

uint16_t Half(float f)
{
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000;
    const int exp = int((x >> 23) & 0xff) - 127 + 15;
    if (exp <= 0)
        return uint16_t(sign);
    if (exp >= 31)
        return uint16_t(sign | 0x7c00);
    return uint16_t(sign | (exp << 10) | ((x & 0x7fffff) >> 13));
}

using PFN_Init = NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice,
                                      NVSDK_NGX_Version);
using PFN_GetCapability = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
using PFN_Create = NVSDK_NGX_Result (*)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                        NVSDK_NGX_Handle**);
using PFN_Evaluate = NVSDK_NGX_Result (*)(VkCommandBuffer, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*,
                                          PFN_NVSDK_NGX_ProgressCallback);

struct Image
{
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    NVSDK_NGX_Resource_VK ngx {};
};

struct Game
{
    HWND hwnd = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkExtent2D extent {};
    std::vector<VkImage> images;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE, rendered = VK_NULL_HANDLE;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
    void* stagingMapped = nullptr;
    Image colour, depth, motion, output;
    PFN_Evaluate evaluate = nullptr;
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* feature = nullptr;
    uint64_t frame = 0;
    bool deviceLost = false;
};

Game game;

uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags flags)
{
    VkPhysicalDeviceMemoryProperties properties {};
    vkGetPhysicalDeviceMemoryProperties(game.physical, &properties);
    for (uint32_t i = 0; i < properties.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & flags) == flags)
            return i;
    return UINT32_MAX;
}

bool MakeImage(Image& image, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
               VkImageAspectFlags aspect)
{
    VkImageCreateInfo info { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = { width, height, 1 };
    info.mipLevels = info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    if (vkCreateImage(game.device, &info, nullptr, &image.image) != VK_SUCCESS)
        return false;
    VkMemoryRequirements requirements {};
    vkGetImageMemoryRequirements(game.device, image.image, &requirements);
    VkMemoryAllocateInfo allocate { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(game.device, &allocate, nullptr, &image.memory) != VK_SUCCESS ||
        vkBindImageMemory(game.device, image.image, image.memory, 0) != VK_SUCCESS)
        return false;
    VkImageViewCreateInfo view { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    view.image = image.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = { aspect, 0, 1, 0, 1 };
    if (vkCreateImageView(game.device, &view, nullptr, &image.view) != VK_SUCCESS)
        return false;
    image.ngx.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
    image.ngx.Resource.ImageViewInfo.ImageView = image.view;
    image.ngx.Resource.ImageViewInfo.Image = image.image;
    image.ngx.Resource.ImageViewInfo.SubresourceRange = view.subresourceRange;
    image.ngx.Resource.ImageViewInfo.Format = format;
    image.ngx.Resource.ImageViewInfo.Width = width;
    image.ngx.Resource.ImageViewInfo.Height = height;
    image.ngx.ReadWrite = (usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
    return true;
}

void Barrier(VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier barrier { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = { aspect, 0, 1, 0, 1 };
    vkCmdPipelineBarrier(game.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &barrier);
}

// A picture twice the render width (stripes, a disc, gradients) that scrolls 4 render pixels a frame
void FillPattern()
{
    auto* t = static_cast<uint16_t*>(game.stagingMapped);
    for (uint32_t y = 0; y < kRenderH; ++y)
        for (uint32_t x = 0; x < 2 * kRenderW; ++x)
        {
            const float u = float(x) / kRenderW, v = float(y) / kRenderH;
            const bool disc = (std::fmod(u, 1.f) - .5f) * (std::fmod(u, 1.f) - .5f) + (v - .5f) * (v - .5f) < .03f;
            const float stripes = ((x / 6) % 2) ? .25f : 0.f;
            uint16_t* p = t + (size_t(y) * 2 * kRenderW + x) * 4;
            p[0] = Half(.2f + .3f * std::fmod(u, 1.f) + (disc ? .4f : 0.f));
            p[1] = Half(.3f + .4f * v + stripes);
            p[2] = Half(.5f + .3f * std::sin(u * 20.f));
            p[3] = Half(1.f);
        }
}

bool MakeSwapchain(uint32_t width, uint32_t height)
{
    VkSurfaceCapabilitiesKHR caps {};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(game.physical, game.surface, &caps);
    VkSwapchainCreateInfoKHR info { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    info.surface = game.surface;
    info.minImageCount = std::max(3u, caps.minImageCount);
    info.imageFormat = profile == "rgb10"  ? VK_FORMAT_A2B10G10R10_UNORM_PACK32
                       : profile == "srgb" ? VK_FORMAT_B8G8R8A8_SRGB
                                           : VK_FORMAT_B8G8R8A8_UNORM;
    info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    info.imageExtent = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : VkExtent2D { width, height };
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    uint32_t modes = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(game.physical, game.surface, &modes, nullptr);
    std::vector<VkPresentModeKHR> supported(modes);
    vkGetPhysicalDeviceSurfacePresentModesKHR(game.physical, game.surface, &modes, supported.data());
    if (std::find(supported.begin(), supported.end(), presentMode) == supported.end())
    {
        Print("present mode %d not offered, FIFO", (int) presentMode);
        presentMode = VK_PRESENT_MODE_FIFO_KHR;
    }
    info.presentMode = presentMode;
    info.clipped = VK_TRUE;
    info.oldSwapchain = game.swapchain;
    VkSwapchainKHR made = VK_NULL_HANDLE;
    if (vkCreateSwapchainKHR(game.device, &info, nullptr, &made) != VK_SUCCESS)
        return false;
    if (game.swapchain)
        vkDestroySwapchainKHR(game.device, game.swapchain, nullptr);
    game.swapchain = made;
    game.extent = info.imageExtent;
    uint32_t count = 0;
    vkGetSwapchainImagesKHR(game.device, game.swapchain, &count, nullptr);
    game.images.resize(count);
    vkGetSwapchainImagesKHR(game.device, game.swapchain, &count, game.images.data());
    Print("swapchain %ux%u, %u images", game.extent.width, game.extent.height, count);
    return true;
}

bool Setup()
{
    WNDCLASSW wc {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"OpenFGVkSmoke";
    RegisterClassW(&wc);
    RECT r { 0, 0, (LONG) kOutW, (LONG) kOutH };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    game.hwnd = CreateWindowW(wc.lpszClassName, L"OpenFG Vulkan smoke", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40,
                              r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!game.hwnd)
        return false;

    VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.apiVersion = Rdr2() ? VK_API_VERSION_1_1 : VK_API_VERSION_1_3;
    if (Rdr2())
        app.pApplicationName = "Red Dead Redemption 2", app.pEngineName = "sga"; // the driver's profile for it
    const char* instanceExtensions[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
    VkInstanceCreateInfo instanceInfo { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    instanceInfo.pApplicationInfo = &app;
    instanceInfo.enabledExtensionCount = 2;
    instanceInfo.ppEnabledExtensionNames = instanceExtensions;
    if (vkCreateInstance(&instanceInfo, nullptr, &game.instance) != VK_SUCCESS)
        return false;
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(game.instance, &count, nullptr);
    std::vector<VkPhysicalDevice> physicals(count);
    vkEnumeratePhysicalDevices(game.instance, &count, physicals.data());
    for (auto candidate : physicals)
    {
        VkPhysicalDeviceProperties properties {};
        vkGetPhysicalDeviceProperties(candidate, &properties);
        if (properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
            continue;
        uint32_t families = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, nullptr);
        std::vector<VkQueueFamilyProperties> queues(families);
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, queues.data());
        for (uint32_t i = 0; i < families && !game.physical; ++i)
            if ((queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (queues[i].queueFlags & VK_QUEUE_COMPUTE_BIT))
            {
                game.physical = candidate;
                game.family = i;
                Print("GPU: %s", properties.deviceName);
            }
    }
    if (!game.physical)
        return false;
    VkWin32SurfaceCreateInfoKHR surfaceInfo { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
    surfaceInfo.hinstance = wc.hInstance;
    surfaceInfo.hwnd = game.hwnd;
    if (vkCreateWin32SurfaceKHR(game.instance, &surfaceInfo, nullptr, &game.surface) != VK_SUCCESS)
        return false;

    // a game's device: its graphics queue, timeline semaphores and dynamic rendering in the core structures
    float priority = 1.f;
    VkDeviceQueueCreateInfo queueInfo { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    queueInfo.queueFamilyIndex = game.family;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;
    VkPhysicalDeviceVulkan13Features features13 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    features13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceVulkan12Features features12 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &features13 };
    features12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES };
    timeline.timelineSemaphore = VK_TRUE;
    const char* deviceExtensions[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME };
    VkDeviceCreateInfo deviceInfo { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features12 };
    deviceInfo.queueCreateInfoCount = 1;
    deviceInfo.pQueueCreateInfos = &queueInfo;
    deviceInfo.enabledExtensionCount = 1;
    if (Rdr2())
    {
        deviceInfo.pNext = &timeline;
        deviceInfo.enabledExtensionCount = 2;
    }
    deviceInfo.ppEnabledExtensionNames = deviceExtensions;
    if (vkCreateDevice(game.physical, &deviceInfo, nullptr, &game.device) != VK_SUCCESS)
        return false;
    vkGetDeviceQueue(game.device, game.family, 0, &game.queue);

    VkCommandPoolCreateInfo poolInfo { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = game.family;
    VkCommandBufferAllocateInfo allocate { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkFenceCreateInfo fenceInfo { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VkSemaphoreCreateInfo semaphoreInfo { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    if (vkCreateCommandPool(game.device, &poolInfo, nullptr, &game.pool) != VK_SUCCESS)
        return false;
    allocate.commandPool = game.pool;
    if (vkAllocateCommandBuffers(game.device, &allocate, &game.cmd) != VK_SUCCESS ||
        vkCreateFence(game.device, &fenceInfo, nullptr, &game.fence) != VK_SUCCESS ||
        vkCreateSemaphore(game.device, &semaphoreInfo, nullptr, &game.acquired) != VK_SUCCESS ||
        vkCreateSemaphore(game.device, &semaphoreInfo, nullptr, &game.rendered) != VK_SUCCESS)
        return false;

    VkBufferCreateInfo bufferInfo { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bufferInfo.size = VkDeviceSize(2 * kRenderW) * kRenderH * 8;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateBuffer(game.device, &bufferInfo, nullptr, &game.staging) != VK_SUCCESS)
        return false;
    VkMemoryRequirements requirements {};
    vkGetBufferMemoryRequirements(game.device, game.staging, &requirements);
    VkMemoryAllocateInfo memoryInfo { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    memoryInfo.allocationSize = requirements.size;
    memoryInfo.memoryTypeIndex = MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                              VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (vkAllocateMemory(game.device, &memoryInfo, nullptr, &game.stagingMemory) != VK_SUCCESS ||
        vkBindBufferMemory(game.device, game.staging, game.stagingMemory, 0) != VK_SUCCESS ||
        vkMapMemory(game.device, game.stagingMemory, 0, VK_WHOLE_SIZE, 0, &game.stagingMapped) != VK_SUCCESS)
        return false;
    FillPattern();

    // OptiScaler copies the FG inputs with vkCmdCopyImage: transfer source too
    const VkImageUsageFlags sampled = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!MakeImage(game.colour, kRenderW, kRenderH, VK_FORMAT_R16G16B16A16_SFLOAT, sampled | VK_IMAGE_USAGE_STORAGE_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT) ||
        !MakeImage(game.depth, kRenderW, kRenderH, Rdr2() ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_D32_SFLOAT,
                   sampled | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT) ||
        !MakeImage(game.motion, kRenderW, kRenderH, VK_FORMAT_R16G16_SFLOAT, sampled | VK_IMAGE_USAGE_STORAGE_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT) ||
        !MakeImage(game.output, kOutW, kOutH, VK_FORMAT_R16G16B16A16_SFLOAT,
                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT))
        return false;

    if (!MakeSwapchain(kOutW, kOutH))
        return false;

    const HMODULE opti = GetModuleHandleW(L"OptiScaler.dll");
    auto init = (PFN_Init) GetProcAddress(opti, "NVSDK_NGX_VULKAN_Init");
    auto capability = (PFN_GetCapability) GetProcAddress(opti, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
    auto create = (PFN_Create) GetProcAddress(opti, "NVSDK_NGX_VULKAN_CreateFeature1");
    game.evaluate = (PFN_Evaluate) GetProcAddress(opti, "NVSDK_NGX_VULKAN_EvaluateFeature");
    if (!init || !capability || !create || !game.evaluate)
        return false;
    wchar_t here[MAX_PATH];
    GetCurrentDirectoryW(MAX_PATH, here);
    if (init(0x5eed, here, game.instance, game.physical, game.device, NVSDK_NGX_Version_API) != NVSDK_NGX_Result_Success ||
        capability(&game.params) != NVSDK_NGX_Result_Success || !game.params)
        return false;
    auto* p = game.params;
    p->Set(NVSDK_NGX_Parameter_Width, kRenderW);
    p->Set(NVSDK_NGX_Parameter_Height, kRenderH);
    p->Set(NVSDK_NGX_Parameter_OutWidth, kOutW);
    p->Set(NVSDK_NGX_Parameter_OutHeight, kOutH);
    p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) NVSDK_NGX_PerfQuality_Value_Balanced);
    p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
           (int) (NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                  NVSDK_NGX_DLSS_Feature_Flags_DepthInverted));
    vkWaitForFences(game.device, 1, &game.fence, VK_TRUE, UINT64_MAX);
    vkResetFences(game.device, 1, &game.fence);
    VkCommandBufferBeginInfo begin { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    vkBeginCommandBuffer(game.cmd, &begin);
    const auto created = create(game.device, game.cmd, NVSDK_NGX_Feature_SuperSampling, p, &game.feature);
    Barrier(game.output.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    vkEndCommandBuffer(game.cmd);
    VkSubmitInfo submit { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &game.cmd;
    vkQueueSubmit(game.queue, 1, &submit, game.fence);
    vkWaitForFences(game.device, 1, &game.fence, VK_TRUE, UINT64_MAX);
    Print("CreateFeature1: %X", (unsigned) created);
    return created == NVSDK_NGX_Result_Success;
}

// One frame: the scrolled picture, depth (reversed, 0.25) and MVs (4 render pixels a frame) for the upscaler, its
// evaluate, the upscaled frame blitted to the swapchain image, the present. False: the swapchain is out of date.
bool Frame()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        TranslateMessage(&msg), DispatchMessageW(&msg);

    uint32_t index = 0;
    VkResult r;
    if (Rdr2())
    {
        static auto acquire2 = (PFN_vkAcquireNextImage2KHR) vkGetDeviceProcAddr(game.device, "vkAcquireNextImage2KHR");
        VkAcquireNextImageInfoKHR acquire { VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR };
        acquire.swapchain = game.swapchain;
        acquire.timeout = 5'000'000'000ull;
        acquire.semaphore = game.acquired;
        acquire.deviceMask = 1;
        r = acquire2(game.device, &acquire, &index);
    }
    else
        r = vkAcquireNextImageKHR(game.device, game.swapchain, 5'000'000'000ull, game.acquired, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR)
        return false;
    if (r == VK_ERROR_DEVICE_LOST)
        game.deviceLost = true;
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
        return false;
    vkWaitForFences(game.device, 1, &game.fence, VK_TRUE, UINT64_MAX);
    vkResetFences(game.device, 1, &game.fence);
    vkResetCommandBuffer(game.cmd, 0);
    VkCommandBufferBeginInfo begin { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(game.cmd, &begin);

    const uint32_t shift = uint32_t(game.frame * 4 % kRenderW);
    Barrier(game.colour.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy region {};
    region.bufferOffset = VkDeviceSize(shift) * 8;
    region.bufferRowLength = 2 * kRenderW;
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageExtent = { kRenderW, kRenderH, 1 };
    vkCmdCopyBufferToImage(game.cmd, game.staging, game.colour.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    Barrier(game.colour.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const VkImageAspectFlags depthAspects =
        Rdr2() ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
    // the layout OptiScaler's NGX Vulkan input takes for granted for every input
    const VkImageLayout depthRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkImageSubresourceRange depthRange { depthAspects, 0, 1, 0, 1 };
    VkImageSubresourceRange colourRange { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    Barrier(game.depth.image, depthAspects, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearDepthStencilValue depth { 0.25f, 0 };
    vkCmdClearDepthStencilImage(game.cmd, game.depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &depth, 1, &depthRange);
    Barrier(game.depth.image, depthAspects, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, depthRead);
    Barrier(game.motion.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue mv {};
    mv.float32[0] = 4.f; // the picture moved left by 4 render pixels: current -> previous is +4
    vkCmdClearColorImage(game.cmd, game.motion.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &mv, 1, &colourRange);
    Barrier(game.motion.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    auto* p = game.params;
    p->Set(NVSDK_NGX_Parameter_Color, (void*) &game.colour.ngx);
    p->Set(NVSDK_NGX_Parameter_Depth, (void*) &game.depth.ngx);
    p->Set(NVSDK_NGX_Parameter_MotionVectors, (void*) &game.motion.ngx);
    p->Set(NVSDK_NGX_Parameter_Output, (void*) &game.output.ngx);
    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, 0.f);
    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.f);
    p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.f);
    p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.f);
    p->Set(NVSDK_NGX_Parameter_Reset, game.frame == 0 ? 1 : 0);
    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, kRenderW);
    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, kRenderH);
    p->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, 16.6f);
    if (game.evaluate(game.cmd, game.feature, p, nullptr) != NVSDK_NGX_Result_Success)
        Print("EvaluateFeature failed at frame %llu", (unsigned long long) game.frame);

    // the upscaled frame onto the swapchain image (scaled to its size)
    VkImage target = game.images[index];
    Barrier(game.output.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    Barrier(target, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit blit {};
    blit.srcSubresource = blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    blit.srcOffsets[1] = { (int32_t) kOutW, (int32_t) kOutH, 1 };
    blit.dstOffsets[1] = { (int32_t) game.extent.width, (int32_t) game.extent.height, 1 };
    vkCmdBlitImage(game.cmd, game.output.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    Barrier(target, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    Barrier(game.output.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    vkEndCommandBuffer(game.cmd);

    VkPipelineStageFlags wait = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &game.acquired;
    submit.pWaitDstStageMask = &wait;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &game.cmd;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &game.rendered;
    if ((r = vkQueueSubmit(game.queue, 1, &submit, game.fence)) != VK_SUCCESS)
    {
        game.deviceLost |= r == VK_ERROR_DEVICE_LOST;
        Print("vkQueueSubmit: %d", (int) r);
        return false;
    }
    VkPresentInfoKHR present { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &game.rendered;
    present.swapchainCount = 1;
    present.pSwapchains = &game.swapchain;
    present.pImageIndices = &index;
    r = vkQueuePresentKHR(game.queue, &present);
    ++game.frame;
    game.deviceLost |= r == VK_ERROR_DEVICE_LOST;
    return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
}

// Frames for a while (the swapchain made again when it goes out of date); the frames per second of the game
double Play(int seconds)
{
    const auto start = std::chrono::steady_clock::now();
    const uint64_t first = game.frame;
    static HANDLE timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    auto next = start;
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(seconds) && !game.deviceLost)
    {
        if (fpsCap > 0.0)
        {
            // the game's own frame limit (CPU side), so the real rate is known
            next += std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(1.0 / fpsCap));
            const auto now = std::chrono::steady_clock::now();
            if (next < now)
                next = now;
            else if (timer)
            {
                LARGE_INTEGER due {};
                due.QuadPart = -(LONGLONG) (std::chrono::duration<double>(next - now).count() * 1e7);
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, 1000);
            }
        }
        if (!Frame())
        {
            vkDeviceWaitIdle(game.device);
            RECT rc {};
            GetClientRect(game.hwnd, &rc);
            if (!MakeSwapchain(uint32_t(rc.right), uint32_t(rc.bottom)))
                break;
        }
    }
    return double(game.frame - first) /
           std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}
// OpenFG_VkMulti's lines: "OpenFG Vulkan pacing: <N>X now, <r> real, <g> generated presented (expected <e>: ...),
// <o> of ours (<f> failed), ..."
struct Pacing
{
    int x = 0;
    unsigned long long reals = 0, generated = 0, expected = 0, ours = 0, failed = 0, catchUps = 0, skipped = 0;
};

std::vector<Pacing> PacingLines(const std::string& log)
{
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

// Every generated frame made was presented, the last window ran at `x`; prints the presents a second
void CheckPacing(const std::vector<Pacing>& lines, size_t from, int x, const std::string& where)
{
    bool counts = lines.size() > from;
    unsigned long long failed = 0;
    for (size_t i = from; i < lines.size(); ++i)
    {
        const auto& p = lines[i];
        // a window can end between a real frame's generated and real presents
        counts &= (p.generated > p.expected ? p.generated - p.expected : p.expected - p.generated) <= 6;
        failed += p.failed;
        Print("  pacing %dX: %llu real, %llu generated (expected %llu), %llu ours, catch-up %llu, skipped %llu, %.0f "
              "presents/s",
              p.x, p.reals, p.generated, p.expected, p.ours, p.catchUps, p.skipped, double(p.reals + p.generated) / 5.0);
    }
    Check(counts, "generated presents = frames made (" + where + ")");
    Check(failed == 0, "none of our presents failed (" + where + ")");
    if (lines.size() > from)
    {
        const auto& last = lines.back();
        Check(last.x == x && last.reals > 0 && double(last.generated) >= 0.9 * (x - 1) * double(last.reals),
              "last window at " + std::to_string(x) + "X, " + std::to_string(x - 1) + " generated per real (" +
                  where + ")");
        // a real frame whose extra frames were never shown (another real frame's shown in their place); with vsync
        // FFX drops real frames the display can't take (6X at 41 real a second at 165 Hz), they skip too
        if (presentMode != VK_PRESENT_MODE_FIFO_KHR)
            Check(last.skipped * 50 <= last.reals, "under 2% of real frames skipped in the last window (" + where + ")");
        Check(lines.size() <= from || last.x != 2 || last.ours == 0, "nothing of ours at 2X (" + where + ")");
    }
}

// OptiScaler's settings through its PDB (as tests\dx11_final_image_smoke.cpp): CustomOptional<int> = optional<int>
bool SetMultiplier(int value)
{
    static int* field = nullptr;
    if (!field)
    {
        const HANDLE process = GetCurrentProcess();
        const HMODULE opti = GetModuleHandleW(L"OptiScaler.dll");
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(opti, path, MAX_PATH);
        if (!SymInitializeW(process, nullptr, FALSE))
            return false;
        const DWORD64 base = SymLoadModuleExW(process, nullptr, path, nullptr, (DWORD64) opti, 0, nullptr, 0);
        std::vector<BYTE> storage(sizeof(SYMBOL_INFOW) + MAX_SYM_NAME * sizeof(wchar_t));
        auto symbol = (SYMBOL_INFOW*) storage.data();
        symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
        symbol->MaxNameLen = MAX_SYM_NAME;
        SYMBOL_INFOW type {};
        type.SizeOfStruct = sizeof(type);
        if (!base || !SymFromNameW(process, L"Config::_config", symbol) ||
            !SymGetTypeFromNameW(process, base, L"Config", &type))
            return false;
        BYTE* config = *(BYTE**) symbol->Address;
        DWORD count = 0;
        SymGetTypeInfo(process, base, type.TypeIndex, TI_GET_CHILDRENCOUNT, &count);
        std::vector<BYTE> list(sizeof(TI_FINDCHILDREN_PARAMS) + count * sizeof(ULONG));
        auto children = (TI_FINDCHILDREN_PARAMS*) list.data();
        children->Count = count;
        SymGetTypeInfo(process, base, type.TypeIndex, TI_FINDCHILDREN, children);
        for (DWORD i = 0; i < count && config && !field; ++i)
        {
            WCHAR* name = nullptr;
            DWORD offset = 0;
            if (!SymGetTypeInfo(process, base, children->ChildId[i], TI_GET_SYMNAME, &name))
                continue;
            if (wcscmp(name, L"OpenFGMultiplier") == 0 &&
                SymGetTypeInfo(process, base, children->ChildId[i], TI_GET_OFFSET, &offset))
                field = (int*) (config + offset);
            LocalFree(name);
        }
        if (!field)
            return false;
    }
    *field = value;
    ((BYTE*) field)[sizeof(int)] = 1;
    return true;
}
} // namespace

int main(int argc, char** argv)
{
    const bool on = argc > 1 && std::string(argv[1]) == "on";
    const int seconds = argc > 2 ? std::max(5, atoi(argv[2])) : 20;
    const int multiplier = argc > 3 ? std::clamp(atoi(argv[3]), 2, 6) : 2;
    const std::string mode = argc > 4 ? argv[4] : "fifo";
    fpsCap = argc > 5 ? atof(argv[5]) : 0.0;
    if (const char* p = getenv("OFG_SMOKE_PROFILE"))
        profile = p;
    const bool multi = on && multiplier >= 3;
    presentMode = mode == "mailbox"     ? VK_PRESENT_MODE_MAILBOX_KHR
                  : mode == "immediate" ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                        : VK_PRESENT_MODE_FIFO_KHR;
    Print("%s, %dX, present mode %s, real frame cap %.0f, profile %s", on ? "OpenFGVulkan on" : "OpenFGVulkan off",
          multiplier, mode.c_str(), fpsCap, profile.empty() ? "plain" : profile.c_str());
    if (!LoadLibraryW(L"vulkan-1.dll") || !LoadLibraryW(L"OptiScaler.dll"))
    {
        Print("FAIL setup: OptiScaler.dll or vulkan-1.dll did not load (%lu)", GetLastError());
        return 1;
    }
    Sleep(1000);
    if (!Setup())
    {
        Print("FAIL setup: window, Vulkan device, swapchain or NGX");
        return 1;
    }

    // 1: frames at 1280x720 (OpenFG builds its pipelines meanwhile: FSR FG makes the frames until then)
    const double fps1 = Play(seconds);
    std::string log = ReadLog();
    Print("phase 1: %.1f fps", fps1);
    Check(!game.deviceLost, "no device lost at 1280x720");
    if (Rdr2())
        Check(log.find("Raising the API version from 1.1 to 1.") != std::string::npos, "the 1.1 instance raised for FG");
    if (on)
    {
        Check(log.find("OpenFG Vulkan: device") != std::string::npos, "the game's device was made with OpenFG's additions");
        Check(log.find("OpenFG Vulkan: running") != std::string::npos, "OpenFG running at 1280x720");
        Check(log.find("OpenFG Vulkan timing") != std::string::npos, "OpenFG generated frames (its timing line)");
        Check(log.find("compiled apart from the game's driver profile") != std::string::npos,
              "its kernels compiled apart from the driver's profile for the game");
        Check((log.find("3X+ on this swapchain") != std::string::npos) == multi,
              multi ? "3X+ on the FFX swapchain" : "nothing of 3X+ at 2X");
        if (multi)
            Check(log.find("FFX's present waits off") != std::string::npos, "FFX's present waits tuned off");
        if (multi)
            CheckPacing(PacingLines(log), 0, multiplier, "1280x720");
    }
    else
        Check(log.find("OpenFG Vulkan") == std::string::npos, "nothing of OpenFG Vulkan with the key off");

    // 2: the window resized, the swapchain made again (OpenFG released with the old one and rebuilt at the new size)
    SetWindowPos(game.hwnd, nullptr, 0, 0, 1616, 939, SWP_NOMOVE | SWP_NOZORDER);
    {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            TranslateMessage(&msg), DispatchMessageW(&msg);
        RECT rc {};
        GetClientRect(game.hwnd, &rc);
        vkDeviceWaitIdle(game.device);
        Check(MakeSwapchain(uint32_t(rc.right), uint32_t(rc.bottom)) && game.extent.width != kOutW,
              "swapchain made again at the new window size");
    }
    const size_t running = Count(log, "OpenFG Vulkan: running"), timing = Count(log, "OpenFG Vulkan timing");
    const size_t pacing = PacingLines(log).size();
    const double fps2 = Play(seconds);
    log = ReadLog();
    Print("phase 2: %.1f fps, swapchain %ux%u", fps2, game.extent.width, game.extent.height);
    Check(!game.deviceLost, "no device lost after the resize");
    if (on)
    {
        Check(Count(log, "OpenFG Vulkan: running") > running, "OpenFG running again after the resize");
        Check(Count(log, "OpenFG Vulkan timing") > timing, "OpenFG generated frames after the resize");
        Check(log.find("OpenFG Vulkan: generation failed") == std::string::npos &&
                  log.find("OpenFG Vulkan: inputs failed") == std::string::npos &&
                  log.find("OpenFG Vulkan: not running") == std::string::npos,
              "no OpenFG failure");
        if (multi)
            CheckPacing(PacingLines(log), pacing + 1, multiplier, "after the resize");
    }

    // 3: the multiplier changed live (the menu's setting), every step a few pacing windows
    if (multi)
    {
        Check(SetMultiplier(multiplier), "OptiScaler's OpenFGMultiplier reached through its PDB");
        for (int x : { 6, 2, 3, multiplier })
        {
            const size_t before = PacingLines(log).size();
            SetMultiplier(x);
            const double fps = Play(std::max(11, seconds / 2));
            log = ReadLog();
            Print("live %dX: %.1f fps", x, fps);
            Check(!game.deviceLost, "no device lost at " + std::to_string(x) + "X (live)");
            // the window that saw the change mixes both: from the second one on
            CheckPacing(PacingLines(log), before + 1, x, std::to_string(x) + "X live");
        }
    }

    vkDeviceWaitIdle(game.device);
    vkDestroySwapchainKHR(game.device, game.swapchain, nullptr);
    Print("%d failed", failures);
    // the device and instance are left to the process exit (OptiScaler's FG objects live on them)
    return failures;
}
