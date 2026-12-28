#include "pch.h"
#include "OpenSrFeature_Dx12.h"

#include <Config.h>
#include <Util.h>
#include <NVNGX_Parameter.h>
#include <misc/IdentifyGpu.h>
#include <upscalers/opennr_rr/OpenNrRrFeature_Dx12.h>
#include <imgui/ImGuiNotify.hpp>
#include <dlssnr/amd/AmdBridge.h>
#include <dlssnr/submission/InteropList.h>
#include <dlssnr/backend/Selector.h>

#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace
{
std::mutex s_mutex;
HMODULE s_module = nullptr;
OsrApi s_api {};
OsrApi2 s_api2 {};
bool s_loadTried = false;
bool s_checked = false;
bool s_usable = false;
LUID s_luid {};
std::string s_reason;
std::string s_blocked;
std::wstring s_dlssPath;
std::string s_dlssShown;
std::string s_onlyK;
void* s_infoContext = nullptr;

std::string RuntimeError()
{
    char text[256] {};
    if (s_api.GetLastError)
        s_api.GetLastError(text, sizeof text);
    return text;
}

// Caller holds s_mutex.
bool Load()
{
    if (s_loadTried)
        return s_module != nullptr;

    s_loadTried = true;

    const auto path = Util::DllPath().parent_path() / L"OpenSrRuntime.dll";
    std::error_code ec;

    if (!std::filesystem::exists(path, ec))
    {
        s_reason = "OpenSrRuntime.dll is not in OptiScaler's folder";
        LOG_INFO("OpenSR: {} ({})", s_reason, wstring_to_string(path.wstring()));
        return false;
    }

    HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);

    if (module == nullptr)
    {
        s_reason = std::format("OpenSrRuntime.dll did not load (error {})", GetLastError());
        LOG_ERROR("OpenSR: {} ({})", s_reason, wstring_to_string(path.wstring()));
        return false;
    }

    auto getApi = reinterpret_cast<PFN_OsrGetApi>(GetProcAddress(module, "OsrGetApi"));
    OsrApi api {};
    const int32_t rc = getApi != nullptr ? getApi(OSR_ABI_VERSION, &api) : OSR_FAILED;

    if (rc != OSR_OK || api.abi_version != OSR_ABI_VERSION || !api.Check || !api.Create || !api.Destroy ||
        !api.Evaluate || !api.GetInfo || !api.GetLastError)
    {
        s_reason = std::format("OpenSrRuntime.dll does not offer ABI {} (rc {}, abi {})", OSR_ABI_VERSION, rc,
                               api.abi_version);
        LOG_ERROR("OpenSR: {}", s_reason);
        FreeLibrary(module);
        return false;
    }

    s_module = module;
    s_api = api;
    // the Vulkan host (ABI 2) in a runtime that has it
    if (OsrApi2 api2 {}; getApi(OSR_ABI_VERSION_VK, &api2.v1) == OSR_OK && api2.PrepareVkDevice && api2.FinishVkDevice)
        s_api2 = api2;
    LOG_INFO("OpenSR: runtime loaded from {} (ABI {}{})", wstring_to_string(path.wstring()), api.abi_version,
             s_api2.PrepareVkDevice ? ", Vulkan host" : "");
    return true;
}

