#include "pch.h"
#include "OpenSrFeature_Vk.h"
#include "OpenSrFeature_Dx12.h"
#include "upscalers/VkMadeDevices.h"

#include <Config.h>
#include <Util.h>
#include <NVNGX_Parameter.h>
#include <nvsdk_ngx_vk.h>
#include <misc/IdentifyGpu.h>
#include <upscalers/opennr_rr/OpenNrRrFeature_Dx12.h>
#include <imgui/ImGuiNotify.hpp>

#include <detours/detours.h>
#include <psapi.h>

#include <cmath>
#include <format>
#include <mutex>
#include <unordered_map>

namespace
{
// For reports on a slow game: the game's device as OpenSR got it, and the queue family of the command buffers the
// game hands to Evaluate (its pools, followed from the device's creation on). Logged once each.
std::mutex s_poolMutex;
std::unordered_map<uint64_t, uint32_t> s_poolFamily, s_cbFamily;
PFN_vkCreateCommandPool o_CreateCommandPool = nullptr;
PFN_vkAllocateCommandBuffers o_AllocateCommandBuffers = nullptr;

// What the images of the game's device were created with. NGX names an image but not its usage; the runtime reads and
// stores an image in place only when that is known, and copies the others.
std::mutex s_imageMutex;
std::unordered_map<uint64_t, VkImageCreateInfo> s_images;
PFN_vkCreateImage o_CreateImage = nullptr;
PFN_vkDestroyImage o_DestroyImage = nullptr;

VkResult VKAPI_CALL hkCreateImage(VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* a, VkImage* image)
{
    const VkResult r = o_CreateImage(device, info, a, image);
    if (r != VK_SUCCESS || info == nullptr)
        return r;
    constexpr VkImageCreateFlags other = VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT |
                                         VK_IMAGE_CREATE_SPARSE_ALIASED_BIT | VK_IMAGE_CREATE_PROTECTED_BIT |
                                         VK_IMAGE_CREATE_SUBSAMPLED_BIT_EXT | VK_IMAGE_CREATE_DISJOINT_BIT;
    std::lock_guard lock(s_imageMutex);
    if (info->imageType == VK_IMAGE_TYPE_2D && info->samples == VK_SAMPLE_COUNT_1_BIT &&
        info->tiling == VK_IMAGE_TILING_OPTIMAL && !(info->flags & other) &&
        (info->usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT)))
    {
        VkImageCreateInfo& kept = s_images[(uint64_t) *image] = *info;
        kept.pNext = nullptr, kept.pQueueFamilyIndices = nullptr;
    }
    else
        s_images.erase((uint64_t) *image);
    return r;
}

void VKAPI_CALL hkDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* a)
{
    if (image != VK_NULL_HANDLE)
    {
        std::lock_guard lock(s_imageMutex);
        s_images.erase((uint64_t) image);
    }
    o_DestroyImage(device, image, a);
}

// 0: not seen being created, or not in the format, size or subresource NGX was given
uint32_t ImageUsage(const NVSDK_NGX_ImageViewInfo_VK& v)
{
    std::lock_guard lock(s_imageMutex);
    const auto it = s_images.find((uint64_t) v.Image);
    if (it == s_images.end())
        return 0;
    const VkImageCreateInfo& i = it->second;
    const uint32_t mip = v.SubresourceRange.baseMipLevel;
    const bool same = i.format == v.Format && mip < i.mipLevels && v.SubresourceRange.baseArrayLayer < i.arrayLayers &&
                      v.Width <= std::max(i.extent.width >> mip, 1u) && v.Height <= std::max(i.extent.height >> mip, 1u);
    return same ? i.usage : 0;
}

VkResult VKAPI_CALL hkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* info, const VkAllocationCallbacks* a,
                                       VkCommandPool* pool)
{
    const VkResult r = o_CreateCommandPool(device, info, a, pool);
    if (r == VK_SUCCESS && info != nullptr)
    {
        std::lock_guard lock(s_poolMutex);
        s_poolFamily[(uint64_t) *pool] = info->queueFamilyIndex;
    }
    return r;
}

