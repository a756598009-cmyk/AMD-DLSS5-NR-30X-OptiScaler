#include "pch.h"

#include "Vulkan_Hooks.h"

#include <Util.h>
#include <Config.h>
#include <SysUtils.h>

#include <menu/menu_overlay_vk.h>
#include <menu/menu_common.h>
#include <proxies/KernelBase_Proxy.h>
#include <upscalers/IFeature_Vk.h>
#include <framegen/ffx/FSRFG_Vk.h>
#include <framegen/dlssg/DLSSG_Vk.h>
#include <framegen/reprojection/Reprojection_Vk.h>
#include <fsr4/FSR4DriverProviderVk.h>

#include <misc/FrameLimit.h>
#include <misc/DeferredRelease.h>
#include "Reflex_Hooks.h"

#include <spoofing/Vulkan_Spoofing.h>
#include <hudfix/Hudfix_Vk.h>

#include <vulkan/vulkan.h>

#include <unordered_map>
#include <shared_mutex>

#include <dlssnr/DlssNr_VkExtensions.h>
#include <dlssnr/amd/VulkanPresentExperimental.h>
#include <dlssnr/amd/AmdBridge.h>
#include <upscalers/opennr_rr/OpenNrRrFeature_Vk.h>
#include <framegen/openfg/OpenFG_Bridge.h>
#include <framegen/openfg/OpenFG_VkMulti.h>
#include <framegen/openfg/OpenFG_VkNative.h>

#include <detours/detours.h>
#include <misc/IdentifyGpu.h>

#include "Hook_Utils.h"

#include <low_latency/input/input_common.h>
#include <low_latency/input/input_reflex_vk.h>
#include <low_latency/input/input_antilag_vk.h>

#pragma intrinsic(_ReturnAddress)

// for menu rendering
static VkDevice _device = VK_NULL_HANDLE;
static VkInstance _instance = VK_NULL_HANDLE;
static VkPhysicalDevice _PD = VK_NULL_HANDLE;
static HWND _hwnd = nullptr;
static uint32_t _nrGraphicsFamily = UINT32_MAX;

static std::mutex _vkApiVersionMutex;
static std::unordered_map<VkInstance, uint32_t> _instanceApiVersions;
// what the driver was given, after the FG raise: OpenFG's kernels need a 1.3 instance in fact, not only asked for
static std::unordered_map<VkInstance, uint32_t> _instanceDriverApiVersions;
static std::unordered_map<VkPhysicalDevice, VkInstance> _physicalDeviceInstances;

static std::mutex _surfaceWindowsMutex;
static std::unordered_map<VkSurfaceKHR, HWND> _surfaceWindows;

static std::mutex _vkPresentMutex;

PFN_vkCreateDevice o_vkCreateDevice = nullptr;
PFN_vkCreateInstance o_vkCreateInstance = nullptr;
PFN_vkCreateWin32SurfaceKHR o_vkCreateWin32SurfaceKHR = nullptr;
static PFN_vkDestroyInstance o_vkDestroyInstance = nullptr;
PFN_vkQueuePresentKHR o_QueuePresentKHR = nullptr;
PFN_vkCreateSwapchainKHR o_CreateSwapchainKHR = nullptr;
static PFN_vkDestroySwapchainKHR o_DestroySwapchainKHR = nullptr;
static PFN_vkGetSwapchainImagesKHR o_GetSwapchainImagesKHR = nullptr;
static PFN_vkAcquireNextImageKHR o_AcquireNextImageKHR = nullptr;
static PFN_vkAcquireNextImage2KHR o_AcquireNextImage2KHR = nullptr;
static PFN_vkSetHdrMetadataEXT o_SetHdrMetadataEXT = nullptr;
static PFN_vkWaitForPresentKHR o_WaitForPresentKHR = nullptr;
static PFN_vkWaitForPresent2KHR o_WaitForPresent2KHR = nullptr;
static PFN_vkGetInstanceProcAddr o_vkGetInstanceProcAddr = nullptr;
static PFN_vkGetDeviceProcAddr o_vkGetDeviceProcAddr = nullptr;
static PFN_vkEnumeratePhysicalDevices o_vkEnumeratePhysicalDevices = nullptr;
static PFN_vkEnumeratePhysicalDeviceGroups o_vkEnumeratePhysicalDeviceGroups = nullptr;
static PFN_vkEnumeratePhysicalDeviceGroupsKHR o_vkEnumeratePhysicalDeviceGroupsKHR = nullptr;

// Those aren't hooked, just grabbed for use
static PFN_vkGetPhysicalDeviceFeatures2 o_vkGetPhysicalDeviceFeatures2 = nullptr;
PFN_vkCreateSemaphore VulkanHooks::o_vkCreateSemaphore = nullptr;
PFN_vkAntiLagUpdateAMD VulkanHooks::o_vkAntiLagUpdateAMD = nullptr;

// The device with VK_NV_low_latency2 enabled
static VkDevice _lowLatency2Device = VK_NULL_HANDLE;

// Set while the FG output handles a swapchain call
static thread_local bool _inFGCall = false;

struct ScopedFGCall
{
    ScopedFGCall() { _inFGCall = true; }
    ~ScopedFGCall() { _inFGCall = false; }
};

// A game asking for every queue lends its highest ones to the FG output (IFGFeature_Vk::PrepareDevice): it gets one of
// its own under those indices, the calls on such a queue are serialised as it may use them from different threads
static PFN_vkGetDeviceQueue o_GetDeviceQueue = nullptr;
static PFN_vkGetDeviceQueue2 o_GetDeviceQueue2 = nullptr;
static PFN_vkQueueSubmit o_QueueSubmit = nullptr;
static PFN_vkQueueSubmit2 o_QueueSubmit2 = nullptr;
static PFN_vkQueueSubmit2 o_QueueSubmit2KHR = nullptr;
static PFN_vkQueueBindSparse o_QueueBindSparse = nullptr;
static PFN_vkQueueWaitIdle o_QueueWaitIdle = nullptr;

static std::atomic<bool> _queuesShared { false };
static std::shared_mutex _sharedQueuesMutex;
// never erased: a lock may be held while another device is made
static std::unordered_map<VkQueue, std::unique_ptr<std::recursive_mutex>> _sharedQueues;

struct SharedQueueLock
{
    std::recursive_mutex* mutex = nullptr;

    explicit SharedQueueLock(VkQueue queue)
    {
        if (!_queuesShared.load(std::memory_order_acquire))
            return;

        {
            std::shared_lock lock(_sharedQueuesMutex);

            if (auto it = _sharedQueues.find(queue); it != _sharedQueues.end())
                mutex = it->second.get();
        }

        if (mutex != nullptr)
            mutex->lock();
    }

    ~SharedQueueLock()
    {
        if (mutex != nullptr)
            mutex->unlock();
    }
};

// FFX's and Streamline's swapchains call the driver through these hooks, those go straight to it.
// Streamline's DLSSG also presents the generated frames from its own thread.
static bool FromFGOutput(void* returnAddress)
{
    if (_inFGCall)
        return true;

    auto& state = State::Instance();
    return state.optiSlInterposer != nullptr && state.IsOptiStreamlineModule(Util::GetCallerModule(returnAddress));
}

// FG outputs present the real and the generated frames through this
static VkResult FGOutputQueuePresent(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    MenuCommon::FGOutputPresent();

    // OpenFG 3X+ in Vulkan: its extra generated frames go between FFX's generated and real presents
    if (OpenFG::VkMultiReady())
    {
        uint32_t extras = 0;
        const VkResult result = OpenFG::VkMultiPresent(queue, pPresentInfo, o_QueuePresentKHR, o_AcquireNextImageKHR,
                                                       o_GetSwapchainImagesKHR, extras);

        for (uint32_t i = 0; i < extras; i++)
            MenuCommon::FGOutputPresent();

        return result;
    }

    return o_QueuePresentKHR(queue, pPresentInfo);
}

// OptiScaler's Streamline calls the driver's swapchain functions directly. Overlays like RTSS hook the same ones on top
// of OptiScaler, through them its calls, also those from its own present thread, would look like the game's.
static PFN_vkVoidFunction StreamlineSwapchainFunction(const char* pName, void* returnAddress)
{
    auto func = VulkanHooks::OriginalSwapchainFunction(pName);

    if (func == nullptr || !State::Instance().IsOptiStreamlineModule(Util::GetCallerModule(returnAddress)))
        return nullptr;

    return func;
}

// VK_NV_low_latency2's sleep signals a timeline semaphore
static bool TimelineSemaphoresEnabled(const VkDeviceCreateInfo* pCreateInfo)
{
    for (auto next = (const VkBaseInStructure*) pCreateInfo->pNext; next != nullptr; next = next->pNext)
    {
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES &&
            ((const VkPhysicalDeviceVulkan12Features*) next)->timelineSemaphore)
        {
            return true;
        }

        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES &&
            ((const VkPhysicalDeviceTimelineSemaphoreFeatures*) next)->timelineSemaphore)
        {
            return true;
        }
    }

    return false;
}

// Forward declaration
static VkResult hkvkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo);
static VkResult hkvkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
                                       const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain);
static void hkvkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator);
static VkResult hkvkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount,
                                          VkImage* pSwapchainImages);
static VkResult hkvkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                                        VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex);
static VkResult hkvkAcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR* pAcquireInfo,
                                         uint32_t* pImageIndex);
static void hkvkSetHdrMetadataEXT(VkDevice device, uint32_t swapchainCount, const VkSwapchainKHR* pSwapchains,
                                  const VkHdrMetadataEXT* pMetadata);
static VkResult hkvkWaitForPresentKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t presentId, uint64_t timeout);
static VkResult hkvkWaitForPresent2KHR(VkDevice device, VkSwapchainKHR swapchain,
                                       const VkPresentWait2InfoKHR* pPresentWait2Info);

// Swapchain calls coming from dxvk/vkd3d-proton's DXGI based modules
// For those the menu is drawn on the DXGI swapchain instead
static bool IsDxgiBackedCaller(void* returnAddress)
{
    // dxvk and vkd3d-proton present from their own threads
    thread_local HMODULE lastModule = nullptr;
    thread_local bool lastResult = false;

    auto module = Util::GetCallerModule(returnAddress);

    if (module == nullptr || module == dllModule)
        return false;

    if (module == lastModule)
        return lastResult;

    auto name = Util::WhoIsTheCaller(returnAddress);
    to_lower_in_place(name);

    lastModule = module;
    lastResult = name == "dxgi.dll" || name == "d3d11.dll" || name == "d3d10core.dll" || name == "d3d12.dll" ||
                 name == "d3d12core.dll";

    LOG_DEBUG("Swapchain caller: {}, DXGI backed: {}", name, lastResult);

    return lastResult;
}

