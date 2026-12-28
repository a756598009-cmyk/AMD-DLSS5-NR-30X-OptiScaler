#pragma once
#include "upscalers/IFeature.h"

#include "misc/Quirks.h"
#include "misc/SkipSpoof.h"
#include "framegen/IFGFeature_Dx12.h"
#include "framegen/IFGFeature_Vk.h"
#include <inputs/FG/Streamline_Inputs.h>
#include <inputs/FG/Streamline_Inputs_Sl1_Dx12.h>

#include <menu/PresentRateMeter.h>
#include <atomic>
#include <chrono>
#include <set>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <sl_dlss_g.h>
#include <vulkan/vulkan.h>
#include <ankerl/unordered_dense.h>

enum class FGPreset : uint32_t
{
    NoFG,
    OptiFG,
    Nukems,
};

enum class FrameTimeSource : uint32_t
{
    Input,
    Opti,
    Zero,
};

enum class FGInput : uint32_t
{
    NoFG,
    Upscaler, // OptiFG
    DLSSG,    // technically Streamline inputs
    NvngxFG,
    FSRFG,
    FSRFG30,
    XeFG,

    ForceXeLL, // Do not expose this option
};

template <> struct EnumConfig<FGInput>
{
    static constexpr auto default_value = FGInput::NoFG;

    static constexpr std::pair<FGInput, std::string_view> mapping[] = {
        { FGInput::NoFG, "NoFG" },       { FGInput::Upscaler, "Upscaler" },   { FGInput::DLSSG, "DLSSG" },
        { FGInput::NvngxFG, "NvngxFG" }, { FGInput::FSRFG, "FSRFG" },         { FGInput::FSRFG30, "FSRFG30" },
        { FGInput::XeFG, "XeFG" },       { FGInput::ForceXeLL, "ForceXeLL" },
    };
};

enum class FGOutput : uint32_t
{
    NoFG,
    FSRFG,
    DLSSG,
    XeFG,
    Reprojection,
    OpenFG, // runs as FSRFG (FFX swapchain and pacing), the OpenFG runtime generates the frames
    FlipMeter, // AMD flip meter + NvngxFX
};

template <> struct EnumConfig<FGOutput>
{
    static constexpr auto default_value = FGOutput::NoFG;

    static constexpr std::pair<FGOutput, std::string_view> mapping[] = {
        { FGOutput::NoFG, "NoFG" },
        { FGOutput::FSRFG, "FSRFG" },
        { FGOutput::DLSSG, "DLSSG" },
        { FGOutput::XeFG, "XeFG" },
        { FGOutput::Reprojection, "Reprojection" },
        { FGOutput::OpenFG, "OpenFG" },
        { FGOutput::FlipMeter, "FlipMeter" },
    };
};

enum class FGNvngxReplacement : uint32_t
{
    None,
    Nukems,
    Arturs,
    FFX,
    Combo,
    OpenFG, // OpenFgRuntime.dll as the DLSS-FG provider under Streamline's pacing (MFG)
    Custom, // State::fgNvngxCustom folder in custom
};

template <> struct EnumConfig<FGNvngxReplacement>
{
    // Any other value is the name of a custom folder
    static constexpr auto default_value = FGNvngxReplacement::Custom;

    static constexpr std::pair<FGNvngxReplacement, std::string_view> mapping[] = {
        { FGNvngxReplacement::None, "None" },     { FGNvngxReplacement::Nukems, "Nukems" },
        { FGNvngxReplacement::Arturs, "Arturs" }, { FGNvngxReplacement::FFX, "FFX" },
        { FGNvngxReplacement::Combo, "Combo" },   { FGNvngxReplacement::OpenFG, "OpenFG" },
    };
};

enum class WorkingMode : uint32_t
{
    Dxgi,
    D3d12,
    Other,
};

enum class PostCode : uint32_t
{
    SlPluginsAlreadyInMemory,
    TryingFsr4Fp8OnUnsupported,
    _
};

enum class GameEngineType : uint32_t
{
    Unity,
    Unreal,
    Katana,
    Other,
};

enum class SwapchainInteropApi : uint32_t
{
    None,
    Dx11wDx12,
    Dx9wDx12,
};

enum class ColorTransfer : uint32_t
{
    Unknown,
    SRGB,
    Linear,
    PQ,
    HLG
};