VkResult VKAPI_CALL hkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* cbs)
{
    const VkResult r = o_AllocateCommandBuffers(device, info, cbs);
    if (r == VK_SUCCESS && info != nullptr)
    {
        std::lock_guard lock(s_poolMutex);
        if (auto it = s_poolFamily.find((uint64_t) info->commandPool); it != s_poolFamily.end() && s_cbFamily.size() < 65536)
            for (uint32_t i = 0; i < info->commandBufferCount; ++i)
                s_cbFamily[(uint64_t) cbs[i]] = it->second;
    }
    return r;
}

void FollowPools(VkDevice device)
{
    if (o_CreateCommandPool != nullptr)
        return;
    o_CreateCommandPool = (PFN_vkCreateCommandPool) vkGetDeviceProcAddr(device, "vkCreateCommandPool");
    o_AllocateCommandBuffers = (PFN_vkAllocateCommandBuffers) vkGetDeviceProcAddr(device, "vkAllocateCommandBuffers");
    if (o_CreateCommandPool == nullptr || o_AllocateCommandBuffers == nullptr)
        return;
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID&) o_CreateCommandPool, hkCreateCommandPool);
    DetourAttach(&(PVOID&) o_AllocateCommandBuffers, hkAllocateCommandBuffers);
    if (DetourTransactionCommit() != NO_ERROR)
        LOG_WARN("OpenSR Vulkan: the command pools cannot be followed");
}

void FollowImages(VkDevice device)
{
    if (o_CreateImage != nullptr)
        return;
    o_CreateImage = (PFN_vkCreateImage) vkGetDeviceProcAddr(device, "vkCreateImage");
    o_DestroyImage = (PFN_vkDestroyImage) vkGetDeviceProcAddr(device, "vkDestroyImage");
    if (o_CreateImage == nullptr || o_DestroyImage == nullptr)
        return;
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID&) o_CreateImage, hkCreateImage);
    DetourAttach(&(PVOID&) o_DestroyImage, hkDestroyImage);
    if (DetourTransactionCommit() != NO_ERROR)
        LOG_WARN("OpenSR Vulkan: the game's images cannot be followed, they are copied");
}

std::string FamilyFlags(VkQueueFlags f)
{
    std::string s;
    for (auto [bit, name] : { std::pair { VK_QUEUE_GRAPHICS_BIT, "graphics" }, { VK_QUEUE_COMPUTE_BIT, "compute" },
                              { VK_QUEUE_TRANSFER_BIT, "transfer" } })
        if (f & bit)
            s += std::string(s.empty() ? "" : "+") + name;
    return s;
}

std::vector<VkQueueFamilyProperties> Families(VkPhysicalDevice physicalDevice)
{
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &n, nullptr);
    std::vector<VkQueueFamilyProperties> f(n);
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &n, f.data());
    return f;
}

void LogGameDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* in)
{
    const auto families = Families(physicalDevice);
    std::string queues;
    for (uint32_t i = 0; i < in->queueCreateInfoCount; ++i)
    {
        const auto& q = in->pQueueCreateInfos[i];
        std::string prio;
        for (uint32_t j = 0; j < q.queueCount && q.pQueuePriorities != nullptr; ++j)
            prio += std::format("{}{:.2f}", j ? "/" : "", q.pQueuePriorities[j]);
        int global = -1;
        for (auto* p = static_cast<const VkBaseInStructure*>(q.pNext); p != nullptr; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR)
                global = (int) reinterpret_cast<const VkDeviceQueueGlobalPriorityCreateInfoKHR*>(p)->globalPriority;
        queues += std::format("{}family {} ({}) x{} priority {}{}{}", i ? "; " : "", q.queueFamilyIndex,
                              q.queueFamilyIndex < families.size() ? FamilyFlags(families[q.queueFamilyIndex].queueFlags) : "?",
                              q.queueCount, prio, q.flags ? std::format(" flags {}", q.flags) : "",
                              global >= 0 ? std::format(" global priority {}", global) : "");
    }
    std::string chain, robust;
    if (in->pEnabledFeatures != nullptr && in->pEnabledFeatures->robustBufferAccess)
        robust += " robustBufferAccess";
    for (auto* p = static_cast<const VkBaseInStructure*>(in->pNext); p != nullptr; p = p->pNext)
    {
        chain += std::format("{}{}", chain.empty() ? "" : " ", (int) p->sType);
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 &&
            reinterpret_cast<const VkPhysicalDeviceFeatures2*>(p)->features.robustBufferAccess)
            robust += " robustBufferAccess";
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT)
        {
            const auto* r = reinterpret_cast<const VkPhysicalDeviceRobustness2FeaturesEXT*>(p);
            robust += std::format(" robustness2 ({} {} {})", r->robustBufferAccess2, r->robustImageAccess2, r->nullDescriptor);
        }
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES &&
            reinterpret_cast<const VkPhysicalDeviceVulkan13Features*>(p)->robustImageAccess)
            robust += " robustImageAccess";
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT &&
            reinterpret_cast<const VkPhysicalDevicePipelineRobustnessFeaturesEXT*>(p)->pipelineRobustness)
            robust += " pipelineRobustness";
    }
    std::string exts;
    for (uint32_t i = 0; i < in->enabledExtensionCount; ++i)
        exts += std::format("{}{}", i ? " " : "", in->ppEnabledExtensionNames[i]);
    LOG_INFO("OpenSR Vulkan: the game's device: queues [{}]; robustness [{}]; chain sTypes [{}]; {} extensions [{}]", queues,
             robust.empty() ? "none" : robust.substr(1), chain, in->enabledExtensionCount, exts);
}

// the queue family of the game's command buffer, and the Vulkan layers loaded in the process (a layer's DLL exports
// vkNegotiateLoaderLayerInterfaceVersion)
void LogGameFrame(VkPhysicalDevice physicalDevice, VkCommandBuffer cb)
{
    std::string family = "unknown (its pool was made before the device was followed)";
    {
        std::lock_guard lock(s_poolMutex);
        if (auto it = s_cbFamily.find((uint64_t) cb); it != s_cbFamily.end())
        {
            const auto families = Families(physicalDevice);
            family = std::format("{} ({})", it->second, it->second < families.size() ? FamilyFlags(families[it->second].queueFlags) : "?");
        }
    }
    std::string layers;
    HMODULE mods[1024];
    DWORD bytes = 0;
    if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &bytes))
        for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < 1024; ++i)
            if (GetProcAddress(mods[i], "vkNegotiateLoaderLayerInterfaceVersion") != nullptr)
            {
                char name[MAX_PATH] = {};
                GetModuleFileNameA(mods[i], name, MAX_PATH);
                layers += std::string(layers.empty() ? "" : ", ") + name;
            }
    LOG_INFO("OpenSR Vulkan: the game's command buffer is of queue family {}; Vulkan layers loaded: [{}]", family,
             layers.empty() ? "none" : layers);
}
VkMadeDevices s_vkDevices;
constexpr const char* VkOff = "set Enabled=true under [OpenSR] and restart the game";

bool Luid(VkPhysicalDevice physicalDevice, LUID& luid)
{
    VkPhysicalDeviceIDProperties id { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
    VkPhysicalDeviceProperties2 props { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id };
    {
        ScopedSkipSpoofingGlobal skipSpoofing {};
        vkGetPhysicalDeviceProperties2(physicalDevice, &props);
    }
    if (!id.deviceLUIDValid)
        return false;
    memcpy(&luid, id.deviceLUID, sizeof(luid));
    return true;
}

void Refused(const std::string& why)
{
    s_vkDevices.Refuse(why);
    LOG_INFO("OpenSR Vulkan: not offered: {}", why);
}
} // namespace

