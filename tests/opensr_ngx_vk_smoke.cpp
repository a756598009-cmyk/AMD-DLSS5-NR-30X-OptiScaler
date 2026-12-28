// OpenSR through OptiScaler's NGX Vulkan entry points, as a Vulkan game asks for DLSS Super Resolution: vulkan-1.dll and
// OptiScaler.dll are loaded from this folder before the game's instance and device are made (so OptiScaler's
// vkCreateDevice hook gives the device OpenSR's setup), a SuperSampling feature is created with the kit's sizes and flags
// (HDR, render-size motion vectors, reversed Z) and evaluated on the OpenSR kit's raw frames in the game's command
// buffer. The output frames go to <out dir> as f%04d.rgba16f, for a byte compare with the D3D12 path on the same inputs
// (opensr_ngx_smoke, or OpenSR's osr_rt_validate).
//
//   opensr_ngx_vk_smoke.exe <kit dir> <rw> <rh> <ow> <oh> <frames> <jitter file> <out dir> [--d32] [--switch N]
//
// --d32: depth in a D32_SFLOAT image. --switch N: after the frames, N times FSR then OpenSR again on the same handle (the
// menu's pick, through the TestSwitch export of a test build of OptiScaler.dll), a few frames each; the process's
// private bytes, handles and the device-local memory in use after each round. --pair A B: the two upscalers of the
// switches (Upscaler numbers, default 7 14: FSR and OpenSR). --cycle N: after the frames, N times ReleaseFeature and
// CreateFeature1 on the same parameters (the upscaler the ini picks), a few frames each, the memory after each.
// --settle MS: wait before each reading (the features left behind by a switch go 2 s after it). --flush: an empty
// submit on the game's queue before each reading. --probe: after each round's reading, one more frame and a second
// reading. After the last round or cycle, a reading every second for 8 s: AMD's Windows Vulkan driver keeps the commit
// of freed memory for up to ~6 s after vkFreeMemory, so a reading right after a release can show memory already freed.
// --scaling W H: with the ini's [OutputScaling] and OptiScaler.pdb beside the DLL, the size OpenSR has to write; over the
// output size, Output Scaling is then switched off in the config with the feature running and OpenSR has to go on at the
// output size.
//
// --drs W H N, --create W H: as in opensr_ngx_smoke.
//
// The folder holds OptiScaler.dll, OptiScaler.ini ([OpenSR] Enabled=true), OpenSrRuntime.dll and opensr\ (kernels and
// an nvngx_dlss*.dll). Exit code 0 when the feature ran on OpenSR on the game's device and every check passed.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <psapi.h>
#include <vulkan/vulkan.h>

#include <nvsdk_ngx_vk.h>
#include <nvsdk_ngx_defs.h>
#include "opti_config.h"

#include "drs_sizes.h"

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

size_t count(const std::string& text, const char* needle)
{
    size_t n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1))
        ++n;
    return n;
}

