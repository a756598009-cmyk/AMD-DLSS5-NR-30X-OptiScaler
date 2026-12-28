#include "pch.h"
#include <framegen/openfg/OpenFG_Pacer.h>
#include <dlssnr/amd/AmdBridge.h>
#include "Util.h"
#include "Config.h"

#include "NVNGX_DLSS.h"
#include "NVNGX_Parameter.h"
#include "proxies/Nvngx_Proxy.h"
#include "dlssnr/DlssNr.h"
#include "dlssnr/DlssNr_ExposureScan.h"
#include <upscalers/dlss/DLSSFeature_Dx12.h>
#include <shaders/output_scaling/OS_Dx12.h>
#include <proxies/FfxApi_Proxy.h>

#include <upscalers/FeatureProvider_Dx12.h>
#include "upscalers/dlss/DLSSFeature_Dx12.h"
#include "upscalers/dlssd/DLSSDFeature.h"
#include "upscalers/opennr_rr/OpenNrRrFeature_Dx12.h"
#include "upscalers/opensr/OpenSrFeature_Dx12.h"

#include <framegen/nvngx/Nvngx_FG.h>
#include <upscalers/nvngx/Nvngx_RR.h>
#include "FG/FSR3_Dx12_FG.h"
#include "FG/Upscaler_Inputs_Dx12.h"
#include "FG/XeFG_Inputs_Dx12.h"

#include <imgui/ImGuiNotify.hpp>

#include <hooks/D3D12_Hooks.h>

#include <dxgi1_4.h>
#include <shared_mutex>
#include "detours/detours.h"
#include <ankerl/unordered_dense.h>
#include <misc/IdentifyGpu.h>
#include <misc/DeferredRelease.h>

// Never destroyed: at the process's exit the driver can no longer release what a live feature holds.
static auto& Dx12Contexts = *new ankerl::unordered_dense::map<unsigned int, ContextData<IFeature_Dx12>>;
static std::unordered_map<unsigned int, NVSDK_NGX_Feature> HandleToFeature;

static void RememberFeature(unsigned int handleId, NVSDK_NGX_Feature feature, const NVSDK_NGX_Parameter* parameters)
{
    HandleToFeature[handleId] = feature;

    unsigned int width = 0, height = 0, outWidth = 0, outHeight = 0;
    if (parameters != nullptr)
    {
        parameters->Get(NVSDK_NGX_Parameter_Width, &width);
        parameters->Get(NVSDK_NGX_Parameter_Height, &height);
        parameters->Get(NVSDK_NGX_Parameter_OutWidth, &outWidth);
        parameters->Get(NVSDK_NGX_Parameter_OutHeight, &outHeight);
    }

    Util::NoteFeature(std::format("feature {} created, handle {}, {}x{} -> {}x{}", (int) feature, handleId, width,
                                  height, outWidth, outHeight));
}

static ID3D12Device* D3D12Device = nullptr;

static bool IsSoftwareDevice(ID3D12Device* device)
{
    if (device == nullptr)
        return false;

    const auto luid = device->GetAdapterLuid();
    for (const auto& gpu : IdentifyGpu::getAllGpus())
    {
        if (IsEqualLUID(gpu.luid, luid))
            return gpu.vendorId == VendorId::Microsoft;
    }

    return false;
}
// A new device can get the destroyed one's address, Init must not skip it as already inited
static std::atomic<bool> _d3d12DeviceDestroyed { false };
static int evalCounter = 0;
static bool shutdown = false;
static thread_local bool _skipInit = false;
static NVNGXClients _clients;

class ScopedInitDx12
{
  private:
    bool previousState;

  public:
    ScopedInitDx12()
    {
        previousState = _skipInit;
        _skipInit = true;
    }

    ~ScopedInitDx12() { _skipInit = previousState; }
};

static void UpdateInitPaths(NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    NVNGXProxy::SetFeaturePaths(InFeatureInfo, &InFeatureInfo->PathListInfo);
}

#pragma region DLSS Init Calls

NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_Init_Ext(unsigned long long InApplicationId,
                                                        const wchar_t* InApplicationDataPath, ID3D12Device* InDevice,
                                                        NVSDK_NGX_Version InSDKVersion,
                                                        const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    LOG_FUNC();
    _clients.Add(_ReturnAddress());

    NVSDK_NGX_FeatureCommonInfo localFeatureInfo = {};

    if (InFeatureInfo != nullptr)
        std::memcpy(&localFeatureInfo, InFeatureInfo, sizeof(NVSDK_NGX_FeatureCommonInfo));

    if (!_skipInit)
        UpdateInitPaths(&localFeatureInfo);

    State::Instance().NVNGX_ApplicationId = InApplicationId;
    State::Instance().NVNGX_ApplicationDataPath = std::wstring(InApplicationDataPath);
    State::Instance().NVNGX_Version = InSDKVersion;
    State::Instance().NVNGX_Version = InSDKVersion;

    DlssNr::AmdBridge::EnsureNgxHost(InDevice, State::Instance().currentCommandQueue);
    if (Config::Instance()->DLSSEnabled.value_or_default() && !_skipInit)
    {
        if (Config::Instance()->UseGenericAppIdWithDlss.value_or_default())
            InApplicationId = app_id_override;

        if (NVNGXProxy::NVNGXModule() == nullptr)
            NVNGXProxy::InitNVNGX();

        if (NVNGXProxy::NVNGXModule() != nullptr && NVNGXProxy::D3D12_Init_Ext() != nullptr)
        {
            LOG_INFO("calling NVNGXProxy::D3D12_Init_Ext");

            auto result =
                NVNGXProxy::D3D12_Init_Ext()(InApplicationId, InApplicationDataPath, NVNGXProxy::ForModule(InDevice),
                                             InSDKVersion, &localFeatureInfo);
            LOG_INFO("calling NVNGXProxy::D3D12_Init_Ext result: {0:X}", (UINT) result);

            if (result == NVSDK_NGX_Result_Success)
                NVNGXProxy::SetDx12Inited(true);
        }
        else
        {
            LOG_WARN("NVNGXProxy::NVNGXModule or NVNGXProxy::D3D12_Init_Ext is nullptr!");
        }
    }

    if (InFeatureInfo != nullptr && InSDKVersion > 0x0000013)
        State::Instance().NVNGX_Logger = InFeatureInfo->LoggingInfo;

    if (State::Instance().nvngxDx12Inited && InDevice == D3D12Device && !_d3d12DeviceDestroyed)
    {
        LOG_WARN("NVNGX already inited");
        return NVSDK_NGX_Result_Success;
    }

    // Features run on the game's GPU, a software (WARP) device must not replace it
    if (State::Instance().nvngxDx12Inited && D3D12Device != nullptr && !_d3d12DeviceDestroyed &&
        IsSoftwareDevice(InDevice))
    {
        LOG_WARN("Ignoring init with software device {:X}, keeping {:X}", (size_t) InDevice, (size_t) D3D12Device);
        return NVSDK_NGX_Result_Success;
    }

    if (State::Instance().activeFgNvngx != FGNvngxReplacement::None)
    {
        Nvngx_FG::D3D12_Init_Ext(InApplicationId, InApplicationDataPath, InDevice, InSDKVersion, &localFeatureInfo);
    }

    // Before the parameter maps, they report what the custom DLSSD gives
    if (auto customRR = Nvngx_RR::Selected(API::DX12); customRR != nullptr)
        customRR->InitDx12(InDevice);

    LOG_INFO("AppId: {0}, Device: {1:X}", InApplicationId, (size_t) InDevice);
    LOG_INFO("SDK: {0:x}", (unsigned int) InSDKVersion);
    LOG_INFO(L"InApplicationDataPath {0}", std::wstring(InApplicationDataPath));

    D3D12Device = InDevice;
    _d3d12DeviceDestroyed = false;
    State::Instance().currentD3D12Device = InDevice;
    D3D12Hooks::HookDevice(InDevice);
    LOG_INFO("Device hooks done");

    State::Instance().nvngxDx12Inited = true;

    UpscalerInputsDx12::Init(InDevice);
    LOG_INFO("Init done");

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_Init(unsigned long long InApplicationId,
                                                    const wchar_t* InApplicationDataPath, ID3D12Device* InDevice,
                                                    NVSDK_NGX_Version InSDKVersion)
{
    LOG_FUNC();
    _clients.Add(_ReturnAddress());

    NVSDK_NGX_FeatureCommonInfo localFeatureInfo = {};

    if (!_skipInit)
        UpdateInitPaths(&localFeatureInfo);

    DlssNr::AmdBridge::EnsureNgxHost(InDevice, State::Instance().currentCommandQueue);
    if (Config::Instance()->DLSSEnabled.value_or_default() && !_skipInit)
    {
        if (Config::Instance()->UseGenericAppIdWithDlss.value_or_default())
            InApplicationId = app_id_override;

        if (NVNGXProxy::NVNGXModule() == nullptr)
            NVNGXProxy::InitNVNGX();

        if (NVNGXProxy::NVNGXModule() != nullptr && NVNGXProxy::D3D12_Init_Ext() != nullptr)
        {
            LOG_INFO("calling NVNGXProxy::D3D12_Init_Ext");

            auto result =
                NVNGXProxy::D3D12_Init_Ext()(InApplicationId, InApplicationDataPath, NVNGXProxy::ForModule(InDevice),
                                             InSDKVersion, &localFeatureInfo);

            LOG_INFO("calling NVNGXProxy::D3D12_Init_Ext result: {0:X}", (UINT) result);

            if (result == NVSDK_NGX_Result_Success)
                NVNGXProxy::SetDx12Inited(true);
        }
        else if (NVNGXProxy::NVNGXModule() != nullptr && NVNGXProxy::D3D12_Init() != nullptr)
        {
            LOG_INFO("calling NVNGXProxy::D3D12_Init");

            auto result = NVNGXProxy::D3D12_Init()(InApplicationId, InApplicationDataPath,
                                                   NVNGXProxy::ForModule(InDevice), InSDKVersion);

            LOG_INFO("calling NVNGXProxy::D3D12_Init result: {0:X}", (UINT) result);

            if (result == NVSDK_NGX_Result_Success)
                NVNGXProxy::SetDx12Inited(true);
        }
    }

    if (State::Instance().nvngxDx12Inited && InDevice == D3D12Device && !_d3d12DeviceDestroyed)
    {
        LOG_WARN("NVNGX already inited");
        return NVSDK_NGX_Result_Success;
    }

    // if (State::Instance().activeFgInput == FGInput::NvngxFG)
    //{
    //     Nvngx_FG::D3D12_Init(InApplicationId, InApplicationDataPath, InDevice, InFeatureInfo, InSDKVersion);
    // }

    ScopedInitDx12 scopedInit {};
    auto result =
        NVSDK_NGX_D3D12_Init_Ext(InApplicationId, InApplicationDataPath, InDevice, InSDKVersion, &localFeatureInfo);

    LOG_DEBUG("was called NVSDK_NGX_D3D12_Init_Ext");
    return result;
}

NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_Init_ProjectID(const char* InProjectId,
                                                              NVSDK_NGX_EngineType InEngineType,
                                                              const char* InEngineVersion,
                                                              const wchar_t* InApplicationDataPath,
                                                              ID3D12Device* InDevice, NVSDK_NGX_Version InSDKVersion,
                                                              const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo)
{
    LOG_FUNC();
    _clients.Add(_ReturnAddress());

    NVSDK_NGX_FeatureCommonInfo localFeatureInfo = {};

    if (InFeatureInfo != nullptr)
        std::memcpy(&localFeatureInfo, InFeatureInfo, sizeof(NVSDK_NGX_FeatureCommonInfo));

    if (!_skipInit)
        UpdateInitPaths(&localFeatureInfo);

    DlssNr::AmdBridge::EnsureNgxHost(InDevice, State::Instance().currentCommandQueue);
    if (Config::Instance()->DLSSEnabled.value_or_default() && !_skipInit)
    {
        if (Config::Instance()->UseGenericAppIdWithDlss.value_or_default())
            InProjectId = project_id_override;

        if (NVNGXProxy::NVNGXModule() == nullptr)
            NVNGXProxy::InitNVNGX();

        if (NVNGXProxy::NVNGXModule() != nullptr && NVNGXProxy::D3D12_Init_ProjectID() != nullptr)
        {
            LOG_INFO("calling NVNGXProxy::D3D12_Init_ProjectID");

            auto result =
                NVNGXProxy::D3D12_Init_ProjectID()(InProjectId, InEngineType, InEngineVersion, InApplicationDataPath,
                                                   NVNGXProxy::ForModule(InDevice), InSDKVersion, &localFeatureInfo);

            LOG_INFO("calling NVNGXProxy::D3D12_Init_ProjectID result: {0:X}", (UINT) result);

            if (result == NVSDK_NGX_Result_Success)
                NVNGXProxy::SetDx12Inited(true);
        }
    }

    LOG_INFO("InProjectId: {0}", InProjectId);
    LOG_INFO("InEngineType: {0}", (int) InEngineType);
    LOG_INFO("InEngineVersion: {0}", InEngineVersion);

    State::Instance().NVNGX_ProjectId = std::string(InProjectId);
    State::Instance().NVNGX_Engine = InEngineType;
    State::Instance().NVNGX_EngineVersion = std::string(InEngineVersion);

    if (State::Instance().nvngxDx12Inited && InDevice == D3D12Device && !_d3d12DeviceDestroyed)
    {
        LOG_WARN("NVNGX already inited");
        return NVSDK_NGX_Result_Success;
    }

    ScopedInitDx12 scopedInit {};
    auto result = NVSDK_NGX_D3D12_Init_Ext(0x1337, InApplicationDataPath, InDevice, InSDKVersion, &localFeatureInfo);
    return result;
}

// Not sure about this one, original nvngx does not export this method
NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_Init_with_ProjectID(
    const char* InProjectId, NVSDK_NGX_EngineType InEngineType, const char* InEngineVersion,
    const wchar_t* InApplicationDataPath, ID3D12Device* InDevice, const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
    NVSDK_NGX_Version InSDKVersion)
{
    LOG_FUNC();
    _clients.Add(_ReturnAddress());

    LOG_INFO("InProjectId: {0}", InProjectId);
    LOG_INFO("InEngineType: {0}", (int) InEngineType);
    LOG_INFO("InEngineVersion: {0}", InEngineVersion);

    State::Instance().NVNGX_ProjectId = std::string(InProjectId);
    State::Instance().NVNGX_Engine = InEngineType;
    State::Instance().NVNGX_EngineVersion = std::string(InEngineVersion);

    if (State::Instance().nvngxDx12Inited && InDevice == D3D12Device && !_d3d12DeviceDestroyed)
    {
        LOG_WARN("NVNGX already inited");
        return NVSDK_NGX_Result_Success;
    }

    auto result = NVSDK_NGX_D3D12_Init_Ext(0x1337, InApplicationDataPath, InDevice, InSDKVersion, InFeatureInfo);

    return result;
}

NVSDK_NGX_Result NVNGXDx12InputInit(const char* InProjectId, NVSDK_NGX_EngineType InEngineType,
                                    const char* InEngineVersion, const wchar_t* InApplicationDataPath,
                                    ID3D12Device* InDevice, const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                    NVSDK_NGX_Version InSDKVersion)
{
    ScopedInitDx12 scopedInit {};
    return NVSDK_NGX_D3D12_Init_with_ProjectID(InProjectId, InEngineType, InEngineVersion, InApplicationDataPath,
                                               InDevice, InFeatureInfo, InSDKVersion);
}

#pragma endregion

void NVNGXDx12DeviceDestroyed(IUnknown* device)
{
    if (D3D12Device == device)
        _d3d12DeviceDestroyed = true;
}

#pragma region DLSS Shutdown Calls

NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_Shutdown(void)
{
    if (!_clients.Remove(_ReturnAddress()))
        return NVSDK_NGX_Result_Success;

    shutdown = true;
    State::Instance().nvngxDx12Inited = false;

    if (const auto feature = State::Instance().currentFeature)
    {
        const bool usesDx12Dlss = feature->GetUpscalerType() == Upscaler::DLSS && feature->Api() == API::DX12;

        if (usesDx12Dlss)
        {
            if (const auto dlssFeature = dynamic_cast<DLSSFeatureDx12*>(feature))
                dlssFeature->Shutdown(D3D12Device);
        }
    }

    D3D12Device = nullptr;
    State::Instance().currentFeature = nullptr;

    // Unhooking and cleaning stuff causing issues during shutdown.
    // Disabled for now to check if it cause any issues
    // UnhookAll();

    // Added `&& !State::Instance().isShuttingDown` hack for crash on exit
    if (Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::IsDx12Inited() &&
        NVNGXProxy::D3D12_Shutdown() != nullptr && !State::Instance().isShuttingDown)
    {
        auto result = NVNGXProxy::D3D12_Shutdown()();
        NVNGXProxy::SetDx12Inited(false);
    }

    // Unhooking and cleaning stuff causing issues during shutdown.
    // Disabled for now to check if it cause any issues
    // HooksDx::UnHook();

    // Disabled to prevent crash
    if (State::Instance().currentFG != nullptr && State::Instance().activeFgInput == FGInput::Upscaler)
    {
        if (State::Instance().isShuttingDown)
            State::Instance().currentFG->Shutdown();
        else
            State::Instance().currentFG->DestroyFGContext();

        State::Instance().clearCapturedHudlesses = true;
    }

    shutdown = false;

    if (State::Instance().activeFgNvngx != FGNvngxReplacement::None)
    {
        Nvngx_FG::D3D12_Shutdown();
    }

    Nvngx_RR::ShutdownDx12(nullptr);

    State::Instance().nvngxDx12Inited = false;

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_Shutdown1(ID3D12Device* InDevice)
{
    if (!_clients.Remove(_ReturnAddress()))
        return NVSDK_NGX_Result_Success;

    shutdown = true;
    State::Instance().nvngxDx12Inited = false;

    if (State::Instance().activeFgNvngx != FGNvngxReplacement::None)
    {
        Nvngx_FG::D3D12_Shutdown1(InDevice);
    }

    Nvngx_RR::ShutdownDx12(InDevice);

    // Added `&& !State::Instance().isShuttingDown` hack for crash on exit
    if (Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::IsDx12Inited() &&
        NVNGXProxy::D3D12_Shutdown1() != nullptr && !State::Instance().isShuttingDown)
    {
        unsigned int remaining = 0;
        auto result = NVNGXProxy::D3D12_Shutdown1()(InDevice, &remaining);
        NVNGXProxy::SetDx12Inited(false);
    }

    return NVSDK_NGX_D3D12_Shutdown();
}

#pragma endregion

#pragma region DLSS Parameter Calls

/**
 * @brief [Deprecated NGX API] Superceeded by NVSDK_NGX_AllocateParameters and NVSDK_NGX_GetCapabilityParameters.
 *
 * Retrieves a common NVSDK parameter map for providing params to the SDK. The lifetime of this
 * map is NOT managed by the application. It is expected to be managed internally by the SDK.
 */
NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_GetParameters(NVSDK_NGX_Parameter** OutParameters)
{
    LOG_FUNC();

    if (OutParameters == nullptr)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    // If DLSS is enabled and the real DLSS module is loaded, get native NGX table
    if (Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::NVNGXModule() != nullptr &&
        NVNGXProxy::IsDx12Inited() && NVNGXProxy::D3D12_GetParameters() != nullptr)
    {
        LOG_INFO("Calling NVNGXProxy::D3D12_GetParameters");
        auto result = NVNGXProxy::D3D12_GetParameters()(OutParameters);
        LOG_INFO("Calling NVNGXProxy::D3D12_GetParameters result: {0:X}, ptr: {1:X}", (UINT) result,
                 (UINT64) *OutParameters);

        // Copy OptiScaler config to real NGX param table
        if (result == NVSDK_NGX_Result_Success)
        {
            InitNGXParameters(*OutParameters, API::DX12);
            SetNGXParamAllocType(*(*OutParameters), NGX_AllocTypes::NVPersistent);
            return NVSDK_NGX_Result_Success;
        }
    }

    // Get custom parameters if using custom backend
    static NVNGX_Parameters oldParams = NVNGX_Parameters(API::DX12, true);
    *OutParameters = &oldParams;
    InitNGXParameters(*OutParameters, API::DX12);

    LOG_DEBUG("Returning custom Opti parameters");

    return NVSDK_NGX_Result_Success;
}

/**
 * @brief Allocates a new NVSDK parameter map pre-populated with NGX capabilities and information about available
 * features. The output parameter map may also be used in the same ways as a parameter map allocated with
 * AllocateParameters(). The lifetime of this map is managed by the calling application with DestroyParameters().
 */
NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_GetCapabilityParameters(NVSDK_NGX_Parameter** OutParameters)
{
    LOG_FUNC();

    if (OutParameters == nullptr)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    // Get native DLSS params if DLSS is enabled and the module is loaded
    if (Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::NVNGXModule() != nullptr &&
        NVNGXProxy::IsDx12Inited() && NVNGXProxy::D3D12_GetCapabilityParameters() != nullptr)
    {
        LOG_INFO("Calling NVNGXProxy::D3D12_GetCapabilityParameters");
        auto result = NVNGXProxy::D3D12_GetCapabilityParameters()(OutParameters);
        LOG_INFO("Calling NVNGXProxy::D3D12_GetCapabilityParameters result: {0:X}, ptr: {1:X}", (UINT) result,
                 (UINT64) *OutParameters);

        if (result == NVSDK_NGX_Result_Success)
        {
            // Init external NGX table with current configuration and mark as dynamic+external
            InitNGXParameters(*OutParameters, API::DX12);
            SetNGXParamAllocType(*(*OutParameters), NGX_AllocTypes::NVDynamic);
            return NVSDK_NGX_Result_Success;
        }
    }

    // Get custom parameters if using custom backend
    auto& params = *(new NVNGX_Parameters(API::DX12, false));
    InitNGXParameters(&params, API::DX12);
    *OutParameters = &params;

    LOG_DEBUG("Returning custom Opti parameters");

    return NVSDK_NGX_Result_Success;
}

/**
 * @brief Allocates a new parameter map used to provide parameters needed by the DLSS API. The lifetime of this map
 * is managed by the calling application with DestroyParameters().
 */
NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_AllocateParameters(NVSDK_NGX_Parameter** OutParameters)
{
    LOG_FUNC();

    if (OutParameters == nullptr)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    if (Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::NVNGXModule() != nullptr &&
        NVNGXProxy::IsDx12Inited() && NVNGXProxy::D3D12_AllocateParameters() != nullptr)
    {
        LOG_INFO("Calling NVNGXProxy::D3D12_AllocateParameters");
        auto result = NVNGXProxy::D3D12_AllocateParameters()(OutParameters);
        LOG_INFO("Calling NVNGXProxy::D3D12_AllocateParameters result: {0:X}, ptr: {1:X}", (UINT) result,
                 (UINT64) *OutParameters);

        if (result == NVSDK_NGX_Result_Success)
        {
            SetNGXParamAllocType(*(*OutParameters), NGX_AllocTypes::NVDynamic);
            return result;
        }
    }

    auto* params = new NVNGX_Parameters(API::DX12, false);
    *OutParameters = params;

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters)
{
    LOG_FUNC();

    if (InParameters == nullptr)
        return NVSDK_NGX_Result_Fail;

    InitNGXParameters(InParameters, API::DX12);

    if (State::Instance().activeFgNvngx != FGNvngxReplacement::None)
    {
        Nvngx_FG::D3D12_PopulateParameters_Impl(InParameters);
    }

    return NVSDK_NGX_Result_Success;
}

/**
 * @brief Destroys a given input parameter map created with AllocateParameters or GetCapabilityParameters.
 Must not be called on maps returned by GetParameters(). Unsupported tables will not be freed.
 */
NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_DestroyParameters(NVSDK_NGX_Parameter* InParameters)
{
    LOG_FUNC();

    if (InParameters == nullptr)
        return NVSDK_NGX_Result_Fail;

    const bool isUsingDlss = Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::NVNGXModule();
    const bool success = TryDestroyNGXParameters(InParameters, NVNGXProxy::D3D12_DestroyParameters());

    if (isUsingDlss)
        UpscalerInputsDx12::Reset();

    return success ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
}

#pragma endregion

#pragma region DLSS Feature Calls

static Upscaler GetUpscalerBackend()
{
    if (Config::Instance()->Dx12Upscaler.has_value())
    {
        const Upscaler upscaler = Config::Instance()->Dx12Upscaler.value();

        // FSR-RR and OpenRR are only ever created for Ray Reconstruction requests and OpenSR is decided per Super
        // Resolution request (OpenSrBackend): the regular FFX backend for ordinary upscaling requests
        if (upscaler == Upscaler::FSR_RR || upscaler == Upscaler::OpenNrRr || upscaler == Upscaler::OpenSr)
            return Upscaler::FFX;

        return upscaler;
    }

    auto primaryGpu = IdentifyGpu::getPrimaryGpu();

    if (primaryGpu.fsr4Support != FSR4Support::None)
        return Upscaler::FFX;

    // Opti's own inputs don't start NVIDIA's runtime, DLSS is the default only when it starts
    if (primaryGpu.dlssCapable && Config::Instance()->DLSSEnabled.value_or_default() && D3D12Device != nullptr &&
        NVNGXProxy::InitDx12(D3D12Device))
    {
        return Upscaler::DLSS;
    }

    // The AmdPreSr NeuralHub host arms NGX DLSS on an AMD GPU as well, once its
    // present publish and evaluate gates are written (AmdPreSr::ArmDlssNgx).
    if (State::Instance().NeuralHubArmOk && NVNGXProxy::IsDx12Inited())
        return Upscaler::DLSS;

    return Upscaler::XeSS;
}

// OpenSR for a DLSS Super Resolution request when [OpenSR] Enabled (or the menu's pick, saved as Dx12Upscaler=opensr)
// and the runtime takes this GPU, an nvngx_dlss.dll it knows and the game's flags and sizes; otherwise `fallback`.
static Upscaler OpenSrBackend(NVSDK_NGX_Parameter* params, Upscaler fallback)
{
    const auto& cfg = *Config::Instance();
    const bool wanted = cfg.OpenSrEnabled.value_or_default() ||
                        (cfg.Dx12Upscaler.has_value() && cfg.Dx12Upscaler.value() == Upscaler::OpenSr);

    if (!wanted || IdentifyGpu::getPrimaryGpu().vendorId == VendorId::Nvidia || D3D12Device == nullptr)
        return fallback;

    if (!OpenSr::Usable(D3D12Device->GetAdapterLuid()))
    {
        LOG_INFO("OpenSR not used: {}", OpenSr::Reason());
        return fallback;
    }

    int flags = 0;
    unsigned int width = 0, height = 0, outWidth = 0, outHeight = 0;
    params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &flags);
    params->Get(NVSDK_NGX_Parameter_Width, &width);
    params->Get(NVSDK_NGX_Parameter_Height, &height);
    params->Get(NVSDK_NGX_Parameter_OutWidth, &outWidth);
    params->Get(NVSDK_NGX_Parameter_OutHeight, &outHeight);

    if (const auto why = OpenSr::Refusal(flags, width, height, outWidth, outHeight); !why.empty())
    {
        LOG_INFO("OpenSR not used for this feature: {}", why);
        ImGui::InsertNotification({ ImGuiToastType::Info, 8000, "OpenSR not used: %s",
                                    MenuLocale::Status(why).c_str() });
        return fallback;
    }

    return Upscaler::OpenSr;
}

static bool EnsureD3D12Device(ID3D12GraphicsCommandList* cmdList)
{
    ID3D12Device* cmdListDevice = nullptr;
    if (FAILED(cmdList->GetDevice(IID_PPV_ARGS(&cmdListDevice))) || !cmdListDevice)
    {
        if (D3D12Device)
            return true;

        LOG_ERROR("Can't get Dx12Device from InCmdList!");
        return false;
    }

    // Not owned, like the device from Init
    cmdListDevice->Release();

    // Features have to be created on the device of the command list they're evaluated with
    if (D3D12Device != cmdListDevice)
    {
        if (D3D12Device != nullptr && !_d3d12DeviceDestroyed)
            LOG_WARN("Init device {:X} isn't InCmdList's, using {:X}", (size_t) D3D12Device, (size_t) cmdListDevice);

        D3D12Device = cmdListDevice;
        _d3d12DeviceDestroyed = false;
    }

    return true;
}

static NVSDK_NGX_Result TryEvaluateOptiFeature(ID3D12GraphicsCommandList* InCmdList,
                                               const NVSDK_NGX_Handle* InFeatureHandle,
                                               NVSDK_NGX_Parameter* InParameters,
                                               PFN_NVSDK_NGX_ProgressCallback InCallback);

static NVSDK_NGX_Result TryCreateOptiFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                             NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    State& state = State::Instance();
    const Config& cfg = *Config::Instance();

    state.api = DX12;

    const uint32_t handleId = IFeature::GetNextHandleId();
    LOG_INFO("Creating OptiScaler feature, HandleId: {}", handleId);

    if (EnsureD3D12Device(InCmdList))
        DlssNr::AmdBridge::EnsureNgxHost(D3D12Device, state.currentCommandQueue);

    // Determine backend name
    const bool rayReconstruction = InFeatureID == NVSDK_NGX_Feature_RayReconstruction;
    Upscaler upscalerBackend;
    if (!rayReconstruction)
    {
        upscalerBackend = OpenSrBackend(InParameters, GetUpscalerBackend());
        LOG_INFO("Creating {} upscaler feature", UpscalerDisplayName(upscalerBackend));
    }
    else
    {
        DLSSDFeature::SyncCreateParams(InParameters);

        const auto primaryGpu = IdentifyGpu::getPrimaryGpu();

        // A regular upscaler picked for ray reconstruction or a custom DLSSD (custom/<name>/dlssd or a plugin)
        // goes first, as on NVIDIA
        const bool upstreamRR = primaryGpu.vendorId == VendorId::Nvidia || Nvngx_RR::Regular().has_value() ||
                                Nvngx_RR::Selected(API::DX12) != nullptr;

        const bool dlssdCapable = state.NeuralHubArmOk && state.NVNGX_DLSSD_Path.has_value();
        const Upscaler preferredUpscaler = GetUpscalerBackend();
        const bool preferDlssd =
            dlssdCapable && (preferredUpscaler == Upscaler::DLSS || preferredUpscaler == Upscaler::DLSSD ||
                             !FfxApiProxy::IsDenoiserApiImplementedDx12());

        if (upstreamRR)
        {
            upscalerBackend = Nvngx_RR::Backend(API::DX12);
            LOG_INFO("Creating {} feature for Ray Reconstruction", UpscalerDisplayName(upscalerBackend));
        }
        // OpenRR when enabled and the runtime takes this GPU and nvngx_dlssd.dll
        else if (cfg.OpenNrRrEnabled.value_or_default() && D3D12Device && OpenNrRr::SplitReady() &&
                 OpenNrRr::Usable(D3D12Device->GetAdapterLuid()))
        {
            upscalerBackend = Upscaler::OpenNrRr;
            LOG_INFO("Creating OpenRR (Ray Reconstruction) feature");
        }
        else if (preferDlssd)
        {
            if (cfg.OpenNrRrEnabled.value_or_default())
                LOG_INFO("OpenRR not used: {}", OpenNrRr::SplitReady()
                                                    ? OpenNrRr::Reason()
                                                    : "the game's command lists are not split proxies");

            upscalerBackend = Upscaler::DLSSD;
            LOG_INFO("Creating DLSSD (Ray Reconstruction) feature");
        }
        else
        {
            if (cfg.OpenNrRrEnabled.value_or_default())
                LOG_INFO("OpenRR not used: {}", OpenNrRr::SplitReady()
                                                    ? OpenNrRr::Reason()
                                                    : "the game's command lists are not split proxies");

            upscalerBackend = Upscaler::FSR_RR;
            LOG_INFO("Creating FSR_RR (Ray Regeneration) feature");
        }

        state.rrHandles.insert(handleId);
    }

    // Root signature restoration setup
    const bool restoreCompute = cfg.RestoreComputeSignature.value_or_default();
    const bool restoreGraphics = cfg.RestoreGraphicSignature.value_or_default();
    const bool shouldRestoreSigs = restoreCompute || restoreGraphics;

    // To avoid capturing the upscaler creation
    D3D12Hooks::SetRootSignatureTracking(false);

    if (shouldRestoreSigs)
        D3D12Hooks::HookToCommandListLate(InCmdList);

    // Create context entry
    Dx12Contexts[handleId] = {};

    // Retrieve feature implementation
    if (!FeatureProvider_Dx12::GetFeature(upscalerBackend, handleId, InParameters, &Dx12Contexts[handleId].feature,
                                          rayReconstruction))
    {
        LOG_ERROR("Failed to retrieve feature implementation for '{}'", UpscalerDisplayName(upscalerBackend));

        D3D12Hooks::SetRootSignatureTracking(true);

        Dx12Contexts.erase(handleId);
        state.rrHandles.erase(handleId);
        return NVSDK_NGX_Result_Fail;
    }

    // Ensure D3D12 device
    if (!EnsureD3D12Device(InCmdList))
    {
        LOG_ERROR("Failed to acquire D3D12 device");

        D3D12Hooks::SetRootSignatureTracking(true);

        // Partial cleanup � handle is allocated but context is incomplete
        Dx12Contexts.erase(handleId);
        state.rrHandles.erase(handleId);
        return NVSDK_NGX_Result_Fail;
    }

    // Assign handle
    *OutHandle = new NVSDK_NGX_Handle { handleId };

    state.autoExposure.reset();

    IFeature_Dx12* feature = Dx12Contexts[handleId].feature.get();

    // Initialize feature
    if (feature->Init(D3D12Device, InCmdList, InParameters))
    {
        Dx12Contexts[handleId].featureKey = upscalerBackend;
        Dx12Contexts[handleId].featureID = InFeatureID;
        state.currentFeature = feature;
        evalCounter = 0;
        UpscalerInputsDx12::Reset();
        DlssNr::AmdBridge::ReserveForUpscaler(D3D12Device, feature->RenderWidth(), feature->RenderHeight(),
                                              feature->DisplayWidth(), feature->DisplayHeight(),
                                              upscalerBackend == Upscaler::OpenNrRr);
    }
    else
    {
        LOG_ERROR("Feature '{}' initialization failed", UpscalerDisplayName(upscalerBackend));
        Upscaler& newBackend = Dx12Contexts[handleId].newBackend;

        if (!rayReconstruction)
            newBackend = Upscaler::FSR21;

        Dx12Contexts[handleId].featureID = InFeatureID;

        if (upscalerBackend == Upscaler::OpenSr)
        {
            newBackend = Upscaler::FFX;
            ImGui::InsertNotification(
                { ImGuiToastType::Warning, 10000, "OpenSR did not start, FSR instead (see the log)" });
            Dx12Contexts[handleId].featureKey = newBackend;
            state.changeBackend[handleId] = true;
        }
        // OpenRR falls back to the provider Ray Reconstruction would have had without it
        else if (upscalerBackend == Upscaler::OpenNrRr)
        {
            OpenNrRr::InitFailed();
            newBackend = FfxApiProxy::IsDenoiserApiImplementedDx12() ? Upscaler::FSR_RR : Upscaler::FSR21;
            Dx12Contexts[handleId].featureKey = newBackend;
            state.changeBackend[handleId] = true;
        }
        // FSR-RR that does not start hands Ray Reconstruction to OpenRR when the runtime takes this GPU, even
        // with OpenRR switched off, else FSR 2.1.2
        else if (upscalerBackend == Upscaler::FSR_RR)
        {
            if (IdentifyGpu::getPrimaryGpu().vendorId != VendorId::Nvidia && OpenNrRr::SplitReady() &&
                OpenNrRr::Usable(D3D12Device->GetAdapterLuid()))
            {
                LOG_INFO("FSR-RR did not initialise, trying OpenRR");
                newBackend = Upscaler::OpenNrRr;
            }
            else
            {
                newBackend = Upscaler::FSR21;
            }

            Dx12Contexts[handleId].featureKey = newBackend;
            state.changeBackend[handleId] = true;
        }
        else
        {
            Dx12Contexts[handleId].featureKey = rayReconstruction ? upscalerBackend : newBackend;

            // The FSR fallback isn't retried
            state.changeBackend[handleId] = !rayReconstruction || Nvngx_RR::InitFailed(feature);
        }
    }

    // Restore root signatures
    if (shouldRestoreSigs)
        D3D12Hooks::RestoreRoot(InCmdList);

    D3D12Hooks::SetRootSignatureTracking(true);

    if (state.activeFgInput == FGInput::Upscaler)
        state.fgChanged = true;

    return NVSDK_NGX_Result_Success;
}