namespace OpenSr
{
bool VkWanted()
{
    const auto& cfg = *Config::Instance();
    return cfg.OpenSrEnabled.value_or_default() ||
           (cfg.VulkanUpscaler.has_value() && cfg.VulkanUpscaler.value() == Upscaler::OpenSr);
}

bool VkSession()
{
    static const bool wanted = VkWanted();
    return wanted;
}

void ForgetVkDevice(VkDevice device) { s_vkDevices.Forget(device); }

bool PrepareVkDevice(VkPhysicalDevice physicalDevice, uint32_t instanceApiVersion, const VkDeviceCreateInfo* in,
                     VkDeviceCreateInfo* out, void** setup)
{
    *setup = nullptr;

    if (!VkSession())
    {
        Refused(VkOff);
        return false;
    }

    std::string why;
    LUID luid {};
    const OsrApi2* api = nullptr;

    if (!Luid(physicalDevice, luid))
        why = "the Vulkan device has no LUID";
    else if (GpuUsable(luid, &why) && (api = Api2()) == nullptr)
        why = "OpenSrRuntime.dll has no Vulkan host (ABI 2)";
    // the kernels are SPIR-V 1.6 with 1.2 / 1.3 features: the game's instance has to allow 1.3 ([OpenSR] Enabled raises it)
    else if (api != nullptr && instanceApiVersion != 0 && instanceApiVersion < VK_API_VERSION_1_3)
        why = std::format("the game's Vulkan instance is {}.{}, OpenSR needs 1.3 (set [OpenSR] Enabled=true and restart the game)",
                          VK_API_VERSION_MAJOR(instanceApiVersion), VK_API_VERSION_MINOR(instanceApiVersion));

    if (!why.empty())
    {
        Refused(why);
        return false;
    }

    int32_t rc;
    {
        ScopedSkipSpoofingGlobal skipSpoofing {};
        rc = api->PrepareVkDevice(physicalDevice, in, out, setup);
    }

    if (rc != OSR_OK)
    {
        *setup = nullptr;
        Refused(LastError());
        return false;
    }

    LOG_INFO("OpenSR Vulkan: the runtime's extensions, features and queue go into the game's device ({} extensions, {} "
             "queue families)",
             out->enabledExtensionCount, out->queueCreateInfoCount);
    LogGameDevice(physicalDevice, in);
    return true;
}

void FinishVkDevice(void* setup, VkPhysicalDevice physicalDevice, VkDevice device)
{
    const OsrApi2* api = Api2();
    if (setup == nullptr || api == nullptr)
        return;

    const int32_t rc = api->FinishVkDevice(setup, device);

    if (rc != OSR_OK || device == VK_NULL_HANDLE)
    {
        s_vkDevices.Refuse("vkCreateDevice refused the runtime's additions");
        return;
    }

    s_vkDevices.Add({ device, physicalDevice });
    LOG_INFO("OpenSR Vulkan: device {:p} made for the runtime", (void*) device);
    FollowPools(device);
    FollowImages(device);
}

bool VkUsable(VkDevice device, VkPhysicalDevice physicalDevice, std::string* why)
{
    std::string reason = s_vkDevices.Refusal(device, physicalDevice);
    // turning it on does not help without the runtime
    if (reason == VkOff && Api2() == nullptr && !Reason().empty())
        reason = Reason();
    if (reason.empty() && Api2() == nullptr)
        reason = "OpenSrRuntime.dll has no Vulkan host (ABI 2)";

    LUID luid {};
    if (reason.empty() && !Luid(physicalDevice, luid))
        reason = "the Vulkan device has no LUID";
    if (reason.empty() && !Usable(luid))
        reason = Reason();

    if (why != nullptr)
        *why = reason;
    return reason.empty();
}
} // namespace OpenSr

OpenSrFeatureVk::OpenSrFeatureVk(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters)
    : IFeature(InHandleId, InParameters), IFeature_Vk(InHandleId, InParameters)
{
    _moduleLoaded = OpenSr::Api2() != nullptr;
}

OpenSrFeatureVk::~OpenSrFeatureVk()
{
    if (State::Instance().isShuttingDown || _context == nullptr)
        return;

    // the host waits for the device before releasing a feature (NVSDK_NGX_VULKAN_ReleaseFeature, ChangeFeature)
    OpenSr::ClearInfoContext(_context);
    if (_oldContext != nullptr)
        OpenSr::Api2()->v1.Destroy(_oldContext);
    OpenSr::Api2()->v1.Destroy(_context);
    _context = nullptr;
}