// The game's low latency calls go to the low latency inputs, nullptr for the other functions. dxvk and vkd3d-proton
// use them for the D3D games' own, those are the D3D inputs.
static PFN_vkVoidFunction LowLatencyInputHook(const char* pName, PFN_vkVoidFunction orgFunc, void* returnAddress)
{
    if (pName == nullptr || State::Instance().vulkanSkipHooks)
        return nullptr;

    // Also captured here in case the device was created before OptiScaler's hooks
    auto hook = [&]<typename PFN>(PFN& original, auto input) -> PFN_vkVoidFunction
    {
        if (IsDxgiBackedCaller(returnAddress))
            return nullptr;

        if (original == nullptr)
            original = (PFN) orgFunc;

        return (PFN_vkVoidFunction) input;
    };

    if (std::strcmp(pName, "vkSetLatencySleepModeNV") == 0)
        return hook(VulkanHooks::o_vkSetLatencySleepModeNV, &InputReflexVk::SetLatencySleepMode);

    if (std::strcmp(pName, "vkLatencySleepNV") == 0)
        return hook(VulkanHooks::o_vkLatencySleepNV, &InputReflexVk::LatencySleep);

    if (std::strcmp(pName, "vkSetLatencyMarkerNV") == 0)
        return hook(VulkanHooks::o_vkSetLatencyMarkerNV, &InputReflexVk::SetLatencyMarker);

    if (std::strcmp(pName, "vkGetLatencyTimingsNV") == 0)
        return hook(VulkanHooks::o_vkGetLatencyTimingsNV, &InputReflexVk::GetLatencyTimings);

    if (std::strcmp(pName, "vkQueueNotifyOutOfBandNV") == 0)
        return hook(VulkanHooks::o_vkQueueNotifyOutOfBandNV, &InputReflexVk::QueueNotifyOutOfBand);

    if (std::strcmp(pName, "vkAntiLagUpdateAMD") == 0)
        return hook(VulkanHooks::o_vkAntiLagUpdateAMD, &InputAntiLagVk::AntiLagUpdate);

    return nullptr;
}

static bool EnableRadvCooperativeMatrix2()
{
    using PFN_wine_set_unix_env = LONG(WINAPI*)(const char*, const char*);

    const auto getModuleHandleW = KernelBaseProxy::GetModuleHandleW_();
    const auto getProcAddress = KernelBaseProxy::GetProcAddress_();
    if (!getModuleHandleW || !getProcAddress)
        return false;

    const auto ntdll = getModuleHandleW(L"ntdll.dll");
    if (!ntdll)
        return false;

    const auto setUnixEnv = reinterpret_cast<PFN_wine_set_unix_env>(getProcAddress(ntdll, "__wine_set_unix_env"));
    return setUnixEnv && setUnixEnv("radv_cooperative_matrix2_nv", "true") >= 0;
}

static void HookDevice(VkDevice InDevice)
{
    if (o_CreateSwapchainKHR != nullptr || State::Instance().vulkanSkipHooks)
        return;

    LOG_FUNC();

    o_QueuePresentKHR = (PFN_vkQueuePresentKHR) (vkGetDeviceProcAddr(InDevice, "vkQueuePresentKHR"));
    o_CreateSwapchainKHR = (PFN_vkCreateSwapchainKHR) (vkGetDeviceProcAddr(InDevice, "vkCreateSwapchainKHR"));
    o_DestroySwapchainKHR = (PFN_vkDestroySwapchainKHR) (vkGetDeviceProcAddr(InDevice, "vkDestroySwapchainKHR"));
    o_GetSwapchainImagesKHR = (PFN_vkGetSwapchainImagesKHR) (vkGetDeviceProcAddr(InDevice, "vkGetSwapchainImagesKHR"));
    o_AcquireNextImageKHR = (PFN_vkAcquireNextImageKHR) (vkGetDeviceProcAddr(InDevice, "vkAcquireNextImageKHR"));
    o_AcquireNextImage2KHR = (PFN_vkAcquireNextImage2KHR) (vkGetDeviceProcAddr(InDevice, "vkAcquireNextImage2KHR"));
    o_SetHdrMetadataEXT = (PFN_vkSetHdrMetadataEXT) (vkGetDeviceProcAddr(InDevice, "vkSetHdrMetadataEXT"));
    o_WaitForPresentKHR = (PFN_vkWaitForPresentKHR) (vkGetDeviceProcAddr(InDevice, "vkWaitForPresentKHR"));
    o_WaitForPresent2KHR = (PFN_vkWaitForPresent2KHR) (vkGetDeviceProcAddr(InDevice, "vkWaitForPresent2KHR"));

    if (o_CreateSwapchainKHR)
    {
        LOG_DEBUG("Hooking VkDevice");

        // Hook
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());

        if (o_QueuePresentKHR != nullptr)
            DetourAttach(&(PVOID&) o_QueuePresentKHR, hkvkQueuePresentKHR);

        if (o_CreateSwapchainKHR != nullptr)
            DetourAttach(&(PVOID&) o_CreateSwapchainKHR, hkvkCreateSwapchainKHR);

        if (o_DestroySwapchainKHR != nullptr)
            DetourAttach(&(PVOID&) o_DestroySwapchainKHR, hkvkDestroySwapchainKHR);

        if (o_GetSwapchainImagesKHR != nullptr)
            DetourAttach(&(PVOID&) o_GetSwapchainImagesKHR, hkvkGetSwapchainImagesKHR);

        if (o_AcquireNextImageKHR != nullptr)
            DetourAttach(&(PVOID&) o_AcquireNextImageKHR, hkvkAcquireNextImageKHR);

        if (o_AcquireNextImage2KHR != nullptr)
            DetourAttach(&(PVOID&) o_AcquireNextImage2KHR, hkvkAcquireNextImage2KHR);

        if (o_SetHdrMetadataEXT != nullptr)
            DetourAttach(&(PVOID&) o_SetHdrMetadataEXT, hkvkSetHdrMetadataEXT);

        if (o_WaitForPresentKHR != nullptr)
            DetourAttach(&(PVOID&) o_WaitForPresentKHR, hkvkWaitForPresentKHR);

        if (o_WaitForPresent2KHR != nullptr)
            DetourAttach(&(PVOID&) o_WaitForPresent2KHR, hkvkWaitForPresent2KHR);

        auto detourResult = DetourTransactionCommit();
        if (detourResult != NO_ERROR)
        {
            LOG_ERROR("Failed to hook VkDevice, error code: {:X}", detourResult);
            o_QueuePresentKHR = nullptr;
            o_CreateSwapchainKHR = nullptr;
            o_DestroySwapchainKHR = nullptr;
            o_GetSwapchainImagesKHR = nullptr;
            o_AcquireNextImageKHR = nullptr;
            o_AcquireNextImage2KHR = nullptr;
            o_SetHdrMetadataEXT = nullptr;
            o_WaitForPresentKHR = nullptr;
            o_WaitForPresent2KHR = nullptr;
        }
    }
}

static bool GameQueueIndex(VkDevice device, uint32_t family, uint32_t& index)
{
    auto fg = State::Instance().currentVkFG;
    const uint32_t asked = index;

    if (_inFGCall || fg == nullptr || !fg->GameQueueIndex(device, family, index))
        return false;

    LOG_INFO("vkGetDeviceQueue family: {}, index: {} went to FG, the game gets its index {}", family, asked, index);
    return true;
}

static void hkvkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue* pQueue)
{
    GameQueueIndex(device, queueFamilyIndex, queueIndex);
    o_GetDeviceQueue(device, queueFamilyIndex, queueIndex, pQueue);
}

static void hkvkGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* pQueueInfo, VkQueue* pQueue)
{
    if (pQueueInfo != nullptr && pQueueInfo->flags == 0)
    {
        VkDeviceQueueInfo2 info = *pQueueInfo;

        if (GameQueueIndex(device, info.queueFamilyIndex, info.queueIndex))
        {
            o_GetDeviceQueue2(device, &info, pQueue);
            return;
        }
    }

    o_GetDeviceQueue2(device, pQueueInfo, pQueue);
}

static VkResult hkvkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence)
{
    SharedQueueLock lock(queue);
    return o_QueueSubmit(queue, submitCount, pSubmits, fence);
}

static VkResult hkvkQueueSubmit2(VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits, VkFence fence)
{
    SharedQueueLock lock(queue);
    return o_QueueSubmit2(queue, submitCount, pSubmits, fence);
}

static VkResult hkvkQueueSubmit2KHR(VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits, VkFence fence)
{
    SharedQueueLock lock(queue);
    return o_QueueSubmit2KHR(queue, submitCount, pSubmits, fence);
}

static VkResult hkvkQueueBindSparse(VkQueue queue, uint32_t bindInfoCount, const VkBindSparseInfo* pBindInfo,
                                    VkFence fence)
{
    SharedQueueLock lock(queue);
    return o_QueueBindSparse(queue, bindInfoCount, pBindInfo, fence);
}

static VkResult hkvkQueueWaitIdle(VkQueue queue)
{
    SharedQueueLock lock(queue);
    return o_QueueWaitIdle(queue);
}

// After the output got its queues: the driver's functions, whoever calls them (vulkan-1's exports lead there too)
static void ShareGameQueues(VkDevice device, IFGFeature_Vk* fg)
{
    const auto shared = fg->SharedGameQueues();

    if (shared.empty() || o_vkGetDeviceProcAddr == nullptr)
        return;

    {
        std::unique_lock lock(_sharedQueuesMutex);

        for (auto [family, index] : shared)
        {
            VkQueue queue = VK_NULL_HANDLE;
            vkGetDeviceQueue(device, family, index, &queue);

            if (queue != VK_NULL_HANDLE && !_sharedQueues.contains(queue))
                _sharedQueues.emplace(queue, std::make_unique<std::recursive_mutex>());

            LOG_INFO("Game queue family: {}, index: {} stands in for the ones FG took, its calls are serialised", family,
                     index);
        }
    }

    _queuesShared = true;

    if (o_GetDeviceQueue != nullptr)
        return;

    auto get = [&](const char* name) { return (PVOID) o_vkGetDeviceProcAddr(device, name); };

    o_GetDeviceQueue = (PFN_vkGetDeviceQueue) get("vkGetDeviceQueue");
    o_GetDeviceQueue2 = (PFN_vkGetDeviceQueue2) get("vkGetDeviceQueue2");
    o_QueueSubmit = (PFN_vkQueueSubmit) get("vkQueueSubmit");
    o_QueueSubmit2 = (PFN_vkQueueSubmit2) get("vkQueueSubmit2");
    o_QueueSubmit2KHR = (PFN_vkQueueSubmit2) get("vkQueueSubmit2KHR");
    o_QueueBindSparse = (PFN_vkQueueBindSparse) get("vkQueueBindSparse");
    o_QueueWaitIdle = (PFN_vkQueueWaitIdle) get("vkQueueWaitIdle");

    // one detour per function
    if (o_QueueSubmit2KHR == o_QueueSubmit2)
        o_QueueSubmit2KHR = nullptr;

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    auto attach = [](auto& original, auto hook)
    {
        if (original != nullptr)
            DetourAttach(&(PVOID&) original, hook);
    };

    attach(o_GetDeviceQueue, hkvkGetDeviceQueue);
    attach(o_GetDeviceQueue2, hkvkGetDeviceQueue2);
    attach(o_QueueSubmit, hkvkQueueSubmit);
    attach(o_QueueSubmit2, hkvkQueueSubmit2);
    attach(o_QueueSubmit2KHR, hkvkQueueSubmit2KHR);
    attach(o_QueueBindSparse, hkvkQueueBindSparse);
    attach(o_QueueWaitIdle, hkvkQueueWaitIdle);

    if (auto error = DetourTransactionCommit(); error != NO_ERROR)
    {
        LOG_ERROR("Can't hook the queue functions, error: {:X}", error);
        _queuesShared = false;
        o_GetDeviceQueue = nullptr;
        o_GetDeviceQueue2 = nullptr;
        o_QueueSubmit = nullptr;
        o_QueueSubmit2 = nullptr;
        o_QueueSubmit2KHR = nullptr;
        o_QueueBindSparse = nullptr;
        o_QueueWaitIdle = nullptr;
    }
}

