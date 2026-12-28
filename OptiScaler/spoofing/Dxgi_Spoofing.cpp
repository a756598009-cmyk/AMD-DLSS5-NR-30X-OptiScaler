#include "pch.h"
#include "Dxgi_Spoofing.h"

#include <Config.h>

#include <detours/detours.h>

#include <string>
#include <algorithm>
#include <cctype>
#include <misc/IdentifyGpu.h>
#include <proxies/FfxApi_Proxy.h>

typedef HRESULT (*PFN_GetDesc)(IDXGIAdapter* This, DXGI_ADAPTER_DESC* pDesc);
typedef HRESULT (*PFN_GetDesc1)(IDXGIAdapter1* This, DXGI_ADAPTER_DESC1* pDesc);
typedef HRESULT (*PFN_GetDesc2)(IDXGIAdapter2* This, DXGI_ADAPTER_DESC2* pDesc);
typedef HRESULT (*PFN_GetDesc3)(IDXGIAdapter4* This, DXGI_ADAPTER_DESC3* pDesc);
typedef HRESULT (*PFN_CheckInterfaceSupport)(IDXGIAdapter* This, REFGUID InterfaceName, LARGE_INTEGER* pUMDVersion);

inline static PFN_GetDesc o_GetDesc = nullptr;
inline static PFN_GetDesc1 o_GetDesc1 = nullptr;
inline static PFN_GetDesc2 o_GetDesc2 = nullptr;
inline static PFN_GetDesc3 o_GetDesc3 = nullptr;
inline static PFN_CheckInterfaceSupport o_CheckInterfaceSupport = nullptr;

inline static std::string toLower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

inline static bool iequals(const std::string& a, const std::string& b) { return toLower(a) == toLower(b); }

// The graphics runtimes, and the AMD neural runtimes (danielblnc's host neuralhub_host.dll and its dlssnr_amd_* passes),
// which pick their kernels by the real GPU: told "RTX 5090" the 0.8.0 host found no gfx target and opened no compute.
inline static bool IsUnspoofedCaller(const std::string& caller)
{
    const auto lower = toLower(caller);
    return lower == "vulkan-1.dll" || lower == "amdvlk64.dll" || lower == "dxgi.dll" || lower == "d3d12.dll" ||
           lower == "d3d12core.dll" || lower == "neuralhub_host.dll" || lower.starts_with("dlssnr_amd_");
}

#pragma region DXGI Adapter methods

HRESULT DxgiSpoofing::hkGetDesc3(IDXGIAdapter4* This, DXGI_ADAPTER_DESC3* pDesc)
{
    auto result = o_GetDesc3(This, pDesc);

    auto caller = Util::WhoIsTheCaller(_ReturnAddress());
    LOG_INFO("GetDesc3 caller={} vendor={:x} name={}", caller, (UINT) pDesc->VendorId,
             wstring_to_string(pDesc->Description));

    if (IsUnspoofedCaller(caller))
    {
        return result;
    }

#if _DEBUG
    LOG_TRACE("result: {:X}, caller: {}", (UINT) result, caller);
#endif

    if (result == S_OK)
    {
        if (Config::Instance()->DxgiVRAM.has_value())
        {
            uint64_t newMemSize = (uint64_t) Config::Instance()->DxgiVRAM.value() * 1073741824; // 1024 * 1024 * 1024
            pDesc->DedicatedVideoMemory = newMemSize;
        }

        if (pDesc->VendorId != VendorId::Microsoft &&
            (!Config::Instance()->TargetVendorId.has_value() ||
             Config::Instance()->TargetVendorId.value() == pDesc->VendorId) &&
            (!Config::Instance()->TargetDeviceId.has_value() ||
             Config::Instance()->TargetDeviceId.value() == pDesc->DeviceId) &&
            Config::Instance()->DxgiSpoofing.value_or_default() && !SkipSpoofing())
        {
            pDesc->VendorId = Config::Instance()->SpoofedVendorId.value_or_default();
            pDesc->DeviceId = Config::Instance()->SpoofedDeviceId.value_or_default();

            auto szName = Config::Instance()->SpoofedGPUName.value_or_default();
            std::memset(pDesc->Description, 0, sizeof(pDesc->Description));
            wcsncpy_s(pDesc->Description, szName.c_str(), _TRUNCATE);

#ifdef _DEBUG
            LOG_DEBUG("spoofing");
#endif
        }
    }

    AttachToAdapter(This);

    return result;
}