enum class ColorPrimaries : uint32_t
{
    Unknown,
    Rec709,
    Rec2020
};

enum class ColorRange : uint32_t
{
    Unknown,
    Full,
    Studio
};

enum class ColorModel : uint32_t
{
    Unknown,
    RGB,
    YCbCr
};

struct OutputColorSpace
{
    DXGI_COLOR_SPACE_TYPE dxgiColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;

    ColorTransfer transfer = ColorTransfer::SRGB;
    ColorPrimaries primaries = ColorPrimaries::Rec709;
    ColorRange range = ColorRange::Full;
    ColorModel model = ColorModel::RGB;

    bool valid = false;
};

typedef struct CapturedHudlessInfo
{
    UINT64 usageCount = 1;
    UINT captureInfo = 0;
    bool enabled = true;
} captured_hudless_info;

class State
{
  public:
    // DllMain initializes State before installing hooks. Once initialized, the fast path must not touch the MSVC
    // magic-static TLS guard: some loader threads do not have a static TLS array.
    static State& Instance()
    {
        auto* instance = _instance.load(std::memory_order_acquire);
        if (instance == nullptr)
            return InitializeInstance();
        return *instance;
    }

    std::string gameExe;
    std::string gameName;
    // Counts from when the dll is attached to the process
    std::chrono::steady_clock::time_point startTime { std::chrono::steady_clock::now() };
    std::string gameVersion;
    GameEngineType gameEngine = GameEngineType::Other;
    bool isWindows10 = false;

    bool nvngxDx11Inited = false;
    bool nvngxDx12Inited = false;
    bool nvngxVkInited = false;

    flag_set<GameQuirk> gameQuirks;
    bool isOptiPatcherSucceed = false;

    // Reseting on creation of new feature
    std::optional<bool> autoExposure;

    // Passed through from the game's FFX create flags
    bool dynamicResolution = false;

    // FG
    uint64_t fgLastFrame = 0;

    // Nvngx FG, uses streamline swapchain
    bool nukemsFgFileAvailable = false;
    bool artursFgFileAvailable = false;
    bool dlssgDebugView = false;
    bool dlssgInterpolatedOnly = false;
    uint64_t dlssgLastFrame = 0;

    // FSR Common
    float lastFsrCameraNear = 0.0f;
    float lastFsrCameraFar = 0.0f;

    // Frame Generation
    FGInput activeFgInput = FGInput::NoFG;
    FGOutput activeFgOutput = FGOutput::NoFG;
    // OpenFG generates: in the FSR FG callback (activeFgOutput FSRFG) or as the DLSS-FG provider (activeFgNvngx OpenFG)
    bool openFgActive = false;
    FGNvngxReplacement activeFgNvngx = FGNvngxReplacement::None;
    std::string fgNvngxCustom;
    std::string activeFgNvngxCustom;
    // Config::FSRFGProvider FSR FG was started with, applied after a restart
    std::string activeFsrFgProvider;

    // Streamline FG inputs
    Sl_Inputs slFGInputs = {};
    sl::Constants slLastConstants = {};
    uint32_t slLastConstantsFrame = UINT32_MAX;
    uint32_t slLastConstantsViewport = UINT32_MAX;
    Sl1_Inputs_Dx12 s_sl1FGInputs {};

    // OptiFG
    bool fgOnlyGenerated = false;
    bool fgHudlessCompare = false;
    bool fgChanged = false;
    bool scChanged = false;
    inline static thread_local bool skipHeapCapture = false;

    bool fgCaptureResources = false;
    size_t fgCapturedResourceCount = 0;
    bool fgResetCapturedResources = false;
    bool fgOnlyUseCapturedResources = false;

    bool fsrfgFramePaceTuningChanged = false;
    bool fsrfgInputActive = false;

    ankerl::unordered_dense::map<void*, CapturedHudlessInfo> capturedHudlesses;
    std::mutex capturedHudlessesMutex; // Changes and the menu, lookups also rely on the hudfix check lock
    bool clearCapturedHudlesses = false;