// Created with the device as the output's queues have to be added to it
static IFGFeature_Vk* CreateFGFeature()
{
    auto& state = State::Instance();

    const bool supportedInput = state.activeFgInput == FGInput::DLSSG || state.activeFgInput == FGInput::Upscaler;

    if (state.currentVkFG != nullptr || !supportedInput)
        return state.currentVkFG;

    // OpenFG on the final image presents in a D3D12 window of its own; the game's swapchain stays the game's. The
    // native route ([FrameGen] OpenFGVulkanNative) takes it instead.
    if (state.openFgActive && Config::Instance()->OpenFGVulkanFinalImage.value_or_default() &&
        Config::Instance()->DlssNrPresent.value_or_default() && !OpenFG::VkNative())
        return nullptr;

    if (state.activeFgOutput == FGOutput::FSRFG)
    {
        // Driver provided ML FG works without amd_fidelityfx_vk.dll
        bool sdkLoaded = FfxApiProxy::InitFfxVk();
        bool driverLoaded = FSR4DriverProviderVk::InitFg();

        if (sdkLoaded || driverLoaded)
            state.currentVkFG = new FSRFG_Vk();
        else
            LOG_ERROR("Can't load amd_fidelityfx_vk.dll, FSR FG won't be available");
    }
    else if (state.activeFgOutput == FGOutput::DLSSG)
    {
        if (StreamlineProxy::InitWithVulkan())
            state.currentVkFG = new DLSSG_Vk();
        else
            LOG_ERROR("Can't init Streamline, DLSSG won't be available");
    }
    else if (state.activeFgOutput == FGOutput::Reprojection)
    {
        state.currentVkFG = new Reprojection_Vk();
    }

    return state.currentVkFG;
}

VALIDATE_HOOK(hkvkCreateWin32SurfaceKHR, PFN_vkCreateWin32SurfaceKHR)
static VkResult hkvkCreateWin32SurfaceKHR(VkInstance instance, const VkWin32SurfaceCreateInfoKHR* pCreateInfo,
                                          const VkAllocationCallbacks* pAllocator, VkSurfaceKHR* pSurface)
{
    if (VulkanHooks::existingSurface != VK_NULL_HANDLE)
    {
        *pSurface = VulkanHooks::existingSurface;
        return VK_SUCCESS;
    }

    LOG_FUNC();

    auto result = o_vkCreateWin32SurfaceKHR(instance, pCreateInfo, pAllocator, pSurface);

    auto procHwnd = Util::GetProcessWindow();
    LOG_DEBUG("procHwnd: {0:X}, swapchain hwnd: {1:X}", (UINT64) procHwnd, (UINT64) pCreateInfo->hwnd);

    if (result == VK_SUCCESS)
    {
        std::scoped_lock lock(_surfaceWindowsMutex);
        _surfaceWindows[*pSurface] = pCreateInfo->hwnd;
    }

    if (result == VK_SUCCESS && !State::Instance().vulkanSkipHooks)
    {
        _instance = instance;
        State::Instance().VulkanInstance = instance;
        LOG_DEBUG("_instance captured: {0:X}", (UINT64) _instance);

        if (!MenuOverlayVk::OnOtherWindow(pCreateInfo->hwnd))
        {
            MenuOverlayVk::DestroyVulkanObjects(false);

            _hwnd = pCreateInfo->hwnd;
            LOG_DEBUG("_hwnd captured: {0:X}", (UINT64) _hwnd);
        }
    }

    LOG_FUNC_RESULT(result);

    return result;
}

// A Vulkan instance or device created while both flags are set is OptiScaler's own, not the game's, and
// reaches the original function unchanged -- no DLSS-NR extensions, no AntiLag probe and no State capture.
// The flags are process-wide, so that is every create made inside both scopes:
//  - set together directly: mochizuki's NR runtime in PrepareSession (LmxxfBackend.cpp) and IdentifyGpu's
//    probe device.
//  - nested: with_dx12 and VkwDx12 set vulkanSkipHooks and then create a DXGI factory or D3D12 device
//    through the hooked CreateDXGIFactory* / D3D12CreateDevice, which set creatingD3DDevice; the menu's
//    getPrimaryGpu does the same through IdentifyGpu::checkGpuInfo while the GPU list is not cached yet.
//    Under Proton these are the instances and devices DXVK and vkd3d-proton create for them.
// A create made with only vulkanSkipHooks set still takes the full hook: hkD3D12CreateDevice leaves
// creatingD3DDevice unset for Intel adapters, and AntiLag 2's init sets only vulkanSkipHooks.
static bool IsForeignCreate() { return State::Instance().vulkanSkipHooks && State::Instance().creatingD3DDevice; }

static void TrackPhysicalDevice(VkInstance instance, VkPhysicalDevice physicalDevice)
{
    if (physicalDevice == VK_NULL_HANDLE)
        return;

    std::scoped_lock lock(_vkApiVersionMutex);
    _physicalDeviceInstances[physicalDevice] = instance;
}

static uint32_t GetPhysicalDeviceApiVersion(VkPhysicalDevice physicalDevice, VkInstance* instance = nullptr)
{
    if (instance != nullptr)
        *instance = VK_NULL_HANDLE;

    std::scoped_lock lock(_vkApiVersionMutex);

    const auto physicalDeviceIt = _physicalDeviceInstances.find(physicalDevice);
    if (physicalDeviceIt != _physicalDeviceInstances.end())
    {
        if (instance != nullptr)
            *instance = physicalDeviceIt->second;

        const auto instanceIt = _instanceApiVersions.find(physicalDeviceIt->second);
        if (instanceIt != _instanceApiVersions.end())
            return instanceIt->second;
    }

    LOG_WARN("No Vulkan instance API version tracked for VkPhysicalDevice {0:X}; API version is unknown",
             (UINT64) physicalDevice);

    return 0;
}

static void UntrackInstance(VkInstance instance)
{
    std::scoped_lock lock(_vkApiVersionMutex);
    _instanceApiVersions.erase(instance);
    _instanceDriverApiVersions.erase(instance);

    for (auto it = _physicalDeviceInstances.begin(); it != _physicalDeviceInstances.end();)
    {
        if (it->second == instance)
            it = _physicalDeviceInstances.erase(it);
        else
            ++it;
    }
}

VALIDATE_HOOK(hkvkEnumeratePhysicalDevices, PFN_vkEnumeratePhysicalDevices)
static VkResult hkvkEnumeratePhysicalDevices(VkInstance instance, uint32_t* pPhysicalDeviceCount,
                                             VkPhysicalDevice* pPhysicalDevices)
{
    const auto result = o_vkEnumeratePhysicalDevices(instance, pPhysicalDeviceCount, pPhysicalDevices);

    if ((result == VK_SUCCESS || result == VK_INCOMPLETE) && pPhysicalDeviceCount != nullptr &&
        pPhysicalDevices != nullptr)
    {
        for (uint32_t i = 0; i < *pPhysicalDeviceCount; ++i)
            TrackPhysicalDevice(instance, pPhysicalDevices[i]);
    }

    return result;
}

static void TrackPhysicalDeviceGroups(VkInstance instance, uint32_t groupCount,
                                      const VkPhysicalDeviceGroupProperties* groups)
{
    for (uint32_t groupIndex = 0; groupIndex < groupCount; ++groupIndex)
    {
        const auto& group = groups[groupIndex];
        for (uint32_t deviceIndex = 0; deviceIndex < group.physicalDeviceCount; ++deviceIndex)
            TrackPhysicalDevice(instance, group.physicalDevices[deviceIndex]);
    }
}

VALIDATE_HOOK(hkvkEnumeratePhysicalDeviceGroups, PFN_vkEnumeratePhysicalDeviceGroups)
static VkResult hkvkEnumeratePhysicalDeviceGroups(VkInstance instance, uint32_t* pPhysicalDeviceGroupCount,
                                                  VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties)
{
    const auto result =
        o_vkEnumeratePhysicalDeviceGroups(instance, pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);

    if ((result == VK_SUCCESS || result == VK_INCOMPLETE) && pPhysicalDeviceGroupCount != nullptr &&
        pPhysicalDeviceGroupProperties != nullptr)
        TrackPhysicalDeviceGroups(instance, *pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);

    return result;
}

VALIDATE_HOOK(hkvkEnumeratePhysicalDeviceGroupsKHR, PFN_vkEnumeratePhysicalDeviceGroupsKHR)
static VkResult hkvkEnumeratePhysicalDeviceGroupsKHR(VkInstance instance, uint32_t* pPhysicalDeviceGroupCount,
                                                     VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties)
{
    const auto result =
        o_vkEnumeratePhysicalDeviceGroupsKHR(instance, pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);

    if ((result == VK_SUCCESS || result == VK_INCOMPLETE) && pPhysicalDeviceGroupCount != nullptr &&
        pPhysicalDeviceGroupProperties != nullptr)
        TrackPhysicalDeviceGroups(instance, *pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);

    return result;
}