// Where an nvngx_dlss.dll to build the weights from may be, in order: copies kept for them alone in the opensr folder
// (any nvngx_dlss*.dll, so OptiScaler's own lookup for nvngx_dlss.dll never lands on one), OptiScaler's lookup, the one
// the game loaded, the one beside the game's exe. Any version: the runtime looks for the weights by content and Usable
// takes the first file it accepts (310.5 and newer carry K, L and M; 310.2 and 310.3 K alone).
std::vector<std::pair<const char*, std::wstring>> DlssCandidates()
{
    std::vector<std::pair<const char*, std::wstring>> found;
    const auto add = [&found](const char* source, const std::wstring& path)
    {
        for (const auto& [_, seen] : found)
            if (_wcsicmp(seen.c_str(), path.c_str()) == 0)
                return;
        found.emplace_back(source, path);
    };

    std::error_code ec;
    for (const auto& entry :
         std::filesystem::directory_iterator(Util::DllPath().parent_path() / L"opensr", ec))
    {
        const auto name = entry.path().filename().wstring();
        if (entry.is_regular_file(ec) && _wcsnicmp(name.c_str(), L"nvngx_dlss", 10) == 0 &&
            _wcsicmp(entry.path().extension().c_str(), L".dll") == 0 && _wcsnicmp(name.c_str(), L"nvngx_dlssd", 11) != 0 &&
            _wcsnicmp(name.c_str(), L"nvngx_dlssg", 11) != 0)
            add("opensr folder", entry.path().wstring());
    }

    if (const auto& known = State::Instance().NVNGX_DLSS_Path; known.has_value())
    {
        std::filesystem::path p(known.value());
        if (std::filesystem::is_directory(p, ec))
            p /= L"nvngx_dlss.dll";
        if (std::filesystem::exists(p, ec))
            add("OptiScaler's nvngx_dlss.dll path", p.wstring());
    }

    if (HMODULE loaded = GetModuleHandleW(L"nvngx_dlss.dll"); loaded != nullptr)
    {
        wchar_t path[MAX_PATH] {};
        if (GetModuleFileNameW(loaded, path, MAX_PATH) != 0)
            add("loaded by the game", path);
    }

    if (const auto beside = Util::ExePath().remove_filename() / L"nvngx_dlss.dll"; std::filesystem::exists(beside, ec))
        add("beside the game's exe", beside.wstring());

    return found;
}

// The same bytes: a copy of a file already tried gets the same answer from the runtime
bool SameFile(const std::wstring& a, const std::wstring& b)
{
    std::error_code ec;
    const auto size = std::filesystem::file_size(a, ec);
    if (ec || size != std::filesystem::file_size(b, ec) || ec)
        return false;
    std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
    std::vector<char> ba(1 << 20), bb(1 << 20);
    while (fa && fb)
    {
        fa.read(ba.data(), ba.size());
        fb.read(bb.data(), bb.size());
        if (fa.gcount() != fb.gcount() || memcmp(ba.data(), bb.data(), (size_t) fa.gcount()) != 0)
            return false;
    }
    return fa.eof() && fb.eof();
}

D3D12_RESOURCE_STATES Barrier(const CustomOptional<int32_t, NoDefault>& value, D3D12_RESOURCE_STATES fallback)
{
    return value.has_value() ? (D3D12_RESOURCE_STATES) value.value() : fallback;
}
} // namespace