HRESULT DxgiSpoofing::hkGetDesc2(IDXGIAdapter2* This, DXGI_ADAPTER_DESC2* pDesc)
{
    auto result = o_GetDesc2(This, pDesc);

    auto caller = Util::WhoIsTheCaller(_ReturnAddress());
    LOG_INFO("hkGetDesc2 caller={} vendor={:x}", caller, (UINT) pDesc->VendorId);

    if (IsUnspoofedCaller(caller))
    {
        return result;
    }

#if _DEBUG
    LOG_TRACE("result: {:X}, caller: {}", (UINT) result, caller);
#endif

    if (result == S_OK)
    {
        if (Config::Instance()->DxgiVRAM.has_value())
        {
            uint64_t newMemSize = (uint64_t) Config::Instance()->DxgiVRAM.value() * 1073741824; // 1024 * 1024 * 1024
            pDesc->DedicatedVideoMemory = newMemSize;
        }

        auto targetVendorIdMatches = !Config::Instance()->TargetVendorId.has_value() ||
                                     Config::Instance()->TargetVendorId.value() == pDesc->VendorId;

        auto targetDeviceIdMatches = !Config::Instance()->TargetDeviceId.has_value() ||
                                     Config::Instance()->TargetDeviceId.value() == pDesc->DeviceId;

        if (pDesc->VendorId != VendorId::Microsoft && targetVendorIdMatches && targetDeviceIdMatches &&
            Config::Instance()->DxgiSpoofing.value_or_default() && !SkipSpoofing())
        {
            pDesc->VendorId = Config::Instance()->SpoofedVendorId.value_or_default();
            pDesc->DeviceId = Config::Instance()->SpoofedDeviceId.value_or_default();

            auto szName = Config::Instance()->SpoofedGPUName.value_or_default();
            std::memset(pDesc->Description, 0, sizeof(pDesc->Description));
            wcsncpy_s(pDesc->Description, szName.c_str(), _TRUNCATE);

#ifdef _DEBUG
            LOG_DEBUG("spoofing");
#endif
        }
    }

    AttachToAdapter(This);

    return result;
}

HRESULT DxgiSpoofing::hkGetDesc1(IDXGIAdapter1* This, DXGI_ADAPTER_DESC1* pDesc)
{
    auto result = o_GetDesc1(This, pDesc);

    auto caller = Util::WhoIsTheCaller(_ReturnAddress());
    LOG_INFO("hkGetDesc1 caller={} vendor={:x}", caller, (UINT) pDesc->VendorId);

    if (IsUnspoofedCaller(caller))
    {
        return result;
    }

#if _DEBUG
    LOG_TRACE("result: {:X}, caller: {}", (UINT) result, caller);
#endif

    if (result == S_OK)
    {
        if (Config::Instance()->DxgiVRAM.has_value())
        {
            uint64_t newMemSize = (uint64_t) Config::Instance()->DxgiVRAM.value() * 1073741824; // 1024 * 1024 * 1024
            pDesc->DedicatedVideoMemory = newMemSize;
        }

        auto targetVendorIdMatches = !Config::Instance()->TargetVendorId.has_value() ||
                                     Config::Instance()->TargetVendorId.value() == pDesc->VendorId;

        auto targetDeviceIdMatches = !Config::Instance()->TargetDeviceId.has_value() ||
                                     Config::Instance()->TargetDeviceId.value() == pDesc->DeviceId;

        // amdxcffx64 and FFX's FSR4 / ML FG support checks need to see AMD vendor id
        auto isFfxDriver = caller.starts_with("amdxcffx64");
        auto isFfxUpscaler = isFfxDriver || caller.starts_with("amd_fidelityfx_upscaler_dx12") ||
                             FfxApiProxy::IsCustomUpscalerModule(Util::GetCallerModule(_ReturnAddress()));
        auto isFfxFg = caller.starts_with("amd_fidelityfx_framegeneration_dx12");
        auto keepRealAmd = (isFfxUpscaler || isFfxFg) && pDesc->VendorId == VendorId::AMD;

        if (pDesc->VendorId != VendorId::Microsoft && targetVendorIdMatches && targetDeviceIdMatches && !keepRealAmd &&
            Config::Instance()->DxgiSpoofing.value_or_default() && !SkipSpoofing())
        {
            pDesc->VendorId = Config::Instance()->SpoofedVendorId.value_or_default();
            pDesc->DeviceId = Config::Instance()->SpoofedDeviceId.value_or_default();

            auto szName = Config::Instance()->SpoofedGPUName.value_or_default();
            std::memset(pDesc->Description, 0, sizeof(pDesc->Description));
            wcsncpy_s(pDesc->Description, szName.c_str(), _TRUNCATE);

#ifdef _DEBUG
            LOG_DEBUG("spoofing");
#endif
        }

        if (isFfxUpscaler)
        {
            const auto primaryGpu = IdentifyGpu::getPrimaryGpu();

            if (primaryGpu.fsr4ForcedSupport && primaryGpu.fsr4Support == FSR4Support::INT8)
            {
                LOG_TRACE("Spoofing vendor AMD for {}", caller);
                pDesc->VendorId = VendorId::AMD;
            }
        }
    }

    AttachToAdapter(This);

    return result;
}