    // NVNGX init parameters
    uint64_t NVNGX_ApplicationId = 1337;
    std::wstring NVNGX_ApplicationDataPath;
    std::string NVNGX_ProjectId;
    NVSDK_NGX_Version NVNGX_Version {};
    NVSDK_NGX_LoggingInfo NVNGX_Logger { nullptr, NVSDK_NGX_LOGGING_LEVEL_OFF, false };
    NVSDK_NGX_EngineType NVNGX_Engine = NVSDK_NGX_ENGINE_TYPE_CUSTOM;
    std::string NVNGX_EngineVersion;
    std::optional<std::wstring> NVNGX_DLSS_Path;
    std::optional<std::wstring> NVNGX_DLSSD_Path;
    std::optional<std::wstring> NVNGX_DLSSG_Path;

    // NeuralHub host (AmdPreSr 0.8.0): the dlssnr_amd_host module was armed as an NGX provider
    // on this AMD GPU (present published, SR/RR gates written, its NGX exports routed into
    // NVNGXProxy). Lets DLSS be selectable without NVIDIA hardware; NVIDIA paths never set this.
    bool NeuralHubArmOk = false;

    // optis dlls
    HMODULE optiSlInterposer = nullptr;
    HMODULE optiSlCommon = nullptr;
    HMODULE optiSlDLSSG = nullptr;
    HMODULE optiSlReflex = nullptr;
    HMODULE optiSlPCL = nullptr;
    HMODULE optiDLSSG = nullptr;

    // One of the modules of OptiScaler's own Streamline (DLSSG output)
    bool IsOptiStreamlineModule(HMODULE module) const
    {
        return module != nullptr && optiSlInterposer != nullptr &&
               (module == optiSlInterposer || module == optiSlCommon || module == optiSlDLSSG ||
                module == optiSlReflex || module == optiSlPCL || module == optiDLSSG);
    }

    // NGX OTA
    std::string NGX_OTA_Dlss;
    std::string NGX_OTA_Dlssd;

    feature_version streamlineVersion = { 0, 0, 0 };

    // Has value when Opti was able to hook sl and the game set DLSSG options
    std::optional<int> dlssgMfgMax = std::nullopt;

    API api = API::NotSelected;
    API swapchainApi = API::NotSelected;
    SwapchainInteropApi swapchainInteropApi = SwapchainInteropApi::None;

    // Framerate
    bool reflexLimitsFps = false;
    bool reflexShowWarning = false;
    bool rtssReflexInjection = false;
    UINT64 reflexFrameId = 0;
    UINT64 frameCount = 0;
    bool vkAntiLagSupported = false;

    // AMD driver flip metering
    bool amdFlipMeterCreated = false;
    uint32_t amdFlipMeterMode = 0;
    std::optional<bool> amdFlipMeterSupported {}; // Set once the flip meter output has asked the driver

    // for realtime changes
    ankerl::unordered_dense::map<unsigned int, bool> changeBackend;
    Upscaler newBackend = Upscaler::Reset;
    // D3D12 and Vulkan: the backend asked of each handle, taken by that handle alone when its change starts
    ankerl::unordered_dense::map<unsigned int, std::optional<Upscaler>> backendRequests;

    void RequestBackend(unsigned int handleId, Upscaler backend)
    {
        newBackend = backend;
        backendRequests[handleId] = backend;
        changeBackend[handleId] = true;
    }

    // Handles of the game's ray reconstruction, they run on a DLSSD picked by Nvngx_RR
    ankerl::unordered_dense::set<unsigned int> rrHandles;

    // The game looked for ray reconstruction: loaded Streamline's DLSSD plugin, asked NGX for its requirements
    // or read its parameters
    bool rrRequested = false;

    // XeSS debug stuff
    bool xessDebug = false;
    int xessDebugFrames = 5;
    float lastMipBias = 100.0f;
    float lastMipBiasMax = -100.0f;

    bool WAR_xefgRequestFGToggle = false;

    // Vulkan present mode override: modes the game's surface supports (bit per VulkanHooks::PresentModeBit), the
    // mode the game asked for, and a request for the game to recreate its swapchain with the new override
    uint32_t vkPresentModeMask = 0;
    int vkGamePresentMode = -1;
    bool vkPresentModeChanged = false;

    // XeFG Dynamic MFG with "Use target as cap": its target while it runs (0 = no cap), the FPS limit when lower
    float xefgDynamicCapFps = 0.0f;

