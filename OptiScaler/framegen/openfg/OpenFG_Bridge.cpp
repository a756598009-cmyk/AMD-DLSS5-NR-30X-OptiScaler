#include "pch.h"
#include "OpenFG_Bridge.h"
#include "openfg_api.h"

#include <Config.h>
#include <State.h>
#include <Util.h>
#include <misc/SkipSpoof.h>
#include <dlssnr/submission/InteropList.h>

#include <dxgi1_4.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <format>
#include <mutex>
#include <thread>

namespace OpenFG
{

namespace
{

using PFN_GetAbi = uint32_t (*)();
using PFN_Create = OfgResult (*)(const OfgCreateInfo*, OfgContext**);
using PFN_Destroy = void (*)(OfgContext*);
using PFN_Inputs = OfgResult (*)(OfgContext*, void*, uint32_t, const OfgFrameInputs*);
using PFN_Generate = OfgResult (*)(OfgContext*, void*, uint32_t, const OfgGenerateDesc*, uint32_t*);
using PFN_Each = OfgResult (*)(OfgContext*, void*, uint32_t, const OfgGenerateDesc*, uint32_t*, OfgAfterFrameFn, void*);
using PFN_Info = OfgResult (*)(OfgContext*, OfgInfo*);
using PFN_Indexed = OfgResult (*)(OfgContext*, void*, uint32_t, const OfgTexture*, const OfgTexture*, uint32_t, uint32_t,
                                  uint32_t*);
using PFN_Error = const char* (*) (OfgContext*);
using PFN_SetOptions = OfgResult (*)(OfgContext*, float, uint32_t);
using PFN_Download = OfgResult (*)(OfgContext*, const char*, void*, uint64_t*);
using PFN_PrepareVk = OfgResult (*)(void*, uint32_t, const void*, void*, void**);
using PFN_FinishVk = OfgResult (*)(void*, void*);
using PFN_CreateVk = OfgResult (*)(const OfgCreateInfo*, const OfgVkDevice*, OfgContext**);
using PFN_DestroyNow = void (*)(OfgContext*);

enum class Phase
{
    Idle,
    Building,
    Ready,
    Failed
};

std::mutex s_mutex;
bool s_loadTried = false;
HMODULE s_module = nullptr;
PFN_Create s_create = nullptr;
PFN_Destroy s_destroy = nullptr;
PFN_Inputs s_inputs = nullptr;
PFN_Generate s_generate = nullptr;
PFN_Each s_each = nullptr; // optional (runtimes from 2026-11-18)
PFN_Info s_info = nullptr;
PFN_Indexed s_indexed = nullptr;
PFN_Error s_error = nullptr;
PFN_SetOptions s_setOptions = nullptr; // older runtimes lack it: the options then rebuild the context
PFN_Download s_download = nullptr; // validation export of the runtime, for the dump below
// the Vulkan host: absent in older runtimes, OpenFGVulkan then does nothing
PFN_PrepareVk s_prepareVk = nullptr;
PFN_FinishVk s_finishVk = nullptr;
PFN_CreateVk s_createVk = nullptr;
PFN_DestroyNow s_destroyNow = nullptr;

OfgContext* s_ctx = nullptr;
Phase s_phase = Phase::Idle;
std::string s_reason;
ID3D12Device* s_device = nullptr;
uint32_t s_width = 0, s_height = 0;
DXGI_FORMAT s_format = DXGI_FORMAT_UNKNOWN;
uint32_t s_preset = OFG_PRESET_C;
bool s_guard = false;
bool s_hdr10 = false;
bool s_sharp = false;
// OfgCreateInfo.ui_recompose: 0 / 1 as set, 3 (auto, unset) = on when the game gives a HUD-less and a UI texture
uint32_t s_uiRecompose = 0;

uint32_t UiRecompose()
{
    const auto& v = Config::Instance()->OpenFGUiRecompose;
    return v.has_value() ? (v.value() ? 1u : 0u) : 3u;
}
bool s_slotReady[OFG_SLOTS] {};
// The runtime starts over whenever the HUD-less comes or goes, as the DLSS-FG does, and holds the real frame that time.
// HUDFix finds it only on some frames in some games: left out until it was there HudlessSteady frames in a row.
constexpr uint32_t HudlessSteady = 30;
uint32_t s_hudlessWait = 0;
bool s_hudlessUsed = false;

// A/B timing: means of the runtime's GPU timestamps over ~300 real frames
uint32_t s_timedFrames = 0;
double s_sumReal = 0.0, s_sumGenerated = 0.0;
uint32_t s_lastCount = 0;
std::atomic<uint64_t> s_buildId { 0 };
// generations refused in a row, rebuilds included: a mismatch a rebuild does not cure stops at 3
uint32_t s_refusedInRow = 0;
// the device's adapter, for the VRAM figures in the timing line (made once per device, off the game's thread)
IDXGIAdapter3* s_adapter = nullptr;
LUID s_adapterLuid {};

IDXGIAdapter3* AdapterOf(ID3D12Device* device)
{
    const uint64_t skip = SkipSpoof::AddEntry(SkipSpoofType::Thread);
    IDXGIFactory4* factory = nullptr;
    IDXGIAdapter3* adapter = nullptr;

    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
    {
        factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter));
        factory->Release();
    }

    SkipSpoof::RemoveEntry(skip);
    return adapter;
}

// "VRAM 9.1 of 15.4 GB" (local segment: usage of the whole process against the OS budget); empty when unknown
std::string VramText()
{
    DXGI_QUERY_VIDEO_MEMORY_INFO info {};

    if (s_adapter == nullptr || FAILED(s_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) ||
        info.Budget == 0)
        return {};

    return std::format(", VRAM {:.1f} of {:.1f} GB{}", info.CurrentUsage / 1073741824.0, info.Budget / 1073741824.0,
                       info.CurrentUsage > info.Budget ? " (over budget: expect stutter, try a lower resolution or 2X/3X)" : "");
}

// A refusal can come every frame: the same text goes to the log once per 5 s, with the repeats
void WarnLimited(const std::string& text)
{
    static std::string last;
    static uint32_t repeats = 0;
    static ULONGLONG lastTick = 0;
    const ULONGLONG now = GetTickCount64();

    if (text == last && now - lastTick < 5000)
    {
        ++repeats;
        return;
    }

    if (repeats > 0)
        LOG_WARN("OpenFG: {} (and {} more times)", text, repeats);
    else
        LOG_WARN("OpenFG: {}", text);

    last = text;
    repeats = 0;
    lastTick = now;
}