HRESULT DxgiSpoofing::hkGetDesc(IDXGIAdapter* This, DXGI_ADAPTER_DESC* pDesc)
{
    auto result = o_GetDesc(This, pDesc);

    auto caller = Util::WhoIsTheCaller(_ReturnAddress());
    LOG_INFO("hkGetDesc caller={} vendor={:x}", caller, (UINT) pDesc->VendorId);

    if (IsUnspoofedCaller(caller))
    {
        return result;
    }

#if _DEBUG
    LOG_TRACE("result: {:X}, caller: {}", (UINT) result, caller);
#endif

    if (result == S_OK)
    {
        if (Config::Instance()->DxgiVRAM.has_value())
        {
            uint64_t newMemSize = (uint64_t) Config::Instance()->DxgiVRAM.value() * 1073741824; // 1024 * 1024 * 1024
            pDesc->DedicatedVideoMemory = newMemSize;
        }

        auto targetVendorIdMatches = !Config::Instance()->TargetVendorId.has_value() ||
                                     Config::Instance()->TargetVendorId.value() == pDesc->VendorId;

        auto targetDeviceIdMatches = !Config::Instance()->TargetDeviceId.has_value() ||
                                     Config::Instance()->TargetDeviceId.value() == pDesc->DeviceId;

        if (pDesc->VendorId != VendorId::Microsoft && targetVendorIdMatches && targetDeviceIdMatches &&
            Config::Instance()->DxgiSpoofing.value_or_default() && !SkipSpoofing())
        {
            pDesc->VendorId = Config::Instance()->SpoofedVendorId.value_or_default();
            pDesc->DeviceId = Config::Instance()->SpoofedDeviceId.value_or_default();

            auto szName = Config::Instance()->SpoofedGPUName.value_or_default();
            std::memset(pDesc->Description, 0, sizeof(pDesc->Description));
            wcsncpy_s(pDesc->Description, szName.c_str(), _TRUNCATE);

#ifdef _DEBUG
            LOG_DEBUG("spoofing");
#endif
        }
    }

    AttachToAdapter(This);

    return result;
}

// Games read the driver version here: AMD's number beside the NVIDIA name is an ancient driver to them (Crimson Desert).
// Only the game's exe gets the other number: our runtimes (whose ELF cache follows it) and AMD's need the real one.
HRESULT DxgiSpoofing::hkCheckInterfaceSupport(IDXGIAdapter* This, REFGUID InterfaceName, LARGE_INTEGER* pUMDVersion)
{
    auto result = o_CheckInterfaceSupport(This, InterfaceName, pUMDVersion);

    if (result != S_OK || pUMDVersion == nullptr || o_GetDesc == nullptr ||
        Util::GetCallerModule(_ReturnAddress()) != GetModuleHandleW(nullptr))
        return result;

    auto config = Config::Instance();

    if (!config->DxgiSpoofing.value_or_default() || SkipSpoofing() ||
        config->SpoofedVendorId.value_or_default() != VendorId::Nvidia)
        return result;

    DXGI_ADAPTER_DESC desc {};
    if (o_GetDesc(This, &desc) != S_OK || desc.VendorId == VendorId::Microsoft || desc.VendorId == VendorId::Nvidia ||
        config->TargetVendorId.value_or(desc.VendorId) != desc.VendorId ||
        config->TargetDeviceId.value_or(desc.DeviceId) != desc.DeviceId)
        return result;

    WORD v[4] {};
    if (swscanf_s(config->SpoofedDriver.value_or_default().c_str(), L"%hu.%hu.%hu.%hu", &v[0], &v[1], &v[2], &v[3]) !=
        4)
        return result;

    pUMDVersion->HighPart = MAKELONG(v[1], v[0]);
    pUMDVersion->LowPart = MAKELONG(v[3], v[2]);
    LOG_INFO("Driver version for the game: {}.{}.{}.{}", v[0], v[1], v[2], v[3]);

    return result;
}

