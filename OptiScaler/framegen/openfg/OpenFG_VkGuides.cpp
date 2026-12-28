#include "OpenFG_VkGuides.h"

#include "OpenFG_VkFfxNames.h"
#include "../../../external/FidelityFX-SDK-v2.4/Kits/FidelityFX/backend/vk/ffx_vk.h"
#include "../../../external/FidelityFX-SDK-v2.4/Kits/FidelityFX/framegeneration/fsr3/include/ffx_opticalflow.h"

#include <opti_vk_guides_spirv.h>

#include <cstring>
#include <string>
#include <vector>

namespace OpenFG
{

namespace
{

struct Image
{
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkImageCreateInfo info {};
};

struct Pass
{
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
};

// The bindings of the generated SPIR-V: t registers from 32, u from 64 (gen_ffx_opticalflow.ps1 -Spirv)
constexpr uint32_t T0 = 32, U0 = 64;

} // namespace

struct VkGuides::State
{
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    Image flowInput, flowSparse, flowScd, flowHeld, motion, depth;
    VkBuffer scdReadback = VK_NULL_HANDLE;
    VkDeviceMemory scdMemory = VK_NULL_HANDLE;
    void* scdMapped = nullptr;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    Pass copy, densify;
    FfxOpticalflowContext flow {};
    std::vector<unsigned char> scratch;
    bool flowCreated = false, failed = false, fresh = true, readbackPending = false, sceneCut = false;
    uint32_t frames = 0;
    std::string status = "not made";

    uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags flags) const
    {
        VkPhysicalDeviceMemoryProperties props {};
        vkGetPhysicalDeviceMemoryProperties(physicalDevice, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; i++)
            if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags)
                return i;
        return UINT32_MAX;
    }

    bool MakeImage(Image& out, VkFormat format, VkImageUsageFlags usage, uint32_t w = 0, uint32_t h = 0)
    {
        out.info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        out.info.imageType = VK_IMAGE_TYPE_2D;
        out.info.format = format;
        out.info.extent = { w ? w : width, h ? h : height, 1 };
        out.info.mipLevels = out.info.arrayLayers = 1;
        out.info.samples = VK_SAMPLE_COUNT_1_BIT;
        out.info.tiling = VK_IMAGE_TILING_OPTIMAL;
        out.info.usage = usage;
        out.info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(device, &out.info, nullptr, &out.image) != VK_SUCCESS)
            return false;
        VkMemoryRequirements req {};
        vkGetImageMemoryRequirements(device, out.image, &req);
        VkMemoryAllocateInfo alloc { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (alloc.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device, &alloc, nullptr, &out.memory) != VK_SUCCESS ||
            vkBindImageMemory(device, out.image, out.memory, 0) != VK_SUCCESS)
            return false;
        VkImageViewCreateInfo view { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = out.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        return vkCreateImageView(device, &view, nullptr, &out.view) == VK_SUCCESS;
    }

    void FreeImage(Image& i)
    {
        if (i.view)
            vkDestroyImageView(device, i.view, nullptr);
        if (i.image)
            vkDestroyImage(device, i.image, nullptr);
        if (i.memory)
            vkFreeMemory(device, i.memory, nullptr);
        i = {};
    }

    // bindings: sampled images from T0, storage images from U0
    bool MakePass(Pass& out, const uint8_t* code, size_t size, uint32_t sampled, uint32_t storage, uint32_t constants)
    {
        VkDescriptorSetLayoutBinding bindings[8] {};
        uint32_t n = 0;
        for (uint32_t i = 0; i < sampled; i++)
            bindings[n++] = { T0 + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
        for (uint32_t i = 0; i < storage; i++)
            bindings[n++] = { U0 + i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
        VkDescriptorSetLayoutCreateInfo setInfo { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        setInfo.bindingCount = n;
        setInfo.pBindings = bindings;
        if (vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &out.setLayout) != VK_SUCCESS)
            return false;
        VkPushConstantRange range { VK_SHADER_STAGE_COMPUTE_BIT, 0, constants * 4 };
        VkPipelineLayoutCreateInfo layoutInfo { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &out.setLayout;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &range;
        if (vkCreatePipelineLayout(device, &layoutInfo, nullptr, &out.layout) != VK_SUCCESS)
            return false;
        VkShaderModuleCreateInfo moduleInfo { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        moduleInfo.codeSize = size;
        moduleInfo.pCode = reinterpret_cast<const uint32_t*>(code);
        VkShaderModule module = VK_NULL_HANDLE;
        if (vkCreateShaderModule(device, &moduleInfo, nullptr, &module) != VK_SUCCESS)
            return false;
        VkComputePipelineCreateInfo info { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
        info.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                       module, "main" };
        info.layout = out.layout;
        const bool made =
            vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &out.pipeline) == VK_SUCCESS;
        vkDestroyShaderModule(device, module, nullptr);
        VkDescriptorSetAllocateInfo alloc { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        alloc.descriptorPool = pool;
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts = &out.setLayout;
        return made && vkAllocateDescriptorSets(device, &alloc, &out.set) == VK_SUCCESS;
    }

    void FreePass(Pass& p)
    {
        if (p.pipeline)
            vkDestroyPipeline(device, p.pipeline, nullptr);
        if (p.layout)
            vkDestroyPipelineLayout(device, p.layout, nullptr);
        if (p.setLayout)
            vkDestroyDescriptorSetLayout(device, p.setLayout, nullptr);
        p = {};
    }

    void Write(Pass& p, std::initializer_list<VkImageView> sampled, std::initializer_list<VkImageView> storage,
               VkImageLayout firstLayout)
    {
        VkDescriptorImageInfo infos[8] {};
        VkWriteDescriptorSet writes[8] {};
        uint32_t n = 0, i = 0;
        for (auto v : sampled)
        {
            infos[n] = { VK_NULL_HANDLE, v, n == 0 ? firstLayout : VK_IMAGE_LAYOUT_GENERAL };
            writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, p.set, T0 + i++, 0, 1,
                          VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &infos[n] };
            n++;
        }
        i = 0;
        for (auto v : storage)
        {
            infos[n] = { VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL };
            writes[n] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, p.set, U0 + i++, 0, 1,
                          VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &infos[n] };
            n++;
        }
        vkUpdateDescriptorSets(device, n, writes, 0, nullptr);
    }

    FfxApiResource Resource(const Image& i, const wchar_t* name)
    {
        return OptiFfxVkGetResourceVK((void*) i.image,
                                      OptiFfxVkGetImageResourceDescriptionVK(i.image, i.info, FFX_API_RESOURCE_USAGE_UAV),
                                      name, FFX_API_RESOURCE_STATE_COMMON);
    }
};

namespace
{

// Our images stay in GENERAL; every step waits for everything before it (a few passes a frame).
void Barrier(VkCommandBuffer cmd)
{
    VkMemoryBarrier b { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0,
                         nullptr, 0, nullptr);
}

} // namespace

VkGuides::VkGuides() : s(std::make_unique<State>()) {}
VkGuides::~VkGuides() { Destroy(); }

bool VkGuides::Create(VkPhysicalDevice physicalDevice, VkDevice device, PFN_vkGetDeviceProcAddr getDeviceProcAddr,
                      uint32_t width, uint32_t height)
{
    Destroy();
    s->physicalDevice = physicalDevice;
    s->device = device;
    s->width = width;
    s->height = height;

    const char* step = "FidelityFX Optical Flow";
    s->scratch.resize(OptiFfxVkGetScratchMemorySizeVK(physicalDevice, FFX_OPTICALFLOW_CONTEXT_COUNT));
    VkDeviceContext context { device, physicalDevice, getDeviceProcAddr };
    FfxOpticalflowContextDescription desc {};
    desc.resolution = { width, height };
    bool ok = OptiFfxVkGetInterfaceVK(&desc.backendInterface, OptiFfxVkGetDeviceVK(&context), s->scratch.data(),
                                      s->scratch.size(), FFX_OPTICALFLOW_CONTEXT_COUNT) == FFX_OK &&
              OptiFfxVkOpticalflowContextCreate(&s->flow, &desc) == FFX_OK;
    s->flowCreated = ok;
    FfxOpticalflowSharedResourceDescriptions shared {};
    ok = ok && OptiFfxVkOpticalflowGetSharedResourceDescriptions(&s->flow, &shared) == FFX_OK;

    const auto storage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (ok)
    {
        step = "images";
        const auto& v = shared.opticalFlowVector.resourceDescription;
        const auto& c = shared.opticalFlowSCD.resourceDescription;
        ok = s->MakeImage(s->flowInput, VK_FORMAT_R8G8B8A8_UNORM, storage) &&
             s->MakeImage(s->flowSparse, VK_FORMAT_R16G16_SINT, storage, v.width, v.height) &&
             s->MakeImage(s->flowScd, VK_FORMAT_R32_UINT, storage, c.width, c.height ? c.height : 1) &&
             s->MakeImage(s->flowHeld, VK_FORMAT_R32_UINT, storage) &&
             s->MakeImage(s->motion, VK_FORMAT_R16G16_SFLOAT, storage) &&
             s->MakeImage(s->depth, VK_FORMAT_R32_SFLOAT, storage);
    }
    if (ok)
    {
        step = "scene change readback";
        VkBufferCreateInfo info { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        info.size = 256;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        ok = vkCreateBuffer(device, &info, nullptr, &s->scdReadback) == VK_SUCCESS;
        VkMemoryRequirements req {};
        if (ok)
            vkGetBufferMemoryRequirements(device, s->scdReadback, &req);
        VkMemoryAllocateInfo alloc { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = s->MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        ok = ok && alloc.memoryTypeIndex != UINT32_MAX &&
             vkAllocateMemory(device, &alloc, nullptr, &s->scdMemory) == VK_SUCCESS &&
             vkBindBufferMemory(device, s->scdReadback, s->scdMemory, 0) == VK_SUCCESS &&
             vkMapMemory(device, s->scdMemory, 0, VK_WHOLE_SIZE, 0, &s->scdMapped) == VK_SUCCESS;
    }
    if (ok)
    {
        step = "guide shaders";
        VkDescriptorPoolSize sizes[] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4 },
                                         { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 } };
        VkDescriptorPoolCreateInfo poolInfo { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        poolInfo.maxSets = 2;
        poolInfo.poolSizeCount = 2;
        poolInfo.pPoolSizes = sizes;
        ok = vkCreateDescriptorPool(device, &poolInfo, nullptr, &s->pool) == VK_SUCCESS &&
             s->MakePass(s->copy, g_optiVk_copy, sizeof(g_optiVk_copy), 1, 1, 2) &&
             s->MakePass(s->densify, g_optiVk_densify, sizeof(g_optiVk_densify), 3, 2, 4);
    }
    if (ok)
        s->Write(s->densify, { s->flowSparse.view, s->depth.view, s->flowScd.view },
                 { s->motion.view, s->flowHeld.view }, VK_IMAGE_LAYOUT_GENERAL);
    if (!ok)
    {
        Destroy();
        s->failed = true;
        s->status = std::string("Vulkan guides: ") + step + " failed";
        return false;
    }
    s->status = "Vulkan guides: Optical Flow warming up";
    return true;
}

void VkGuides::Destroy()
{
    if (!s->device)
        return;
    if (s->flowCreated)
        OptiFfxVkOpticalflowContextDestroy(&s->flow);
    s->flowCreated = false;
    for (Image* i : { &s->flowInput, &s->flowSparse, &s->flowScd, &s->flowHeld, &s->motion, &s->depth })
        s->FreeImage(*i);
    s->FreePass(s->copy);
    s->FreePass(s->densify);
    if (s->pool)
        vkDestroyDescriptorPool(s->device, s->pool, nullptr);
    if (s->scdReadback)
        vkDestroyBuffer(s->device, s->scdReadback, nullptr);
    if (s->scdMemory)
        vkFreeMemory(s->device, s->scdMemory, nullptr);
    s = std::make_unique<State>();
}

bool VkGuides::Record(VkCommandBuffer cmd, VkImageView color, VkImageLayout layout)
{
    if (s->failed || !s->device)
        return false;

    // the score the previous frame's copy brought back (ReadSceneCut)
    s->sceneCut = false;
    if (s->readbackPending)
    {
        float score = 0;
        std::memcpy(&score, s->scdMapped, sizeof(score));
        s->sceneCut = score == score && score > .45f;
        s->readbackPending = false;
    }

    if (s->fresh)
    {
        VkImageMemoryBarrier b[6] {};
        uint32_t n = 0;
        for (Image* i : { &s->flowInput, &s->flowSparse, &s->flowScd, &s->flowHeld, &s->motion, &s->depth })
        {
            b[n].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b[n].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b[n].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b[n].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b[n].srcQueueFamilyIndex = b[n].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b[n].image = i->image;
            b[n].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            n++;
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                             0, nullptr, n, b);
        s->fresh = false;
    }

    Barrier(cmd);
    // As on D3D12: motion cleared to zero and depth to 0.5 every frame; Optical Flow's scene change history cleared
    // before each dispatch (only the frame it detects one on goes without vectors, densify holds the motion there).
    const VkImageSubresourceRange range { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkClearColorValue zero {}, half {};
    half.float32[0] = .5f;
    vkCmdClearColorImage(cmd, s->motion.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    vkCmdClearColorImage(cmd, s->depth.image, VK_IMAGE_LAYOUT_GENERAL, &half, 1, &range);
    vkCmdClearColorImage(cmd, s->flowScd.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);

    s->Write(s->copy, { color }, { s->flowInput.view }, layout);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->copy.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->copy.layout, 0, 1, &s->copy.set, 0, nullptr);
    const uint32_t size[] = { s->width, s->height };
    vkCmdPushConstants(cmd, s->copy.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(size), size);
    vkCmdDispatch(cmd, (s->width + 7) / 8, (s->height + 7) / 8, 1);
    Barrier(cmd);

    FfxOpticalflowDispatchDescription dispatch {};
    dispatch.commandList = OptiFfxVkGetCommandListVK(cmd);
    dispatch.color = s->Resource(s->flowInput, L"OptiScaler flow input");
    dispatch.opticalFlowVector = s->Resource(s->flowSparse, L"OptiScaler flow vectors");
    dispatch.opticalFlowSCD = s->Resource(s->flowScd, L"OptiScaler scene change");
    dispatch.reset = s->frames == 0;
    dispatch.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    dispatch.minMaxLuminance = { 0.f, 1.f };
    if (OptiFfxVkOpticalflowContextDispatch(&s->flow, &dispatch) != FFX_OK)
    {
        s->failed = true;
        s->status = "Vulkan guides: Optical Flow dispatch failed";
        return false;
    }
    const bool valid = s->frames++ >= 6;
    Barrier(cmd);
    if (valid)
    {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->densify.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->densify.layout, 0, 1, &s->densify.set, 0,
                                nullptr);
        // hold: the held motion exists from the second valid frame on
        const uint32_t constants[] = { s->width, s->height, 0u, s->frames > 7 ? 1u : 0u };
        vkCmdPushConstants(cmd, s->densify.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), constants);
        vkCmdDispatch(cmd, (s->width + 7) / 8, (s->height + 7) / 8, 1);
        Barrier(cmd);

        VkBufferImageCopy copy {};
        copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        copy.imageExtent = { 3, 1, 1 };
        vkCmdCopyImageToBuffer(cmd, s->flowScd.image, VK_IMAGE_LAYOUT_GENERAL, s->scdReadback, 1, &copy);
        VkMemoryBarrier host { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr,
                             0, nullptr);
        s->readbackPending = true;
    }
    s->status = valid ? "Vulkan guides: FidelityFX Optical Flow" : "Vulkan guides: Optical Flow warming up";
    return valid;
}

bool VkGuides::SceneCut() const { return s->sceneCut; }
bool VkGuides::Failed() const { return s->failed; }
const char* VkGuides::Status() const { return s->status.c_str(); }
VkImage VkGuides::Motion() const { return s->motion.image; }
VkImage VkGuides::Depth() const { return s->depth.image; }
VkImageView VkGuides::MotionView() const { return s->motion.view; }
VkImageView VkGuides::DepthView() const { return s->depth.view; }

} // namespace OpenFG