void RuntimeLog(int level, const char* message)
{
    if (level >= 2)
        LOG_ERROR("OpenFG: {}", message);
    else if (level == 1)
        LOG_WARN("OpenFG: {}", message);
    else
        LOG_INFO("OpenFG: {}", message);
}

// Caller holds s_mutex
bool Load()
{
    if (s_loadTried)
        return s_module != nullptr;

    s_loadTried = true;
    const auto path = Util::DllPath().parent_path() / L"OpenFgRuntime.dll";

    if (!Installed())
    {
        s_reason = kNotInstalled;
        LOG_WARN("OpenFG: {} ({})", s_reason, wstring_to_string(path.wstring()));
        return false;
    }

    s_module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);

    if (s_module == nullptr)
    {
        s_reason = std::format("OpenFgRuntime.dll did not load (error {})", GetLastError());
        LOG_ERROR("OpenFG: {}", s_reason);
        return false;
    }

    auto abi = reinterpret_cast<PFN_GetAbi>(GetProcAddress(s_module, "OfgGetAbiVersion"));
    s_create = reinterpret_cast<PFN_Create>(GetProcAddress(s_module, "OfgCreate"));
    s_destroy = reinterpret_cast<PFN_Destroy>(GetProcAddress(s_module, "OfgDestroy"));
    s_inputs = reinterpret_cast<PFN_Inputs>(GetProcAddress(s_module, "OfgRecordFrameInputs"));
    s_generate = reinterpret_cast<PFN_Generate>(GetProcAddress(s_module, "OfgRecordGenerate"));
    s_info = reinterpret_cast<PFN_Info>(GetProcAddress(s_module, "OfgGetInfo"));
    s_indexed = reinterpret_cast<PFN_Indexed>(GetProcAddress(s_module, "OfgRecordGenerateIndexed"));
    s_each = reinterpret_cast<PFN_Each>(GetProcAddress(s_module, "OfgRecordGenerateEach"));
    s_error = reinterpret_cast<PFN_Error>(GetProcAddress(s_module, "OfgGetLastError"));
    s_setOptions = reinterpret_cast<PFN_SetOptions>(GetProcAddress(s_module, "OfgSetOptions"));
    s_download = reinterpret_cast<PFN_Download>(GetProcAddress(s_module, "OfgDebugDownload"));
    s_prepareVk = reinterpret_cast<PFN_PrepareVk>(GetProcAddress(s_module, "OfgPrepareVkDevice"));
    s_finishVk = reinterpret_cast<PFN_FinishVk>(GetProcAddress(s_module, "OfgFinishVkDevice"));
    s_createVk = reinterpret_cast<PFN_CreateVk>(GetProcAddress(s_module, "OfgCreateVk"));
    s_destroyNow = reinterpret_cast<PFN_DestroyNow>(GetProcAddress(s_module, "OfgDestroyNow"));

    if (!abi || abi() != OFG_ABI_VERSION || !s_create || !s_destroy || !s_inputs || !s_generate || !s_info || !s_error || !s_indexed)
    {
        s_reason = std::format("OpenFgRuntime.dll does not offer ABI {}", OFG_ABI_VERSION);
        LOG_ERROR("OpenFG: {}", s_reason);
        FreeLibrary(s_module);
        s_module = nullptr;
        return false;
    }

    LOG_INFO("OpenFG: runtime loaded ({})", wstring_to_string(path.wstring()));
    return true;
}

std::wstring FindDlssg()
{
    std::error_code ec;
    std::vector<std::filesystem::path> candidates;

    if (State::Instance().NVNGX_DLSSG_Path.has_value())
    {
        std::filesystem::path p = State::Instance().NVNGX_DLSSG_Path.value();
        candidates.push_back(std::filesystem::is_directory(p, ec) ? p / L"nvngx_dlssg.dll" : p);
    }

    auto exe = Util::ExePath();
    candidates.push_back((std::filesystem::is_directory(exe, ec) ? exe : exe.parent_path()) / L"nvngx_dlssg.dll");
    candidates.push_back(Util::DllPath().parent_path() / L"nvngx_dlssg.dll");

    for (auto& c : candidates)
    {
        if (std::filesystem::exists(c, ec))
            return c.wstring();
    }

    return {};
}

// An RGB10A2 swapchain in HDR10 (PQ BT.2020): the runtime works on it in its SDR-like space unless PQ is asked
bool Hdr10(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_R10G10B10A2_UNORM && !Config::Instance()->OpenFGHdrPQ.value_or_default() &&
           State::Instance().outputColorSpace.dxgiColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
}

bool ConfigPresetA() { return Config::Instance()->OpenFGPreset.value_or_default() == 1; }
// The runtime refuses preset A above 1440 lines (runtime.cpp); C runs there instead of no frames at all
uint32_t PresetFor(uint32_t height) { return ConfigPresetA() && height <= 1440 ? OFG_PRESET_A : OFG_PRESET_C; }
// The guard only patches the sharp warp: without it the chain is the DLSS-FG's own, the guard's pick included off
bool ConfigGuard()
{
    return Config::Instance()->OpenFGReflectionGuard.value_or_default() && Config::Instance()->OpenFGSharpWarp.value_or_default();
}

const char* PresetName(uint32_t preset) { return preset == OFG_PRESET_A ? "A" : "C"; }

// Backbuffers can come typeless or sRGB, the runtime takes the plain formats of the same layout
DXGI_FORMAT RuntimeFormat(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return format;
    }
}