namespace OpenSr
{
bool Usable(LUID adapter)
{
    std::lock_guard lock(s_mutex);

    if (!s_blocked.empty())
        return false;

    if (s_checked && IsEqualLUID(adapter, s_luid))
        return s_usable;

    s_checked = true;
    s_luid = adapter;
    s_usable = false;

    if (IdentifyGpu::getPrimaryGpu().vendorId != VendorId::AMD)
    {
        s_reason = "needs an AMD RX 9000 or RX 7000 GPU";
        return false;
    }

    if (!Load())
        return false;

    const auto candidates = DlssCandidates();
    int32_t rc = OSR_OK;
    std::string firstReason, version;
    std::vector<std::wstring> tried;
    s_dlssPath.clear();
    s_dlssShown.clear();
    // none found still asks the runtime, for the answer about the GPU
    for (size_t i = 0; i < (std::max) (candidates.size(), size_t(1)); ++i)
    {
        const wchar_t* path = candidates.empty() ? nullptr : candidates[i].second.c_str();
        if (path != nullptr)
        {
            const auto same =
                std::find_if(tried.begin(), tried.end(), [&](const std::wstring& t) { return SameFile(t, path); });
            if (same != tried.end())
            {
                LOG_INFO("OpenSR: nvngx_dlss.dll {} ({}): the same file as {}, skipped", candidates[i].first,
                         wstring_to_string(path), wstring_to_string(*same));
                continue;
            }
            tried.push_back(path);
            version = Util::GetFileVersionString(path);
            LOG_INFO("OpenSR: nvngx_dlss.dll {} ({}), version {}", candidates[i].first, wstring_to_string(path),
                     version.empty() ? "unknown" : version);
        }
        {
            ScopedSkipVulkanHooks skipVulkanHooks {};
            ScopedNoReShadeLayer noReShadeLayer {};
            ScopedCreatingD3DDevice creatingDevice {};
            ScopedSkipSpoofingGlobal skipSpoofing {};
            rc = s_api.Check(&adapter, path);
        }
        if (rc == OSR_OK)
        {
            if (path != nullptr)
            {
                s_dlssPath = path;
                s_dlssShown = std::format("{} ({}, {})", wstring_to_string(path),
                                          version.empty() ? "no version" : version, candidates[i].first);
            }
            break;
        }
        auto why = RuntimeError();
        if (why.empty())
            why = std::format("not supported here (rc {})", rc);
        LOG_INFO("OpenSR: Check rc={}: {}", rc, why);
        if (firstReason.empty())
            firstReason = path != nullptr && !version.empty() && why.find("nvngx_dlss") != std::string::npos
                              ? std::format("{} (version {})", why, version)
                              : why;
        // the GPU itself is refused: no DLL changes that
        if (path == nullptr || why.find("nvngx_dlss") == std::string::npos)
            break;
    }

    if (rc != OSR_OK)
    {
        s_reason = firstReason;
        return false;
    }

    if (s_dlssPath.empty())
    {
        s_reason = "no nvngx_dlss.dll found, the weights are built from it (one of 310.5 or newer, as most recent games "
                   "ship; or put one in the opensr folder)";
        LOG_INFO("OpenSR: {}", s_reason);
        return false;
    }

    s_reason.clear();
    s_usable = true;
    LOG_INFO("OpenSR: Check passed on adapter {:08X}:{:08X}, weights from {}", (uint32_t) adapter.HighPart,
             adapter.LowPart, s_dlssShown);
    return true;
}

bool GpuUsable(LUID adapter, std::string* why)
{
    std::lock_guard lock(s_mutex);
    static std::optional<std::string> verdict;

    if (!s_blocked.empty())
        verdict = s_blocked;
    else if (!verdict.has_value())
    {
        if (IdentifyGpu::getPrimaryGpu().vendorId != VendorId::AMD)
            verdict = "needs an AMD RX 9000, RX 7000 or RX 6000 GPU";
        else if (!Load())
            verdict = s_reason;
        else
        {
            int32_t rc;
            {
                ScopedSkipVulkanHooks skipVulkanHooks {};
                ScopedNoReShadeLayer noReShadeLayer {};
                ScopedCreatingD3DDevice creatingDevice {};
                ScopedSkipSpoofingGlobal skipSpoofing {};
                rc = s_api.Check(&adapter, nullptr);
            }
            verdict = rc == OSR_OK ? std::string() : RuntimeError();
            if (rc != OSR_OK && verdict->empty())
                verdict = std::format("not supported here (rc {})", rc);
        }
    }

    if (why != nullptr)
        *why = *verdict;
    return verdict->empty();
}

bool Checked()
{
    std::lock_guard lock(s_mutex);
    return s_checked || !s_blocked.empty();
}

std::string Reason()
{
    std::lock_guard lock(s_mutex);
    return s_blocked.empty() ? s_reason : s_blocked;
}

void Block(const std::string& why)
{
    std::lock_guard lock(s_mutex);
    if (s_blocked.empty())
        s_blocked = "stopped this session: " + why;
    s_usable = false;
}

std::string Refusal(int createFlags, unsigned renderWidth, unsigned renderHeight, unsigned outWidth, unsigned outHeight)
{
    // LDR colour and display-size motion vectors: all three presets read them (K then without depth). A runtime that
    // does not refuses the Create and the feature goes to FSR
    if (renderWidth == 0 || renderHeight == 0 || outWidth == 0 || outHeight == 0)
        return "no render or output size";
    if (renderWidth > outWidth || renderHeight > outHeight)
        return std::format("render size {}x{} above the output {}x{}", renderWidth, renderHeight, outWidth, outHeight);
    if (outWidth > 8192 || outHeight > 8192)
        return "output above 8192";
    return {};
}

void ScaledOutput(float ratio, unsigned renderWidth, unsigned renderHeight, unsigned displayWidth, unsigned displayHeight,
                  unsigned& width, unsigned& height)
{
    width = displayWidth;
    height = displayHeight;

    constexpr float maxSide = 8192.0f;
    const float w = float(displayWidth), h = float(displayHeight);

    if (w > maxSide || h > maxSide || renderWidth > displayWidth || renderHeight > displayHeight)
        return;

    ratio = std::max({ std::clamp(ratio, 0.5f, 3.0f), renderWidth / w, renderHeight / h });
    ratio = std::min({ ratio, maxSide / w, maxSide / h });
    width = unsigned(std::lround(w * ratio));
    height = unsigned(std::lround(h * ratio));
}

bool Info(OsrInfo& info)
{
    std::lock_guard lock(s_mutex);

    if (s_infoContext == nullptr)
        return false;

    info = {};
    info.size = sizeof(info);
    return s_api.GetInfo(s_infoContext, &info) == OSR_OK;
}

std::wstring DlssPath()
{
    std::lock_guard lock(s_mutex);
    return s_dlssPath;
}

std::string DlssShown()
{
    std::lock_guard lock(s_mutex);
    return s_dlssShown;
}

uint32_t PresetFromConfig()
{
    const auto preset = Config::Instance()->OpenSrPreset.value_or_default();
    return _stricmp(preset.c_str(), "M") == 0 ? OSR_PRESET_M : _stricmp(preset.c_str(), "L") == 0 ? OSR_PRESET_L : OSR_PRESET_K;
}

bool FallToK(uint32_t preset)
{
    std::lock_guard lock(s_mutex);
    const auto error = RuntimeError();
    if (preset == OSR_PRESET_K || error.find("were not found in this file") == std::string::npos)
        return false;
    s_onlyK = Util::GetFileVersionString(s_dlssPath);
    if (s_onlyK.empty())
        s_onlyK = "?";
    Config::Instance()->OpenSrPreset.set_volatile_value("K");
    LOG_WARN("OpenSR: {}: this nvngx_dlss.dll ({}) has preset K only, L and M need 310.5.3 or newer. Running K", error,
             s_onlyK);
    return true;
}

std::string OnlyK()
{
    std::lock_guard lock(s_mutex);
    return s_onlyK;
}

const OsrApi2* Api2()
{
    std::lock_guard lock(s_mutex);
    return Load() && s_api2.PrepareVkDevice != nullptr ? &s_api2 : nullptr;
}

std::string LastError()
{
    std::lock_guard lock(s_mutex);
    return RuntimeError();
}

void SetInfoContext(void* context)
{
    std::lock_guard lock(s_mutex);
    s_infoContext = context;
}

void ClearInfoContext(void* context)
{
    std::lock_guard lock(s_mutex);
    if (s_infoContext == context)
        s_infoContext = nullptr;
}
} // namespace OpenSr