#pragma endregion

#pragma region DXGI Attach methods

void DxgiSpoofing::AttachToAdapter(IUnknown* unkAdapter)
{
    static bool logAdded = false;
    if (!Config::Instance()->DxgiSpoofing.value_or_default() && !Config::Instance()->DxgiVRAM.has_value())
    {
        if (!logAdded)
        {
            LOG_WARN("DxgiSpoofing and DxgiVRAM is disabled, skipping hooking");
            logAdded = true;
        }

        return;
    }

    if (o_GetDesc != nullptr && o_GetDesc1 != nullptr && o_GetDesc2 != nullptr && o_GetDesc3 != nullptr &&
        o_CheckInterfaceSupport != nullptr)
        return;

    // Adapters are hooked from any thread, concurrent Detours transactions fail
    static std::mutex attachMutex;
    std::scoped_lock lock(attachMutex);

    if (o_GetDesc != nullptr && o_GetDesc1 != nullptr && o_GetDesc2 != nullptr && o_GetDesc3 != nullptr &&
        o_CheckInterfaceSupport != nullptr)
        return;

    bool attached[5] = {};
    PVOID* pVTable = *(PVOID**) unkAdapter;

    IDXGIAdapter* adapter = nullptr;
    bool adapterOk = unkAdapter->QueryInterface(__uuidof(IDXGIAdapter), (void**) &adapter) == S_OK;

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    if (o_GetDesc == nullptr && adapterOk)
    {
        LOG_DEBUG("Attach to GetDesc");
        o_GetDesc = (PFN_GetDesc) pVTable[8];
        DetourAttach(&(PVOID&) o_GetDesc, hkGetDesc);
        attached[0] = true;
    }

    if (o_CheckInterfaceSupport == nullptr && adapterOk)
    {
        LOG_DEBUG("Attach to CheckInterfaceSupport");
        o_CheckInterfaceSupport = (PFN_CheckInterfaceSupport) pVTable[9];
        DetourAttach(&(PVOID&) o_CheckInterfaceSupport, hkCheckInterfaceSupport);
        attached[4] = true;
    }

    if (adapter != nullptr)
        adapter->Release();

    IDXGIAdapter1* adapter1 = nullptr;
    if (o_GetDesc1 == nullptr && unkAdapter->QueryInterface(__uuidof(IDXGIAdapter1), (void**) &adapter1) == S_OK)
    {
        LOG_DEBUG("Attach to GetDesc1");
        o_GetDesc1 = (PFN_GetDesc1) pVTable[10];
        DetourAttach(&(PVOID&) o_GetDesc1, hkGetDesc1);
        attached[1] = true;
    }

    if (adapter1 != nullptr)
        adapter1->Release();

    IDXGIAdapter2* adapter2 = nullptr;
    if (o_GetDesc2 == nullptr && unkAdapter->QueryInterface(__uuidof(IDXGIAdapter2), (void**) &adapter2) == S_OK)
    {
        LOG_DEBUG("Attach to GetDesc2");
        o_GetDesc2 = (PFN_GetDesc2) pVTable[11];
        DetourAttach(&(PVOID&) o_GetDesc2, hkGetDesc2);
        attached[2] = true;
    }

    if (adapter2 != nullptr)
        adapter2->Release();

    IDXGIAdapter4* adapter4 = nullptr;
    if (o_GetDesc3 == nullptr && unkAdapter->QueryInterface(__uuidof(IDXGIAdapter4), (void**) &adapter4) == S_OK)
    {
        LOG_DEBUG("Attach to GetDesc3");
        o_GetDesc3 = (PFN_GetDesc3) pVTable[18];
        DetourAttach(&(PVOID&) o_GetDesc3, hkGetDesc3);
        attached[3] = true;
    }

    if (adapter4 != nullptr)
        adapter4->Release();

    auto detourResult = DetourTransactionCommit();
    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("DetourTransactionCommit error: {:X}", detourResult);

        // Hooks from earlier transactions stay live
        if (attached[0])
            o_GetDesc = nullptr;
        if (attached[1])
            o_GetDesc1 = nullptr;
        if (attached[2])
            o_GetDesc2 = nullptr;
        if (attached[3])
            o_GetDesc3 = nullptr;
        if (attached[4])
            o_CheckInterfaceSupport = nullptr;
    }
}

#pragma endregion