// Caller holds s_mutex
void StartBuild(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, const FrameInputs& in)
{
    if (s_ctx != nullptr)
    {
        s_destroy(s_ctx); // the runtime releases it two seconds later
        s_ctx = nullptr;
    }

    for (auto& r : s_slotReady)
        r = false;

    s_preset = PresetFor(height);
    s_guard = ConfigGuard();
    // what this build is for, before any failure: a failure holds for these only (RecordInputs)
    s_device = device;
    s_width = width;
    s_height = height;
    s_format = format;
    auto dlssg = FindDlssg();

    if (dlssg.empty())
    {
        s_phase = Phase::Failed;
        s_reason = "no nvngx_dlssg.dll found (the game's folder or OptiScaler's); the network weights come from it";
        LOG_ERROR("OpenFG: {}", s_reason);
        return;
    }

    s_hdr10 = Hdr10(format);
    s_sharp = Config::Instance()->OpenFGSharpWarp.value_or_default();
    s_uiRecompose = UiRecompose();
    s_timedFrames = 0;
    s_sumReal = s_sumGenerated = 0.0;
    s_phase = Phase::Building;
    s_reason.clear();
    const uint64_t id = ++s_buildId;
    device->AddRef();

    // The final image's guides have no camera to find (flat synthetic depth, optical-flow motion): the fit is identity at
    // best, and on a still view with a few things moving it came out as a zoom now and then, a second copy of the
    // picture over the generated frame
    const bool estimate = Config::Instance()->OpenFGEstimateCamera.value_or_default() &&
                          !(Config::Instance()->OpenFGFinalImage.value_or_default() &&
                            Config::Instance()->DlssNrPresent.value_or_default());
    if (ConfigPresetA() && s_preset != OFG_PRESET_A)
        LOG_INFO("OpenFG: preset A goes up to 1440 lines, preset C at {}x{}", width, height);

    LOG_INFO("OpenFG: building for {}x{} format {}, preset {} with {} (sharp warp {}, reflection guard {}, UI recompose {}, HDR in PQ {}, HDR10 {}, camera fit {})",
             width, height, (UINT) format, PresetName(s_preset), wstring_to_string(dlssg), s_sharp,
             s_guard, s_uiRecompose,
             Config::Instance()->OpenFGHdrPQ.value_or_default(), s_hdr10, estimate);

    // The shaders beside OptiScaler, not beside the loaded runtime: the RE Engine (with REFramework) loads the game
    // folder's DLLs from copies in _storage_, where the openfg folder is not copied
    std::wstring shaderDir;
    {
        std::error_code ec;
        const auto dir = Util::DllPath().parent_path() / L"openfg";

        if (std::filesystem::is_directory(dir, ec))
            shaderDir = dir.wstring();
    }

    // The inputs as this frame gives them: the runtime makes their buffers while it builds, not at the first frames on
    // the game's thread with its list open (Pragmata: 55 ms there, right before Streamline failed to close that list)
    OfgCreateInfo pre {};
    ID3D12Resource* const inputs[4] = { in.depth, in.motionVectors, in.hudless, in.ui };

    for (int i = 0; i < 4; ++i)
    {
        if (inputs[i] != nullptr)
        {
            const auto d = inputs[i]->GetDesc();
            pre.inputs[i] = { (uint32_t) d.Format, (uint32_t) d.Width, d.Height };
        }
    }

    pre.render_width = in.renderWidth;
    pre.render_height = in.renderHeight;
    pre.inputs_keep = in.keep ? 1 : 0;

    std::thread(
        [device, width, height, format, dlssg, id, shaderDir, pre, preset = s_preset, guard = s_guard, hdr10 = s_hdr10, sharp = s_sharp, uiRecompose = s_uiRecompose, estimate]()
        {
            OfgCreateInfo ci = pre;
            ci.size = sizeof(ci);
            ci.device = device;
            ci.width = width;
            ci.height = height;
            ci.format = (uint32_t) format;
            ci.dlssg_dll = dlssg.c_str();
            ci.shader_dir = shaderDir.empty() ? nullptr : shaderDir.c_str();
            ci.log = RuntimeLog;
            ci.preset = preset;
            ci.candidate_blend = sharp ? 0.25f : 0.f;
            ci.hdr_space = Config::Instance()->OpenFGHdrPQ.value_or_default() ? 1 : 0;
            ci.ui_recompose = uiRecompose;
            ci.color_space = hdr10 ? 1 : 0;
            ci.estimate_camera = estimate ? 1 : 0;
            ci.hdr_paper_white = Config::Instance()->OpenFGHdrPaperWhite.value_or_default();
            ci.cubic_warp = Config::Instance()->OpenFGCubicWarp.value_or_default() ? 1 : 0;
            ci.candidate_gate = guard ? 0.02f : 0.f;
            ci.candidate_pick = guard ? 0.2f : 0.f;

            OfgContext* ctx = nullptr;
            OfgResult result;
            {
                ScopedNoReShadeLayer noReShadeLayer {};
                // on Proton the runtime checks the GPU through Vulkan: the real one, on this thread only
                ScopedSkipSpoofingThread skipSpoofing {};
                result = s_create(&ci, &ctx);
            }
            const LUID luid = device->GetAdapterLuid();
            IDXGIAdapter3* adapter = nullptr;

            if (result == OFG_OK && (s_adapter == nullptr || memcmp(&luid, &s_adapterLuid, sizeof(luid)) != 0))
                adapter = AdapterOf(device);

            std::lock_guard<std::mutex> lock(s_mutex);

            if (id != s_buildId.load() || result != OFG_OK)
            {
                if (result != OFG_OK && id == s_buildId.load())
                {
                    s_phase = Phase::Failed;
                    s_reason = s_error(nullptr);
                    LOG_ERROR("OpenFG: not running: {}", s_reason);
                }

                if (ctx != nullptr)
                    s_destroy(ctx);
            }
            else
            {
                s_ctx = ctx;
                s_phase = Phase::Ready;

                if (adapter != nullptr)
                {
                    if (s_adapter != nullptr)
                        s_adapter->Release();

                    s_adapter = adapter;
                    s_adapterLuid = luid;
                    adapter = nullptr;
                }

                LOG_INFO("OpenFG: running{}", VramText());
            }

            if (adapter != nullptr)
                adapter->Release();

            device->Release();
        })
        .detach();
}

// Diagnostics: with a folder "openfg-dump" beside OptiScaler, a file "go" put there records the next DumpFrames real
// frames, each into openfg-dump\run<n>\f<k>: the runtime's copies of the inputs, both colour sets, the last generated
// frame and a few chain buffers (raw, OpenFG/tools/fg_dump.py and opt-loop tools read them), and from the final image
// path its own guides (DumpFolder below). The runtime's buffers are read at the next frame's inputs after the GPU had
// time to finish the dumped frame. Nothing runs while the folder is missing: one existence check every 30 frames.
constexpr uint32_t DumpFrames = 8;
std::mutex s_dumpMutex;
std::filesystem::path s_dumpRun, s_dumpPending;
uint32_t s_dumpLeft = 0, s_dumpIndex = 0, s_dumpPoll = 0;

// Caller holds s_mutex
void DumpPending()
{
    std::filesystem::path dir;
    {
        std::lock_guard<std::mutex> lock(s_dumpMutex);
        dir.swap(s_dumpPending);
    }

    if (dir.empty() || !s_download || s_ctx == nullptr)
        return;

    Sleep(100);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::vector<char> buf(256u << 20);
    std::string written;

    for (const char* name : { "in_depth", "in_mv", "in_ui", "bb_raw", "out_raw", "gout8", "M", "r_20", "p2c", "c.0e",
                              "p.0e", "c.0f", "p.0f", "c.11", "p.11", "c.14", "c.15", "c.21", "p.21", "c.07", "r_16",
                              "r_17", "k25", "k26", "r_1f" })
    {
        uint64_t size = buf.size();

        if (s_download(s_ctx, name, buf.data(), &size) != OFG_OK)
            continue;

        std::ofstream(dir / (std::string(name) + ".bin"), std::ios::binary).write(buf.data(), (std::streamsize) size);
        written += std::string(" ") + name;
    }

    std::ofstream(dir / "meta.txt") << std::format("{} {} {} {}\n", s_width, s_height, (int) s_format, s_preset);
    LOG_INFO("OpenFG: dump in {}:{}", wstring_to_string(dir.wstring()), written);
}