OpenSrFeatureDx12::OpenSrFeatureDx12(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters)
    : IFeature(InHandleId, InParameters), IFeature_Dx12(InHandleId, InParameters)
{
    std::lock_guard lock(s_mutex);
    _moduleLoaded = Load();
}

// The game releases a feature without waiting for its lists (and ChangeFeature's DelayedDestroy only holds the feature two
// seconds): the context goes two seconds after, once the GPU is surely done with its buffers.
static void DestroyLater(void* context)
{
    std::thread([context] {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        s_api.Destroy(context);
    }).detach();
}

OpenSrFeatureDx12::~OpenSrFeatureDx12()
{
    if (State::Instance().isShuttingDown || _context == nullptr)
        return;

    {
        std::lock_guard lock(s_mutex);
        if (s_infoContext == _context)
            s_infoContext = nullptr;
    }

    DestroyLater(_context);
    _context = nullptr;
}

bool OpenSrFeatureDx12::InitInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters)
{
    if (IsInited())
        return true;

    if (!ModuleLoaded() || Device == nullptr)
        return false;

    _initParameters = SetInitParameters(InParameters);

    if (!_initParameters)
        return false;

    if (!OpenSr::Usable(Device->GetAdapterLuid()))
    {
        LOG_ERROR("OpenSR: not usable: {}", OpenSr::Reason());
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

    // The feature's own flags, after OptiScaler's [InitFlags] overrides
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

    OsrCreateInfo info {};
    info.size = sizeof(info);
    info.preset = _preset;
    info.backend = OSR_BACKEND_D3D12;
    info.d3d12_device = Device;
    info.max_render_width = _maxRenderWidth;
    info.max_render_height = _maxRenderHeight;
    info.output_width = TargetWidth();
    info.output_height = TargetHeight();
    info.dlss_path = dlss.c_str();
    info.flags = 0;
    if (IsHdr())
        info.flags |= OSR_CREATE_HDR;
    if (LowResMV())
        info.flags |= OSR_CREATE_MV_LOW_RES;
    if (DepthInverted())
        info.flags |= OSR_CREATE_DEPTH_INVERTED;
    if (JitteredMV())
        info.flags |= OSR_CREATE_MV_JITTERED;
    if (OsrAutoExposure())
        info.flags |= OSR_CREATE_AUTO_EXPOSURE;

    // the runtime reads its L / M history filter from the process environment at Create
    SetEnvironmentVariableA("OSR_RRL_FILTER", Config::Instance()->OpenSrHistoryFilter.value_or_default() ? "1" : "0");
    SetEnvironmentVariableA("OSR_RRL_FAST", Config::Instance()->OpenSrFast.value_or_default() ? "1" : "0");
    SetEnvironmentVariableA("OSR_RRL_TEX", Config::Instance()->OpenSrHistoryTexture.value_or_default() ? "1" : "0");

    int32_t rc;
    {
        ScopedSkipVulkanHooks skipVulkanHooks {};
        ScopedNoReShadeLayer noReShadeLayer {};
        ScopedCreatingD3DDevice creatingDevice {};
        ScopedSkipSpoofingGlobal skipSpoofing {};
        // vkd3d-proton's BeginVkCommandBufferInterop takes only its own lists: the runtime's list stays native when
        // our proxy is armed (mochizuki or OpenRR)
        std::optional<DlssNr::Submission::SuppressProxyWrap> nativeLists;
        if (IdentifyGpu::getPrimaryGpu().d3d12IsVkd3dProton)
        {
            nativeLists.emplace();
            LOG_INFO("OpenSR on vkd3d-proton: the runtime's lists are made native (game's lists proxied: {})",
                     DlssNr::Backend::SubmissionHooksWanted());
        }
        rc = s_api.Create(&info, &_context);

        if (rc != OSR_OK && OpenSr::FallToK(_preset))
        {
            info.preset = _preset = OSR_PRESET_K;
            rc = s_api.Create(&info, &_context);
        }

        // Output Scaling's target may not fit in memory: the display's size then
        if (rc != OSR_OK && TargetWidth() > DisplayWidth() && SUCCEEDED(Device->GetDeviceRemovedReason()))
        {
            LOG_WARN("OpenSR: Create at {}x{} rc={}: {}; made without Output Scaling", TargetWidth(), TargetHeight(), rc,
                     RuntimeError());
            info.output_width = _targetWidth = DisplayWidth();
            info.output_height = _targetHeight = DisplayHeight();
            rc = s_api.Create(&info, &_context);

            // FSR in its place keeps the option
            if (rc == OSR_OK)
                Config::Instance()->OutputScalingEnabled.set_volatile_value(false);
        }
    }

    if (rc != OSR_OK || _context == nullptr)
    {
        const auto error = RuntimeError();
        LOG_ERROR("OpenSR: Create rc={}: {}", rc, error);
        // A preset the runtime does not build is the INI's choice, not a broken runtime
        if (!(rc == OSR_INVALID_ARGUMENT && _preset != OSR_PRESET_K))
            OpenSr::Block(std::format("Create failed ({})", error));
        _context = nullptr;
        return false;
    }

    _dlssPath = dlss;
    _createInfo = info;
    _createInfo.dlss_path = _dlssPath.c_str();

    {
        std::lock_guard lock(s_mutex);
        s_infoContext = _context;
    }

    LOG_INFO("OpenSR: created, preset {}, render {}x{} -> output {}x{} (display {}x{}), colour {}, depth {}, MV {} {}, "
             "exposure {}, weights from {}",
             _preset == OSR_PRESET_M ? "M" : _preset == OSR_PRESET_L ? "L" : "K", _maxRenderWidth, _maxRenderHeight,
             TargetWidth(), TargetHeight(), DisplayWidth(), DisplayHeight(), IsHdr() ? "HDR" : "LDR",
             DepthInverted() ? "reversed Z" : "standard Z", LowResMV() ? "render-size" : "display-size",
             JitteredMV() ? "jittered" : "not jittered", OsrAutoExposure() ? "auto" : "the game's texture",
             wstring_to_string(dlss));

    if (!IsHdr())
        _warnFloatLdr = true;

    SetInit(true);
    return true;
}

// The game's AutoExposure flag or the INI's, never the one OptiScaler's FSR path leaves behind: with the DLL a game
// without an exposure texture and without the flag runs at exposure 1, and K's auto exposure changes the image.
bool OpenSrFeatureDx12::OsrAutoExposure() const
{
    const auto& cfg = *Config::Instance();
    return cfg.AutoExposure.has_value() ? cfg.AutoExposure.value()
                                        : (GetFeatureFlags() & NVSDK_NGX_DLSS_Feature_Flags_AutoExposure) != 0;
}

// A context that takes every render size up to the output's: made once, so dynamic resolution's next steps cost nothing.
// Its history starts here.
void OpenSrFeatureDx12::Grow()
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
        std::optional<DlssNr::Submission::SuppressProxyWrap> nativeLists;
        if (IdentifyGpu::getPrimaryGpu().d3d12IsVkd3dProton)
            nativeLists.emplace();
        rc = s_api.Create(&info, &context);
    }

    if (rc != OSR_OK || context == nullptr)
    {
        LOG_WARN("OpenSR: render {}x{} past the {}x{} it was created with, and a larger context rc={}: {}", RenderWidth(),
                 RenderHeight(), _maxRenderWidth, _maxRenderHeight, rc, RuntimeError());
        _cannotGrow = true;
        return;
    }

    LOG_INFO("OpenSR: render {}x{} past the {}x{} it was created with, takes up to {}x{} now", RenderWidth(), RenderHeight(),
             _maxRenderWidth, _maxRenderHeight, info.max_render_width, info.max_render_height);
    {
        std::lock_guard lock(s_mutex);
        if (s_infoContext == _context)
            s_infoContext = context;
    }
    DestroyLater(_context);
    _context = context;
    _maxRenderWidth = info.max_render_width;
    _maxRenderHeight = info.max_render_height;
}