    bool dlssgGameDMFGSupported = false;
    sl::DLSSGMode dlssgLastSetMode = sl::DLSSGMode::eOff;
    // Frames the game's DLSS-G was last asked to generate (with dlssgLastSetMode)
    int dlssgLastSetFrames = 0;
    // slInit kept the game's own DLSS-G (NeuralHub's NGX host serves DLSS-FG)
    bool gameDlssgNative = false;

    // The game's DLSSG frame count from its DLSSG evaluates. It stops calling them in menus and loading screens,
    // so the count expires instead of staying at the last value
    // ponytail: time based, a game below 2 FPS reads as FG off
    int DlssgDetectedInterpolationCount() const
    {
        return std::chrono::steady_clock::now() - _dlssgDetectedTime < std::chrono::milliseconds(500)
                   ? _dlssgDetectedCount
                   : 0;
    }

    void SetDlssgDetectedInterpolationCount(int count)
    {
        _dlssgDetectedCount = count;
        _dlssgDetectedTime = std::chrono::steady_clock::now();
    }

    int _dlssgDetectedCount = 0;
    std::chrono::steady_clock::time_point _dlssgDetectedTime {};

    // The game's own frames, for the base frame rate of frame generation. Timed where they arrive instead of
    // the output rate divided by the FG ratio, that would be wrong whenever FG doesn't generate what it's set to
    PresentRateMeter gameFrameRate { 500.0 };

    // What the game requested from DLSSG when it's used as FG Input
    // This might need to get moved to Sl_Inputs
    bool dlssgInputGameEnabled = false;
    int dlssgInputGameInterpolationCount = 1;

    // DLSS
    bool dlssPresetsOverriddenExternally = false;
    bool dlssPresetsOverridenByOpti = false;
    uint32_t dlssRenderPresetExternal = 0;
    uint32_t dlssRenderPresetDLAA = 0;
    uint32_t dlssRenderPresetUltraQuality = 0;
    uint32_t dlssRenderPresetQuality = 0;
    uint32_t dlssRenderPresetBalanced = 0;
    uint32_t dlssRenderPresetPerformance = 0;
    uint32_t dlssRenderPresetUltraPerformance = 0;

    // DLSSD
    bool dlssdPresetsOverriddenExternally = false;
    bool dlssdPresetsOverridenByOpti = false;
    uint32_t dlssdRenderPresetExternal = 0;
    uint32_t dlssdRenderPresetDLAA = 0;
    uint32_t dlssdRenderPresetUltraQuality = 0;
    uint32_t dlssdRenderPresetQuality = 0;
    uint32_t dlssdRenderPresetBalanced = 0;
    uint32_t dlssdRenderPresetPerformance = 0;
    uint32_t dlssdRenderPresetUltraPerformance = 0;

    // Spoofing
    // For DXVK, it calls DXGI which cause softlock
    // Per thread: while GPU detection had it on, the game got adapters without our hooks, so without the spoofing
    inline static thread_local bool skipDxgiLoadChecks = false;
    // Per thread: another thread creating a swapchain meanwhile left the game with unwrapped factories
    inline static thread_local bool skipParentWrapping = false;

    // quirks
    std::vector<std::string> detectedQuirks {};

    // ASI plugins loaded from the plugins folder, late-load ones are added from another thread
    struct LoadedAsiPlugin
    {
        std::string name;
        std::string version;
    };
    std::vector<LoadedAsiPlugin> loadedAsiPlugins {};
    std::mutex loadedAsiPluginsMutex;

    // FFX
    // Separate lists as DX12 (incl. w/Dx12) and Vulkan FFX can report different upscalers
    struct FfxVersionList
    {
        std::vector<const char*> names {};
        std::vector<uint64_t> ids {};
    };
    FfxVersionList ffxUpscalerVersionsDx12 {};
    FfxVersionList ffxUpscalerVersionsVk {};
    std::vector<const char*> ffxFGVersionNames {};
    std::vector<uint64_t> ffxFGVersionIds {};
    std::optional<uint32_t> currentFsr4Preset {};

    // FSR-RR
    std::vector<const char*> ffxDenoiserVersionNames {};
    std::vector<uint64_t> ffxDenoiserVersionIds {};
    // Debug
    std::vector<uint64_t> ffxDenoiserDebugModes;
    std::unordered_map<uint64_t, const char*> ffxDenoiserDebugModeNames;

    // Linux checks
    bool isRunningOnLinux = false;

    // Other checks
    WorkingMode workingMode = WorkingMode::Other;