// After each real frame (s_mutex held)
void DumpTick()
{
    std::lock_guard<std::mutex> lock(s_dumpMutex);

    if (s_dumpLeft > 0)
    {
        s_dumpPending = s_dumpRun / std::format("f{}", s_dumpIndex++);

        if (--s_dumpLeft == 0)
            LOG_INFO("OpenFG: dump of {} frames done in {}", DumpFrames, wstring_to_string(s_dumpRun.wstring()));

        return;
    }

    if (++s_dumpPoll % 30 != 0)
        return;

    std::error_code ec;
    const auto dir = Util::DllPath().parent_path() / L"openfg-dump";

    if (!std::filesystem::exists(dir / L"go", ec))
        return;

    std::filesystem::remove(dir / L"go", ec);

    for (uint32_t n = 1;; ++n)
    {
        s_dumpRun = dir / std::format("run{}", n);

        if (!std::filesystem::exists(s_dumpRun, ec))
            break;
    }

    s_dumpLeft = DumpFrames;
    s_dumpIndex = 0;
    LOG_INFO("OpenFG: dump of the next {} real frames into {}", DumpFrames, wstring_to_string(s_dumpRun.wstring()));
}

} // namespace

bool Active() { return State::Instance().openFgActive; }

std::filesystem::path DumpFolder()
{
    std::lock_guard<std::mutex> lock(s_dumpMutex);
    return s_dumpLeft > 0 ? s_dumpRun / std::format("f{}", s_dumpIndex) : std::filesystem::path {};
}

bool RecordInputs(ID3D12Device* device, ID3D12GraphicsCommandList* list, uint32_t slot, uint32_t width, uint32_t height,
                  DXGI_FORMAT format, const FrameInputs& in)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    DumpPending();
    slot %= OFG_SLOTS;
    s_slotReady[slot] = false;
    format = RuntimeFormat(format);

    // a failure holds until the preset, the device, the size or the format changes (preset A refuses more than 1440
    // lines, a game recreates its device after a removal: a smaller window or the new device gets OpenFG back)
    if (!Load() || device == nullptr || list == nullptr)
        return false;

    if (s_phase == Phase::Failed && PresetFor(height) == s_preset && ConfigGuard() == s_guard && device == s_device && width == s_width &&
        height == s_height && format == s_format)
        return false;

    if (s_phase == Phase::Building)
        return false;

    if (s_ctx == nullptr || device != s_device || width != s_width || height != s_height || format != s_format ||
        PresetFor(height) != s_preset || ConfigGuard() != s_guard || Hdr10(format) != s_hdr10)
    {
        StartBuild(device, width, height, format, in);
        return false;
    }

    // the menu's sharp warp / HUD recompose go to the live context (push constants, no rebuild)
    const bool sharp = Config::Instance()->OpenFGSharpWarp.value_or_default();
    const uint32_t uiRecompose = UiRecompose();

    if (sharp != s_sharp || uiRecompose != s_uiRecompose)
    {
        if (s_setOptions == nullptr)
        {
            StartBuild(device, width, height, format, in);
            return false;
        }

        s_setOptions(s_ctx, sharp ? 0.25f : 0.f, uiRecompose);
        s_sharp = sharp;
        s_uiRecompose = uiRecompose;
        LOG_INFO("OpenFG: sharp warp {}, UI recompose {}", sharp, uiRecompose);
    }

    OfgFrameInputs fi {};
    fi.size = sizeof(fi);
    fi.depth = { in.depth, (uint32_t) in.depthState };
    fi.motion_vectors = { in.motionVectors, (uint32_t) in.motionVectorsState };

    if (in.hudless == nullptr)
    {
        if (s_hudlessUsed || s_hudlessWait > 0)
            s_hudlessWait = HudlessSteady;
    }
    else if (s_hudlessWait > 0)
    {
        --s_hudlessWait;
    }

    s_hudlessUsed = in.hudless != nullptr && s_hudlessWait == 0;

    if (s_hudlessUsed)
        fi.hudless = { in.hudless, (uint32_t) in.hudlessState };

    fi.ui = { in.ui, (uint32_t) in.uiState };
    fi.render_width = in.renderWidth;
    fi.render_height = in.renderHeight;
    fi.mv_scale[0] = in.mvScale[0];
    fi.mv_scale[1] = in.mvScale[1];

    if (in.clipToPrevClip != nullptr)
        memcpy(fi.clip_to_prev_clip, in.clipToPrevClip, sizeof(fi.clip_to_prev_clip));

    if (in.prevClipToClip != nullptr)
        memcpy(fi.prev_clip_to_clip, in.prevClipToClip, sizeof(fi.prev_clip_to_clip));

    fi.depth_inverted = in.invertedDepth ? 1 : 0;
    fi.reset = in.reset ? 1 : 0;
    fi.keep = in.keep ? 1 : 0;

    const auto result = s_inputs(s_ctx, DlssNr::Submission::InteropList(list), slot, &fi);

    if (result == OFG_OK)
    {
        s_slotReady[slot] = true;
        return true;
    }

    if (result == OFG_ERROR)
    {
        s_phase = Phase::Failed;
        s_reason = s_error(s_ctx);
        LOG_ERROR("OpenFG: inputs failed, FG off: {}", s_reason);
    }
    else
    {
        WarnLimited(std::string("inputs refused: ") + s_error(s_ctx));
    }

    return false;
}