bool OpenSrFeatureVk::InitInternal(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Parameter* InParameters)
{
    if (IsInited())
        return true;

    if (!ModuleLoaded() || Device == VK_NULL_HANDLE)
        return false;

    _initParameters = SetInitParameters(InParameters);

    if (!_initParameters)
        return false;

    if (std::string why; !OpenSr::VkUsable(Device, PhysicalDevice, &why))
    {
        LOG_ERROR("OpenSR Vulkan: not usable: {}", why);
        return false;
    }

    _maxRenderWidth = RenderWidth();
    _maxRenderHeight = RenderHeight();

    // display-size motion vectors would be cut to the render size the dual feature gives as the target
    if (!LowResMV() && DualFeatureSplit())
    {
        LOG_WARN("OpenSR: not used for this feature: display-size motion vectors with the DLSS-NR dual feature");
        return false;
    }

    // display-size motion vectors have to be the size of the output: no scaling then
    if (Config::Instance()->OutputScalingEnabled.value_or_default() && LowResMV())
        OpenSr::ScaledOutput(Config::Instance()->OutputScalingMultiplier.value_or_default(), RenderWidth(), RenderHeight(),
                             DisplayWidth(), DisplayHeight(), _targetWidth, _targetHeight);

    const int flags = (IsHdr() ? NVSDK_NGX_DLSS_Feature_Flags_IsHDR : 0) |
                      (LowResMV() ? NVSDK_NGX_DLSS_Feature_Flags_MVLowRes : 0);
    if (const auto why = OpenSr::Refusal(flags, _maxRenderWidth, _maxRenderHeight, TargetWidth(), TargetHeight());
        !why.empty())
    {
        LOG_WARN("OpenSR: not used for this feature: {}", why);
        return false;
    }

    const auto dlss = OpenSr::DlssPath();
    _preset = OpenSr::PresetFromConfig();

    OsrVkDevice vd { sizeof(vd), VK_API_VERSION_1_3, Instance, PhysicalDevice, Device };
    OsrCreateInfo info {};
    info.size = sizeof(info);
    info.preset = _preset;
    info.backend = OSR_BACKEND_VULKAN_HOST;
    info.vk_device = &vd;
    info.max_render_width = _maxRenderWidth;
    info.max_render_height = _maxRenderHeight;
    info.output_width = TargetWidth();
    info.output_height = TargetHeight();
    info.dlss_path = dlss.c_str();
    info.flags = (IsHdr() ? OSR_CREATE_HDR : 0) | (LowResMV() ? OSR_CREATE_MV_LOW_RES : 0) |
                 (DepthInverted() ? OSR_CREATE_DEPTH_INVERTED : 0) | (JitteredMV() ? OSR_CREATE_MV_JITTERED : 0) |
                 (OsrAutoExposure() ? OSR_CREATE_AUTO_EXPOSURE : 0);
    info.options = OSR_OPTION_VK_USAGE;

    // the runtime reads its L / M options from the process environment at Create, as on D3D12
    SetEnvironmentVariableA("OSR_RRL_FILTER", Config::Instance()->OpenSrHistoryFilter.value_or_default() ? "1" : "0");
    SetEnvironmentVariableA("OSR_RRL_FAST", Config::Instance()->OpenSrFast.value_or_default() ? "1" : "0");
    SetEnvironmentVariableA("OSR_RRL_TEX", Config::Instance()->OpenSrHistoryTexture.value_or_default() ? "1" : "0");

    int32_t rc;
    {
        ScopedSkipVulkanHooks skipVulkanHooks {};
        ScopedNoReShadeLayer noReShadeLayer {};
        ScopedCreatingD3DDevice creatingDevice {};
        ScopedSkipSpoofingGlobal skipSpoofing {};
        rc = OpenSr::Api2()->v1.Create(&info, &_context);

        if (rc != OSR_OK && OpenSr::FallToK(_preset))
        {
            info.preset = _preset = OSR_PRESET_K;
            rc = OpenSr::Api2()->v1.Create(&info, &_context);
        }

        // Output Scaling's target may not fit in memory: the display's size then
        if (rc != OSR_OK && TargetWidth() > DisplayWidth())
        {
            LOG_WARN("OpenSR Vulkan: Create at {}x{} rc={}: {}; made without Output Scaling", TargetWidth(), TargetHeight(),
                     rc, OpenSr::LastError());
            info.output_width = _targetWidth = DisplayWidth();
            info.output_height = _targetHeight = DisplayHeight();
            rc = OpenSr::Api2()->v1.Create(&info, &_context);

            // FSR in its place keeps the option
            if (rc == OSR_OK)
                Config::Instance()->OutputScalingEnabled.set_volatile_value(false);
        }
    }

    if (rc != OSR_OK || _context == nullptr)
    {
        const auto error = OpenSr::LastError();
        LOG_ERROR("OpenSR Vulkan: Create rc={}: {}", rc, error);
        // A preset the runtime does not build is the INI's choice, not a broken runtime
        if (!(rc == OSR_INVALID_ARGUMENT && _preset != OSR_PRESET_K))
            OpenSr::Block(std::format("Create failed ({})", error));
        _context = nullptr;
        return false;
    }

    _vkDevice = vd;
    _dlssPath = dlss;
    _createInfo = info;
    _createInfo.vk_device = &_vkDevice;
    _createInfo.dlss_path = _dlssPath.c_str();

    OpenSr::SetInfoContext(_context);
    LOG_INFO("OpenSR: created on the game's Vulkan device, preset {}, render {}x{} -> output {}x{} (display {}x{}), "
             "colour {}, depth {}, MV {} {}, exposure {}, weights from {}",
             _preset == OSR_PRESET_M ? "M" : _preset == OSR_PRESET_L ? "L" : "K", _maxRenderWidth, _maxRenderHeight,
             TargetWidth(), TargetHeight(), DisplayWidth(), DisplayHeight(), IsHdr() ? "HDR" : "LDR",
             DepthInverted() ? "reversed Z" : "standard Z", LowResMV() ? "render-size" : "display-size",
             JitteredMV() ? "jittered" : "not jittered", OsrAutoExposure() ? "auto" : "the game's texture",
             wstring_to_string(dlss));
    LOG_WARN("OpenSR on Vulkan is experimental: compare the GPU time with FSR");

    SetInit(true);
    return true;
}