    // Vulkan stuff
    // Per thread: a global flag made other threads' D3D12 swapchains look like Vulkan ones and skipped wrapping
    inline static thread_local bool vulkanCreatingSC = false;
    // Per thread, it's only meant for the call chain of the thread creating the device
    // and overlapping ScopedCreatingD3DDevice from different threads could leave it stuck
    inline static thread_local bool creatingD3DDevice = false;
    // Per thread, set while vkCreateInstance runs, layers load dlls from inside it
    inline static thread_local bool creatingVulkanInstance = false;
    // Per thread as well: the devices the game makes on another thread meanwhile are still its own
    inline static thread_local bool vulkanSkipHooks = false;
    // The AMD NR seam splits the game's command buffers at a native Vulkan upscaler's evaluate (dlssnr/amd/VulkanSeam),
    // so Vulkan_wDx12's state tracker follows them as it does for a w/Dx12 upscaler.
    bool vulkanSeamTracking = false;
    // MenuOverlayVk holds ImGui's renderer backend. Independent of swapchainApi, and the condition
    // MenuOverlayDx::Present stands down on: ImGui has one renderer backend at a time.
    bool menuOverlayIsVulkan = false;
    VkInstance VulkanInstance = nullptr;

    // Framegraph
    std::deque<double> upscaleTimes;
    std::deque<double> frameTimes;
    std::vector<DetailedGpuTime> detailedGpuTimes;
    double lastFGFrameTime = 0.0;
    double lastFGPresentMs = 0.0;                    // FG swapchain present plus the FPS limiter sleep after it
    double presentFrameTime = 0.0;
    std::mutex frameTimeMutex;

    // Opti checking if everything is setup correctly on game launch
    // Takes effect up to the first time Opti can show anything on the screen
    // Beyond that use notifications
    bool postDone = false;
    flag_set<PostCode> postCodes;

    // Version check
    std::mutex versionCheckMutex;
    bool versionCheckInProgress = false;
    bool versionCheckCompleted = false;
    bool updateAvailable = false;
    std::string latestVersionTag;
    std::string latestVersionUrl;
    std::string versionCheckError;

    // Swapchain info
    float screenWidth = 800.0;
    float screenHeight = 450.0;
    bool realExclusiveFullscreen = false;
    bool SCExclusiveFullscreen = false;
    // Requested by the swapchain being created, applied when it gets the FG swapchain
    bool SCExclusiveFullscreenRequested = false;
    bool SCAllowTearing = false;
    UINT SCLastFlags = 0;

    // HDR
    OutputColorSpace outputColorSpace {};
    bool hdrOutputActive = false;
    bool menuTargetSrgb = false;

    std::optional<ApiUpscalerInput> setInputApiName;
    ApiUpscalerInput currentInputApiName;

    bool isShuttingDown = false;
    std::set<PVOID> modulesToFree;
    std::mutex modulesToFreeMutex;

    // menu warnings
    bool fgSettingsChanged = false;
    bool nvngxIniDetected = false;

    bool nvngxExists = false;
    std::optional<std::wstring> nvngxReplacement = std::nullopt;
    bool libxessExists = false;
    bool fsrHooks = false;

    IFeature* currentFeature = nullptr;
    // Vulkan: the game created currentFeature as Ray Reconstruction, whatever upscaler runs it now
    bool vkFeatureIsRr = false;
    IFGFeature_Dx12* currentFG = nullptr;
    IFGFeature_Vk* currentVkFG = nullptr;
    IDXGISwapChain* currentSwapchain = nullptr;
    IDXGISwapChain* currentWrappedSwapchain = nullptr;
    IDXGISwapChain* currentRealSwapchain = nullptr;
    IDXGISwapChain* currentFGSwapchain = nullptr;
    ID3D12Device* currentD3D12Device = nullptr;
    ID3D11Device* currentD3D11Device = nullptr;
    ID3D12CommandQueue* currentCommandQueue = nullptr;
    VkDevice currentVkDevice = nullptr;
    DXGI_SWAP_CHAIN_DESC currentSwapchainDesc {};

    // The FG output of whichever API the game uses
    IFGFeature* CurrentFG() const
    {
        if (currentFG != nullptr)
            return currentFG;

        return currentVkFG;
    }

