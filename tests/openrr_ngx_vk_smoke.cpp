// OpenRR through OptiScaler's NGX Vulkan entry points, as a Vulkan game asks for Ray Reconstruction: vulkan-1.dll and
// OptiScaler.dll are loaded from this folder before the game's instance and device are made (so OptiScaler's
// vkCreateDevice hook, with its FFX extensions and feature structures, prepares the device for OpenRR), a DLSS-D feature
// is created with a scene's sizes and evaluated on its guides (OpenNR-Denoiser scenes_out, sequence.json) in the game's
// command buffer. The outputs go to <out dir> as f%04d.rgba16f, for a byte compare with opennr_rr_validate_vk.
//
//   openrr_ngx_vk_smoke.exe <scene dir> <frames> <out dir> [v12|game] [scaling]
//   openrr_ngx_vk_smoke.exe <scene dir> <frames> <out dir> [v12|game] drs <WxH> [create]
//   openrr_ngx_vk_smoke.exe <scene dir> <frames> <out dir> [v12|game] memory <count>
//
// v12: the game's features in one VkPhysicalDeviceVulkan12Features (timeline semaphores); game (default): Features2,
// Vulkan11, Vulkan12 and Vulkan13 features as an id Tech game passes them.
// scaling: with the ini's [OutputScaling] and OptiScaler.pdb beside the DLL, after the scene Output Scaling is switched
// off in the config with the feature running, as the menu does, and OpenRR has to go on at the scene's output size.
//
// drs: dynamic resolution from frame 8 on, drs_sizes.h; create: the feature is made with that small size. The frames from
// 8 on have to be those of a run without create.
//
// memory: that many allocations are refused in the first CreateFeature, as without memory (no_memory.h). All of them
// (1000000): the feature goes to another upscaler or fails, and 11 s later one made again is OpenRR's. One, with the
// ini's [OutputScaling] over the output size: OpenRR is made without it.
//
// The folder holds OptiScaler.dll, OptiScaler.ini, OpenNrRrRuntime.dll, opennr-rr\ and nvngx_dlssd.dll. Exit code 0 when
// the device was made for OpenRR, the feature ran on OpenRR and nothing fell back.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <vulkan/vulkan.h>

#include <nvsdk_ngx_vk.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssd.h>
#include <json.hpp>
#include "opti_config.h"
#include "drs_sizes.h"
#include "no_memory.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "dbghelp.lib")

namespace
{
void vk(VkResult r, const char* w)
{
    if (r != VK_SUCCESS)
        throw std::runtime_error(std::string(w) + " failed (VkResult " + std::to_string(int(r)) + ")");
}

void ngx(NVSDK_NGX_Result r, const char* w)
{
    if (NVSDK_NGX_FAILED(r))
    {
        char b[128];
        snprintf(b, sizeof b, "%s failed 0x%08x", w, (unsigned) r);
        throw std::runtime_error(b);
    }
}

std::vector<uint8_t> read_file(const std::string& p)
{
    std::ifstream f(p, std::ios::binary);
    if (!f)
        throw std::runtime_error("cannot open " + p);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), {});
}