VALIDATE_HOOK(hkvkCreateInstance, PFN_vkCreateInstance)
static VkResult hkvkCreateInstance(const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
                                   VkInstance* pInstance)
{
    LOG_FUNC();

    if (IsForeignCreate())
    {
        LOG_DEBUG("Not the game's instance, passing straight through");

        // Spoofing stays off for the call itself, as it does for the game's create below
        ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
        return o_vkCreateInstance(pCreateInfo, pAllocator, pInstance);
    }

    VkInstanceCreateInfo localCreateInfo {};
    memcpy(&localCreateInfo, pCreateInfo, sizeof(VkInstanceCreateInfo));

    const uint32_t requestedApiVersion =
        pCreateInfo->pApplicationInfo != nullptr && pCreateInfo->pApplicationInfo->apiVersion != 0
            ? pCreateInfo->pApplicationInfo->apiVersion
            : VK_API_VERSION_1_0;

    if (State::Instance().isRunningOnLinux && !State::Instance().vulkanSkipHooks &&
        !State::Instance().creatingD3DDevice)
    {
        static const bool radvCooperativeMatrix2Enabled = EnableRadvCooperativeMatrix2();
        if (radvCooperativeMatrix2Enabled)
        {
            LOG_INFO("Enabled RADV cooperative matrix 2 support");
        }
    }

    VulkanSpoofing::hkvkCreateInstance(&localCreateInfo, pAllocator, pInstance);

    // FFX and Streamline use Vulkan 1.2 core functions like vkWaitSemaphores. Wine only provides those to 1.2 apps,
    // older ones crash calling them, Streamline's own vkCreateInstance raises the version too.
    VkApplicationInfo appInfo { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    const auto fgOutput = State::Instance().activeFgOutput;

    if ((fgOutput == FGOutput::FSRFG || fgOutput == FGOutput::DLSSG) && !State::Instance().creatingD3DDevice)
    {
        if (localCreateInfo.pApplicationInfo != nullptr)
            appInfo = *localCreateInfo.pApplicationInfo;

        // OpenFG's kernels ([FrameGen] OpenFGVulkan) are SPIR-V 1.6: a Vulkan 1.3 device
        const uint32_t fgApiVersion = OpenFG::VkWanted() ? VK_API_VERSION_1_3 : VK_API_VERSION_1_2;

        if (appInfo.apiVersion < fgApiVersion)
        {
            LOG_INFO("Raising the API version from {}.{} to 1.{} for FG", VK_API_VERSION_MAJOR(appInfo.apiVersion),
                     VK_API_VERSION_MINOR(appInfo.apiVersion), VK_API_VERSION_MINOR(fgApiVersion));

            appInfo.apiVersion = fgApiVersion;
            localCreateInfo.pApplicationInfo = &appInfo;
        }
    }

    VkResult result;
    {
        ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
        result = o_vkCreateInstance(&localCreateInfo, pAllocator, pInstance);
    }

    // OptiScaler's own Streamline only makes short lived ones
    if (result == VK_SUCCESS && !State::Instance().vulkanSkipHooks && !StreamlineProxy::IsInitializing())
    {
        {
            std::scoped_lock lock(_vkApiVersionMutex);
            _instanceApiVersions[*pInstance] = requestedApiVersion;
            _instanceDriverApiVersions[*pInstance] =
                localCreateInfo.pApplicationInfo != nullptr && localCreateInfo.pApplicationInfo->apiVersion != 0
                    ? localCreateInfo.pApplicationInfo->apiVersion
                    : VK_API_VERSION_1_0;
        }

        State::Instance().VulkanInstance = *pInstance;
        LOG_DEBUG("State::Instance().VulkanInstance captured: {0:X}", (UINT64) State::Instance().VulkanInstance);

#ifdef VULKAN_DEBUG_LAYER
        auto address = vkGetInstanceProcAddr(State::Instance().VulkanInstance, "vkCreateDebugUtilsMessengerEXT");
        auto vkCreateDebugUtilsMessengerEXT = (PFN_vkCreateDebugUtilsMessengerEXT) address;
        VkDebugUtilsMessengerEXT debugMessenger;
        vkCreateDebugUtilsMessengerEXT(State::Instance().VulkanInstance, &VulkanSpoofing::debugCreateInfo, nullptr,
                                       &debugMessenger);
#endif
    }

    // Disabled to prevent unnecessary object release
    // if (result == VK_SUCCESS && !State::Instance().vulkanSkipHooks)
    //{
    //     MenuOverlayVk::DestroyVulkanObjects(false);
    // }

    LOG_FUNC_RESULT(result);

    return result;
}

VALIDATE_HOOK(hkvkDestroyInstance, PFN_vkDestroyInstance)
static void hkvkDestroyInstance(VkInstance instance, const VkAllocationCallbacks* pAllocator)
{
    UntrackInstance(instance);
    o_vkDestroyInstance(instance, pAllocator);
}

VALIDATE_HOOK(hkvkCreateDevice, PFN_vkCreateDevice)
static VkResult hkvkCreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
                                 const VkAllocationCallbacks* pAllocator, VkDevice* pDevice)
{
    LOG_FUNC();

    if (IsForeignCreate())
    {
        LOG_DEBUG("Not the game's device, passing straight through");
        return o_vkCreateDevice(physicalDevice, pCreateInfo, pAllocator, pDevice);
    }

    VkDeviceCreateInfo localCreateInfo {};
    memcpy(&localCreateInfo, pCreateInfo, sizeof(VkDeviceCreateInfo));

    VkInstance physicalDeviceInstance = VK_NULL_HANDLE;
    const uint32_t requestedApiVersion = GetPhysicalDeviceApiVersion(physicalDevice, &physicalDeviceInstance);

    PFN_vkGetPhysicalDeviceFeatures2 getPhysicalDeviceFeatures2 = o_vkGetPhysicalDeviceFeatures2;

    if (requestedApiVersion < VK_API_VERSION_1_1)
    {
        getPhysicalDeviceFeatures2 = nullptr;

        if (physicalDeviceInstance != VK_NULL_HANDLE && o_vkGetInstanceProcAddr != nullptr)
        {
            getPhysicalDeviceFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
                o_vkGetInstanceProcAddr(physicalDeviceInstance, "vkGetPhysicalDeviceFeatures2KHR"));
        }
    }

    // Check support for AntiLag before spoof
    VkPhysicalDeviceFeatures2 features2 = {};
    features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;

    VkPhysicalDeviceAntiLagFeaturesAMD antiLagFeatures = {};
    antiLagFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD;

    features2.pNext = &antiLagFeatures;

    if (getPhysicalDeviceFeatures2)
    {
        getPhysicalDeviceFeatures2(physicalDevice, &features2);
        State::Instance().vkAntiLagSupported = antiLagFeatures.antiLag != 0;
    }

    IFGFeature_Vk* fg = nullptr;
    VulkanDeviceFeatureState fgFeatures(&localCreateInfo, getPhysicalDeviceFeatures2);

    // Before spoofing, which drops the extensions it only pretends to have
    if (!State::Instance().vulkanSkipHooks && !State::Instance().creatingD3DDevice &&
        getPhysicalDeviceFeatures2 != nullptr && !IsDxgiBackedCaller(_ReturnAddress()) &&
        (fg = CreateFGFeature()) != nullptr)
    {
        if (fgFeatures.EnableTimelineSemaphores(physicalDevice))
        {
            fg->PrepareDevice(physicalDevice, localCreateInfo);
        }
        else
        {
            LOG_WARN("Timeline semaphores aren't supported, can't use FG with this device");
            fg = nullptr;
        }
    }

    // The AMD NR seam in front of OptiScaler's Vulkan upscalers splits the game's submit around a D3D12 fence imported
    // as a timeline semaphore (dlssnr/amd/VulkanSeam), as the w/Dx12 upscalers do.
    if (fg == nullptr && !State::Instance().vulkanSkipHooks && !State::Instance().creatingD3DDevice &&
        getPhysicalDeviceFeatures2 != nullptr && !IsDxgiBackedCaller(_ReturnAddress()) &&
        Config::Instance()->DlssNrEnabled.value_or_default() && DlssNr::AmdBridge::HasFiles())
    {
        LOG_INFO("DLSS-NR Vulkan seam: timeline semaphores {}",
                 fgFeatures.EnableTimelineSemaphores(physicalDevice) ? "enabled" : "not supported");
    }

    VkResult result;
    bool timelineSemaphoresEnabled = false;
    // Outlives the create call, the extension list points into it
    DlssNr::VkExt::Merged nrExtensions;
    {
        VulkanDeviceFeatureState deviceFeatures(&localCreateInfo, getPhysicalDeviceFeatures2);
        VulkanDeviceFeatureState* featureState = nullptr;
        if (!State::Instance().vulkanSkipHooks && !State::Instance().creatingD3DDevice &&
            getPhysicalDeviceFeatures2 != nullptr)
            featureState = &deviceFeatures;

        VulkanSpoofing::hkvkCreateDevice(physicalDevice, &localCreateInfo, pAllocator, pDevice, featureState,
                                         requestedApiVersion);

        // Neural Rendering on Vulkan without a D3D12 bridge, or the reason it cannot be.
        //
        // The model needs two NVIDIA vendor extensions to load its kernels, a game never asks for them,
        // and a device's extension list cannot be changed after creation. This is the only moment it can
        // be arranged. Reported either way: if the answer is no, the log says so here rather than leaving
        // a create failure three layers down to be explained.
        //
        // Only appended when the feature is switched on, and only what the physical device already
        // offers -- asking for an extension a driver does not have makes vkCreateDevice fail and the game
        // not start.

        if (Config::Instance()->DlssNrEnabled.value_or_default())
        {
            const auto supported = DlssNr::VkExt::SupportedDeviceExtensions(
                o_vkGetInstanceProcAddr, State::Instance().VulkanInstance, physicalDevice);

            nrExtensions.names.assign(localCreateInfo.ppEnabledExtensionNames,
                                      localCreateInfo.ppEnabledExtensionNames + localCreateInfo.enabledExtensionCount);

            std::string present, added, missing;

            for (const char* want : DlssNr::VkExt::kDevice)
            {
                const bool already = DlssNr::VkExt::ListHas(localCreateInfo.ppEnabledExtensionNames,
                                                            localCreateInfo.enabledExtensionCount, want);

                if (already)
                    present += std::string(present.empty() ? "" : ", ") + want;
                else if (!DlssNr::VkExt::Contains(supported, want))
                    missing += std::string(missing.empty() ? "" : ", ") + want;
                else
                {
                    nrExtensions.names.push_back(want);
                    added += std::string(added.empty() ? "" : ", ") + want;
                }
            }

            if (Config::Instance()->DlssNrPresent.value_or_default() &&
                !DlssNr::VkExt::ListHas(localCreateInfo.ppEnabledExtensionNames,
                                        localCreateInfo.enabledExtensionCount,
                                        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) &&
                DlssNr::VkExt::Contains(supported, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME))
            {
                nrExtensions.names.push_back(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
                added += std::string(added.empty() ? "" : ", ") + VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME;
            }

            LOG_INFO("DLSS-NR Vulkan: device offers {} extensions. game already enabled: [{}]. added here: "
                     "[{}]. NOT AVAILABLE: [{}]",
                     supported.size(), present.empty() ? "none" : present, added.empty() ? "none" : added,
                     missing.empty() ? "none" : missing);

            if (!missing.empty())
                LOG_WARN("DLSS-NR Vulkan: the native path is not possible on this device -- the model's kernels "
                         "cannot be loaded without the extensions listed as NOT AVAILABLE");

            if (!added.empty())
            {
                localCreateInfo.ppEnabledExtensionNames = nrExtensions.names.data();
                localCreateInfo.enabledExtensionCount = (uint32_t) nrExtensions.names.size();
            }
        }

        timelineSemaphoresEnabled = TimelineSemaphoresEnabled(&localCreateInfo);

        // OpenFG in a Vulkan game ([FrameGen] OpenFGVulkan, FSR FG swapchain): its kernels run on this device too, their
        // extension and features go in first (OpenRR's on top). Refused: made again without, FSR FG as before.
        VkDeviceCreateInfo openFgInfo {};
        void* openFgSetup = nullptr;
        const VkDeviceCreateInfo* createInfo = &localCreateInfo;
        if (fg != nullptr && OpenFG::VkWanted())
        {
            // the version the driver got for this instance (raised above unless that create was skipped); untracked:
            // unknown, refused
            uint32_t driverApiVersion = 0;
            {
                std::scoped_lock lock(_vkApiVersionMutex);
                if (auto it = _instanceDriverApiVersions.find(physicalDeviceInstance);
                    it != _instanceDriverApiVersions.end())
                    driverApiVersion = it->second;
            }

            LOG_INFO("OpenFG Vulkan: instance API version {}.{} (the game asked for {}.{})",
                     VK_API_VERSION_MAJOR(driverApiVersion), VK_API_VERSION_MINOR(driverApiVersion),
                     VK_API_VERSION_MAJOR(requestedApiVersion), VK_API_VERSION_MINOR(requestedApiVersion));

            if (OpenFG::PrepareVkDevice(physicalDevice, driverApiVersion, &localCreateInfo, &openFgInfo, &openFgSetup))
                createInfo = &openFgInfo;
        }

        // OpenRR in a Vulkan game: the runtime's kernels run on this device, so what they need goes in now (the
        // runtime names it: extensions, features, one queue of its own). A device that refuses it is made again
        // without, and Ray Reconstruction then stays with the other providers.
        VkDeviceCreateInfo openRrInfo {};
        void* openRrSetup = nullptr;
        if (Config::Instance()->OpenNrRrEnabled.value_or_default() && !State::Instance().vulkanSkipHooks &&
            !State::Instance().creatingD3DDevice && !IsDxgiBackedCaller(_ReturnAddress()) &&
            IdentifyGpu::getPrimaryGpu().vendorId == VendorId::AMD &&
            OpenNrRr::PrepareVkDevice(physicalDevice, createInfo, &openRrInfo, &openRrSetup))
        {
            result = o_vkCreateDevice(physicalDevice, &openRrInfo, pAllocator, pDevice);
            OpenNrRr::FinishVkDevice(openRrSetup, physicalDevice, result == VK_SUCCESS ? *pDevice : VK_NULL_HANDLE,
                                     requestedApiVersion);

            if (result != VK_SUCCESS)
            {
                LOG_WARN("OpenRR Vulkan: vkCreateDevice with the runtime's additions returned {}, again without them",
                         (int) result);
                result = o_vkCreateDevice(physicalDevice, createInfo, pAllocator, pDevice);
            }
        }
        else
        {
            result = o_vkCreateDevice(physicalDevice, createInfo, pAllocator, pDevice);
        }

        if (openFgSetup != nullptr)
        {
            OpenFG::FinishVkDevice(openFgSetup, result == VK_SUCCESS ? *pDevice : VK_NULL_HANDLE);

            if (result != VK_SUCCESS)
            {
                LOG_WARN("OpenFG Vulkan: vkCreateDevice with the runtime's additions returned {}, again without them",
                         (int) result);
                result = o_vkCreateDevice(physicalDevice, &localCreateInfo, pAllocator, pDevice);
            }
        }
    }

    if (result == VK_SUCCESS)
        DeferredRelease::DropOwnersExcept((uint64_t) *pDevice);

    if (result == VK_SUCCESS && fg != nullptr)
    {
        {
            ScopedFGCall fgCall {};
            fg->OnDeviceCreated(*pDevice);
        }

        ShareGameQueues(*pDevice, fg);
        HookDevice(*pDevice);
        Hudfix_Vk::HookDevice(*pDevice);
    }

    if (result == VK_SUCCESS && !State::Instance().vulkanSkipHooks &&
        (Config::Instance()->OverlayMenu.value_or_default() || Config::Instance()->DlssNrPresent.value_or_default()))
    {
        _PD = physicalDevice;
        _device = *pDevice;
        _nrGraphicsFamily = UINT32_MAX;
        uint32_t count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &count, families.data());
        for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; ++i)
        {
            const auto family = pCreateInfo->pQueueCreateInfos[i].queueFamilyIndex;
            if (family < count && families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT &&
                pCreateInfo->pQueueCreateInfos[i].queueCount)
            {
                _nrGraphicsFamily = family;
                break;
            }
        }
        HookDevice(_device);
    }

    if (Config::Instance()->DlssNrEnabled.value_or_default())
        LOG_INFO("DLSS-NR Vulkan: vkCreateDevice returned {} with {} extensions requested", (int) result,
                 localCreateInfo.enabledExtensionCount);

    if (result == VK_SUCCESS && Config::Instance()->OverlayMenu.value_or_default())
    {
        if (!State::Instance().vulkanSkipHooks)
        {
            // Disabled to prevent unnecessary object release
            // MenuOverlayVk::DestroyVulkanObjects(false);

            _PD = physicalDevice;
            LOG_DEBUG("_PD captured: {0:X}", (UINT64) _PD);
            _device = *pDevice;
            LOG_DEBUG("_device captured: {0:X}", (UINT64) _device);
            HookDevice(_device);
            // the queues as made, FG's included
            ScopedFGCall fgCall {};
            MenuOverlayVk::DeviceCreated(_device, &localCreateInfo);
        }

        ScopedSkipSpoofingGlobal skipSpoofingGlobal {};

        VkPhysicalDeviceIDProperties idProps {};
        idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;

        VkPhysicalDeviceProperties2 props2 {};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &idProps;

        vkGetPhysicalDeviceProperties2(physicalDevice, &props2);

        if (idProps.deviceLUIDValid == VK_TRUE)
        {
            auto primaryGpu = IdentifyGpu::getPrimaryGpu();
            auto luid = (PLUID) idProps.deviceLUID;
            if (!IsEqualLUID(*luid, primaryGpu.luid))
                LOG_WARN("VkDevice created with non-primary GPU");
        }
    }

    if (State::Instance().vkAntiLagSupported)
    {
        if (result == VK_SUCCESS && o_vkGetDeviceProcAddr)
        {
            VulkanHooks::o_vkAntiLagUpdateAMD =
                (PFN_vkAntiLagUpdateAMD) o_vkGetDeviceProcAddr(*pDevice, "vkAntiLagUpdateAMD");
        }
        else
        {
            State::Instance().vkAntiLagSupported = false;
            LOG_WARN("Vulkan AntiLag can't be enabled");
        }
    }

    // The driver's VK_NV_low_latency2, only there when the device has it enabled
    if (result == VK_SUCCESS && o_vkGetDeviceProcAddr && !State::Instance().vulkanSkipHooks &&
        !State::Instance().creatingD3DDevice && timelineSemaphoresEnabled)
    {
        auto getProc = [&](const char* name) { return o_vkGetDeviceProcAddr(*pDevice, name); };

        if (auto setSleepMode = (PFN_vkSetLatencySleepModeNV) getProc("vkSetLatencySleepModeNV"))
        {
            VulkanHooks::o_vkSetLatencySleepModeNV = setSleepMode;
            VulkanHooks::o_vkLatencySleepNV = (PFN_vkLatencySleepNV) getProc("vkLatencySleepNV");
            VulkanHooks::o_vkSetLatencyMarkerNV = (PFN_vkSetLatencyMarkerNV) getProc("vkSetLatencyMarkerNV");
            VulkanHooks::o_vkGetLatencyTimingsNV = (PFN_vkGetLatencyTimingsNV) getProc("vkGetLatencyTimingsNV");
            VulkanHooks::o_vkQueueNotifyOutOfBandNV =
                (PFN_vkQueueNotifyOutOfBandNV) getProc("vkQueueNotifyOutOfBandNV");

            _lowLatency2Device = *pDevice;
            LOG_INFO("VK_NV_low_latency2 enabled");
        }
    }