    bool FGSwapchainExists() const
    {
        return currentFGSwapchain != nullptr || (currentVkFG != nullptr && currentVkFG->HasSwapchain());
    }

    // The game's DLSS-FG runs through to its own DLSS-G, so a DLSSG output of ours would stack a second FG on it
    bool GameDlssgBlocksOwnFG() const
    {
        return gameDlssgNative && activeFgOutput == FGOutput::DLSSG &&
               (activeFgInput == FGInput::DLSSG || activeFgInput == FGInput::NoFG);
    }

    // The game's DLSS-FG is generating through its own DLSS-G
    bool GameDlssgGenerating() const
    {
        return gameDlssgNative && dlssgLastSetMode != sl::DLSSGMode::eOff && dlssgLastSetFrames > 0;
    }

    static UINT GetOwner()
    {
        return ++_lastOwner;
    }

    // Moved checks here to prevent circular includes
    /// <summary>
    /// Enables skipping of LoadLibrary checks
    /// </summary>
    /// <param name="dllName">Lower case dll name without `.dll` at the end. Leave blank for skipping all dll's</param>
    static void DisableChecks(UINT owner, std::string dllName = "")
    {
        std::scoped_lock lock(_skipMutex);

        // if (_skipOwner == 0 || _skipOwner < owner)
        //{
        _skipOwner = owner;
        _skipChecks = true;
        _skipDllName[_skipOwner] = dllName;
        //}
    };

    static void EnableChecks(UINT owner)
    {
        std::scoped_lock lock(_skipMutex);
        _skipDllName.erase(owner);

        // if (_skipOwner == owner)
        //{
        if (_skipDllName.size() > 0)
        {
            // loop in reverse to get the last added owner
            _skipOwner = _skipDllName.rbegin()->first;
        }
        else
        {
            _skipOwner = 0;
        }

        _skipChecks = (_skipOwner != 0);
        //}
    };

    static void DisableServeOriginal(UINT owner)
    {
        if (_serveOwner == 0 || _serveOwner == owner)
        {
            _serveOriginal = false;
            _serveOwner = 0;
        }
    };

    static void EnableServeOriginal(UINT owner)
    {
        if (_serveOwner == 0 || _serveOwner == owner)
        {
            _serveOriginal = true;
            _serveOwner = owner;
        }
    };

    // Empty for all dlls, nullopt when the checks aren't skipped
    static std::optional<std::string> SkippedDllName()
    {
        if (!_skipChecks)
            return std::nullopt;

        std::scoped_lock lock(_skipMutex);
        auto it = _skipDllName.find(_skipOwner);
        return it != _skipDllName.end() ? std::optional(it->second) : std::nullopt;
    }
    static bool ServeOriginal() { return _serveOriginal; }

    // Back buffers of the game's swapchain, read from view creation on any thread
    bool IsSCBuffer(IUnknown* resource)
    {
        std::shared_lock<std::shared_mutex> lock(_scBuffersMutex);
        return std::find(_scBuffers.begin(), _scBuffers.end(), resource) != _scBuffers.end();
    }

    void SetSCBuffers(std::vector<IUnknown*> buffers)
    {
        std::unique_lock<std::shared_mutex> lock(_scBuffersMutex);
        _scBuffers = std::move(buffers);
    }

    // The game's live D3D12 devices, created and destroyed on any thread
    void AddD3D12Device(ID3D12Device* device)
    {
        std::scoped_lock lock(_d3d12DevicesMutex);
        _d3d12Devices.push_back(device);
        _d3d12DeviceCreated = true;
    }

    void RemoveD3D12Device(IUnknown* device)
    {
        std::scoped_lock lock(_d3d12DevicesMutex);
        std::erase(_d3d12Devices, device);
    }

    bool IsD3D12Device(IUnknown* device)
    {
        std::scoped_lock lock(_d3d12DevicesMutex);
        return std::find(_d3d12Devices.begin(), _d3d12Devices.end(), device) != _d3d12Devices.end();
    }

    ID3D12Device* LastD3D12Device()
    {
        std::scoped_lock lock(_d3d12DevicesMutex);
        return _d3d12Devices.empty() ? nullptr : _d3d12Devices.back();
    }

    // Stays set after the devices are destroyed
    bool D3D12DeviceCreated()
    {
        std::scoped_lock lock(_d3d12DevicesMutex);
        return _d3d12DeviceCreated;
    }

