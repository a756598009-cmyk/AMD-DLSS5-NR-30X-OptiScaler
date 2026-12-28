// OptiScaler's NGX Vulkan exports without a window, as a Vulkan game or Streamline calls them.
//   ngx_vk_smoke fg [frames]
//     FrameGeneration on the FFX replacement ([FrameGen] FGInput=nvngxfg, FGNvngxReplacement=ffx): the buffer of
//     DLSSG.OutputDisableInterpolation comes with garbage every frame, as Streamline's after a resize, and has to be
//     zero after the evaluate (Streamline drops the generated frame otherwise). A frame has to be generated too.
//   ngx_vk_smoke colour <rgba16f|a2b10|a2r10> <rgba16f|a2b10|a2r10> [frames]
//     SuperSampling on the ini's VulkanUpscaler, a flat colour in the first format upscaled into the second: red, green
//     and blue have to stay where they are.
// The folder holds OptiScaler.dll, OptiScaler.ini and, for fg, amd_fidelityfx_vk.dll. Exit code 0 when all passed.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <vulkan/vulkan.h>

#include <nvsdk_ngx_vk.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
constexpr uint32_t kRenderW = 960, kRenderH = 540, kOutW = 1280, kOutH = 720, kFlagBytes = 16;

void Vk(VkResult result, const char* what)
{
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string(what) + " failed (VkResult " + std::to_string(int(result)) + ")");
}

void Ngx(NVSDK_NGX_Result result, const char* what)
{
    if (NVSDK_NGX_FAILED(result))
        throw std::runtime_error(std::string(what) + " failed (NGX " + std::to_string(uint32_t(result)) + ")");
}

VkInstance instance = VK_NULL_HANDLE;
VkPhysicalDevice physical = VK_NULL_HANDLE;
VkDevice device = VK_NULL_HANDLE;
VkQueue queue = VK_NULL_HANDLE;
VkCommandBuffer cmd = VK_NULL_HANDLE;
VkFence fence = VK_NULL_HANDLE;

VkDeviceMemory Allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags flags)
{
    VkPhysicalDeviceMemoryProperties properties {};
    vkGetPhysicalDeviceMemoryProperties(physical, &properties);
    VkMemoryAllocateInfo info { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, requirements.size };
    while (!((requirements.memoryTypeBits >> info.memoryTypeIndex) & 1) ||
           (properties.memoryTypes[info.memoryTypeIndex].propertyFlags & flags) != flags)
        if (++info.memoryTypeIndex == properties.memoryTypeCount)
            throw std::runtime_error("no memory type");
    VkDeviceMemory memory = VK_NULL_HANDLE;
    Vk(vkAllocateMemory(device, &info, nullptr, &memory), "vkAllocateMemory");
    return memory;
}

VkBuffer MakeBuffer(VkDeviceSize size, VkMemoryPropertyFlags flags, void** mapped = nullptr)
{
    VkBufferCreateInfo info { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, size };
    info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    Vk(vkCreateBuffer(device, &info, nullptr, &buffer), "vkCreateBuffer");
    VkMemoryRequirements requirements {};
    vkGetBufferMemoryRequirements(device, buffer, &requirements);
    const VkDeviceMemory memory = Allocate(requirements, flags);
    Vk(vkBindBufferMemory(device, buffer, memory, 0), "vkBindBufferMemory");
    if (mapped)
        Vk(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, mapped), "vkMapMemory");
    return buffer;
}

struct Image
{
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    NVSDK_NGX_Resource_VK ngx {};