#ifdef USE_QUEUE_SUBMIT_2_KHR
    if (result == VK_SUCCESS)
        hkvkGetDeviceProcAddr(*pDevice, "vkQueueSubmit2KHR");
#endif

    LOG_FUNC_RESULT(result);

    return result;
}

VALIDATE_HOOK(hkvkQueuePresentKHR, PFN_vkQueuePresentKHR)
static VkResult hkvkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
{
    SharedQueueLock sharedQueue(queue);
    auto fg = State::Instance().currentVkFG;

    // FFX presents the real swapchain from its own queue
    if (FromFGOutput(_ReturnAddress()) || (fg != nullptr && fg->OwnsQueue(queue)))
        return FGOutputQueuePresent(queue, pPresentInfo);

    LOG_FUNC();

    // Upscaler GPU time computation
    if (auto vkFeature = dynamic_cast<IFeature_Vk*>(State::Instance().currentFeature); vkFeature != nullptr)
    {
        if (auto upscalerTimeOpt = vkFeature->ReadUpscalerTime(nullptr); upscalerTimeOpt.has_value())
        {
            vkFeature->ReadDetailedGpuTimes(nullptr, State::Instance().detailedGpuTimes);

            auto upscalerTime = upscalerTimeOpt.value();
            // filter out possibly wrong measured high values
            if (upscalerTime < 100.0)
            {
                State::Instance().frameTimeMutex.lock();
                State::Instance().upscaleTimes.push_back(upscalerTime);
                State::Instance().upscaleTimes.pop_front();
                State::Instance().frameTimeMutex.unlock();
            }
        }
    }

    // dxvk/vkd3d-proton presents are handled by the DXGI swapchain
    const bool dxgiBacked = IsDxgiBackedCaller(_ReturnAddress());

    if (!dxgiBacked)
    {
        State::Instance().swapchainApi = Vulkan;

        // Tick feature to let it know if it's frozen
        if (auto currentFeature = State::Instance().currentFeature; currentFeature != nullptr)
        {
            if (auto currentFg = State::Instance().CurrentFG(); currentFg != nullptr)
                currentFeature->TickFrozenCheck(currentFg->GetInterpolatedFrameCount());
            else
                currentFeature->TickFrozenCheck();
        }
    }

    // Ends the hudless search before the menu renders to the swapchain
    if (!dxgiBacked)
        Hudfix_Vk::PresentStart();

    VkPresentInfoKHR localPresentInfo {};
    memcpy(&localPresentInfo, pPresentInfo, sizeof(VkPresentInfoKHR));

    // the guides are made from the game's image, before final-image NR changes it
    if (!dxgiBacked)
        OpenFG::VkNativeFeed(queue, localPresentInfo);

    if (!AmdVkPresent::Process(queue, localPresentInfo))
        return VK_ERROR_DEVICE_LOST;

    // render menu if needed
    if (Config::Instance()->OverlayMenu.value_or_default() && !dxgiBacked &&
        !MenuOverlayVk::QueuePresent(queue, &localPresentInfo))
    {
        LOG_ERROR("QueuePresent: false!");
        return VK_ERROR_OUT_OF_DATE_KHR;
    }

    if (!AmdVkPresent::PresentGenerated(localPresentInfo))
        return VK_ERROR_DEVICE_LOST;

    ReflexHooks::update(false, true);

    // dxvk/vkd3d-proton's go through the DXGI swapchain
    if (!dxgiBacked)
        InputCommon::update();

    const bool fgPresent = !dxgiBacked && fg != nullptr && localPresentInfo.swapchainCount == 1 &&
                           fg->OwnsSwapchain(localPresentInfo.pSwapchains[0]);

    MenuCommon::FGOutputPresents(fgPresent && fg->IsActive() && !fg->IsPaused());

    if (fgPresent)
    {
        auto& state = State::Instance();
        state.fgLastFrame++;

        static double lastPresentTime = 0.0;
        auto now = Util::MillisecondsNow();
        state.lastFGFrameTime = lastPresentTime > 0.0 ? now - lastPresentTime : 0.0;
        lastPresentTime = now;

        if (fg->IsActive() && !fg->IsPaused())
            fg->Present();
    }

    // original call
    ScopedVulkanCreatingSC scopedVulkanCreatingSC {};
    VkResult result;

    if (fgPresent)
    {
        ScopedFGCall fgCall {};
        result = fg->QueuePresent(queue, &localPresentInfo);
    }
    else
    {
        result = o_QueuePresentKHR(queue, &localPresentInfo);
    }

    // dxvk/vkd3d-proton's are counted by the DXGI swapchain
    if (!dxgiBacked)
        DeferredRelease::Process();

    // The limit counts presented frames, the FG output presents its generated frames from the game's present
    if (!State::Instance().reflexLimitsFps && !InputCommon::can_limit_fps())
        FrameLimit::sleep(fgPresent && fg->IsActive() && !fg->IsPaused());

    LOG_FUNC_RESULT(result);
    return result;
}