// After a runtime record call (s_mutex held): timing on real frames, a failure turns the runtime off
bool Finish(OfgResult result, uint32_t count, bool realFrame)
{
    if (result == OFG_OK)
    {
        s_lastCount = count;
        s_refusedInRow = 0;

        if (!realFrame)
            return true;

        OfgInfo info { sizeof(info) };
        DumpTick();

        if (s_info(s_ctx, &info) == OFG_OK && info.gpu_ms_real > 0.0f)
        {
            s_sumReal += info.gpu_ms_real;
            s_sumGenerated += info.gpu_ms_generated;

            if (++s_timedFrames >= 300)
            {
                LOG_INFO("OpenFG timing: real {:.3f} ms, generated {:.3f} ms/frame, count {}, preset {}, {}x{} fmt {} "
                         "({} frames, {} interpolated){}",
                         s_sumReal / s_timedFrames, s_sumGenerated / s_timedFrames, count, PresetName(s_preset),
                         s_width, s_height, (UINT) s_format, info.frames, info.interpolated, VramText());
                s_timedFrames = 0;
                s_sumReal = s_sumGenerated = 0.0;
            }
        }

        return true;
    }

    if (result == OFG_ERROR)
    {
        s_phase = Phase::Failed;
        s_reason = s_error(s_ctx);
        LOG_ERROR("OpenFG: generation failed, FG off: {}", s_reason);
    }
    else
    {
        // a size / format change: rebuilt at the next inputs. Frames that never match what the inputs describe (a
        // present resource of another size or format than the swapchain) would rebuild forever: off for this setup
        const std::string error = s_error(s_ctx);
        WarnLimited("generation refused: " + error);

        if (++s_refusedInRow >= 3)
        {
            s_phase = Phase::Failed;
            s_reason = "the frames to generate from do not match what OpenFG was built for (" + error + ")";
            LOG_ERROR("OpenFG: refused 3 times in a row with rebuilds, FG off for this setup: {}", s_reason);
        }
        else
        {
            s_width = 0;
        }
    }

    return false;
}

bool Generate(ID3D12GraphicsCommandList* list, uint32_t slot, ID3D12Resource* backbuffer,
              D3D12_RESOURCE_STATES backbufferState, ID3D12Resource* const* outputs,
              const D3D12_RESOURCE_STATES* outputStates, uint32_t count)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    slot %= OFG_SLOTS;

    if (s_phase != Phase::Ready || s_ctx == nullptr || !s_slotReady[slot] || list == nullptr || backbuffer == nullptr ||
        count == 0)
        return false;

    s_slotReady[slot] = false;

    OfgGenerateDesc d {};
    d.size = sizeof(d);
    d.backbuffer = { backbuffer, (uint32_t) backbufferState };
    d.count = std::min<uint32_t>(count, OFG_MAX_GENERATED);

    for (uint32_t i = 0; i < d.count; ++i)
        d.outputs[i] = { outputs[i], (uint32_t) outputStates[i] };

    uint32_t interpolated = 0;
    return Finish(s_generate(s_ctx, DlssNr::Submission::InteropList(list), slot, &d, &interpolated), d.count, true);
}

bool GenerateIndexed(ID3D12GraphicsCommandList* list, uint32_t slot, uint32_t index, uint32_t count,
                     ID3D12Resource* backbuffer, D3D12_RESOURCE_STATES backbufferState, ID3D12Resource* output,
                     D3D12_RESOURCE_STATES outputState)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    slot %= OFG_SLOTS;

    if (s_phase != Phase::Ready || s_ctx == nullptr || list == nullptr || backbuffer == nullptr || output == nullptr ||
        count == 0 || index == 0 || index > count)
        return false;

    // index 1 needs this real frame's inputs; later ones need nothing (the runtime holds the backbuffer when it has
    // no pair for them)
    if (index == 1)
    {
        if (!s_slotReady[slot])
            return false;

        s_slotReady[slot] = false;
    }

    const OfgTexture bb { backbuffer, (uint32_t) backbufferState };
    const OfgTexture out { output, (uint32_t) outputState };
    uint32_t interpolated = 0;
    return Finish(s_indexed(s_ctx, DlssNr::Submission::InteropList(list), slot, &bb, &out, index,
                            std::min<uint32_t>(count, OFG_MAX_GENERATED), &interpolated),
                  count, index == 1);
}

bool GenerateForPacer(ID3D12GraphicsCommandList* list, uint32_t slot, ID3D12Resource* backbuffer,
                      D3D12_RESOURCE_STATES backbufferState, const PacerFrame& frame, uint32_t count)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    slot %= OFG_SLOTS;

    if (s_phase != Phase::Ready || s_ctx == nullptr || !s_slotReady[slot] || list == nullptr || backbuffer == nullptr ||
        count == 0)
        return false;

    s_slotReady[slot] = false;

    OfgGenerateDesc d {};
    d.size = sizeof(d);
    d.backbuffer = { backbuffer, (uint32_t) backbufferState };
    d.count = std::min<uint32_t>(count, OFG_MAX_GENERATED);

    for (uint32_t i = 0; i < d.count; ++i)
        d.outputs[i] = { frame.outputs[i], (uint32_t) D3D12_RESOURCE_STATE_COMMON };

    uint32_t interpolated = 0;

    if (s_each == nullptr || d.count < 2 || !Config::Instance()->OpenFGEarlyStart.value_or_default())
        return Finish(s_generate(s_ctx, DlssNr::Submission::InteropList(list), slot, &d, &interpolated), d.count,
                      true);

    auto after = [](void* user, void* cl, uint32_t k)
    { PacerMarkOne(static_cast<ID3D12GraphicsCommandList*>(cl), *static_cast<const PacerFrame*>(user), k); };

    return Finish(s_each(s_ctx, DlssNr::Submission::InteropList(list), slot, &d, &interpolated, after,
                         const_cast<PacerFrame*>(&frame)),
                  d.count, true);
}

bool VkUsed();
OfgContext* VkContext();
std::string VkStatus();
std::string VkNativeOffReason();

std::string StatusD3D12();

bool Installed()
{
    std::error_code ec;
    static const bool installed = std::filesystem::exists(Util::DllPath().parent_path() / L"OpenFgRuntime.dll", ec);
    return installed;
}

std::string Status()
{
    // the game's DLSS-FG gets another provider then, and Load is never asked
    if (!Installed())
        return std::string("not running: ") + kNotInstalled;

    if (VkUsed())
        return VkStatus();

    if (const auto reason = VkNativeOffReason(); !reason.empty())
        return "Vulkan native off (" + reason + "), D3D12 window: " + StatusD3D12();

    return StatusD3D12();
}

std::string StatusD3D12()
{

    if (State::Instance().swapchainApi == API::Vulkan && !Config::Instance()->OpenFGVulkan.value_or_default() &&
        !Config::Instance()->OpenFGVulkanFinalImage.value_or_default() &&
        !Config::Instance()->OpenFGVulkanNative.value_or_default())
        return "Vulkan, off ([FrameGen] OpenFGVulkan=false): FSR FG makes the frames";

    std::lock_guard<std::mutex> lock(s_mutex);

    switch (s_phase)
    {
    case Phase::Idle:
        return s_reason.empty() ? "waiting for the first frame" : "not running: " + s_reason;
    case Phase::Building:
        return std::format("building pipelines for {}x{} (first run: a few seconds)", s_width, s_height);
    case Phase::Ready:
        return std::format("running at {}x{}, preset {}{}", s_width, s_height, PresetName(s_preset),
                           ConfigPresetA() && s_preset != OFG_PRESET_A ? " (A goes up to 1440 lines)" : "");
    default:
        return "not running: " + s_reason;
    }
}