std::string read_log()
{
    std::ifstream f("OptiScaler.log", std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

struct Image
{
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0, bpp = 0;
    NVSDK_NGX_Resource_VK ngx {};
};

struct Game
{
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory {};

    uint32_t type(uint32_t bits, VkMemoryPropertyFlags want) const
    {
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
            if ((bits >> i & 1) && (memory.memoryTypes[i].propertyFlags & want) == want)
                return i;
        throw std::runtime_error("no memory type");
    }
    void begin()
    {
        vk(vkResetCommandBuffer(cmd, 0), "vkResetCommandBuffer");
        VkCommandBufferBeginInfo bi { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vk(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
    }
    void submit()
    {
        vk(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
        VkSubmitInfo si { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vk(vkQueueSubmit(queue, 1, &si, fence), "vkQueueSubmit");
        vk(vkWaitForFences(device, 1, &fence, VK_TRUE, 30'000'000'000ull), "vkWaitForFences");
        vk(vkResetFences(device, 1, &fence), "vkResetFences");
    }
    void barrier(const Image& i, VkImageLayout from, VkImageLayout to)
    {
        VkImageMemoryBarrier b { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = i.image;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &b);
    }
    Image image(uint32_t w, uint32_t h, VkFormat f, uint32_t bpp)
    {
        Image i;
        i.width = w, i.height = h, i.bpp = bpp;
        VkImageCreateInfo ci { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = f;
        ci.extent = { w, h, 1 };
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        vk(vkCreateImage(device, &ci, nullptr, &i.image), "vkCreateImage");
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(device, i.image, &req);
        VkMemoryAllocateInfo ai { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        vk(vkAllocateMemory(device, &ai, nullptr, &i.memory), "vkAllocateMemory");
        vk(vkBindImageMemory(device, i.image, i.memory, 0), "vkBindImageMemory");
        VkImageViewCreateInfo vc { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vc.image = i.image;
        vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vc.format = f;
        vc.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vk(vkCreateImageView(device, &vc, nullptr, &i.view), "vkCreateImageView");
        i.ngx.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
        i.ngx.Resource.ImageViewInfo = { i.view, i.image, vc.subresourceRange, f, w, h };
        i.ngx.ReadWrite = false; // inputs as a game hands them to NGX; the output is set read-write below
        return i;
    }
    VkBuffer buffer(uint64_t size, VkDeviceMemory& mem, void*& map)
    {
        VkBuffer b = VK_NULL_HANDLE;
        VkBufferCreateInfo bi { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size = size;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        vk(vkCreateBuffer(device, &bi, nullptr, &b), "vkCreateBuffer");
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device, b, &req);
        VkMemoryAllocateInfo ai { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        vk(vkAllocateMemory(device, &ai, nullptr, &mem), "vkAllocateMemory");
        vk(vkBindBufferMemory(device, b, mem, 0), "vkBindBufferMemory");
        vk(vkMapMemory(device, mem, 0, VK_WHOLE_SIZE, 0, &map), "vkMapMemory");
        return b;
    }
};

using PFN_Init = NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice,
                                      NVSDK_NGX_Version);
using PFN_GetCapability = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
using PFN_Create = NVSDK_NGX_Result (*)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                        NVSDK_NGX_Handle**);
using PFN_Evaluate = NVSDK_NGX_Result (*)(VkCommandBuffer, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*,
                                          PFN_NVSDK_NGX_ProgressCallback);
using PFN_Release = NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*);
using PFN_Shutdown = NVSDK_NGX_Result (*)(VkDevice);
} // namespace

int main(int argc, char** argv)
{
    if (argc < 4)
    {
        fprintf(stderr, "usage: openrr_ngx_vk_smoke <scene dir> <frames> <out dir> [v12|game]\n");
        return 2;
    }

    int failures = 0;
    auto check = [&failures](bool ok, const std::string& what)
    {
        printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        fflush(stdout);
        if (!ok)
            ++failures;
    };

    try
    {
        const std::string scene = argv[1], outdir = argv[3];
        const int nf = atoi(argv[2]);
        const bool gameChain = argc < 5 || strcmp(argv[4], "v12") != 0;
        DrsSizes drs;
        if (argc > 6 && !strcmp(argv[5], "drs") && sscanf_s(argv[6], "%ux%u", &drs.w, &drs.h) == 2)
            drs.from = 8;
        const bool created = drs.w && argc > 7 && !strcmp(argv[7], "create");
        const auto seq = nlohmann::json::parse(read_file(scene + "/sequence.json"));
        const uint32_t rw = seq["render_size"][0], rh = seq["render_size"][1];
        const uint32_t ow = seq["output_size"][0], oh = seq["output_size"][1];
        if (int(seq["frames"].size()) < nf)
            throw std::runtime_error("the scene has fewer frames");

        if (!LoadLibraryW(L"vulkan-1.dll"))
            throw std::runtime_error("vulkan-1.dll did not load");
        HMODULE opti = LoadLibraryW(L"OptiScaler.dll");
        if (!opti)
            throw std::runtime_error("OptiScaler.dll did not load");
        Sleep(1000);

        Game g;
        VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO };
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ici { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
        ici.pApplicationInfo = &app;
        vk(vkCreateInstance(&ici, nullptr, &g.instance), "vkCreateInstance");
        uint32_t n = 0;
        vkEnumeratePhysicalDevices(g.instance, &n, nullptr);
        std::vector<VkPhysicalDevice> devs(n);
        vkEnumeratePhysicalDevices(g.instance, &n, devs.data());
        for (auto d : devs)
        {
            VkPhysicalDeviceProperties p;
            vkGetPhysicalDeviceProperties(d, &p);
            if (p.vendorID == 0x1002 && !g.physical)
                g.physical = d, printf("GPU %s, Vulkan %u.%u.%u\n", p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
                                       VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
        }
        if (!g.physical)
            throw std::runtime_error("no AMD Vulkan device");
        vkGetPhysicalDeviceMemoryProperties(g.physical, &g.memory);
        vkGetPhysicalDeviceQueueFamilyProperties(g.physical, &n, nullptr);
        std::vector<VkQueueFamilyProperties> families(n);
        vkGetPhysicalDeviceQueueFamilyProperties(g.physical, &n, families.data());
        while (g.family < n && !(families[g.family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            ++g.family;
        const float priority = 1.0f;
        VkDeviceQueueCreateInfo qci { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
        qci.queueFamilyIndex = g.family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &priority;
        VkPhysicalDeviceVulkan13Features features13 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
        features13.synchronization2 = VK_TRUE;
        features13.dynamicRendering = VK_TRUE;
        VkPhysicalDeviceVulkan12Features features12 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
        features12.timelineSemaphore = VK_TRUE;
        VkPhysicalDeviceVulkan11Features features11 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &features12 };
        features11.shaderDrawParameters = VK_TRUE;
        VkPhysicalDeviceFeatures2 features2 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &features11 };
        features2.features.samplerAnisotropy = VK_TRUE;
        if (gameChain)
        {
            features12.pNext = &features13;
            features12.bufferDeviceAddress = VK_TRUE;
            features12.descriptorIndexing = VK_TRUE;
        }
        VkDeviceCreateInfo dci { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, gameChain ? (void*) &features2 : (void*) &features12 };
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        vk(vkCreateDevice(g.physical, &dci, nullptr, &g.device), "vkCreateDevice");
        vkGetDeviceQueue(g.device, g.family, 0, &g.queue);
        VkCommandPoolCreateInfo pci { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = g.family;
        vk(vkCreateCommandPool(g.device, &pci, nullptr, &g.pool), "vkCreateCommandPool");
        VkCommandBufferAllocateInfo cai { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        cai.commandPool = g.pool;
        cai.commandBufferCount = 1;
        vk(vkAllocateCommandBuffers(g.device, &cai, &g.cmd), "vkAllocateCommandBuffers");
        VkFenceCreateInfo fci { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        vk(vkCreateFence(g.device, &fci, nullptr, &g.fence), "vkCreateFence");
        {
            const std::string log = read_log();
            check(log.find("OpenRR Vulkan: device") != std::string::npos, "the game's device was made with OpenRR's setup");
            if (const auto at = log.find("OpenRR Vulkan: not offered"); at != std::string::npos)
                printf("  %s\n", log.substr(at, log.find('\n', at) - at).c_str());
        }

        // the scene's guides: name, NGX key, format, bytes per texel
        struct Guide
        {
            const char* name;
            const char* key;
            VkFormat format;
            uint32_t bpp;
        };
        const Guide guides[] = {
            { "color", NVSDK_NGX_Parameter_Color, VK_FORMAT_R16G16B16A16_SFLOAT, 8 },
            { "diffuse_albedo", NVSDK_NGX_Parameter_DiffuseAlbedo, VK_FORMAT_R8G8B8A8_UNORM, 4 },
            { "specular_albedo", NVSDK_NGX_Parameter_SpecularAlbedo, VK_FORMAT_R8G8B8A8_UNORM, 4 },
            { "normals", NVSDK_NGX_Parameter_GBuffer_Normals, VK_FORMAT_R16G16B16A16_SFLOAT, 8 },
            { "roughness", NVSDK_NGX_Parameter_GBuffer_Roughness, VK_FORMAT_R16_SFLOAT, 2 },
            { "depth", NVSDK_NGX_Parameter_Depth, VK_FORMAT_R32_SFLOAT, 4 },
            { "motion_vectors", NVSDK_NGX_Parameter_MotionVectors, VK_FORMAT_R16G16_SFLOAT, 4 },
            { "specular_hit_distance", NVSDK_NGX_Parameter_DLSSD_SpecularHitDistance, VK_FORMAT_R16_SFLOAT, 2 },
        };
        std::vector<Image> images;
        for (const auto& gd : guides)
            images.push_back(g.image(rw, rh, gd.format, gd.bpp));
        Image exposure = g.image(1, 1, VK_FORMAT_R32_SFLOAT, 4);
        Image output = g.image(ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, 8);
        output.ngx.ReadWrite = true;
        VkDeviceMemory upMem = VK_NULL_HANDLE, rbMem = VK_NULL_HANDLE;
        void *upMap = nullptr, *rbMap = nullptr;
        const VkBuffer up = g.buffer(uint64_t(rw) * rh * 40 + 256, upMem, upMap);
        const VkBuffer rb = g.buffer(uint64_t(ow) * oh * 8, rbMem, rbMap);

        auto init = (PFN_Init) GetProcAddress(opti, "NVSDK_NGX_VULKAN_Init");
        auto capability = (PFN_GetCapability) GetProcAddress(opti, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
        auto create = (PFN_Create) GetProcAddress(opti, "NVSDK_NGX_VULKAN_CreateFeature1");
        auto evaluate = (PFN_Evaluate) GetProcAddress(opti, "NVSDK_NGX_VULKAN_EvaluateFeature");
        auto release = (PFN_Release) GetProcAddress(opti, "NVSDK_NGX_VULKAN_ReleaseFeature");
        auto shutdown = (PFN_Shutdown) GetProcAddress(opti, "NVSDK_NGX_VULKAN_Shutdown1");
        if (!init || !capability || !create || !evaluate || !release || !shutdown)
            throw std::runtime_error("OptiScaler.dll lacks the NGX Vulkan exports");

        wchar_t here[MAX_PATH];
        GetCurrentDirectoryW(MAX_PATH, here);
        ngx(init(0x5e5e, here, g.instance, g.physical, g.device, NVSDK_NGX_Version_API), "NVSDK_NGX_VULKAN_Init");
        NVSDK_NGX_Parameter* p = nullptr;
        ngx(capability(&p), "GetCapabilityParameters");
        p->Set(NVSDK_NGX_Parameter_Width, created ? drs.w : rw);
        p->Set(NVSDK_NGX_Parameter_Height, created ? drs.h : rh);
        p->Set(NVSDK_NGX_Parameter_OutWidth, ow);
        p->Set(NVSDK_NGX_Parameter_OutHeight, oh);
        p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) NVSDK_NGX_PerfQuality_Value_MaxQuality);
        p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, int(NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes));
        p->Set(NVSDK_NGX_Parameter_DLSS_Denoise_Mode, (int) NVSDK_NGX_DLSS_Denoise_Mode_DLUnified);
        p->Set(NVSDK_NGX_Parameter_DLSS_Roughness_Mode, (int) NVSDK_NGX_DLSS_Roughness_Mode_Unpacked);
        p->Set(NVSDK_NGX_Parameter_Use_HW_Depth, int(seq["create"]["hw_depth"]) ? (int) NVSDK_NGX_DLSS_Depth_Type_HW
                                                                                : (int) NVSDK_NGX_DLSS_Depth_Type_Linear);
        NVSDK_NGX_Handle* handle = nullptr;
        const int memory = argc > 6 && !strcmp(argv[5], "memory") ? atoi(argv[6]) : 0;
        if (memory > 0)
            NoMemory::Refuse(memory);
        g.begin();
        const auto first = create(g.device, g.cmd, NVSDK_NGX_Feature_RayReconstruction, p, &handle);
        g.submit();
        if (memory > 0)
            NoMemory::Refuse(0), printf("CreateFeature1: %08x, %d allocations refused\n", (unsigned) first, NoMemory::refused);
        if (memory <= 1)
            ngx(first, "CreateFeature1");
        else
        {
            Sleep(11000);
            vkDeviceWaitIdle(g.device);
            if (NVSDK_NGX_SUCCEED(first))
                ngx(release(handle), "ReleaseFeature");
            g.begin();
            ngx(create(g.device, g.cmd, NVSDK_NGX_Feature_RayReconstruction, p, &handle), "CreateFeature1 with memory");
            g.submit();
        }
        check(read_log().find("OpenRR: created on the game's Vulkan device") != std::string::npos,
              "the Ray Reconstruction feature was created on OpenRR (Vulkan host)");

        const VkImageLayout READ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        bool fresh = true;
        float w2v[16], v2c[16];
        auto upload = [&](const Image& i, const std::vector<uint8_t>& d, uint64_t& off)
        {
            if (d.size() != uint64_t(i.width) * i.height * i.bpp)
                throw std::runtime_error("a guide has the wrong size");
            memcpy(static_cast<uint8_t*>(upMap) + off, d.data(), d.size());
            g.barrier(i, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : READ, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy r {};
            r.bufferOffset = off;
            r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            r.imageExtent = { i.width, i.height, 1 };
            vkCmdCopyBufferToImage(g.cmd, up, i.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            g.barrier(i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, READ);
            off += (d.size() + 255) & ~uint64_t(255);
        };
        // one frame of the scene, evaluated; dump: the output written to <out dir>
        auto frame = [&](int f, bool dump)
        {
            const auto& fr = seq["frames"][f];
            char name[32];
            snprintf(name, sizeof name, "%04d.raw", f);
            g.begin();
            uint64_t off = 0;
            for (size_t i = 0; i < std::size(guides); ++i)
                upload(images[i], read_file(scene + "/" + guides[i].name + "/" + name), off);
            upload(exposure, read_file(scene + "/exposure/0000.raw"), off);
            if (fresh)
                g.barrier(output, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            fresh = false;
            for (size_t i = 0; i < std::size(guides); ++i)
                p->Set(guides[i].key, (void*) &images[i].ngx);
            p->Set(NVSDK_NGX_Parameter_ExposureTexture, (void*) &exposure.ngx);
            p->Set(NVSDK_NGX_Parameter_Output, (void*) &output.ngx);
            p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, float(fr["jitter"][0]));
            p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, float(fr["jitter"][1]));
            p->Set(NVSDK_NGX_Parameter_MV_Scale_X, float(fr["mv_scale"][0]));
            p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, float(fr["mv_scale"][1]));
            p->Set(NVSDK_NGX_Parameter_Reset, drs.starts(f) ? 1 : int(fr["reset"]));
            uint32_t sw = rw, sh = rh;
            drs.at(f, rw, rh, sw, sh);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, sw);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, sh);
            p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, float(fr["pre_exposure"]));
            p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, float(fr["exposure_scale"]));
            p->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, float(fr["frame_time_ms"]));
            for (int k = 0; k < 16; ++k)
                w2v[k] = fr["world_to_view"][k], v2c[k] = fr["view_to_clip"][k];
            p->Set(NVSDK_NGX_Parameter_DLSS_WORLD_TO_VIEW_MATRIX, (void*) w2v);
            p->Set(NVSDK_NGX_Parameter_DLSS_VIEW_TO_CLIP_MATRIX, (void*) v2c);
            ngx(evaluate(g.cmd, handle, p, nullptr), "EvaluateFeature");
            if (!dump)
            {
                g.submit();
                return;
            }
            g.barrier(output, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy r {};
            r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            r.imageExtent = { ow, oh, 1 };
            vkCmdCopyImageToBuffer(g.cmd, output.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &r);
            g.barrier(output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
            g.submit();
            snprintf(name, sizeof name, "/f%04d.rgba16f", f);
            std::ofstream o(outdir + name, std::ios::binary);
            o.write(static_cast<const char*>(rbMap), std::streamsize(uint64_t(ow) * oh * 8));
        };
        // the network builds in the background and the frames show the scaled colour until then: the first frame again
        // until its output changes, which is the network's first frame, as in opennr_rr_validate_vk (the dither's frame
        // index then matches the RTX captures'); two minutes at most
        const size_t outBytes = size_t(ow) * oh * 8;
        std::vector<uint8_t> last(outBytes);
        bool ready = false;
        for (int i = 0; i < 600 && !ready; ++i)
        {
            frame(0, true);
            ready = i > 0 && memcmp(last.data(), rbMap, outBytes) != 0;
            memcpy(last.data(), rbMap, outBytes);
            if (!ready)
                Sleep(200);
        }
        check(ready, "the network was built");
        for (int f = 1; f < nf; ++f)
            frame(f, true);
        if (argc > 5 && !strcmp(argv[5], "scaling"))
        {
            SetOptiConfig(opti, L"OutputScalingEnabled", false);
            for (int i = 0; i < 60; ++i)
                frame(0, false), Sleep(20);
            const std::string size = " -> output " + std::to_string(ow) + "x" + std::to_string(oh);
            const std::string log = read_log();
            const auto first = log.find("OpenRR: created on the game's Vulkan device");
            const auto again = log.rfind("OpenRR: created on the game's Vulkan device");
            check(log.find(size, first) > log.find('\n', first), "Output Scaling: OpenRR was made for another size");
            check(again != first && log.find(size, again) < log.find('\n', again),
                  "switched off: OpenRR was made again for" + size.substr(3));
        }
        const std::string log = read_log();
        check(log.find("OpenRR: guides diffuse albedo true") != std::string::npos, "frames evaluated by OpenRR");
        check(memory > 1 || (log.find("OpenRR stopped") == std::string::npos && log.find("goes to FSR 2.2") == std::string::npos &&
                             log.find("did not initialise") == std::string::npos),
              "OpenRR did not fall back");
        if (memory == 1)
            check(log.find("made without Output Scaling") != std::string::npos, "OpenRR was made without Output Scaling");

        vkDeviceWaitIdle(g.device);
        ngx(release(handle), "ReleaseFeature");
        shutdown(g.device);
        printf("%s, %d frames\n", failures ? "failed" : "ok", nf);
        return failures;
    }
    catch (const std::exception& e)
    {
        fprintf(stderr, "error: %s\n", e.what());
        return 100 + failures;
    }
}