VALIDATE_HOOK(hkvkCreateSwapchainKHR, PFN_vkCreateSwapchainKHR)
static VkResult hkvkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
                                       const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain)
{
    if (FromFGOutput(_ReturnAddress()))
        return o_CreateSwapchainKHR(device, pCreateInfo, pAllocator, pSwapchain);

    LOG_FUNC();

    if (!pCreateInfo)
        return o_CreateSwapchainKHR(device, pCreateInfo, pAllocator, pSwapchain);

    VkSwapchainCreateInfoKHR requested = *pCreateInfo;
    // Final-image NR copies the image in and out, so its swapchains need transfer usage. The screenshot key
    // copies it out.
    const bool screenshots =
        Config::Instance()->OverlayMenu.value_or_default() && Config::Instance()->ScreenshotKey.value_or_default() > 0;
    if ((Config::Instance()->DlssNrPresent.value_or_default() || screenshots) && !State::Instance().vulkanSkipHooks &&
        _PD)
    {
        VkSurfaceCapabilitiesKHR capabilities {};
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(_PD, pCreateInfo->surface, &capabilities) == VK_SUCCESS)
        {
            constexpr auto transfers = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            if (!Config::Instance()->DlssNrPresent.value_or_default())
            {
                if (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
                    requested.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            }
            else if ((capabilities.supportedUsageFlags & transfers) == transfers)
                requested.imageUsage |= transfers;
            else
                LOG_WARN("Vulkan final-image NR: swapchain does not support transfer source and destination");
        }
    }

    // Everything below starts from the usage asked for above
    pCreateInfo = &requested;

    ScopedVulkanCreatingSC scopedVulkanCreatingSC {};

    // dxvk/vkd3d-proton swapchains get the menu on the DXGI swapchain
    const bool dxgiBacked = IsDxgiBackedCaller(_ReturnAddress());

    // Menu blur copies the swapchain image
    VkSwapchainCreateInfoKHR localCreateInfo {};
    if (pCreateInfo != nullptr && Config::Instance()->OverlayMenu.value_or_default() &&
        !State::Instance().vulkanSkipHooks && !dxgiBacked && _PD != VK_NULL_HANDLE &&
        (pCreateInfo->imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) == 0)
    {
        VkSurfaceCapabilitiesKHR surfaceCaps {};
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(_PD, pCreateInfo->surface, &surfaceCaps) == VK_SUCCESS &&
            (surfaceCaps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0)
        {
            localCreateInfo = *pCreateInfo;
            localCreateInfo.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            pCreateInfo = &localCreateInfo;
        }
    }

    // The Reflex output needs the swapchain's low latency mode, games with VK_NV_low_latency2 enable it themselves
    VkSwapchainLatencyCreateInfoNV latencyCreateInfo {};
    bool lowLatencySwapchain = false;

    if (pCreateInfo != nullptr && device == _lowLatency2Device && !State::Instance().vulkanSkipHooks && !dxgiBacked)
    {
        auto next = (const VkBaseInStructure*) pCreateInfo->pNext;

        while (next != nullptr && next->sType != VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV)
            next = next->pNext;

        if (next != nullptr)
        {
            lowLatencySwapchain = ((const VkSwapchainLatencyCreateInfoNV*) next)->latencyModeEnable;
        }
        else
        {
            if (pCreateInfo != &localCreateInfo)
            {
                localCreateInfo = *pCreateInfo;
                pCreateInfo = &localCreateInfo;
            }

            latencyCreateInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV;
            latencyCreateInfo.pNext = localCreateInfo.pNext;
            latencyCreateInfo.latencyModeEnable = VK_TRUE;
            localCreateInfo.pNext = &latencyCreateInfo;
            lowLatencySwapchain = true;
        }
    }

    VkResult result = VK_SUCCESS;
    {
        ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
        bool fgSwapchain = false;

        if (auto fg = State::Instance().currentVkFG;
            fg != nullptr && pCreateInfo != nullptr && !dxgiBacked && !State::Instance().vulkanSkipHooks)
        {
            const bool fgOld = fg->OwnsSwapchain(pCreateInfo->oldSwapchain);
            ScopedFGCall fgCall {};
            fgSwapchain = fg->CreateSwapchain(device, pCreateInfo, pAllocator, pSwapchain);

            // Refused after FFX let its swapchain go: its handle means nothing to the driver
            if (!fgSwapchain && fgOld)
            {
                if (pCreateInfo != &localCreateInfo)
                {
                    localCreateInfo = *pCreateInfo;
                    pCreateInfo = &localCreateInfo;
                }

                localCreateInfo.oldSwapchain = VK_NULL_HANDLE;
            }
        }

        if (!fgSwapchain)
            result = o_CreateSwapchainKHR(device, pCreateInfo, pAllocator, pSwapchain);
    }

    if (result == VK_SUCCESS && lowLatencySwapchain)
        VulkanHooks::SetLowLatencySwapchain(*pSwapchain);

    if (result == VK_SUCCESS && device != VK_NULL_HANDLE && pCreateInfo != nullptr && *pSwapchain != VK_NULL_HANDLE &&
        !State::Instance().vulkanSkipHooks && !dxgiBacked)
    {
        State::Instance().screenWidth = static_cast<float>(pCreateInfo->imageExtent.width);
        State::Instance().screenHeight = static_cast<float>(pCreateInfo->imageExtent.height);

        // The same question the DXGI side asks: what does one unit of this buffer mean?
        //
        // EXTENDED_SRGB_LINEAR is scRGB, 1.0 = 80 nits. HDR10_ST2084 is PQ, 1.0 = 10000 nits. Both
        // are absolute, so in either the white point is arithmetic rather than a reading -- which
        // matters most for the games that supply no exposure texture, since nothing else answers for
        // them. Logged, not yet used.
        {
            static VkColorSpaceKHR lastSpace = (VkColorSpaceKHR) -1;

            if (pCreateInfo->imageColorSpace != lastSpace)
            {
                lastSpace = pCreateInfo->imageColorSpace;

                const char* name = "other";
                const char* meaning = "relative -- no scale to be had";

                switch (pCreateInfo->imageColorSpace)
                {
                case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT:
                    name = "scRGB (extended sRGB, linear)";
                    meaning = "absolute: 1.0 = 80 nits, so 203-nit paper white = 2.5375";
                    break;
                case VK_COLOR_SPACE_HDR10_ST2084_EXT:
                    name = "PQ / ST.2084 (HDR10)";
                    meaning = "absolute: 1.0 = 10000 nits, so 203-nit paper white = 0.0203";
                    break;
                case VK_COLOR_SPACE_SRGB_NONLINEAR_KHR:
                    name = "sRGB (SDR)";
                    break;
                case VK_COLOR_SPACE_HDR10_HLG_EXT:
                    name = "HLG";
                    break;
                default:
                    break;
                }

                LOG_INFO("DLSS-NR: swapchain colour space {} -- {} ({}), format {}", (int) pCreateInfo->imageColorSpace,
                         name, meaning, (int) pCreateInfo->imageFormat);
            }
        }

        LOG_DEBUG("if (result == VK_SUCCESS && device != VK_NULL_HANDLE && pCreateInfo != nullptr && pSwapchain != "
                  "VK_NULL_HANDLE)");

        _device = device;
        LOG_DEBUG("_device captured: {0:X}", (UINT64) _device);

        auto hwnd = VulkanHooks::SurfaceWindow(pCreateInfo->surface);
        if (hwnd == nullptr)
            hwnd = _hwnd;

        if (Config::Instance()->DlssNrPresent.value_or_default())
            AmdVkPresent::Created(_instance, _PD, device, hwnd, _nrGraphicsFamily, *pSwapchain, *pCreateInfo);

        if (Config::Instance()->OverlayMenu.value_or_default())
            MenuOverlayVk::CreateSwapchain(device, _PD, _instance, hwnd, pCreateInfo, pAllocator, pSwapchain);
    }

    LOG_FUNC_RESULT(result);
    return result;
}

VALIDATE_HOOK(hkvkDestroySwapchainKHR, PFN_vkDestroySwapchainKHR)
static void hkvkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator)
{
    if (FromFGOutput(_ReturnAddress()))
    {
        o_DestroySwapchainKHR(device, swapchain, pAllocator);
        return;
    }

    AmdVkPresent::Destroyed(device, swapchain);

    if (swapchain != VK_NULL_HANDLE)
        VulkanHooks::ForgetLowLatencySwapchain(swapchain);

    if (auto fg = State::Instance().currentVkFG; fg != nullptr)
    {
        ScopedFGCall fgCall {};

        if (fg->DestroySwapchain(device, swapchain, pAllocator))
            return;
    }

    o_DestroySwapchainKHR(device, swapchain, pAllocator);
}

VALIDATE_HOOK(hkvkGetSwapchainImagesKHR, PFN_vkGetSwapchainImagesKHR)
static VkResult hkvkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount,
                                          VkImage* pSwapchainImages)
{
    if (auto fg = State::Instance().currentVkFG;
        fg != nullptr && fg->OwnsSwapchain(swapchain) && !FromFGOutput(_ReturnAddress()))
    {
        ScopedFGCall fgCall {};

        // A count above the swapchain's is legal, Streamline's proxy swapchain then
        // leaves null images in the array and the game's vkCreateImageView crashes the driver
        if (pSwapchainImages != nullptr && pSwapchainImageCount != nullptr)
        {
            uint32_t available = 0;

            if (fg->GetSwapchainImages(device, swapchain, &available, nullptr) == VK_SUCCESS &&
                *pSwapchainImageCount > available)
            {
                LOG_DEBUG("Clamping the requested swapchain image count {} to {}", *pSwapchainImageCount, available);
                *pSwapchainImageCount = available;
            }
        }

        auto result = fg->GetSwapchainImages(device, swapchain, pSwapchainImageCount, pSwapchainImages);

        if (result == VK_SUCCESS && pSwapchainImages != nullptr)
            Hudfix_Vk::AddSwapchainImages(pSwapchainImages, *pSwapchainImageCount);

        return result;
    }

    return o_GetSwapchainImagesKHR(device, swapchain, pSwapchainImageCount, pSwapchainImages);
}