// The game's AutoExposure flag or the INI's, as on D3D12
bool OpenSrFeatureVk::OsrAutoExposure() const
{
    const auto& cfg = *Config::Instance();
    return cfg.AutoExposure.has_value() ? cfg.AutoExposure.value()
                                        : (GetFeatureFlags() & NVSDK_NGX_DLSS_Feature_Flags_AutoExposure) != 0;
}

// As on D3D12
void OpenSrFeatureVk::Grow()
{
    OsrCreateInfo info = _createInfo;
    info.max_render_width = info.output_width;
    info.max_render_height = info.output_height;

    void* context = nullptr;
    int32_t rc;
    {
        ScopedSkipVulkanHooks skipVulkanHooks {};
        ScopedNoReShadeLayer noReShadeLayer {};
        ScopedCreatingD3DDevice creatingDevice {};
        ScopedSkipSpoofingGlobal skipSpoofing {};
        rc = OpenSr::Api2()->v1.Create(&info, &context);
    }

    if (rc != OSR_OK || context == nullptr)
    {
        LOG_WARN("OpenSR: render {}x{} past the {}x{} it was created with, and a larger context rc={}: {}", RenderWidth(),
                 RenderHeight(), _maxRenderWidth, _maxRenderHeight, rc, OpenSr::LastError());
        _cannotGrow = true;
        return;
    }

    LOG_INFO("OpenSR: render {}x{} past the {}x{} it was created with, takes up to {}x{} now", RenderWidth(), RenderHeight(),
             _maxRenderWidth, _maxRenderHeight, info.max_render_width, info.max_render_height);
    OpenSr::ClearInfoContext(_context);
    OpenSr::SetInfoContext(context);
    _oldContext = _context;
    _oldSince = GetTickCount64();
    _context = context;
    _maxRenderWidth = info.max_render_width;
    _maxRenderHeight = info.max_render_height;
}

void OpenSrFeatureVk::FallBack(const std::string& why)
{
    if (_fellBack)
        return;

    _fellBack = true;
    LOG_ERROR("OpenSR: {}; switching to FSR", why);
    ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "OpenSR stopped, the upscaler goes back to FSR (see the log)" });
    OpenSr::Block(why);

    State::Instance().RequestBackend(Handle()->Id, Upscaler::FFX);
}