/**
 * @brief Instantiates a new feature based on the given unique feature ID and param table and
 * provides a handle used to reference the feature elsewhere in the API. Currently supports
 * various TSR and Frame Generation algorithms, including a special case for DLSS-RR passthrough.
 */
static NVSDK_NGX_Result D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                            NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    LOG_FUNC();

    if (!InCmdList)
    {
        LOG_ERROR("InCmdList is null");
        return NVSDK_NGX_Result_Fail;
    }

    if (!OutHandle)
    {
        LOG_ERROR("OutHandle is null");
        return NVSDK_NGX_Result_Fail;
    }

    const State& state = State::Instance();
    const Config& cfg = *Config::Instance();

    // DLSSG replacements passthrough
    if (State::Instance().activeFgNvngx != FGNvngxReplacement::None && Nvngx_FG::isDx12Available() &&
        InFeatureID == NVSDK_NGX_Feature_FrameGeneration)
    {
        LOG_INFO("Passthrough to DLSSG Replacement's CreateFeature for FrameGeneration");

        NVSDK_NGX_Result res = Nvngx_FG::D3D12_CreateFeature(InCmdList, InFeatureID, InParameters, OutHandle);

        if (*OutHandle)
        {
            LOG_INFO("Created modded DLSSG feature with HandleId: {}", (*OutHandle)->Id);
            RememberFeature((*OutHandle)->Id, InFeatureID, InParameters);
        }

        return res;
    }

    // Native DLSS passthrough (exclude SuperSampling and RayReconstruction)
    if (InFeatureID != NVSDK_NGX_Feature_SuperSampling && InFeatureID != NVSDK_NGX_Feature_RayReconstruction)
    {
        if (cfg.DLSSEnabled.value_or_default() && NVNGXProxy::InitDx12(D3D12Device) &&
            NVNGXProxy::D3D12_CreateFeature() != nullptr)
        {
            LOG_INFO("Passthrough to native NGX CreateFeature for feature {}", (int) InFeatureID);

            NVSDK_NGX_Result res = Util::RunWithStackHeadroom(
                [&]
                {
                    return NVNGXProxy::D3D12_CreateFeature()(NVNGXProxy::ForModule(InCmdList), InFeatureID,
                                                             InParameters, OutHandle);
                });

            if (*OutHandle)
            {
                LOG_INFO("Native CreateFeature success, HandleId: {}", (*OutHandle)->Id);
                RememberFeature((*OutHandle)->Id, InFeatureID, InParameters);
            }
            else
            {
                LOG_INFO("Native CreateFeature failed: 0x{:X}", (uint32_t) res);
            }

            return res;
        }

        LOG_WARN("Native DLSS passthrough not available for feature {}", (int) InFeatureID);
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    }

    // OptiScaler internal handling (SuperSampling or RayReconstruction)
    auto tryResult = TryCreateOptiFeature(InCmdList, InFeatureID, InParameters, OutHandle);

    if (tryResult == NVSDK_NGX_Result_Success)
        RememberFeature((*OutHandle)->Id, InFeatureID, InParameters);

    return tryResult;
}

NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList,
                                                             NVSDK_NGX_Feature InFeatureID,
                                                             NVSDK_NGX_Parameter* InParameters,
                                                             NVSDK_NGX_Handle** OutHandle)
{
    return Util::RunWithStackHeadroom([&]
                                      { return D3D12_CreateFeature(InCmdList, InFeatureID, InParameters, OutHandle); });
}

static NVSDK_NGX_Result D3D12_ReleaseFeature(NVSDK_NGX_Handle* InHandle)
{
    LOG_FUNC();

    if (!InHandle)
        return NVSDK_NGX_Result_Success;

    // Capture the actual native/GPU state before any release-side cleanup.
    // Diagnostic only: do not infer that game-owned work has retired here.
    if (!shutdown)
        DlssNr::AmdBridge::TraceContextRelease(InHandle->Id, false);

    // Before any feature's resources are freed, drop the exposure scan's references to whatever it
    // captured. The scan AddRef's candidates and never released them; a Streamline/DLSS-D resource it
    // pinned would otherwise be used after its heap is freed here -- the Cyberpunk device-removal.
    // Capture is gated on NR being enabled (not the scan source), so this drops whatever was captured
    // whenever NR is on; a no-op only when NR is off.
    DlssNr::ExposureScan::ReleaseTrackedResources();

    auto handleId = InHandle->Id;

    // Clean up framegen
    if (State::Instance().currentFG != nullptr && State::Instance().activeFgInput == FGInput::Upscaler)
    {
        State::Instance().fgChanged = true;
        State::Instance().currentFG->DestroyFGContext();
        State::Instance().clearCapturedHudlesses = true;
        UpscalerInputsDx12::Reset();
    }

    if (!shutdown)
    {
        LOG_INFO("releasing feature with id {0}", handleId);
        Util::NoteFeature(std::format("handle {} released", handleId));
    }

    // OptiScaler handles start after this offset. If it's outside this range, it doesn't belong to OptiScaler.
    if (handleId < DLSS_MOD_ID_OFFSET)
    {
        if (Config::Instance()->DLSSEnabled.value_or_default() && NVNGXProxy::D3D12_ReleaseFeature() != nullptr)
        {
            if (!shutdown)
                LOG_INFO("calling D3D12_ReleaseFeature for ({0})", handleId);

            // Clean up real DLSS feature
            auto result = NVNGXProxy::D3D12_ReleaseFeature()(InHandle);

            if (!shutdown)
                LOG_INFO("D3D12_ReleaseFeature result for ({0}): {1:X}", handleId, (UINT) result);

            return result;
        }
        else
        {
            if (!shutdown)
                LOG_INFO("D3D12_ReleaseFeature not available for ({0})", handleId);

            return NVSDK_NGX_Result_FAIL_FeatureNotFound;
        }
    }
    // Clean up OptiScaler feature with framegen
    else if (State::Instance().activeFgNvngx != FGNvngxReplacement::None && handleId >= NVNGX_PROVIDER_ID_OFFSET)
    {
        LOG_INFO("D3D12_ReleaseFeature modded DLSSG with HandleId: {0}", handleId);
        return Nvngx_FG::D3D12_ReleaseFeature(InHandle);
    }

    // Remove feature from context map
    if (auto it = Dx12Contexts.find(handleId); it != Dx12Contexts.end())
    {
        auto& entry = it->second;

        if (auto* deviceContext = entry.feature.get())
        {
            // Clear global reference if it matches
            if (deviceContext == State::Instance().currentFeature)
                State::Instance().currentFeature = nullptr;

            // Streamline before 2.9 releases on a resize with the last frames still on the GPU. A real NGX feature
            // goes now, before the game can shut NGX down.
            const auto type = deviceContext->GetUpscalerType();
            if (!shutdown && type != Upscaler::DLSS && type != Upscaler::DLSSD)
            {
                deviceContext->ReleaseMenu();
                DeferredRelease::Enqueue([feature = entry.feature.release()]() { delete feature; });
            }

            Dx12Contexts.erase(it);
            if (!shutdown)
                DlssNr::AmdBridge::TraceContextRelease(handleId, true);
        }

        State::Instance().rrHandles.erase(handleId);
    }
    else
    {
        // Fallback Error Handling
        if (!shutdown)
            LOG_ERROR("can't release feature with id {0}!", handleId);
    }

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_ReleaseFeature(NVSDK_NGX_Handle* InHandle)
{
    return Util::RunWithStackHeadroom([&] { return D3D12_ReleaseFeature(InHandle); }, Util::FrameStackHeadroom);
}

/**
 * @brief Used by the client application to check for feature support.
 * @param Adapter Device the feature is for.
 * @param FeatureDiscoveryInfo Specifies the feature being queried.
 * @param OutSupported Used to indicate whether a feature is supported and its requirements.
 */
NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_GetFeatureRequirements(
    IDXGIAdapter* Adapter, const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
    NVSDK_NGX_FeatureRequirement* OutSupported)
{
    if (FeatureDiscoveryInfo == nullptr || OutSupported == nullptr)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    LOG_DEBUG("for ({0})", (int) FeatureDiscoveryInfo->FeatureID);

    if (FeatureDiscoveryInfo->FeatureID == NVSDK_NGX_Feature_RayReconstruction)
        State::Instance().rrRequested = true;

    if (auto customRR = FeatureDiscoveryInfo->FeatureID == NVSDK_NGX_Feature_RayReconstruction
                            ? Nvngx_RR::Selected(API::DX12)
                            : nullptr;
        customRR != nullptr)
    {
        if (customRR->ngx.D3D12_GetFeatureRequirements != nullptr)
            return customRR->ngx.D3D12_GetFeatureRequirements(Adapter, FeatureDiscoveryInfo, OutSupported);

        return Nvngx_RR::ReportSupported(OutSupported);
    }

    // A regular upscaler picked for ray reconstruction
    if (FeatureDiscoveryInfo->FeatureID == NVSDK_NGX_Feature_RayReconstruction && Nvngx_RR::Offered(API::DX12))
        return Nvngx_RR::ReportSupported(OutSupported);

    const bool isUpscaling = FeatureDiscoveryInfo->FeatureID == NVSDK_NGX_Feature_SuperSampling;
    const bool isFG = FeatureDiscoveryInfo->FeatureID == NVSDK_NGX_Feature_FrameGeneration;
    const bool neuralHubFg = DlssNr::AmdBridge::NeuralHubFgServed();
    const bool dlssgAdjacent =
        Nvngx_FG::isDx12Available() || State::Instance().activeFgInput == FGInput::DLSSG || neuralHubFg;

    if (isUpscaling || (isFG && dlssgAdjacent))
    {
        OutSupported->FeatureSupported = NVSDK_NGX_FeatureSupportResult_Supported;
        OutSupported->MinHWArchitecture = 0;

        // Some old windows 10 os version
        strcpy_s(OutSupported->MinOSVersion, "10.0.10240.16384");
        return NVSDK_NGX_Result_Success;
    }

    // FSR Ray Regen check
    if (IdentifyGpu::getPrimaryGpu().vendorId != VendorId::Nvidia &&
        FeatureDiscoveryInfo->FeatureID == NVSDK_NGX_Feature_RayReconstruction)
    {
        if (!FfxApiProxy::IsDenoiserReady())
            FfxApiProxy::InitFfxDx12();

        /* Somewhat flawed check. ffxQuery can't be used for RR to check support because
        this runs before the D3D12Device* is captured, and the newer FFX APIs require it
        to validate support. Slightly inconvenient, but actually a non-issue.

        InitNGXParameters() executes later, after the device is available, so full validation
        can be done there. All this does is allow the game to actually checks the params
        instead of failing early.
        */
        if (FfxApiProxy::IsSRReady(false) && FfxApiProxy::IsDenoiserReady())
        {
            LOG_DEBUG("Reporting support for DLSSD -> FSR Ray Regeneration");

            if (OutSupported == nullptr)
            {
                static auto tmp = NVSDK_NGX_FeatureRequirement();
                OutSupported = &tmp;
            }

            OutSupported->FeatureSupported = NVSDK_NGX_FeatureSupportResult_Supported;
            OutSupported->MinHWArchitecture = 0;
            strcpy_s(OutSupported->MinOSVersion, "10.0.10240.16384");
            return NVSDK_NGX_Result_Success;
        }
        else
            LOG_DEBUG("DLSSD -> FSR Ray Regeneration not supported");
    }

    if (Config::Instance()->DLSSEnabled.value_or_default() &&
        (IdentifyGpu::getPrimaryGpu().dlssCapable || State::Instance().NeuralHubArmOk) &&
        NVNGXProxy::NVNGXModule() == nullptr)
    {
        NVNGXProxy::InitNVNGX();
    }

    if (Config::Instance()->DLSSEnabled.value_or_default() &&
        (IdentifyGpu::getPrimaryGpu().dlssCapable || State::Instance().NeuralHubArmOk) &&
        NVNGXProxy::D3D12_GetFeatureRequirements() != nullptr)
    {
        LOG_DEBUG("D3D12_GetFeatureRequirements for ({0})", (int) FeatureDiscoveryInfo->FeatureID);
        auto result = NVNGXProxy::D3D12_GetFeatureRequirements()(Adapter, FeatureDiscoveryInfo, OutSupported);
        LOG_DEBUG("D3D12_GetFeatureRequirements result for ({0}): {1:X}", (int) FeatureDiscoveryInfo->FeatureID,
                  (UINT) result);

        return result;
    }
    else
    {
        LOG_DEBUG("D3D12_GetFeatureRequirements not available for ({0})", (int) FeatureDiscoveryInfo->FeatureID);
    }

    OutSupported->FeatureSupported = NVSDK_NGX_FeatureSupportResult_AdapterUnsupported;
    return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
}

// The game's colour, unscaled, over the bottom left of the output: [OpenSR] ShowInput and a feature that could not start
static void ShowInput(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Parameter* params, uint32_t width, uint32_t height)
{
    ID3D12Resource* color = nullptr;
    ID3D12Resource* output = nullptr;
    params->Get(NVSDK_NGX_Parameter_Color, &color);
    params->Get(NVSDK_NGX_Parameter_Output, &output);

    if (color == nullptr || output == nullptr || color == output)
        return;

    const auto in = color->GetDesc();
    const auto out = output->GetDesc();

    if (in.Format != out.Format)
    {
        static bool told = false;
        if (!std::exchange(told, true))
            LOG_WARN("ShowInput: colour format {} is not the output's {}", (int) in.Format, (int) out.Format);
        return;
    }

    const auto& cfg = *Config::Instance();
    const uint32_t w = std::min({ width, (uint32_t) in.Width, (uint32_t) out.Width });
    const uint32_t h = std::min({ height, in.Height, out.Height });

    D3D12_RESOURCE_BARRIER b[2] = {};
    b[0].Transition = { color, 0, (D3D12_RESOURCE_STATES) cfg.ColorResourceBarrier.value_or(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                        D3D12_RESOURCE_STATE_COPY_SOURCE };
    b[1].Transition = { output, 0, (D3D12_RESOURCE_STATES) cfg.OutputResourceBarrier.value_or(D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                        D3D12_RESOURCE_STATE_COPY_DEST };
    list->ResourceBarrier(2, b);

    const CD3DX12_TEXTURE_COPY_LOCATION dst(output, 0), src(color, 0);
    const uint32_t bottom = std::min(height, in.Height);
    const D3D12_BOX box { 0, bottom - h, 0, w, bottom, 1 };
    list->CopyTextureRegion(&dst, 0, out.Height - h, 0, &src, &box);

    std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
    std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
    list->ResourceBarrier(2, b);
}

static NVSDK_NGX_Result TryEvaluateOptiFeature(ID3D12GraphicsCommandList* InCmdList,
                                               const NVSDK_NGX_Handle* InFeatureHandle,
                                               NVSDK_NGX_Parameter* InParameters,
                                               PFN_NVSDK_NGX_ProgressCallback InCallback)
{
    State& state = State::Instance();
    const Config& cfg = *Config::Instance();
    const uint32_t handleId = InFeatureHandle->Id;

    auto ctxIt = Dx12Contexts.find(handleId);

    if (ctxIt == Dx12Contexts.end())
    {
        LOG_WARN("No context found for handle {}", handleId);
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;
    }

    ContextData<IFeature_Dx12>& ctxData = ctxIt->second;
    IFeature_Dx12* feature = ctxData.feature.get();

    if (feature == nullptr) // Prevent source api name flicker when dlssg is active
        state.setInputApiName = state.currentInputApiName;

    const auto targetApiName =
        !state.setInputApiName.has_value()
            ? (state.rrHandles.contains(handleId) ? ApiUpscalerInput::DLSSD_DX12 : ApiUpscalerInput::DLSS_DX12)
            : state.setInputApiName.value();

    if (state.currentInputApiName != targetApiName)
        state.currentInputApiName = targetApiName;

    state.setInputApiName.reset();
    evalCounter++;

    // Skip evaluation for the first N frames if configured
    if (cfg.SkipFirstFrames.has_value() && evalCounter < cfg.SkipFirstFrames.value())
        return NVSDK_NGX_Result_Success;

    // Root signature restoration setup
    const bool restoreCompute = cfg.RestoreComputeSignature.value_or_default();
    const bool restoreGraphics = cfg.RestoreGraphicSignature.value_or_default();
    const bool shouldRestoreSigs = restoreCompute || restoreGraphics;

    if (shouldRestoreSigs)
    {
        D3D12Hooks::HookToCommandListLate(InCmdList);

        if (!D3D12Hooks::CanRestoreRootSignature(InCmdList))
        {
            LOG_DEBUG("Skipping upscaling because can't restore root signature");
            return NVSDK_NGX_Result_Success;
        }
    }

    if (InCallback)
        LOG_INFO("Progress callback provided but unused in synchronous OptiScaler path");

    // Resolution change detection (only for upscalers that may require recreation)
    if (feature != nullptr)
    {
        const bool isFFX =
            feature->GetUpscalerType() == Upscaler::FFX || feature->GetUpscalerType() == Upscaler::FFX_on12;
        const bool isFSR31OrLater = isFFX && feature->Version() >= feature_version { 3, 1, 0 };

        // FSR 3.1 supports upscaleSize that doesn't need reinit to change output resolution
        if (!isFSR31OrLater && !feature->PadsToMaxUpscaleSize() && feature->UpdateOutputResolution(InParameters))
            state.changeBackend[handleId] = true;
    }

    // To avoid capturing potential upscaler change (creation) and then upscaling itself
    D3D12Hooks::SetRootSignatureTracking(false);

    // Backend change or recreation requested
    if (state.changeBackend[handleId])
    {
        UpscalerInputsDx12::Reset();

        auto successfulPhase = FeatureProvider_Dx12::ChangeFeature(ctxData.newBackend, D3D12Device, InCmdList,
                                                                   handleId, InParameters, &ctxData);
        feature = ctxData.feature.get();

        evalCounter = 0;

        if (ctxData.changeBackendCounter != 0 || !successfulPhase)
        {
            if (shouldRestoreSigs)
                D3D12Hooks::RestoreRoot(InCmdList);

            D3D12Hooks::SetRootSignatureTracking(true);
            return NVSDK_NGX_Result_Success;
        }
    }

    if (feature == nullptr)
    {
        LOG_DEBUG("trying to use released handle, returning NVSDK_NGX_Result_Success");

        if (shouldRestoreSigs)
            D3D12Hooks::RestoreRoot(InCmdList);

        D3D12Hooks::SetRootSignatureTracking(true);
        return NVSDK_NGX_Result_Success;
    }

    // Fallback to FSR 2.1.2 if feature failed to initialize and user didn't explicitly request it
    const bool rayReconstruction = state.rrHandles.contains(handleId);
    const auto configuredBackend =
        rayReconstruction ? Nvngx_RR::Backend(API::DX12) : cfg.Dx12Upscaler.value_or_default();

    bool backToDlssd = false;

    if (!feature->IsInited())
    {
        backToDlssd = rayReconstruction && Nvngx_RR::InitFailed(feature);

        // The last fallback isn't retried at once: the game's image goes to the output, unscaled
        if (rayReconstruction ? !backToDlssd : feature->GetUpscalerType() == Upscaler::FSR21)
        {
            if (ctxData.givenUp++ == 0)
            {
                LOG_ERROR("Feature '{}' failed to initialize, nothing left to try", feature->Name());
                ImGui::InsertNotification({ ImGuiToastType::Error, 10000, "Upscaler failed to run!" });
            }
            else if (ctxData.givenUp > 600)
            {
                // Whatever stopped it may have passed
                ctxData.givenUp = 1;
                state.changeBackend[handleId] = true;
            }

            // The menu offers another upscaler
            state.currentFeature = feature;

            ShowInput(InCmdList, InParameters, feature->RenderWidth(), feature->RenderHeight());

            if (shouldRestoreSigs)
                D3D12Hooks::RestoreRoot(InCmdList);

            D3D12Hooks::SetRootSignatureTracking(true);

            return NVSDK_NGX_Result_Success;
        }
    }

    if (!feature->IsInited() && (backToDlssd || configuredBackend != Upscaler::FSR21))
    {
        LOG_WARN("Feature '{}' failed to initialize", feature->Name());

        if (!rayReconstruction)
        {
            ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "Falling back to FSR 2.1.2" });
            ctxData.newBackend = Upscaler::FSR21;
        }

        state.changeBackend[handleId] = true;

        if (shouldRestoreSigs)
            D3D12Hooks::RestoreRoot(InCmdList);

        D3D12Hooks::SetRootSignatureTracking(true);

        return NVSDK_NGX_Result_Success;
    }

    state.currentFeature = feature;

    // Prepare upscaling inputs
    UpscalerInputsDx12::UpscaleStart(InCmdList, InParameters, feature);
    FSR3FG::SetUpscalerInputs(InCmdList, InParameters, feature);
    XeFGInputs::SetUpscalerInputs(InCmdList, InParameters, feature);

    // Evaluate the feature
    bool evalSuccess = false;
    {
        ScopedSkipHeapCapture skip {};
        evalSuccess = feature->Evaluate(InCmdList, InParameters);

        if (evalSuccess && cfg.OpenSrShowInput.value_or_default())
            ShowInput(InCmdList, InParameters, feature->RenderWidth(), feature->RenderHeight());

        // Resource tracking
        UpscalerInputsDx12::UpscaleEnd(InCmdList, InParameters, feature);
    }

    if (!evalSuccess)
    {
        // A feature that asked to be rebuilt from inside its own evaluate declined this one frame on
        // purpose and returns on the next: a preset change can land the render size past the
        // allocation ceiling the context was created with, and releasing those resources mid-frame
        // would pull them out from under command lists already submitted. The player sees the preset
        // apply normally, so reporting it as a failure only says the upscaler broke when it did not.
        if (state.changeBackend[handleId])
        {
            LOG_INFO("Feature '{}' declined this frame and asked to be rebuilt", feature->Name());
        }
        else
        {
            LOG_ERROR("Feature evaluation failed for '{}'", feature->Name());
            ImGui::InsertNotification({ ImGuiToastType::Error, 10000, "Upscaler failed to run!" });
        }
    }

    // Restore root signatures
    if (shouldRestoreSigs)
        D3D12Hooks::RestoreRoot(InCmdList);

    D3D12Hooks::SetRootSignatureTracking(true);

    return evalSuccess ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
}

/**
 * @brief Per-frame feature execution. Runs a feature (upscaler, framegen, etc.) on a given command list using a
 * preexisting feature instance referenced by a unique handle.
 */
static NVSDK_NGX_Result D3D12_EvaluateFeature(ID3D12GraphicsCommandList* InCmdList,
                                              const NVSDK_NGX_Handle* InFeatureHandle,
                                              NVSDK_NGX_Parameter* InParameters,
                                              PFN_NVSDK_NGX_ProgressCallback InCallback)
{
    if (!InFeatureHandle)
    {
        LOG_DEBUG("InFeatureHandle is null");
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;
    }

    if (!InCmdList)
    {
        LOG_ERROR("InCmdList is null");
        return NVSDK_NGX_Result_Fail;
    }

    const uint32_t handleId = InFeatureHandle->Id;
    LOG_DEBUG("EvaluateFeature - Handle: {}, CmdList: {:p}", handleId, (void*) InCmdList);

    const State& state = State::Instance();
    const Config& cfg = *Config::Instance();

    auto feature = HandleToFeature[handleId];
    static size_t evalWithoutFG = 0;
    bool fgCreated = std::any_of(HandleToFeature.begin(), HandleToFeature.end(),
                                 [](const auto& pair) { return pair.second == NVSDK_NGX_Feature_FrameGeneration; });

    static std::optional<float> lastDlssgCameraNear {};
    static std::optional<float> lastDlssgCameraFar {};

    if (feature == NVSDK_NGX_Feature_FrameGeneration)
    {
        evalWithoutFG = 0;

        int frameCount = 0;
        InParameters->Get("DLSSG.MultiFrameCount", &frameCount);

        // OpenFG 4X and up: Streamline runs 2X for the pacer, the count is the game's (the 1 it passes here flipped
        // the shared count every frame, and Anti-Lag 2 read it at the wrong moment now and then)
        if (const uint32_t own = OpenFG::PacerOwnFrames(); own > 0)
            frameCount = (int) own;
        State::Instance().SetDlssgDetectedInterpolationCount(frameCount);

        // MFG can evaluate once per generated frame, only the first one is a new game frame
        uint32_t frameIndex = 1;
        InParameters->Get("DLSSG.MultiFrameIndex", &frameIndex);

        if (state.activeFgInput == FGInput::NvngxFG && frameIndex <= 1)
            State::Instance().gameFrameRate.Present(Util::MillisecondsNow());
        ReflexHooks::setDlssgFrameCount(frameCount);

        float dlssgCameraNear = 0.0f;
        float dlssgCameraFar = 0.0f;

        if (InParameters->Get("DLSSG.CameraNear", &dlssgCameraNear) == NVSDK_NGX_Result_Success)
            lastDlssgCameraNear = dlssgCameraNear;

        if (InParameters->Get("DLSSG.CameraFar", &dlssgCameraFar) == NVSDK_NGX_Result_Success)
            lastDlssgCameraFar = dlssgCameraFar;
    }
    else if (fgCreated)
    {
        evalWithoutFG++;

        if (evalWithoutFG == 6)
        {
            // Report FG as disabled
            State::Instance().SetDlssgDetectedInterpolationCount(0);
            ReflexHooks::setDlssgFrameCount(0);
        }
    }

    if (feature == NVSDK_NGX_Feature_SuperSampling || feature == NVSDK_NGX_Feature_RayReconstruction)
        DlssNr::AmdBridge::GameFrame(handleId, InParameters);

    // Neural Rendering ahead of the upscaler rather than after it.
    //
    // The model runs on the game's colour buffer at render resolution and writes a surface of ours,
    // which stands in for colour across the upscale and is put back straight after. Restoring matters:
    // the parameter block is the game's and it reuses it.
    struct PreUpscaleNr
    {
        NVSDK_NGX_Parameter* params = nullptr;
        ID3D12Resource* original = nullptr;
        bool substituted = false;

        void run(ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* p, NVSDK_NGX_Feature f, IFeature* upscaler)
        {
            // The dual-feature arrangement runs the model inside the upscaler's own pipeline instead.
            // Both would be the same model twice on the same frame.
            if (!Config::Instance()->DlssNrPreUpscale.value_or_default() ||
                Config::Instance()->DlssNrDualFeature.value_or_default() ||
                !Config::Instance()->DlssNrEnabled.value_or_default() || f == NVSDK_NGX_Feature_FrameGeneration ||
                cmdList == nullptr || p == nullptr)
                return;

            params = p;

            if (p->Get(NVSDK_NGX_Parameter_Color, (void**) &original) != NVSDK_NGX_Result_Success ||
                original == nullptr)
                return;

            DlssNr::EvaluateBeforeUpscale(cmdList, p, upscaler);

            if (auto* edited = DlssNr::PreUpscaleResult(); edited != nullptr)
            {
                p->Set(NVSDK_NGX_Parameter_Color, (void*) edited);
                substituted = true;
            }
        }

        ~PreUpscaleNr()
        {
            if (substituted)
                params->Set(NVSDK_NGX_Parameter_Color, (void*) original);
        }
    };

    // Native DLSS passthrough
    if (handleId < DLSS_MOD_ID_OFFSET)
    {
        if (cfg.DLSSEnabled.value_or_default() && NVNGXProxy::D3D12_EvaluateFeature() != nullptr)
        {
            PreUpscaleNr preNr;
            preNr.run(InCmdList, InParameters, feature, nullptr);

            LOG_DEBUG("Passthrough to native DLSS EvaluateFeature for handle {}", handleId);

            // Pre-SR placement runs on the render-resolution colour of Super Resolution and of Ray Reconstruction.
            if (feature == NVSDK_NGX_Feature_SuperSampling || feature == NVSDK_NGX_Feature_RayReconstruction)
                DlssNr::EvaluateBeforeUpscale(InCmdList, InParameters, nullptr);

            NVSDK_NGX_Result result = NVNGXProxy::D3D12_EvaluateFeature()(NVNGXProxy::ForModule(InCmdList),
                                                                          InFeatureHandle, InParameters, InCallback);
            DlssNr::AmdBridge::Restore(InParameters);
            LOG_DEBUG("Native DLSS EvaluateFeature result: 0x{:X}", (uint32_t) result);

            // Neural Rendering runs over what the upscaler just wrote, on the same list, so frame
            // generation interpolates from enhanced frames and the model still costs one run per
            // rendered frame. The feature check is the point: frame generation is handed depth and
            // motion vectors too, and its handle can reach here because the branch above does not
            // return, so filtering on the parameter block alone would run the model twice a frame.
            //
            // Skipped when the pass already ran ahead of the upscaler: the two are the same model and
            // the same per-frame cost, placed at one seam or the other.
            if (result == NVSDK_NGX_Result_Success && feature != NVSDK_NGX_Feature_FrameGeneration &&
                !preNr.substituted)
                DlssNr::EvaluateAfterUpscale(InCmdList, InParameters, nullptr, nullptr,
                                             feature == NVSDK_NGX_Feature_RayReconstruction);

            return result;
        }

        LOG_DEBUG("Native DLSS EvaluateFeature not available for handle {}", handleId);
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;
    }

    // DLSSG replacements passthrough
    if (State::Instance().activeFgNvngx != FGNvngxReplacement::None && handleId >= NVNGX_PROVIDER_ID_OFFSET)
    {
        LOG_DEBUG("Passthrough to DLSSG Replacement's EvaluateFeature for handle {}", handleId);
        return Nvngx_FG::D3D12_EvaluateFeature(InCmdList, InFeatureHandle, InParameters, InCallback);
    }

    if (lastDlssgCameraNear.has_value())
        InParameters->Set("DLSSG.CameraNear", lastDlssgCameraNear.value());

    if (lastDlssgCameraFar.has_value())
        InParameters->Set("DLSSG.CameraFar", lastDlssgCameraFar.value());

    // FSR-RR runs the before-SR pass itself, between its denoise and its upscale (FSRDFeatureDx12::EvaluateInternal).
    // OpenRR needs the list's one split for itself, so the before-SR pass does not run on its frames.
    // Looked up at each use: another feature's create or release moves the map's entries.
    const auto upscaler = [id = InFeatureHandle->Id]() -> IFeature_Dx12*
    {
        const auto it = Dx12Contexts.find(id);
        return it != Dx12Contexts.end() ? it->second.feature.get() : nullptr;
    };
    const Upscaler featureType = upscaler() != nullptr ? upscaler()->GetUpscalerType() : Upscaler::Reset;
    const bool nrInsideFeature = featureType == Upscaler::FSR_RR || featureType == Upscaler::OpenNrRr;

    if ((feature == NVSDK_NGX_Feature_SuperSampling || feature == NVSDK_NGX_Feature_RayReconstruction) &&
        !nrInsideFeature)
        DlssNr::EvaluateBeforeUpscale(InCmdList, InParameters, upscaler());

    // OptiScaler internal handling
    PreUpscaleNr preNr;
    if (featureType != Upscaler::OpenNrRr)
        preNr.run(InCmdList, InParameters, feature, upscaler());

    const NVSDK_NGX_Result optiResult = TryEvaluateOptiFeature(InCmdList, InFeatureHandle, InParameters, InCallback);

    DlssNr::AmdBridge::Restore(InParameters);

    // Same pass, for OptiScaler's own upscalers rather than native DLSS.
    //
    // The dual-feature arrangement runs the model inside that upscaler's own pipeline, at render
    // resolution. Running it here as well runs it a second time on the enlarged frame, at exactly the
    // full cost the arrangement exists to avoid.
    //
    // EvaluateAfterUpscale declines by itself on a frame the pipeline stage already handled, so every
    // call site is covered rather than this one.
    if (optiResult == NVSDK_NGX_Result_Success && feature != NVSDK_NGX_Feature_FrameGeneration && !preNr.substituted)
        DlssNr::EvaluateAfterUpscale(InCmdList, InParameters, upscaler(), nullptr,
                                     feature == NVSDK_NGX_Feature_RayReconstruction);

    return optiResult;
}

NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_EvaluateFeature(ID3D12GraphicsCommandList* InCmdList,
                                                               const NVSDK_NGX_Handle* InFeatureHandle,
                                                               NVSDK_NGX_Parameter* InParameters,
                                                               PFN_NVSDK_NGX_ProgressCallback InCallback)
{
    return Util::RunWithStackHeadroom(
        [&] { return D3D12_EvaluateFeature(InCmdList, InFeatureHandle, InParameters, InCallback); },
        Util::FrameStackHeadroom);
}

#pragma endregion

#pragma region DLSS Buffer Size Call

NVSDK_NGX_API NVSDK_NGX_Result NVSDK_NGX_D3D12_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                                    const NVSDK_NGX_Parameter* InParameters,
                                                                    size_t* OutSizeInBytes)
{
    if (OutSizeInBytes == nullptr)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    if (State::Instance().activeFgNvngx != FGNvngxReplacement::None && InFeatureId == NVSDK_NGX_Feature_FrameGeneration)
    {
        return Nvngx_FG::D3D12_GetScratchBufferSize(InFeatureId, InParameters, OutSizeInBytes);
    }

    LOG_WARN("-> 52428800");
    *OutSizeInBytes = 52428800;
    return NVSDK_NGX_Result_Success;
}

#pragma endregion