void OpenSrFeatureDx12::FallBack(const std::string& why)
{
    if (_fellBack)
        return;

    _fellBack = true;
    LOG_ERROR("OpenSR: {}; switching to FSR", why);
    if (Device != nullptr && FAILED(Device->GetDeviceRemovedReason()))
        Util::GetDeviceRemovedReason(Device);
    ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "OpenSR stopped, the upscaler goes back to FSR (see the log)" });

    OpenSr::Block(why);

    State::Instance().RequestBackend(Handle()->Id, Upscaler::FFX);
}

// ScaledOutput rounds and limits the target, the base's display x multiplier would never match it: made again only when
// the game's own upscaleSize changes
bool OpenSrFeatureDx12::UpdateOutputResolution(const NVSDK_NGX_Parameter* InParameters)
{
    unsigned int width = 0, height = 0;
    InParameters->Get("FSR.upscaleSize.width", &width);
    InParameters->Get("FSR.upscaleSize.height", &height);

    if (width == 0 || height == 0 || (width == _displayWidth && height == _displayHeight))
        return false;

    _displayWidth = _targetWidth = width;
    _displayHeight = _targetHeight = height;
    return true;
}

bool OpenSrFeatureDx12::EvaluateInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters)
{
    if (!IsInited() || _context == nullptr || _fellBack)
        return false;

    const auto& cfg = *Config::Instance();
    auto& state = State::Instance();

    if (_frameCount % 30 == 0)
    {
        OsrInfo info {};
        info.size = sizeof(info);

        if (s_api.GetInfo(_context, &info) == OSR_OK)
        {
            if (_frameCount % 600 == 0)
                LOG_INFO("OpenSR: {}, {} frames, GPU {:.2f} ms (avg {:.2f}: copies {:.2f}, input {:.2f}, network {:.2f}, "
                         "output {:.2f}), network {}x{}",
                         info.message, info.frames, info.gpu_ms_last, info.gpu_ms_average, info.gpu_ms_parts[0],
                         info.gpu_ms_parts[1], info.gpu_ms_parts[2], info.gpu_ms_parts[3], info.network_width,
                         info.network_height);

            if (info.state == OSR_STATE_FAILED)
            {
                const auto why = std::format("the runtime failed: {}", info.message);

                if (SUCCEEDED(Device->GetDeviceRemovedReason()) && OpenNrRr::DropOutputScaling(this, why))
                    return true;

                FallBack(why);
                return false;
            }
        }
    }

    const auto get = [InParameters](const char* key)
    {
        ID3D12Resource* resource = nullptr;
        TryGetNGXVoidPointer(*InParameters, key, resource);
        return resource;
    };

    ID3D12Resource* color = get(NVSDK_NGX_Parameter_Color);
    ID3D12Resource* depth = get(NVSDK_NGX_Parameter_Depth);
    ID3D12Resource* motion = get(NVSDK_NGX_Parameter_MotionVectors);
    ID3D12Resource* output = get(NVSDK_NGX_Parameter_Output);
    ID3D12Resource* exposure = OsrAutoExposure() ? nullptr : get(NVSDK_NGX_Parameter_ExposureTexture);

    // display-size motion vectors: K does not read depth (L and M always do)
    if (color == nullptr || (depth == nullptr && (LowResMV() || _preset != OSR_PRESET_K)) || motion == nullptr ||
        output == nullptr)
    {
        FallBack(std::format("the game gave no {}", color == nullptr    ? "colour"
                                                    : motion == nullptr ? "motion vectors"
                                                    : depth == nullptr  ? "depth"
                                                                        : "output"));
        return false;
    }

    // The states FSR assumes: inputs readable by compute, output a UAV (Evaluate already moved the game's there); the
    // INI's barriers say otherwise for the inputs, and a game that names Unreal to NGX keeps the colour as a render
    // target and the motion vectors as a UAV. The AMD NR replacement colour is already readable and is never moved.
    const bool unreal =
        state.NVNGX_Engine == NVSDK_NGX_ENGINE_TYPE_UNREAL || state.gameQuirks & GameQuirk::ForceUnrealEngine;
    const auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const bool amdReplacement = DlssNr::AmdBridge::HasReplacement(InParameters);
    const auto colorState = amdReplacement ? read : Barrier(cfg.ColorResourceBarrier, unreal ? D3D12_RESOURCE_STATE_RENDER_TARGET : read);
    const auto motionState = Barrier(cfg.MVResourceBarrier, unreal ? uav : read);
    const auto depthState = Barrier(cfg.DepthResourceBarrier, read);
    const auto exposureState = Barrier(cfg.ExposureResourceBarrier, read);

    OsrFrame frame {};
    frame.size = sizeof(frame);

    unsigned int width = 0;
    unsigned int height = 0;
    GetRenderResolution(InParameters, &width, &height);
    if (const auto desc = color->GetDesc();
        !_cannotGrow && PastCreateSize(InParameters, _maxRenderWidth, _maxRenderHeight, _createInfo.output_width,
                                       _createInfo.output_height, desc.Width, desc.Height))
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
        unsigned int x = 0, y = 0;
        InParameters->Get(baseX, &x);
        InParameters->Get(baseY, &y);
        t.x = x;
        t.y = y;
    };

    frame.color = { color, (uint32_t) read };
    subrect(frame.color, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X,
            NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y);
    frame.depth = { depth, (uint32_t) read };
    subrect(frame.depth, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X,
            NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y);
    frame.motion = { motion, (uint32_t) read };
    subrect(frame.motion, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X,
            NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y);
    frame.exposure = { exposure, (uint32_t) read };
    // Output may be OptiScaler's own buffer ahead of RCAS or output scaling, so it is written from its origin (as FSR).
    frame.output = { output, (uint32_t) uav };

    // Into the states above for the runtime, back afterwards
    struct Move
    {
        ID3D12Resource* resource;
        D3D12_RESOURCE_STATES from, to;
    };
    const Move moves[] = { { color, colorState, read },
                           { motion, motionState, read },
                           { depth, depthState, read },
                           { exposure, exposureState, read } };
    for (const auto& m : moves)
        if (m.resource != nullptr && m.from != m.to)
            ResourceBarrier(InCommandList, m.resource, m.from, m.to);

    const int32_t rc = s_api.Evaluate(_context, &frame, DlssNr::Submission::InteropList(InCommandList));

    for (const auto& m : moves)
        if (m.resource != nullptr && m.from != m.to)
            ResourceBarrier(InCommandList, m.resource, m.to, m.from);

    if (rc != OSR_OK)
    {
        const auto why = std::format("Evaluate rc={}: {}", rc, RuntimeError());

        if (SUCCEEDED(Device->GetDeviceRemovedReason()) && OpenNrRr::DropOutputScaling(this, why))
            return true;

        FallBack(why);
        return false;
    }

    if (_warnFloatLdr)
    {
        _warnFloatLdr = false;
        const auto f = color->GetDesc().Format;
        if (f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R11G11B10_FLOAT || f == DXGI_FORMAT_R32G32B32A32_FLOAT)
            LOG_WARN("OpenSR: the colour is floating point but the game says LDR; set [InitFlags] HDR=true if the image "
                     "looks dull");
    }

    if (_frameCount == 0)
        LOG_INFO("OpenSR: first frame {}x{} -> {}x{}, colour {} depth {} motion {} output {} exposure {}, pre-exposure "
                 "{:.3f}, MV scale {:.1f} x {:.1f}",
                 frame.render_width, frame.render_height, TargetWidth(), TargetHeight(), (int) color->GetDesc().Format,
                 depth != nullptr ? (int) depth->GetDesc().Format : -1, (int) motion->GetDesc().Format, (int) output->GetDesc().Format,
                 exposure != nullptr ? (int) exposure->GetDesc().Format : -1, frame.pre_exposure, frame.mv_scale_x,
                 frame.mv_scale_y);

    _hasColor = true;
    _hasDepth = depth != nullptr;
    _hasMV = true;
    _hasOutput = true;
    _hasExposure = exposure != nullptr;
    _frameCount++;
    return true;
}