VALIDATE_HOOK(hkvkAcquireNextImageKHR, PFN_vkAcquireNextImageKHR)
static VkResult hkvkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                                        VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex)
{
    if (auto fg = State::Instance().currentVkFG;
        fg != nullptr && fg->OwnsSwapchain(swapchain) && !FromFGOutput(_ReturnAddress()))
    {
        ScopedFGCall fgCall {};
        return fg->AcquireNextImage(device, swapchain, timeout, semaphore, fence, pImageIndex);
    }

    return o_AcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, pImageIndex);
}

// RDR2 acquires with this one, the FG output's swapchain only has the plain acquire. The device mask is for device
// groups, the FG output runs on one GPU.
VALIDATE_HOOK(hkvkAcquireNextImage2KHR, PFN_vkAcquireNextImage2KHR)
static VkResult hkvkAcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR* pAcquireInfo,
                                         uint32_t* pImageIndex)
{
    if (auto fg = State::Instance().currentVkFG; fg != nullptr && pAcquireInfo != nullptr &&
                                                 fg->OwnsSwapchain(pAcquireInfo->swapchain) &&
                                                 !FromFGOutput(_ReturnAddress()))
    {
        ScopedFGCall fgCall {};
        return fg->AcquireNextImage(device, pAcquireInfo->swapchain, pAcquireInfo->timeout, pAcquireInfo->semaphore,
                                    pAcquireInfo->fence, pImageIndex);
    }

    return o_AcquireNextImage2KHR(device, pAcquireInfo, pImageIndex);
}

VALIDATE_HOOK(hkvkSetHdrMetadataEXT, PFN_vkSetHdrMetadataEXT)
static void hkvkSetHdrMetadataEXT(VkDevice device, uint32_t swapchainCount, const VkSwapchainKHR* pSwapchains,
                                  const VkHdrMetadataEXT* pMetadata)
{
    auto fg = State::Instance().currentVkFG;

    for (uint32_t i = 0; i < swapchainCount; i++)
    {
        if (fg != nullptr && fg->OwnsSwapchain(pSwapchains[i]) && !FromFGOutput(_ReturnAddress()))
        {
            ScopedFGCall fgCall {};
            fg->SetHdrMetadata(device, pSwapchains[i], &pMetadata[i]);
        }
        else
            o_SetHdrMetadataEXT(device, 1, &pSwapchains[i], &pMetadata[i]);
    }
}

// The FG output's swapchain isn't a driver one and the game's present ids don't reach the real presents,
// the output paces the presents itself
VALIDATE_HOOK(hkvkWaitForPresentKHR, PFN_vkWaitForPresentKHR)
static VkResult hkvkWaitForPresentKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t presentId, uint64_t timeout)
{
    if (auto fg = State::Instance().currentVkFG;
        fg != nullptr && fg->OwnsSwapchain(swapchain) && !FromFGOutput(_ReturnAddress()))
    {
        return VK_SUCCESS;
    }

    return o_WaitForPresentKHR(device, swapchain, presentId, timeout);
}

VALIDATE_HOOK(hkvkWaitForPresent2KHR, PFN_vkWaitForPresent2KHR)
static VkResult hkvkWaitForPresent2KHR(VkDevice device, VkSwapchainKHR swapchain,
                                       const VkPresentWait2InfoKHR* pPresentWait2Info)
{
    if (auto fg = State::Instance().currentVkFG;
        fg != nullptr && fg->OwnsSwapchain(swapchain) && !FromFGOutput(_ReturnAddress()))
    {
        return VK_SUCCESS;
    }

    return o_WaitForPresent2KHR(device, swapchain, pPresentWait2Info);
}

VALIDATE_HOOK(hkvkGetInstanceProcAddr, PFN_vkGetInstanceProcAddr)
PFN_vkVoidFunction hkvkGetInstanceProcAddr(VkInstance instance, const char* pName)
{
    auto orgFunc = o_vkGetInstanceProcAddr(instance, pName);

    if (orgFunc == VK_NULL_HANDLE)
        return VK_NULL_HANDLE;

    auto procName = std::string(pName);

    if (procName == std::string("vkCreateInstance"))
    {
        if (o_vkCreateInstance == nullptr)
            o_vkCreateInstance = (PFN_vkCreateInstance) orgFunc;

        LOG_DEBUG("vkCreateInstance");
        return (PFN_vkVoidFunction) hkvkCreateInstance;
    }
    else if (procName == std::string("vkDestroyInstance"))
    {
        if (o_vkDestroyInstance == nullptr)
            o_vkDestroyInstance = (PFN_vkDestroyInstance) orgFunc;

        return (PFN_vkVoidFunction) hkvkDestroyInstance;
    }
    else if (procName == std::string("vkEnumeratePhysicalDevices"))
    {
        if (o_vkEnumeratePhysicalDevices == nullptr)
            o_vkEnumeratePhysicalDevices = (PFN_vkEnumeratePhysicalDevices) orgFunc;

        return (PFN_vkVoidFunction) hkvkEnumeratePhysicalDevices;
    }
    else if (procName == std::string("vkEnumeratePhysicalDeviceGroups"))
    {
        if (o_vkEnumeratePhysicalDeviceGroups == nullptr)
            o_vkEnumeratePhysicalDeviceGroups = (PFN_vkEnumeratePhysicalDeviceGroups) orgFunc;

        return (PFN_vkVoidFunction) hkvkEnumeratePhysicalDeviceGroups;
    }
    else if (procName == std::string("vkEnumeratePhysicalDeviceGroupsKHR"))
    {
        if (o_vkEnumeratePhysicalDeviceGroupsKHR == nullptr)
            o_vkEnumeratePhysicalDeviceGroupsKHR = (PFN_vkEnumeratePhysicalDeviceGroupsKHR) orgFunc;

        return (PFN_vkVoidFunction) hkvkEnumeratePhysicalDeviceGroupsKHR;
    }
    else if (procName == std::string("vkCreateDevice"))
    {
        if (o_vkCreateDevice == nullptr)
            o_vkCreateDevice = (PFN_vkCreateDevice) orgFunc;

        LOG_DEBUG("vkCreateDevice");
        return (PFN_vkVoidFunction) hkvkCreateDevice;
    }

    if (auto direct = StreamlineSwapchainFunction(pName, _ReturnAddress()))
        return direct;

    if (auto lowLatencyInput = LowLatencyInputHook(pName, orgFunc, _ReturnAddress()))
        return lowLatencyInput;

    auto result = VulkanSpoofing::hkvkGetInstanceProcAddr(orgFunc, pName);
    if (result != VK_NULL_HANDLE)
        return result;

    return orgFunc;
}

VALIDATE_HOOK(hkvkGetDeviceProcAddr, PFN_vkGetDeviceProcAddr)
PFN_vkVoidFunction hkvkGetDeviceProcAddr(VkDevice device, const char* pName)
{
    auto orgFunc = o_vkGetDeviceProcAddr(device, pName);

    if (orgFunc == VK_NULL_HANDLE)
        return VK_NULL_HANDLE;

    auto procName = std::string(pName);

    if (procName == std::string("vkCreateInstance"))
    {
        if (o_vkCreateInstance == nullptr)
            o_vkCreateInstance = (PFN_vkCreateInstance) orgFunc;

        LOG_DEBUG("vkCreateInstance");
        return (PFN_vkVoidFunction) hkvkCreateInstance;
    }
    else if (procName == std::string("vkCreateDevice"))
    {
        if (o_vkCreateDevice == nullptr)
            o_vkCreateDevice = (PFN_vkCreateDevice) orgFunc;

        LOG_DEBUG("vkCreateDevice");
        return (PFN_vkVoidFunction) hkvkCreateDevice;
    }

    if (auto direct = StreamlineSwapchainFunction(pName, _ReturnAddress()))
        return direct;

    if (auto lowLatencyInput = LowLatencyInputHook(pName, orgFunc, _ReturnAddress()))
        return lowLatencyInput;

    auto result = VulkanSpoofing::hkvkGetDeviceProcAddr(orgFunc, pName);
    if (result != VK_NULL_HANDLE)
        return result;

    return orgFunc;
}

void VulkanHooks::SetLowLatencySwapchain(VkSwapchainKHR swapchain)
{
    // FFX's handle of the FG swapchain isn't a driver one, and its real one has no low latency mode
    if (auto fg = State::Instance().currentVkFG;
        fg != nullptr && fg->OwnsSwapchain(swapchain) && !fg->HasDriverSwapchain())
    {
        swapchain = VK_NULL_HANDLE;
    }

    lowLatencySwapchain = swapchain;
}

HWND VulkanHooks::SurfaceWindow(VkSurfaceKHR surface)
{
    std::scoped_lock lock(_surfaceWindowsMutex);

    auto it = _surfaceWindows.find(surface);
    return it != _surfaceWindows.end() ? it->second : nullptr;
}

// A promoted core function is missing on a device that only has its extension (RDR2's vkGetSemaphoreCounterValue and
// vkCmdPushDescriptorSetWithTemplate are null), the extension's name then gives the same function. FFX and OptiScaler
// ask for the core names.
PFN_vkVoidFunction VulkanHooks::GetDeviceProcAddr(VkDevice device, const char* pName)
{
    auto getProc = o_vkGetDeviceProcAddr != nullptr ? o_vkGetDeviceProcAddr : vkGetDeviceProcAddr;

    if (auto function = getProc(device, pName))
        return function;

    if (pName == nullptr)
        return nullptr;

    for (auto suffix : { "KHR", "EXT" })
    {
        auto name = std::string(pName) + suffix;

        if (auto function = getProc(device, name.c_str()))
        {
            LOG_DEBUG("{} is missing, using {}", pName, name);
            return function;
        }
    }

    return nullptr;
}

// vulkan-1's exported vkSignalSemaphore dispatches through the device's core 1.2 entry, which a device with only
// VK_KHR_timeline_semaphore (RDR2) doesn't have
VkResult VulkanHooks::SignalSemaphore(VkDevice device, const VkSemaphoreSignalInfo* pSignalInfo)
{
    static std::mutex mutex;
    static VkDevice lastDevice = VK_NULL_HANDLE;
    static PFN_vkSignalSemaphore signalSemaphore = nullptr;

    {
        std::scoped_lock lock(mutex);

        if (device != lastDevice)
        {
            signalSemaphore = (PFN_vkSignalSemaphore) GetDeviceProcAddr(device, "vkSignalSemaphore");

            if (signalSemaphore == nullptr)
                LOG_ERROR("Device {:X} has neither vkSignalSemaphore nor vkSignalSemaphoreKHR", (size_t) device);

            lastDevice = device;
        }
    }

    if (signalSemaphore == nullptr)
        return VK_ERROR_FEATURE_NOT_PRESENT;

    return signalSemaphore(device, pSignalInfo);
}