void Timings(float& realMs, float& generatedMs, uint32_t& count)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    realMs = generatedMs = 0.0f;
    count = s_lastCount;
    OfgContext* ctx = VkUsed() ? VkContext() : s_ctx;

    if (ctx == nullptr || s_info == nullptr)
        return;

    OfgInfo info { sizeof(info) };

    if (s_info(ctx, &info) == OFG_OK)
    {
        realMs = info.gpu_ms_real;
        generatedMs = info.gpu_ms_generated;
    }
}

bool UiRecomposeActive()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    OfgContext* ctx = VkUsed() ? VkContext() : s_ctx;

    if (ctx == nullptr || s_info == nullptr)
        return false;

    // runtimes before ui_recompose_active fill the shorter struct and say so in size
    OfgInfo info { sizeof(info) };
    return s_info(ctx, &info) == OFG_OK && info.size >= sizeof(info) && info.ui_recompose_active != 0;
}

void Shutdown()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    ++s_buildId;

    if (s_ctx != nullptr)
        s_destroy(s_ctx);

    s_ctx = nullptr;
    s_phase = Phase::Idle;
    s_width = 0;
    s_refusedInRow = 0;
}

// ---- Vulkan ([FrameGen] OpenFGVulkan): its own context and state beside the D3D12 one, the same runtime module ----

namespace
{

struct VkSide
{
    OfgContext* ctx = nullptr;
    Phase phase = Phase::Idle;
    std::string reason;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t preset = OFG_PRESET_C;
    bool guard = false;
    uint32_t uiRecompose = 0;
    bool hdr10 = false;
    bool sharp = false;
    bool slotReady[OFG_SLOTS] {};
    uint32_t timedFrames = 0;
    double sumReal = 0.0, sumGenerated = 0.0;
};

VkSide s_vk;                                    // under s_mutex
std::atomic<uint64_t> s_vkBuildId { 0 };
std::atomic<VkDevice> s_vkDevice { VK_NULL_HANDLE }; // made with the runtime's additions
std::thread& s_vkBuild = *new std::thread(); // under s_mutex; never destroyed: it can still run at the exit
std::atomic<bool> s_vkUsed { false };           // the menu / timing lines speak of the Vulkan side
std::string s_nativeOff;                        // under s_mutex: why the native route gave way to the D3D12 window

// Caller holds s_mutex
void StartBuildVk(VkPhysicalDevice physicalDevice, VkDevice device, PFN_vkGetDeviceProcAddr getDeviceProcAddr,
                  uint32_t width, uint32_t height, VkFormat format, bool hdr10)
{
    if (s_vk.ctx != nullptr)
    {
        s_destroy(s_vk.ctx); // released two seconds later, or with ShutdownVk
        s_vk.ctx = nullptr;
    }

    for (auto& r : s_vk.slotReady)
        r = false;

    s_vkUsed = true;
    s_vk.preset = PresetFor(height);
    s_vk.guard = ConfigGuard();
    s_vk.device = device;
    s_vk.width = width;
    s_vk.height = height;
    s_vk.format = format;
    s_vk.hdr10 = hdr10;
    auto dlssg = FindDlssg();

    if (dlssg.empty())
    {
        s_vk.phase = Phase::Failed;
        s_vk.reason = "no nvngx_dlssg.dll found (the game's folder or OptiScaler's); the network weights come from it";
        LOG_ERROR("OpenFG Vulkan: {}", s_vk.reason);
        return;
    }

    s_vk.sharp = Config::Instance()->OpenFGSharpWarp.value_or_default();
    s_vk.uiRecompose = UiRecompose();
    s_vk.timedFrames = 0;
    s_vk.sumReal = s_vk.sumGenerated = 0.0;
    s_vk.phase = Phase::Building;
    s_vk.reason.clear();
    const uint64_t id = ++s_vkBuildId;

    if (ConfigPresetA() && s_vk.preset != OFG_PRESET_A)
        LOG_INFO("OpenFG Vulkan: preset A goes up to 1440 lines, preset C at {}x{}", width, height);

    LOG_INFO("OpenFG Vulkan: building for {}x{} VkFormat {}, preset {} with {} (sharp warp {}, UI recompose {}, HDR10 {})",
             width, height, (int) format, PresetName(s_vk.preset), wstring_to_string(dlssg), s_vk.sharp,
             s_vk.uiRecompose, hdr10);

    std::wstring shaderDir;
    {
        std::error_code ec;
        const auto dir = Util::DllPath().parent_path() / L"openfg";

        if (std::filesystem::is_directory(dir, ec))
            shaderDir = dir.wstring();
    }

    s_vkBuild = std::thread(
        [physicalDevice, device, getDeviceProcAddr, width, height, format, dlssg, id, shaderDir, preset = s_vk.preset,
         guard = s_vk.guard, hdr10, sharp = s_vk.sharp, uiRecompose = s_vk.uiRecompose,
         previous = std::move(s_vkBuild)]() mutable
        {
            OfgCreateInfo ci {};
            ci.size = sizeof(ci);
            ci.width = width;
            ci.height = height;
            ci.format = (uint32_t) format;
            ci.dlssg_dll = dlssg.c_str();
            ci.shader_dir = shaderDir.empty() ? nullptr : shaderDir.c_str();
            ci.log = RuntimeLog;
            ci.preset = preset;
            ci.candidate_blend = sharp ? 0.25f : 0.f;
            ci.hdr_space = Config::Instance()->OpenFGHdrPQ.value_or_default() ? 1 : 0;
            ci.ui_recompose = uiRecompose;
            ci.color_space = hdr10 ? 1 : 0;
            ci.estimate_camera = Config::Instance()->OpenFGEstimateCamera.value_or_default() ? 1 : 0;
            ci.hdr_paper_white = Config::Instance()->OpenFGHdrPaperWhite.value_or_default();
            ci.cubic_warp = Config::Instance()->OpenFGCubicWarp.value_or_default() ? 1 : 0;
            ci.candidate_gate = guard ? 0.02f : 0.f;
            ci.candidate_pick = guard ? 0.2f : 0.f;

            OfgVkDevice vd { sizeof(vd), physicalDevice, device, (void*) getDeviceProcAddr };
            vd.own_instance = 1;
            OfgContext* ctx = nullptr;
            OfgResult result;
            {
                // the runtime checks the GPU's vendor and name: the real ones, on this thread only
                ScopedSkipSpoofingThread skipSpoofing {};
                // it compiles its kernels on a Vulkan device of its own
                ScopedOwnVulkanThread ownVulkan {};
                ScopedNoReShadeLayer noReShadeLayer {};
                result = s_createVk(&ci, &vd, &ctx);
            }

            std::unique_lock<std::mutex> lock(s_mutex);

            if (id != s_vkBuildId.load() || result != OFG_OK)
            {
                if (result != OFG_OK && id == s_vkBuildId.load())
                {
                    s_vk.phase = Phase::Failed;
                    s_vk.reason = s_error(nullptr);
                    LOG_ERROR("OpenFG Vulkan: not running, FSR FG goes on: {}", s_vk.reason);
                }

                if (ctx != nullptr)
                    (s_destroyNow ? s_destroyNow : s_destroy)(ctx); // never recorded
            }
            else
            {
                s_vk.ctx = ctx;
                s_vk.phase = Phase::Ready;
                LOG_INFO("OpenFG Vulkan: running");
            }

            lock.unlock();

            // ForgetVkDevice waits for the last thread only
            if (previous.joinable())
                previous.join();
        });
}

// Caller holds s_mutex: a failure turns the Vulkan side off until its setup changes
void FailVk(const char* what)
{
    s_vk.phase = Phase::Failed;
    s_vk.reason = s_error(s_vk.ctx);
    LOG_ERROR("OpenFG Vulkan: {} failed, FSR FG goes on: {}", what, s_vk.reason);
}

} // namespace