    // The game's D3D11 devices, removed only when the device Release hook is installed
    void AddD3D11Device(ID3D11Device* device)
    {
        std::scoped_lock lock(_d3d11DevicesMutex);
        _d3d11Devices.push_back(device);
    }

    void RemoveD3D11Device(IUnknown* device)
    {
        std::scoped_lock lock(_d3d11DevicesMutex);
        std::erase(_d3d11Devices, device);
        std::erase(_d3d10Devices, device);
    }

    // One of them that d3d10.dll made for a D3D10 game (D3D10 runs on the D3D11 core)
    void MarkD3D10Device(ID3D11Device* device)
    {
        std::scoped_lock lock(_d3d11DevicesMutex);
        _d3d10Devices.push_back(device);
    }

    // Made with D3D11CreateDevice for a D3D11 game, not by d3d10.dll
    bool IsD3D11GameDevice(IUnknown* device)
    {
        std::scoped_lock lock(_d3d11DevicesMutex);
        return std::find(_d3d11Devices.begin(), _d3d11Devices.end(), device) != _d3d11Devices.end() &&
               std::find(_d3d10Devices.begin(), _d3d10Devices.end(), device) == _d3d10Devices.end();
    }

    bool IsD3D11Device(IUnknown* device)
    {
        std::scoped_lock lock(_d3d11DevicesMutex);
        return std::find(_d3d11Devices.begin(), _d3d11Devices.end(), device) != _d3d11Devices.end();
    }

    ID3D11Device* LastD3D11Device()
    {
        std::scoped_lock lock(_d3d11DevicesMutex);
        return _d3d11Devices.empty() ? nullptr : _d3d11Devices.back();
    }

  private:
    std::vector<IUnknown*> _scBuffers;
    std::shared_mutex _scBuffersMutex;

    std::vector<ID3D12Device*> _d3d12Devices;
    std::mutex _d3d12DevicesMutex;
    bool _d3d12DeviceCreated = false;

    std::vector<ID3D11Device*> _d3d11Devices;
    std::vector<IUnknown*> _d3d10Devices;
    std::mutex _d3d11DevicesMutex;

    // Factories are created and libraries loaded on several threads at once
    inline static std::mutex _skipMutex;
    inline static std::atomic_bool _skipChecks = false;
    inline static std::map<UINT, std::string> _skipDllName;
    inline static UINT _skipOwner = 0;
    inline static std::atomic<UINT> _lastOwner = 0;

    inline static bool _serveOriginal = false;
    inline static UINT _serveOwner = 0;

    // Publish only after construction completes. Keep the original static object's CRT-managed lifetime, including
    // destruction on DLL unload.
    inline static constinit std::atomic<State*> _instance { nullptr };
    static_assert(std::atomic<State*>::is_always_lock_free);

    // Retain lazy initialization for pre-DllMain callers, but keep the TLS guard out of Instance() even when building
    // with link-time optimization.
    static __declspec(noinline) State& InitializeInstance()
    {
        static State instance;
        _instance.store(&instance, std::memory_order_release);
        return instance;
    }

    State() = default;
};

class ScopedSkipSpoofingBase
{
  private:
    uint64_t entryId;

  public:
    explicit ScopedSkipSpoofingBase(SkipSpoofType type) { entryId = SkipSpoof::AddEntry(type); }

    ~ScopedSkipSpoofingBase() { SkipSpoof::RemoveEntry(entryId); }
};

class ScopedSkipSpoofingGlobal : public ScopedSkipSpoofingBase
{
  public:
    explicit ScopedSkipSpoofingGlobal() : ScopedSkipSpoofingBase(SkipSpoofType::Global) {}
};

class ScopedSkipSpoofingThread : public ScopedSkipSpoofingBase
{
  public:
    explicit ScopedSkipSpoofingThread() : ScopedSkipSpoofingBase(SkipSpoofType::Thread) {}
};

class ScopedSkipDxgiLoadChecks
{
  private:
    bool previousState;

  public:
    ScopedSkipDxgiLoadChecks()
    {
        previousState = State::Instance().skipDxgiLoadChecks;
        State::Instance().skipDxgiLoadChecks = true;
    }

    ~ScopedSkipDxgiLoadChecks() { State::Instance().skipDxgiLoadChecks = previousState; }
};