PFN_vkVoidFunction VulkanHooks::GetInstanceProcAddr(VkInstance instance, const char* pName)
{
    if (o_vkGetInstanceProcAddr != nullptr)
        return o_vkGetInstanceProcAddr(instance, pName);

    return vkGetInstanceProcAddr(instance, pName);
}

PFN_vkVoidFunction VulkanHooks::OriginalSwapchainFunction(const char* pName)
{
    if (std::strcmp(pName, "vkCreateSwapchainKHR") == 0)
        return (PFN_vkVoidFunction) o_CreateSwapchainKHR;

    if (std::strcmp(pName, "vkDestroySwapchainKHR") == 0)
        return (PFN_vkVoidFunction) o_DestroySwapchainKHR;

    if (std::strcmp(pName, "vkGetSwapchainImagesKHR") == 0)
        return (PFN_vkVoidFunction) o_GetSwapchainImagesKHR;

    if (std::strcmp(pName, "vkAcquireNextImageKHR") == 0)
        return (PFN_vkVoidFunction) o_AcquireNextImageKHR;

    if (std::strcmp(pName, "vkQueuePresentKHR") == 0)
        return o_QueuePresentKHR != nullptr ? (PFN_vkVoidFunction) FGOutputQueuePresent : nullptr;

    if (std::strcmp(pName, "vkSetHdrMetadataEXT") == 0)
        return (PFN_vkVoidFunction) o_SetHdrMetadataEXT;

    return nullptr;
}

void VulkanHooks::Hook(HMODULE vulkan1)
{
    if (vulkanModule == nullptr)
        vulkanModule = vulkan1;

    VulkanSpoofing::HookForVulkanSpoofing(vulkan1);
    VulkanSpoofing::HookForVulkanExtensionSpoofing(vulkan1);
    VulkanSpoofing::HookForVulkanVRAMSpoofing(vulkan1);

    if (o_vkCreateDevice != nullptr)
        return;

    FARPROC address = nullptr;

    o_vkCreateDevice = (PFN_vkCreateDevice) KernelBaseProxy::GetProcAddress_()(vulkan1, "vkCreateDevice");
    o_vkCreateInstance = (PFN_vkCreateInstance) KernelBaseProxy::GetProcAddress_()(vulkan1, "vkCreateInstance");
    o_vkDestroyInstance = (PFN_vkDestroyInstance) KernelBaseProxy::GetProcAddress_()(vulkan1, "vkDestroyInstance");

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkGetInstanceProcAddr");
    o_vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkGetDeviceProcAddr");
    o_vkGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkEnumeratePhysicalDevices");
    o_vkEnumeratePhysicalDevices = (PFN_vkEnumeratePhysicalDevices) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkEnumeratePhysicalDeviceGroups");
    o_vkEnumeratePhysicalDeviceGroups = (PFN_vkEnumeratePhysicalDeviceGroups) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkEnumeratePhysicalDeviceGroupsKHR");
    o_vkEnumeratePhysicalDeviceGroupsKHR = (PFN_vkEnumeratePhysicalDeviceGroupsKHR) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkCreateWin32SurfaceKHR");
    o_vkCreateWin32SurfaceKHR = (PFN_vkCreateWin32SurfaceKHR) address;

    // address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkCmdPipelineBarrier");
    // o_vkCmdPipelineBarrier = (PFN_vkCmdPipelineBarrier) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkGetPhysicalDeviceFeatures2");
    o_vkGetPhysicalDeviceFeatures2 = (PFN_vkGetPhysicalDeviceFeatures2) address;

    address = KernelBaseProxy::GetProcAddress_()(vulkan1, "vkCreateSemaphore");
    o_vkCreateSemaphore = (PFN_vkCreateSemaphore) address;

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    if (o_vkCreateDevice != nullptr)
        DetourAttach(&(PVOID&) o_vkCreateDevice, hkvkCreateDevice);

    if (o_vkGetInstanceProcAddr != nullptr)
        DetourAttach(&(PVOID&) o_vkGetInstanceProcAddr, hkvkGetInstanceProcAddr);

    if (o_vkGetDeviceProcAddr != nullptr)
        DetourAttach(&(PVOID&) o_vkGetDeviceProcAddr, hkvkGetDeviceProcAddr);

    if (o_vkEnumeratePhysicalDevices != nullptr)
        DetourAttach(&(PVOID&) o_vkEnumeratePhysicalDevices, hkvkEnumeratePhysicalDevices);

    if (o_vkEnumeratePhysicalDeviceGroups != nullptr)
        DetourAttach(&(PVOID&) o_vkEnumeratePhysicalDeviceGroups, hkvkEnumeratePhysicalDeviceGroups);

    if (o_vkEnumeratePhysicalDeviceGroupsKHR != nullptr)
        DetourAttach(&(PVOID&) o_vkEnumeratePhysicalDeviceGroupsKHR, hkvkEnumeratePhysicalDeviceGroupsKHR);

    if (o_vkCreateInstance != nullptr)
        DetourAttach(&(PVOID&) o_vkCreateInstance, hkvkCreateInstance);

    if (o_vkDestroyInstance != nullptr)
        DetourAttach(&(PVOID&) o_vkDestroyInstance, hkvkDestroyInstance);

    if (o_vkCreateWin32SurfaceKHR != nullptr)
        DetourAttach(&(PVOID&) o_vkCreateWin32SurfaceKHR, hkvkCreateWin32SurfaceKHR);

    // if (o_vkCmdPipelineBarrier != nullptr)
    //     DetourAttach(&(PVOID&) o_vkCmdPipelineBarrier, hkvkCmdPipelineBarrier);

    auto detourResult = DetourTransactionCommit();
    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to hook Vulkan, error code: {:X}", detourResult);
        o_vkCreateDevice = nullptr;
        o_vkCreateInstance = nullptr;
        o_vkDestroyInstance = nullptr;
        o_vkGetInstanceProcAddr = nullptr;
        o_vkGetDeviceProcAddr = nullptr;
        o_vkEnumeratePhysicalDevices = nullptr;
        o_vkEnumeratePhysicalDeviceGroups = nullptr;
        o_vkEnumeratePhysicalDeviceGroupsKHR = nullptr;
        o_vkCreateWin32SurfaceKHR = nullptr;
        // o_vkCmdPipelineBarrier = nullptr;

        std::scoped_lock lock(_vkApiVersionMutex);
        _instanceApiVersions.clear();
        _instanceDriverApiVersions.clear();
        _physicalDeviceInstances.clear();
    }
}

void VulkanHooks::Unhook()
{
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    if (o_QueuePresentKHR != nullptr)
        DetourDetach(&(PVOID&) o_QueuePresentKHR, hkvkQueuePresentKHR);

    if (o_CreateSwapchainKHR != nullptr)
        DetourDetach(&(PVOID&) o_CreateSwapchainKHR, hkvkCreateSwapchainKHR);

    if (o_DestroySwapchainKHR != nullptr)
        DetourDetach(&(PVOID&) o_DestroySwapchainKHR, hkvkDestroySwapchainKHR);

    if (o_GetSwapchainImagesKHR != nullptr)
        DetourDetach(&(PVOID&) o_GetSwapchainImagesKHR, hkvkGetSwapchainImagesKHR);

    if (o_AcquireNextImageKHR != nullptr)
        DetourDetach(&(PVOID&) o_AcquireNextImageKHR, hkvkAcquireNextImageKHR);

    if (o_AcquireNextImage2KHR != nullptr)
        DetourDetach(&(PVOID&) o_AcquireNextImage2KHR, hkvkAcquireNextImage2KHR);

    if (o_SetHdrMetadataEXT != nullptr)
        DetourDetach(&(PVOID&) o_SetHdrMetadataEXT, hkvkSetHdrMetadataEXT);

    if (o_WaitForPresentKHR != nullptr)
        DetourDetach(&(PVOID&) o_WaitForPresentKHR, hkvkWaitForPresentKHR);

    if (o_WaitForPresent2KHR != nullptr)
        DetourDetach(&(PVOID&) o_WaitForPresent2KHR, hkvkWaitForPresent2KHR);

    if (o_vkCreateDevice != nullptr)
        DetourDetach(&(PVOID&) o_vkCreateDevice, hkvkCreateDevice);

    if (o_vkEnumeratePhysicalDevices != nullptr)
        DetourDetach(&(PVOID&) o_vkEnumeratePhysicalDevices, hkvkEnumeratePhysicalDevices);

    if (o_vkEnumeratePhysicalDeviceGroups != nullptr)
        DetourDetach(&(PVOID&) o_vkEnumeratePhysicalDeviceGroups, hkvkEnumeratePhysicalDeviceGroups);

    if (o_vkEnumeratePhysicalDeviceGroupsKHR != nullptr)
        DetourDetach(&(PVOID&) o_vkEnumeratePhysicalDeviceGroupsKHR, hkvkEnumeratePhysicalDeviceGroupsKHR);

    if (o_vkCreateInstance != nullptr)
        DetourDetach(&(PVOID&) o_vkCreateInstance, hkvkCreateInstance);

    if (o_vkDestroyInstance != nullptr)
        DetourDetach(&(PVOID&) o_vkDestroyInstance, hkvkDestroyInstance);

    if (o_vkCreateWin32SurfaceKHR != nullptr)
        DetourDetach(&(PVOID&) o_vkCreateWin32SurfaceKHR, hkvkCreateWin32SurfaceKHR);

    // if (o_vkCmdPipelineBarrier != nullptr)
    //     DetourDetach(&(PVOID&) o_vkCmdPipelineBarrier, hkvkCmdPipelineBarrier);

    auto detourResult = DetourTransactionCommit();
    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to unhook Vulkan, error code: {:X}", detourResult);
    }
    else
    {
        o_QueuePresentKHR = nullptr;
        o_CreateSwapchainKHR = nullptr;
        o_DestroySwapchainKHR = nullptr;
        o_GetSwapchainImagesKHR = nullptr;
        o_AcquireNextImageKHR = nullptr;
        o_AcquireNextImage2KHR = nullptr;
        o_SetHdrMetadataEXT = nullptr;
        o_WaitForPresentKHR = nullptr;
        o_WaitForPresent2KHR = nullptr;
        o_vkCreateDevice = nullptr;
        o_vkCreateInstance = nullptr;
        o_vkDestroyInstance = nullptr;
        o_vkGetInstanceProcAddr = nullptr;
        o_vkGetDeviceProcAddr = nullptr;
        o_vkEnumeratePhysicalDevices = nullptr;
        o_vkEnumeratePhysicalDeviceGroups = nullptr;
        o_vkEnumeratePhysicalDeviceGroupsKHR = nullptr;
        o_vkCreateWin32SurfaceKHR = nullptr;
        // o_vkCmdPipelineBarrier = nullptr;

        std::scoped_lock lock(_vkApiVersionMutex);
        _instanceApiVersions.clear();
        _instanceDriverApiVersions.clear();
        _physicalDeviceInstances.clear();
    }
}