struct Image
{
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    uint32_t width = 0, height = 0;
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
        b.subresourceRange = { i.aspect, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &b);
    }
    Image image(uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags usage, VkImageAspectFlags aspect)
    {
        Image i;
        i.width = w, i.height = h, i.aspect = aspect;
        VkImageCreateInfo ci { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = f;
        ci.extent = { w, h, 1 };
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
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
        vc.subresourceRange = { aspect, 0, 1, 0, 1 };
        vk(vkCreateImageView(device, &vc, nullptr, &i.view), "vkCreateImageView");
        i.ngx.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
        i.ngx.Resource.ImageViewInfo = { i.view, i.image, vc.subresourceRange, f, w, h };
        i.ngx.ReadWrite = (usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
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
using PFN_Switch = void (*)(int, unsigned int);
constexpr int kFFX = 7, kOpenSR = 14; // Upscaler::FFX, Upscaler::OpenSr (OptiTypes.h)
} // namespace

int main(int argc, char** argv)
{
    if (argc < 9)
    {
        fprintf(stderr, "usage: opensr_ngx_vk_smoke <kit dir> <rw> <rh> <ow> <oh> <frames> <jitter file> <out dir> [--d32] [--switch N]\n");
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
        const std::string kit = argv[1], outdir = argv[8];
        const uint32_t rw = atoi(argv[2]), rh = atoi(argv[3]), ow = atoi(argv[4]), oh = atoi(argv[5]);
        const int nf = atoi(argv[6]);
        uint32_t cw = rw, ch = rh;
        DrsSizes drs;
        Longest longest;
        bool d32 = false;
        int rounds = 0, cycles = 0, settle = 0, pairA = kFFX, pairB = kOpenSR;
        bool flush = false, probe = false;
        int loop = 0;
        uint32_t tw = 0, th = 0;
        for (int i = 9; i < argc; ++i)
        {
            if (!strcmp(argv[i], "--loop") && i + 1 < argc)
                loop = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--scaling") && i + 2 < argc)
                tw = atoi(argv[i + 1]), th = atoi(argv[i + 2]), i += 2;
            else if (!strcmp(argv[i], "--d32"))
                d32 = true;
            else if (!strcmp(argv[i], "--switch") && i + 1 < argc)
                rounds = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--cycle") && i + 1 < argc)
                cycles = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--drs") && i + 3 < argc)
                drs = { (uint32_t) atoi(argv[i + 1]), (uint32_t) atoi(argv[i + 2]), atoi(argv[i + 3]) }, i += 3;
            else if (!strcmp(argv[i], "--create") && i + 2 < argc)
                cw = atoi(argv[i + 1]), ch = atoi(argv[i + 2]), i += 2;
            else if (!strcmp(argv[i], "--flush"))
                flush = true;
            else if (!strcmp(argv[i], "--probe"))
                probe = true;
            else if (!strcmp(argv[i], "--settle") && i + 1 < argc)
                settle = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--pair") && i + 2 < argc)
                pairA = atoi(argv[i + 1]), pairB = atoi(argv[i + 2]), i += 2;
        }
        std::vector<float> jit;
        {
            std::ifstream jf(argv[7]);
            float a, b;
            while (jf >> a >> b)
                jit.push_back(a), jit.push_back(b);
        }
        if (int(jit.size()) < 2 * nf)
            throw std::runtime_error("jitter file has fewer frames");

        if (!LoadLibraryW(L"vulkan-1.dll"))
            throw std::runtime_error("vulkan-1.dll did not load");
        HMODULE opti = LoadLibraryW(L"OptiScaler.dll");
        if (!opti)
            throw std::runtime_error("OptiScaler.dll did not load");
        Sleep(1000);

        Game g;
        VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO };
        app.apiVersion = getenv("SMOKE_VK11") ? VK_API_VERSION_1_1 : VK_API_VERSION_1_3; // a 1.1 game: OptiScaler raises it
        app.pApplicationName = getenv("SMOKE_APP_NAME"); // driver profiles by name (A/B)
        app.pEngineName = getenv("SMOKE_ENGINE_NAME");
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
                g.physical = d, printf("GPU %s\n", p.deviceName);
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
        VkPhysicalDeviceVulkan12Features features12 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
        features12.timelineSemaphore = VK_TRUE;
        VkDeviceCreateInfo dci { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features12 };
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
        check(read_log().find("OpenSR Vulkan: device") != std::string::npos, "the game's device was made with OpenSR's setup");

        const VkImageUsageFlags rw_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        Image color = g.image(rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_usage, VK_IMAGE_ASPECT_COLOR_BIT);
        Image depth = d32 ? g.image(rw, rh, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                    VK_IMAGE_ASPECT_DEPTH_BIT)
                          : g.image(rw, rh, VK_FORMAT_R32_SFLOAT, rw_usage, VK_IMAGE_ASPECT_COLOR_BIT);
        Image motion = g.image(rw, rh, VK_FORMAT_R16G16_SFLOAT, rw_usage, VK_IMAGE_ASPECT_COLOR_BIT);
        Image exposure = g.image(1, 1, VK_FORMAT_R32_SFLOAT, rw_usage, VK_IMAGE_ASPECT_COLOR_BIT);
        Image output = g.image(ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_usage, VK_IMAGE_ASPECT_COLOR_BIT);
        VkDeviceMemory upMem = VK_NULL_HANDLE, rbMem = VK_NULL_HANDLE;
        void *upMap = nullptr, *rbMap = nullptr;
        const VkBuffer up = g.buffer(uint64_t(rw) * rh * 16 + 256, upMem, upMap);
        const VkBuffer rb = g.buffer(uint64_t(ow) * oh * 8, rbMem, rbMap);
        bool fresh = true;

        auto init = (PFN_Init) GetProcAddress(opti, "NVSDK_NGX_VULKAN_Init");
        auto capability = (PFN_GetCapability) GetProcAddress(opti, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
        auto create = (PFN_Create) GetProcAddress(opti, "NVSDK_NGX_VULKAN_CreateFeature1");
        auto evaluate = (PFN_Evaluate) GetProcAddress(opti, "NVSDK_NGX_VULKAN_EvaluateFeature");
        auto release = (PFN_Release) GetProcAddress(opti, "NVSDK_NGX_VULKAN_ReleaseFeature");
        auto shutdown = (PFN_Shutdown) GetProcAddress(opti, "NVSDK_NGX_VULKAN_Shutdown1");
        auto flip = (PFN_Switch) GetProcAddress(opti, "TestSwitch");
        if (!init || !capability || !create || !evaluate || !release || !shutdown)
            throw std::runtime_error("OptiScaler.dll lacks the NGX Vulkan exports");
        if (rounds && !flip)
            throw std::runtime_error("--switch needs a test build of OptiScaler.dll (TestSwitch export)");

        wchar_t here[MAX_PATH];
        GetCurrentDirectoryW(MAX_PATH, here);
        ngx(init(0x5e5e, here, g.instance, g.physical, g.device, NVSDK_NGX_Version_API), "NVSDK_NGX_VULKAN_Init");
        NVSDK_NGX_Parameter* p = nullptr;
        ngx(capability(&p), "GetCapabilityParameters");
        p->Set(NVSDK_NGX_Parameter_Width, cw);
        p->Set(NVSDK_NGX_Parameter_Height, ch);
        p->Set(NVSDK_NGX_Parameter_OutWidth, ow);
        p->Set(NVSDK_NGX_Parameter_OutHeight, oh);
        p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) NVSDK_NGX_PerfQuality_Value_MaxQuality);
        p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, int(NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                                                                  NVSDK_NGX_DLSS_Feature_Flags_DepthInverted));
        NVSDK_NGX_Handle* handle = nullptr;
        g.begin();
        ngx(create(g.device, g.cmd, NVSDK_NGX_Feature_SuperSampling, p, &handle), "CreateFeature1");
        g.submit();
        check(count(read_log(), "OpenSR: created on the game's Vulkan device") == 1, "the feature was created on OpenSR (Vulkan host)");

        const VkImageLayout READ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        auto upload = [&](const Image& i, const std::vector<uint8_t>& d, uint64_t off)
        {
            memcpy(static_cast<uint8_t*>(upMap) + off, d.data(), d.size());
            g.barrier(i, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : READ, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy r {};
            r.bufferOffset = off;
            r.imageSubresource = { i.aspect, 0, 0, 1 };
            r.imageExtent = { i.width, i.height, 1 };
            vkCmdCopyBufferToImage(g.cmd, up, i.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            g.barrier(i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, READ);
        };
        // one frame of the kit (f), evaluated; dump: the output written to <out dir>
        auto frame = [&](int f, bool reset, bool dump, bool load = true)
        {
            char name[32];
            snprintf(name, sizeof name, "%04d.raw", f);
            g.begin();
            if (load)
            {
                upload(color, read_file(kit + "/color/" + name), 0);
                upload(depth, read_file(kit + "/depth/" + name), uint64_t(rw) * rh * 8);
                upload(motion, read_file(kit + "/motion_vectors/" + name), uint64_t(rw) * rh * 12);
                upload(exposure, read_file(kit + "/exposure/" + name), uint64_t(rw) * rh * 16);
            }
            if (fresh)
                g.barrier(output, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            fresh = false;
            p->Set(NVSDK_NGX_Parameter_Color, (void*) &color.ngx);
            p->Set(NVSDK_NGX_Parameter_Depth, (void*) &depth.ngx);
            p->Set(NVSDK_NGX_Parameter_MotionVectors, (void*) &motion.ngx);
            p->Set(NVSDK_NGX_Parameter_ExposureTexture, (void*) &exposure.ngx);
            p->Set(NVSDK_NGX_Parameter_Output, (void*) &output.ngx);
            p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, jit[2 * f]);
            p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, jit[2 * f + 1]);
            p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
            p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
            p->Set(NVSDK_NGX_Parameter_Reset, reset ? 1 : 0);
            uint32_t sw = rw, sh = rh;
            drs.at(f, rw, rh, sw, sh);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, sw);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, sh);
            p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
            p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
            p->Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
            ngx(longest.time(f, dump && f > 0 && f >= drs.from, [&] { return evaluate(g.cmd, handle, p, nullptr); }), "EvaluateFeature");
            if (dump)
            {
                g.barrier(output, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                VkBufferImageCopy r {};
                r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                r.imageExtent = { ow, oh, 1 };
                vkCmdCopyImageToBuffer(g.cmd, output.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &r);
                g.barrier(output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
            }
            g.submit();
            if (dump)
            {
                snprintf(name, sizeof name, "/f%04d.rgba16f", f);
                std::ofstream o(outdir + name, std::ios::binary);
                o.write(static_cast<const char*>(rbMap), std::streamsize(uint64_t(ow) * oh * 8));
            }
        };
        auto memory = [&](const char* when)
        {
            if (flush)
                g.begin(), g.submit();
            PROCESS_MEMORY_COUNTERS_EX pm {};
            pm.cb = sizeof pm;
            GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm);
            DWORD handles = 0;
            GetProcessHandleCount(GetCurrentProcess(), &handles);
            VkPhysicalDeviceMemoryBudgetPropertiesEXT bp { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
            VkPhysicalDeviceMemoryProperties2 mp2 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &bp };
            vkGetPhysicalDeviceMemoryProperties2(g.physical, &mp2);
            double local = 0, system = 0;
            for (uint32_t h = 0; h < mp2.memoryProperties.memoryHeapCount; ++h)
                (mp2.memoryProperties.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? local : system) += double(bp.heapUsage[h]);
            double heaps = 0;
            HANDLE hs[256];
            const DWORD nh = GetProcessHeaps(256, hs);
            for (DWORD h = 0; h < nh && h < 256; ++h)
            {
                HEAP_SUMMARY sum { sizeof(HEAP_SUMMARY) };
                if (HeapSummary(hs[h], 0, &sum))
                    heaps += double(sum.cbCommitted);
            }
            printf("%s: private %.1f MB, handles %lu, device-local %.1f MB, working set %.1f MB, heaps %.1f MB, system heap %.1f MB\n",
                   when, pm.PrivateUsage / 1048576.0, handles, local / 1048576.0, pm.WorkingSetSize / 1048576.0, heaps / 1048576.0,
                   system / 1048576.0);
            fflush(stdout);
        };

        for (int f = 0; f < nf; ++f)
            frame(f, f == 0 || drs.starts(f), true);
        longest.print();
        const std::string log = read_log();
        check(log.find("OpenSR: first frame") != std::string::npos, "frames evaluated by OpenSR");
        check(log.find("OpenSR stopped") == std::string::npos && log.find("switching to FSR") == std::string::npos,
              "OpenSR did not fall back");
        if (loop) // the last frame's inputs again; OptiScaler logs the runtime's GPU time every 300 frames
        {
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < loop; ++i)
                frame(nf - 1, false, false, false);
            printf("%d frames more in %.1f s\n", loop, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
            memory("after them");
            const std::string after = read_log();
            const size_t at = after.rfind("OpenSR: ready on");
            if (at != std::string::npos)
                printf("%s\n", after.substr(at, after.find('\n', at) - at).c_str());
        }

        if (tw)
        {
            const auto size = [](uint32_t w, uint32_t h)
            { return " -> output " + std::to_string(w) + "x" + std::to_string(h) + " (display"; };
            memory("with Output Scaling");
            check(count(read_log(), size(tw, th).c_str()) == 1, "OpenSR was made to write the --scaling size");
            if (tw > ow)
            {
                SetOptiConfig(opti, L"OutputScalingEnabled", false);
                for (int i = 0; i < 60; ++i)
                    frame(nf - 1, false, false, false);
                check(count(read_log(), size(ow, oh).c_str()) == 1, "Output Scaling switched off: OpenSR made again at the output size");
            }
        }

        if (rounds)
        {
            memory("before the switches");
            const size_t made = count(log, "OpenSR: created on the game's Vulkan device");
            for (int r = 0; r < rounds; ++r)
            {
                flip(pairA, handle->Id);   // release, create, init: one evaluate each
                for (int f = 0; f < 6; ++f)
                    frame(f % nf, f == 3, false);
                flip(pairB, handle->Id);
                for (int f = 0; f < 6; ++f)
                    frame(f % nf, f == 3, false);
                char when[32];
                snprintf(when, sizeof when, "round %d", r + 1);
                Sleep(settle);
                memory(when);
                if (probe)
                {
                    frame(0, false, false);
                    memory((std::string(when) + " + 1 frame").c_str());
                }
            }
            const std::string after = read_log();
            check(count(after, "OpenSR: created on the game's Vulkan device") ==
                      made + size_t(rounds) * ((pairA == kOpenSR) + (pairB == kOpenSR)),
                  "OpenSR made again after every switch back");
            check(count(after, "init successful for") >= size_t(2 * rounds), "every switch initialised its upscaler");
            // the last frames on OpenSR again: written for a look; the features left behind go 2 s after a switch
            for (int f = 0; f < nf; ++f)
                frame(f, f == 0, true);
            for (int s = 1; s <= 8; ++s)
            {
                Sleep(1000);
                const std::string when = std::to_string(s) + " s after the last switch";
                memory(when.c_str());
            }
        }

        if (cycles)
        {
            memory("before the cycles");
            for (int r = 0; r < cycles; ++r)
            {
                vkDeviceWaitIdle(g.device);
                ngx(release(handle), "ReleaseFeature");
                handle = nullptr;
                g.begin();
                ngx(create(g.device, g.cmd, NVSDK_NGX_Feature_SuperSampling, p, &handle), "CreateFeature1");
                g.submit();
                for (int f = 0; f < 6; ++f)
                    frame(f % nf, f == 0, false);
                char when[32];
                snprintf(when, sizeof when, "cycle %d", r + 1);
                Sleep(settle);
                memory(when);
            }
            for (int s = 1; s <= 8; ++s)
            {
                Sleep(1000);
                const std::string when = std::to_string(s) + " s after the last cycle";
                memory(when.c_str());
            }
        }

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