class ScopedSkipParentWrapping
{
  private:
    bool previousState;

  public:
    ScopedSkipParentWrapping()
    {
        previousState = State::Instance().skipParentWrapping;
        State::Instance().skipParentWrapping = true;
    }

    ~ScopedSkipParentWrapping() { State::Instance().skipParentWrapping = previousState; }
};

class ScopedSkipHeapCapture
{
  private:
    bool previousState;

  public:
    ScopedSkipHeapCapture()
    {
        previousState = State::Instance().skipHeapCapture;
        State::Instance().skipHeapCapture = true;
    }

    ~ScopedSkipHeapCapture() { State::Instance().skipHeapCapture = previousState; }
};

class ScopedSkipVulkanHooks
{
  private:
    bool previousState;

  public:
    ScopedSkipVulkanHooks()
    {
        previousState = State::Instance().vulkanSkipHooks;
        State::Instance().vulkanSkipHooks = true;
    }
    ~ScopedSkipVulkanHooks() { State::Instance().vulkanSkipHooks = previousState; }
};

// The Vulkan instance and device this thread makes and destroys are a runtime's own, not the game's (Vulkan_Hooks.cpp).
// Unlike the two scopes above and below it leaves the hooks on for the game's other threads: for long builds in Vulkan games
class ScopedOwnVulkanThread
{
  private:
    inline static thread_local bool on = false;

  public:
    ScopedOwnVulkanThread() { on = true; }
    ~ScopedOwnVulkanThread() { on = false; }
    static bool Active() { return on; }
};

// Our runtimes open a Vulkan instance of their own inside D3D12 games (to compile their kernels). ReShade's Vulkan
// layer, installed for every program, then loads into any game with a ReShade.ini beside its exe and hooks its D3D12 and
// DXGI from that moment on, its add-ons our device too. The variable is the layer's own off switch, read by the Vulkan
// loader inside vkCreateInstance; a Vulkan game made its instance, with the layer, long before.
class ScopedNoReShadeLayer
{
  private:
    static constexpr const wchar_t* Name = L"DISABLE_VK_LAYER_reshade_1";
    inline static std::mutex mutex;
    inline static int depth = 0; // scopes of several threads overlap: the first sets it, the last puts it back
    inline static std::wstring before;

  public:
    ScopedNoReShadeLayer()
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (depth++ > 0)
            return;

        wchar_t value[16] {};
        const DWORD size = GetEnvironmentVariableW(Name, value, 16);
        before = size < 16 ? value : L"1";
        SetEnvironmentVariableW(Name, L"1");
    }
    ~ScopedNoReShadeLayer()
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (--depth == 0)
            SetEnvironmentVariableW(Name, before.empty() ? nullptr : before.c_str());
    }
    ScopedNoReShadeLayer(const ScopedNoReShadeLayer&) = delete;
    ScopedNoReShadeLayer& operator=(const ScopedNoReShadeLayer&) = delete;
};

class ScopedVulkanCreatingSC
{
  private:
    bool previousState;

  public:
    ScopedVulkanCreatingSC()
    {
        previousState = State::Instance().vulkanCreatingSC;
        State::Instance().vulkanCreatingSC = true;
    }
    ~ScopedVulkanCreatingSC() { State::Instance().vulkanCreatingSC = previousState; }
};

class ScopedCreatingD3DDevice
{
  private:
    bool previousState;

  public:
    ScopedCreatingD3DDevice()
    {
        previousState = State::Instance().creatingD3DDevice;
        State::Instance().creatingD3DDevice = true;
    }
    ~ScopedCreatingD3DDevice() { State::Instance().creatingD3DDevice = previousState; }
};

// Highest number of interpolated frames the game is told it may ask for. Everything that is not
// OptiScaler's own XeFG backend has always been reported as 1, which is what keeps the game's frame
// generation setting collapsed to a plain on/off toggle. XeFG knows its own ceiling, so report that and
// let the game offer the matching multipliers. While the XeFG swapchain does not exist yet - which is
// what happens when the game asks for the capabilities early - the caller supplied value is used.
inline int MaxInterpolationCountForGame(int fallback)
{
    const auto& state = State::Instance();

    if (state.activeFgOutput != FGOutput::XeFG)
        return 1;

    if (state.currentFG != nullptr)
        return state.currentFG->GetMaxInterpolationCount();

    return fallback;
}