bool VkUsed() { return s_vkUsed.load(); }

std::string VkNativeOffReason()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_nativeOff;
}

void VkNativeFallback(const std::string& reason)
{
    if (!Config::Instance()->OpenFGVulkanNative.value_or_default())
        return;

    // the INI keeps the key; this run goes on as with it off: OpenFGVulkanFinalImage's D3D12 window takes OpenFG
    Config::Instance()->OpenFGVulkanNative.set_volatile_value(false);
    s_vkUsed = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_nativeOff = reason;
    }
    LOG_WARN("OpenFG Vulkan native: off on this device ({}), the D3D12 window (OpenFGVulkanFinalImage) takes OpenFG",
             reason);
}

// Caller holds s_mutex
OfgContext* VkContext() { return s_vk.ctx; }

std::string VkStatus()
{
    std::lock_guard<std::mutex> lock(s_mutex);

    switch (s_vk.phase)
    {
    case Phase::Idle:
        return s_vk.reason.empty() ? "Vulkan: waiting for the first frame" : "Vulkan, off: " + s_vk.reason;
    case Phase::Building:
        return std::format("Vulkan: building pipelines for {}x{} (first run: a few seconds)", s_vk.width, s_vk.height);
    case Phase::Ready:
        return std::format("Vulkan: running at {}x{}, preset {}{} ({}X)", s_vk.width, s_vk.height, PresetName(s_vk.preset),
                           ConfigPresetA() && s_vk.preset != OFG_PRESET_A ? " (A goes up to 1440 lines)" : "",
                           s_lastCount + 1);
    default:
        return "Vulkan, off (FSR FG makes the frames): " + s_vk.reason;
    }
}

bool VkWanted()
{
    auto& state = State::Instance();
    return (Config::Instance()->OpenFGVulkan.value_or_default() ||
            Config::Instance()->OpenFGVulkanNative.value_or_default()) &&
           state.openFgActive && state.activeFgOutput == FGOutput::FSRFG;
}

bool VkNative() { return Config::Instance()->OpenFGVulkanNative.value_or_default() && VkWanted(); }

bool PrepareVkDevice(VkPhysicalDevice physicalDevice, uint32_t instanceApiVersion, const VkDeviceCreateInfo* in,
                     VkDeviceCreateInfo* out, void** setup)
{
    *setup = nullptr;
    std::lock_guard<std::mutex> lock(s_mutex);
    // the menu speaks of the Vulkan side from here on, a refusal's reason included
    s_vkUsed = true;

    if (!Load() || s_prepareVk == nullptr || s_finishVk == nullptr || s_createVk == nullptr)
    {
        s_vk.reason = s_module == nullptr ? s_reason : "OpenFgRuntime.dll has no Vulkan host";
        LOG_INFO("OpenFG Vulkan: not offered: {}", s_vk.reason);
        return false;
    }

    // only a game the weights can be read for gets its device changed
    if (FindDlssg().empty())
    {
        s_vk.reason = "no nvngx_dlssg.dll found (the game's folder or OptiScaler's)";
        LOG_INFO("OpenFG Vulkan: not offered: {}", s_vk.reason);
        return false;
    }

    OfgResult result;
    {
        ScopedSkipSpoofingThread skipSpoofing {};
        result = s_prepareVk(physicalDevice, instanceApiVersion, in, out, setup);
    }

    if (result != OFG_OK)
    {
        *setup = nullptr;
        s_vk.reason = s_error(nullptr);
        LOG_INFO("OpenFG Vulkan: not offered on this device: {}", s_vk.reason);
        return false;
    }

    LOG_INFO("OpenFG Vulkan: the runtime's extension and features go into the game's device");
    return true;
}

void FinishVkDevice(void* setup, VkDevice device)
{
    std::lock_guard<std::mutex> lock(s_mutex);

    if (setup == nullptr || s_finishVk == nullptr)
        return;

    if (s_finishVk(setup, device) == OFG_OK && device != VK_NULL_HANDLE)
    {
        s_vkDevice = device;
        LOG_INFO("OpenFG Vulkan: device {:p} made for the runtime ({})", (void*) device, s_error(nullptr));
    }
    else
    {
        s_vk.reason = "vkCreateDevice refused the runtime's additions";
    }
}

bool VkEnabled(VkDevice device)
{
    return device != VK_NULL_HANDLE && device == s_vkDevice.load() && VkWanted();
}