    void Make(uint32_t width, uint32_t height, VkFormat format, bool depth = false)
    {
        auto& view = ngx.Resource.ImageViewInfo;
        view = { VK_NULL_HANDLE, VK_NULL_HANDLE, {}, format, width, height };
        view.SubresourceRange = { VkImageAspectFlags(depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1 };
        ngx.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
        ngx.ReadWrite = !depth;
        VkImageCreateInfo info { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = { width, height, 1 };
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                     (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_STORAGE_BIT);
        Vk(vkCreateImage(device, &info, nullptr, &view.Image), "vkCreateImage");
        VkMemoryRequirements requirements {};
        vkGetImageMemoryRequirements(device, view.Image, &requirements);
        Vk(vkBindImageMemory(device, view.Image, Allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0),
           "vkBindImageMemory");
        VkImageViewCreateInfo viewInfo { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        viewInfo.image = view.Image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = format;
        viewInfo.subresourceRange = view.SubresourceRange;
        Vk(vkCreateImageView(device, &viewInfo, nullptr, &view.ImageView), "vkCreateImageView");
    }
    void To(VkImageLayout to)
    {
        VkImageMemoryBarrier barrier { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.oldLayout = layout;
        barrier.newLayout = to;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = ngx.Resource.ImageViewInfo.Image;
        barrier.subresourceRange = ngx.Resource.ImageViewInfo.SubresourceRange;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &barrier);
        layout = to;
    }
    void Fill(float r, float g, float b, VkImageLayout after)
    {
        To(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const auto& view = ngx.Resource.ImageViewInfo;
        const VkClearColorValue colour { { r, g, b, 1.f } };
        const VkClearDepthStencilValue depth { r, 0 };
        if (view.SubresourceRange.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT)
            vkCmdClearDepthStencilImage(cmd, view.Image, layout, &depth, 1, &view.SubresourceRange);
        else
            vkCmdClearColorImage(cmd, view.Image, layout, &colour, 1, &view.SubresourceRange);
        To(after);
    }
    void Read(VkBuffer to, VkImageLayout after)
    {
        To(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy region {};
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageExtent = { ngx.Resource.ImageViewInfo.Width, ngx.Resource.ImageViewInfo.Height, 1 };
        vkCmdCopyImageToBuffer(cmd, ngx.Resource.ImageViewInfo.Image, layout, to, 1, &region);
        To(after);
    }
};

void Begin()
{
    VkCommandBufferBeginInfo info { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    Vk(vkBeginCommandBuffer(cmd, &info), "vkBeginCommandBuffer");
}

void Submit()
{
    Vk(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
    VkSubmitInfo info { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    info.commandBufferCount = 1;
    info.pCommandBuffers = &cmd;
    Vk(vkQueueSubmit(queue, 1, &info, fence), "vkQueueSubmit");
    Vk(vkWaitForFences(device, 1, &fence, VK_TRUE, 30'000'000'000ull), "vkWaitForFences");
    Vk(vkResetFences(device, 1, &fence), "vkResetFences");
}

void MakeDevice()
{
    VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo instanceInfo { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    instanceInfo.pApplicationInfo = &app;
    Vk(vkCreateInstance(&instanceInfo, nullptr, &instance), "vkCreateInstance");
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance, &count, devices.data());
    for (auto candidate : devices)
    {
        VkPhysicalDeviceProperties properties {};
        vkGetPhysicalDeviceProperties(candidate, &properties);
        if (!physical && properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
            physical = candidate;
    }
    if (!physical)
        throw std::runtime_error("no discrete GPU");
    uint32_t family = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
    while (!(families.at(family).queueFlags & VK_QUEUE_GRAPHICS_BIT))
        ++family;
    const float priority = 1.f;
    VkDeviceQueueCreateInfo queueInfo { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family, 1, &priority };
    VkPhysicalDeviceVulkan13Features features13 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    features13.synchronization2 = VK_TRUE;
    VkPhysicalDeviceVulkan12Features features12 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &features13 };
    features12.timelineSemaphore = VK_TRUE;
    VkDeviceCreateInfo info { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features12 };
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queueInfo;
    Vk(vkCreateDevice(physical, &info, nullptr, &device), "vkCreateDevice");
    vkGetDeviceQueue(device, family, 0, &queue);
    VkCommandPool pool = VK_NULL_HANDLE;
    const VkCommandPoolCreateInfo poolInfo { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                             VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family };
    Vk(vkCreateCommandPool(device, &poolInfo, nullptr, &pool), "vkCreateCommandPool");
    const VkCommandBufferAllocateInfo allocate { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool,
                                                 VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    Vk(vkAllocateCommandBuffers(device, &allocate, &cmd), "vkAllocateCommandBuffers");
    const VkFenceCreateInfo fenceInfo { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    Vk(vkCreateFence(device, &fenceInfo, nullptr, &fence), "vkCreateFence");
}

struct Format
{
    const char* name;
    VkFormat format;
};
constexpr Format kFormats[] { { "rgba16f", VK_FORMAT_R16G16B16A16_SFLOAT },
                              { "a2b10", VK_FORMAT_A2B10G10R10_UNORM_PACK32 },
                              { "a2r10", VK_FORMAT_A2R10G10B10_UNORM_PACK32 } };

VkFormat FormatOf(const char* name)
{
    for (const auto& f : kFormats)
        if (!strcmp(f.name, name))
            return f.format;
    throw std::runtime_error(std::string("unknown format ") + name);
}

float HalfToFloat(uint16_t h)
{
    const int exponent = (h >> 10) & 31;
    const float mantissa = float(h & 1023) / 1024.f;
    const float value = exponent ? std::ldexp(1.f + mantissa, exponent - 15) : std::ldexp(mantissa, -14);
    return h & 0x8000 ? -value : value;
}

using PFN_Init = NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice,
                                      NVSDK_NGX_Version);
using PFN_GetCapability = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
using PFN_Create = NVSDK_NGX_Result (*)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                        NVSDK_NGX_Handle**);
using PFN_Evaluate = NVSDK_NGX_Result (*)(VkCommandBuffer, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*,
                                          PFN_NVSDK_NGX_ProgressCallback);

bool Run(int argc, char** argv)
{
    const bool fg = !strcmp(argv[1], "fg");
    const VkFormat in = fg ? VK_FORMAT_R8G8B8A8_UNORM : FormatOf(argv[2]);
    const VkFormat out = fg ? VK_FORMAT_R8G8B8A8_UNORM : FormatOf(argv[3]);
    const int frames = argc > (fg ? 2 : 4) ? atoi(argv[fg ? 2 : 4]) : 30;

    const HMODULE opti = LoadLibraryW(L"OptiScaler.dll");
    if (!opti)
        throw std::runtime_error("OptiScaler.dll did not load");
    Sleep(1000); // its thread hooks Vulkan
    const auto init = (PFN_Init) GetProcAddress(opti, "NVSDK_NGX_VULKAN_Init");
    const auto capability = (PFN_GetCapability) GetProcAddress(opti, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
    const auto create = (PFN_Create) GetProcAddress(opti, "NVSDK_NGX_VULKAN_CreateFeature1");
    const auto evaluate = (PFN_Evaluate) GetProcAddress(opti, "NVSDK_NGX_VULKAN_EvaluateFeature");
    if (!init || !capability || !create || !evaluate)
        throw std::runtime_error("OptiScaler.dll lacks the NGX Vulkan exports");
    MakeDevice();

    const uint32_t inW = fg ? kOutW : kRenderW, inH = fg ? kOutH : kRenderH;
    Image colour, depth, motion, output;
    colour.Make(inW, inH, in);
    depth.Make(kRenderW, kRenderH, VK_FORMAT_D32_SFLOAT, true);
    motion.Make(kRenderW, kRenderH, VK_FORMAT_R16G16_SFLOAT);
    output.Make(kOutW, kOutH, out);
    void* mapped = nullptr;
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkBuffer readback = MakeBuffer(uint64_t(kOutW) * kOutH * 8 + kFlagBytes, host, &mapped);
    const VkDeviceSize flagAt = uint64_t(kOutW) * kOutH * 8;
    const VkBuffer flag = MakeBuffer(kFlagBytes, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    NVSDK_NGX_Resource_VK flagNgx {};
    flagNgx.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_BUFFER;
    flagNgx.ReadWrite = true;
    flagNgx.Resource.BufferInfo = { flag, kFlagBytes };

    wchar_t here[MAX_PATH];
    GetCurrentDirectoryW(MAX_PATH, here);
    Ngx(init(0x5eed, here, instance, physical, device, NVSDK_NGX_Version_API), "NVSDK_NGX_VULKAN_Init");
    NVSDK_NGX_Parameter* p = nullptr;
    Ngx(capability(&p), "GetCapabilityParameters");
    p->Set(NVSDK_NGX_Parameter_Width, inW);
    p->Set(NVSDK_NGX_Parameter_Height, inH);
    p->Set(NVSDK_NGX_Parameter_OutWidth, kOutW);
    p->Set(NVSDK_NGX_Parameter_OutHeight, kOutH);
    p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) NVSDK_NGX_PerfQuality_Value_MaxQuality);
    p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
           (int) (NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted));
    NVSDK_NGX_Handle* handle = nullptr;
    Begin();
    Ngx(create(device, cmd, fg ? NVSDK_NGX_Feature_FrameGeneration : NVSDK_NGX_Feature_SuperSampling, p, &handle),
        "CreateFeature1");
    Submit();

    const float want[3] { .8f, .4f, .1f };
    const auto sampled = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, copied = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    int dropped = 0;
    for (int i = 0; i < frames; ++i)
    {
        Begin();
        colour.Fill(want[0], want[1], want[2], sampled);
        depth.Fill(.5f, 0, 0, fg ? copied : sampled);
        motion.Fill(0, 0, 0, fg ? copied : sampled);
        output.Fill(0, 0, 0, VK_IMAGE_LAYOUT_GENERAL);
        vkCmdFillBuffer(cmd, flag, 0, VK_WHOLE_SIZE, 0x5a5a5a5a);
        if (fg)
        {
            p->Set("DLSSG.Backbuffer", (void*) &colour.ngx);
            p->Set("DLSSG.Depth", (void*) &depth.ngx);
            p->Set("DLSSG.MVecs", (void*) &motion.ngx);
            p->Set("DLSSG.OutputInterpolated", (void*) &output.ngx);
            p->Set("DLSSG.OutputDisableInterpolation", (void*) &flagNgx);
            p->Set("DLSSG.DepthSubrectWidth", kRenderW);
            p->Set("DLSSG.DepthSubrectHeight", kRenderH);
            p->Set("DLSSG.MvecScaleX", float(kRenderW));
            p->Set("DLSSG.MvecScaleY", float(kRenderH));
            p->Set("DLSSG.DepthInverted", 1u);
            p->Set("DLSSG.CameraNear", .1f);
            p->Set("DLSSG.CameraFar", 1000.f);
            p->Set("DLSSG.CameraFOV", 1.f);
            p->Set("DLSSG.Reset", i == 0 ? 1u : 0u);
            p->Set("DLSSG.MultiFrameIndex", 1u);
            p->Set("DLSSG.MultiFrameCount", 1u);
        }
        else
        {
            p->Set(NVSDK_NGX_Parameter_Color, (void*) &colour.ngx);
            p->Set(NVSDK_NGX_Parameter_Depth, (void*) &depth.ngx);
            p->Set(NVSDK_NGX_Parameter_MotionVectors, (void*) &motion.ngx);
            p->Set(NVSDK_NGX_Parameter_Output, (void*) &output.ngx);
            p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, float(i % 4) * .25f - .375f);
            p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, float(i % 3) * .25f - .25f);
            p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.f);
            p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.f);
            p->Set(NVSDK_NGX_Parameter_Reset, i == 0 ? 1 : 0);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, kRenderW);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, kRenderH);
        }
        Ngx(evaluate(cmd, handle, p, nullptr), "EvaluateFeature");
        Submit();

        Begin();
        output.Read(readback, VK_IMAGE_LAYOUT_GENERAL);
        VkMemoryBarrier barrier { VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT,
                                  VK_ACCESS_MEMORY_READ_BIT };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier,
                             0, nullptr, 0, nullptr);
        const VkBufferCopy region { 0, flagAt, kFlagBytes };
        vkCmdCopyBuffer(cmd, flag, readback, 1, &region);
        Submit();
        uint32_t value[kFlagBytes / 4];
        memcpy(value, static_cast<const uint8_t*>(mapped) + flagAt, kFlagBytes);
        dropped += (value[0] | value[1] | value[2] | value[3]) != 0;
        if (!fg)
            Sleep(5);
    }

    float got[3] {};
    const size_t centre = size_t(kOutH / 2) * kOutW + kOutW / 2;
    if (out == VK_FORMAT_R16G16B16A16_SFLOAT)
        for (int c = 0; c < 3; ++c)
            got[c] = HalfToFloat(static_cast<const uint16_t*>(mapped)[centre * 4 + c]);
    else
    {
        const uint32_t texel = static_cast<const uint32_t*>(mapped)[centre];
        const bool eight = out == VK_FORMAT_R8G8B8A8_UNORM;
        for (int c = 0; c < 3; ++c)
        {
            const int channel = out == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ? 2 - c : c;
            got[c] = eight ? float((texel >> (8 * channel)) & 255) / 255.f : float((texel >> (10 * channel)) & 1023) / 1023.f;
        }
    }
    bool same = true;
    for (int c = 0; c < 3; ++c)
        same = same && std::fabs(got[c] - want[c]) < .03f;
    printf("%s output %.3f %.3f %.3f, the game's colour %.3f %.3f %.3f\n", same ? "PASS" : "FAIL", got[0], got[1],
           got[2], want[0], want[1], want[2]);
    if (fg)
        printf("%s generated frames Streamline would drop: %d of %d\n", dropped ? "FAIL" : "PASS", dropped, frames);
    return same && (!fg || dropped == 0);
}
} // namespace

int main(int argc, char** argv)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    bool ok = false;
    if (argc < 2 || (strcmp(argv[1], "fg") && (strcmp(argv[1], "colour") || argc < 4)))
        printf("usage: ngx_vk_smoke fg [frames] | colour <in> <out> [frames]\n");
    else
        try
        {
            ok = Run(argc, argv);
        }
        catch (const std::exception& e)
        {
            printf("FAIL %s\n", e.what());
        }
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), ok ? 0 : 1); // OptiScaler's threads and hooks: no orderly unload
    return 1;
}