bool OpenSrFeatureVk::EvaluateInternal(VkCommandBuffer InCmdBuffer, NVSDK_NGX_Parameter* InParameters)
{
    if (!IsInited() || _context == nullptr || _fellBack)
        return false;

    const OsrApi& api = OpenSr::Api2()->v1;

    if (_oldContext != nullptr && GetTickCount64() - _oldSince > 2000)
    {
        api.Destroy(_oldContext);
        _oldContext = nullptr;
    }

    if (_frameCount % 30 == 0)
    {
        OsrInfo info {};
        info.size = sizeof(info);

        if (api.GetInfo(_context, &info) == OSR_OK)
        {
            if (_frameCount % 600 == 0)
                LOG_INFO("OpenSR: {}, {} frames, GPU {:.2f} ms (avg {:.2f}: copies {:.2f}, input {:.2f}, network {:.2f}, "
                         "output {:.2f}), network {}x{}, Vulkan",
                         info.message, info.frames, info.gpu_ms_last, info.gpu_ms_average, info.gpu_ms_parts[0],
                         info.gpu_ms_parts[1], info.gpu_ms_parts[2], info.gpu_ms_parts[3], info.network_width,
                         info.network_height);

            if (info.state == OSR_STATE_FAILED)
            {
                const auto why = std::format("the runtime failed: {}", info.message);

                if (OpenNrRr::DropOutputScaling(this, why))
                    return true;

                FallBack(why);
                return false;
            }
        }
    }

    // NGX on Vulkan takes its inputs readable by shaders and the output in GENERAL; [OpenNR-RR] VkInputLayout=general
    // (the same NGX contract as OpenRR's) says the game keeps its inputs in GENERAL instead
    const uint32_t read = _stricmp(Config::Instance()->OpenNrRrVkInputLayout.value_or_default().c_str(), "general") == 0
                              ? VK_IMAGE_LAYOUT_GENERAL
                              : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    const auto texture = [&](const char* key, OsrVkImage& image, uint32_t layout)
    {
        OsrTexture t {};
        void* p = nullptr;
        if (InParameters->Get(key, &p) != NVSDK_NGX_Result_Success || p == nullptr)
            return t;
        const auto* resource = static_cast<NVSDK_NGX_Resource_VK*>(p);
        if (resource->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW || resource->Resource.ImageViewInfo.Image == VK_NULL_HANDLE)
            return t;
        const auto& v = resource->Resource.ImageViewInfo;
        image = { reinterpret_cast<uint64_t>(v.Image),
                  reinterpret_cast<uint64_t>(v.ImageView),
                  (uint32_t) v.Format,
                  v.Width,
                  v.Height,
                  ImageUsage(v),
                  v.SubresourceRange.baseMipLevel,
                  v.SubresourceRange.baseArrayLayer };
        t.resource = &image;
        t.state = layout;
        return t;
    };

    OsrFrame frame {};
    frame.size = sizeof(frame);
    frame.color = texture(NVSDK_NGX_Parameter_Color, _images[0], read);
    frame.depth = texture(NVSDK_NGX_Parameter_Depth, _images[1], read);
    frame.motion = texture(NVSDK_NGX_Parameter_MotionVectors, _images[2], read);
    if (!OsrAutoExposure())
        frame.exposure = texture(NVSDK_NGX_Parameter_ExposureTexture, _images[3], read);
    // Output may be OptiScaler's own image ahead of RCAS or output scaling, so it is written from its origin (as FSR).
    frame.output = texture(NVSDK_NGX_Parameter_Output, _images[4], VK_IMAGE_LAYOUT_GENERAL);

    // display-size motion vectors: K does not read depth (L and M always do)
    if (frame.color.resource == nullptr || (frame.depth.resource == nullptr && (LowResMV() || _preset != OSR_PRESET_K)) ||
        frame.motion.resource == nullptr || frame.output.resource == nullptr)
    {
        FallBack(std::format("the game gave no {}", frame.color.resource == nullptr    ? "colour"
                                                    : frame.motion.resource == nullptr ? "motion vectors"
                                                    : frame.depth.resource == nullptr  ? "depth"
                                                                                       : "output"));
        return false;
    }

    unsigned int width = 0;
    unsigned int height = 0;
    GetRenderResolution(InParameters, &width, &height);
    if (!_cannotGrow && PastCreateSize(InParameters, _maxRenderWidth, _maxRenderHeight, _createInfo.output_width,
                                       _createInfo.output_height, _images[0].width, _images[0].height))
        Grow();
    frame.render_width = std::min<uint32_t>(width, _maxRenderWidth);
    frame.render_height = std::min<uint32_t>(height, _maxRenderHeight);

    InParameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &frame.jitter_x);
    InParameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &frame.jitter_y);
    if (!std::isfinite(frame.jitter_x))
        frame.jitter_x = 0.0f;
    if (!std::isfinite(frame.jitter_y))
        frame.jitter_y = 0.0f;

    // A missing, non-finite or zero component counts as one, as NGX does; a negative one is the game's axis.
    if (InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_X, &frame.mv_scale_x) != NVSDK_NGX_Result_Success ||
        !std::isfinite(frame.mv_scale_x) || frame.mv_scale_x == 0.0f)
        frame.mv_scale_x = 1.0f;
    if (InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &frame.mv_scale_y) != NVSDK_NGX_Result_Success ||
        !std::isfinite(frame.mv_scale_y) || frame.mv_scale_y == 0.0f)
        frame.mv_scale_y = 1.0f;

    if (InParameters->Get(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, &frame.pre_exposure) != NVSDK_NGX_Result_Success ||
        !std::isfinite(frame.pre_exposure) || frame.pre_exposure <= 0.0f)
        frame.pre_exposure = 1.0f;
    if (InParameters->Get(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, &frame.exposure_scale) != NVSDK_NGX_Result_Success ||
        !std::isfinite(frame.exposure_scale) || frame.exposure_scale <= 0.0f)
        frame.exposure_scale = 1.0f;

    if (uint32_t reset = 0; InParameters->Get(NVSDK_NGX_Parameter_Reset, &reset) == NVSDK_NGX_Result_Success && reset == 1)
        frame.flags |= OSR_FRAME_RESET;

    const auto subrect = [InParameters](OsrTexture& t, const char* baseX, const char* baseY)
    {
        InParameters->Get(baseX, &t.x);
        InParameters->Get(baseY, &t.y);
    };
    subrect(frame.color, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y);
    subrect(frame.depth, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y);
    subrect(frame.motion, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y);

    if (const int32_t rc = api.Evaluate(_context, &frame, InCmdBuffer); rc != OSR_OK)
    {
        const auto why = std::format("Evaluate rc={}: {}", rc, OpenSr::LastError());

        if (OpenNrRr::DropOutputScaling(this, why))
            return true;

        FallBack(why);
        return false;
    }

    if (_frameCount == 0)
        LOG_INFO("OpenSR: first frame {}x{} -> {}x{}, VkFormat colour {} depth {} motion {} output {} exposure {}, "
                 "inputs {}, usage {:x} {:x} {:x} {:x} (0: not known, copied), pre-exposure {:.3f}, MV scale {:.1f} x {:.1f}",
                 frame.render_width, frame.render_height, TargetWidth(), TargetHeight(), _images[0].format,
                 frame.depth.resource != nullptr ? (int) _images[1].format : -1, _images[2].format, _images[4].format,
                 frame.exposure.resource != nullptr ? (int) _images[3].format : -1,
                 read == VK_IMAGE_LAYOUT_GENERAL ? "GENERAL" : "SHADER_READ_ONLY_OPTIMAL", _images[0].usage,
                 frame.depth.resource != nullptr ? _images[1].usage : 0, _images[2].usage, _images[4].usage, frame.pre_exposure,
                 frame.mv_scale_x, frame.mv_scale_y);
    if (_frameCount == 0)
        LogGameFrame(PhysicalDevice, InCmdBuffer);

    _hasColor = true;
    _hasDepth = frame.depth.resource != nullptr;
    _hasMV = true;
    _hasOutput = true;
    _hasExposure = frame.exposure.resource != nullptr;
    _frameCount++;
    return true;
}