bool RecordInputsVk(VkPhysicalDevice physicalDevice, VkDevice device, PFN_vkGetDeviceProcAddr getDeviceProcAddr,
                    VkCommandBuffer cmd, uint32_t slot, uint32_t width, uint32_t height, VkFormat format, bool hdr10,
                    const VkFrameInputs& in)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    slot %= OFG_SLOTS;
    s_vk.slotReady[slot] = false;

    if (!Load() || s_createVk == nullptr || device == VK_NULL_HANDLE || cmd == VK_NULL_HANDLE)
        return false;

    const bool sameSetup = PresetFor(height) == s_vk.preset && ConfigGuard() == s_vk.guard && device == s_vk.device &&
                           width == s_vk.width &&
                           height == s_vk.height && format == s_vk.format && hdr10 == s_vk.hdr10;

    if ((s_vk.phase == Phase::Failed && sameSetup) || s_vk.phase == Phase::Building)
        return false;

    if (s_vk.ctx == nullptr || !sameSetup)
    {
        // what a new game shows first: its inputs as the runtime will read them
        LOG_INFO("OpenFG Vulkan inputs: depth VkFormat {} {}x{} layout {}, MVs VkFormat {} {}x{} layout {}, render {}x{}, "
                 "MV scale {:.6f} {:.6f}, inverted depth {}, HUD-less {}, UI {}",
                 (int) in.depth.format, in.depth.width, in.depth.height, (int) in.depth.layout,
                 (int) in.motionVectors.format, in.motionVectors.width, in.motionVectors.height,
                 (int) in.motionVectors.layout, in.renderWidth, in.renderHeight, in.mvScale[0], in.mvScale[1],
                 in.invertedDepth, in.hudless.image != VK_NULL_HANDLE ? (int) in.hudless.format : -1,
                 in.ui.image != VK_NULL_HANDLE ? (int) in.ui.format : -1);
        StartBuildVk(physicalDevice, device, getDeviceProcAddr, width, height, format, hdr10);
        return false;
    }

    const bool sharp = Config::Instance()->OpenFGSharpWarp.value_or_default();
    const uint32_t uiRecompose = UiRecompose();

    if ((sharp != s_vk.sharp || uiRecompose != s_vk.uiRecompose) && s_setOptions != nullptr)
    {
        s_setOptions(s_vk.ctx, sharp ? 0.25f : 0.f, uiRecompose);
        s_vk.sharp = sharp;
        s_vk.uiRecompose = uiRecompose;
        LOG_INFO("OpenFG Vulkan: sharp warp {}, UI recompose {}", sharp, uiRecompose);
    }

    OfgVkImage images[4] {};
    auto tex = [&](int i, const VkImageIn& x) -> OfgTexture
    {
        if (x.image == VK_NULL_HANDLE)
            return {};

        images[i] = { (uint64_t) x.image, (uint32_t) x.format, x.width, x.height };
        return { &images[i], (uint32_t) x.layout };
    };

    OfgFrameInputs fi {};
    fi.size = sizeof(fi);
    fi.depth = tex(0, in.depth);
    fi.motion_vectors = tex(1, in.motionVectors);
    fi.hudless = tex(2, in.hudless);
    fi.ui = tex(3, in.ui);
    fi.render_width = in.renderWidth;
    fi.render_height = in.renderHeight;
    fi.mv_scale[0] = in.mvScale[0];
    fi.mv_scale[1] = in.mvScale[1];

    if (in.clipToPrevClip != nullptr)
        memcpy(fi.clip_to_prev_clip, in.clipToPrevClip, sizeof(fi.clip_to_prev_clip));

    if (in.prevClipToClip != nullptr)
        memcpy(fi.prev_clip_to_clip, in.prevClipToClip, sizeof(fi.prev_clip_to_clip));

    fi.depth_inverted = in.invertedDepth ? 1 : 0;
    fi.reset = in.reset ? 1 : 0;

    if (const auto result = s_inputs(s_vk.ctx, cmd, slot, &fi); result == OFG_OK)
    {
        s_vk.slotReady[slot] = true;
        return true;
    }

    FailVk("inputs");
    return false;
}

uint32_t GenerateVk(VkCommandBuffer cmd, uint32_t slot, const VkImageIn& backbuffer, const VkImageIn* outputs,
                    uint32_t count)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    slot %= OFG_SLOTS;

    if (s_vk.phase != Phase::Ready || s_vk.ctx == nullptr || !s_vk.slotReady[slot] || cmd == VK_NULL_HANDLE ||
        backbuffer.image == VK_NULL_HANDLE || count == 0 || count > MaxGenerated ||
        std::any_of(outputs, outputs + count, [](const VkImageIn& o) { return o.image == VK_NULL_HANDLE; }))
        return 0;

    s_vk.slotReady[slot] = false;

    OfgVkImage bb { (uint64_t) backbuffer.image, (uint32_t) backbuffer.format, backbuffer.width, backbuffer.height };
    OfgVkImage out[MaxGenerated] {};
    OfgGenerateDesc d {};
    d.size = sizeof(d);
    d.backbuffer = { &bb, (uint32_t) backbuffer.layout };

    for (uint32_t i = 0; i < count; i++)
    {
        out[i] = { (uint64_t) outputs[i].image, (uint32_t) outputs[i].format, outputs[i].width, outputs[i].height };
        d.outputs[i] = { &out[i], (uint32_t) outputs[i].layout };
    }

    d.count = count;
    uint32_t interpolated = 0;

    if (s_generate(s_vk.ctx, cmd, slot, &d, &interpolated) != OFG_OK)
    {
        FailVk("generation");
        return 0;
    }

    s_lastCount = count;
    OfgInfo info { sizeof(info) };

    if (s_info(s_vk.ctx, &info) == OFG_OK && info.gpu_ms_real > 0.0f)
    {
        s_vk.sumReal += info.gpu_ms_real;
        s_vk.sumGenerated += info.gpu_ms_generated;

        if (++s_vk.timedFrames >= 300)
        {
            LOG_INFO("OpenFG Vulkan timing: real {:.3f} ms, generated {:.3f} ms/frame, preset {}, {}x{} VkFormat {} ({} "
                     "frames, {} interpolated)",
                     s_vk.sumReal / s_vk.timedFrames, s_vk.sumGenerated / s_vk.timedFrames, PresetName(s_vk.preset),
                     s_vk.width, s_vk.height, (int) s_vk.format, info.frames, info.interpolated);
            s_vk.timedFrames = 0;
            s_vk.sumReal = s_vk.sumGenerated = 0.0;
        }
    }

    // without history the runtime copied the real frame: the FFX interpolation makes this one
    return interpolated != 0 ? count : 0;
}

void ShutdownVk()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    ++s_vkBuildId;

    if (s_vk.ctx != nullptr)
        (s_destroyNow ? s_destroyNow : s_destroy)(s_vk.ctx);

    s_vk.ctx = nullptr;
    s_vk.phase = Phase::Idle;
    s_vk.width = 0;
}

void ForgetVkDevice(VkDevice device)
{
    std::thread build;

    {
        std::lock_guard<std::mutex> lock(s_mutex);

        // A context still being made compiles its pipelines on the device
        if (device != VK_NULL_HANDLE && device == s_vk.device)
            build = std::move(s_vkBuild);
    }

    if (build.joinable())
        build.join();

    s_vkDevice.compare_exchange_strong(device, VK_NULL_HANDLE);
}

} // namespace OpenFG
