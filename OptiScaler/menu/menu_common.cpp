#include "pch.h"
#include "menu_common.h"
#include <framegen/openfg/OpenFG_Bridge.h>
#include <framegen/openfg/OpenFG_Pacer.h>
#include <framegen/openfg/OpenFG_VkMulti.h>
#include <dlssnr/DlssNr_ExposureScan.h>

#include <algorithm>
#include <cfloat>

#include <dlssnr/DlssNr.h>
#include <dlssnr/DlssNrFeature_Vk.h>
#include <dlssnr/amd/AmdBridge.h>
#include <dlssnr/amd/AmdPreSr.h>
#include <dlssnr/amd/ChildFgSettings.h>
#include <dlssnr/backend/Selector.h>
#include <dlssnr/backend/LmxxfBackend.h>
#include <dlssnr/backend/mochizuki_runtime/MochizukiNrControls.h>
#include "PresentRateMeter.h"
#include "HwMonitor.h"
#include "Benchmark.h"
#include <inputs/FG/XeFG_Inputs_Dx12.h>

#include "input/input_system.h"
#include "input/shortcut_keys.h"
#include <shellapi.h>
#include <misc/Screenshot.h>

#include "font/Hack_Compressed.h"
#include "font/NrOnBadge.h"

#include <proxies/XeSS_Proxy.h>
#include <proxies/XeFG_Proxy.h>
#include <proxies/FfxApi_Proxy.h>
#include <upscalers/ffx/FFXFeature.h>
#include <upscalers/opennr_rr/OpenNrRrFeature_Dx12.h>
#include <upscalers/opennr_rr/OpenNrRrFeature_Vk.h>
#include <upscalers/opensr/OpenSrFeature_Dx12.h>
#include <upscalers/opensr/OpenSrFeature_Vk.h>
#include <upscalers/dlssd/DLSSDFeature.h>
#include <fsr4/FSR4Models.h>
#include <fsr4/FSR4Presets.h>
#include <fsr4/FSR4DriverProviderVk.h>
#include <proxies/Streamline_Proxy.h>

#include <framegen/nvngx/Nvngx_FG.h>
#include <framegen/nvngx/Nvngx_OpenFG.h>
#include <framegen/dlssg/MfgUnlock.h>
#include <upscalers/nvngx/Nvngx_RR.h>
#include <framegen/reprojection/Reprojection_Dx12.h>
#include <framegen/flipmeter/FlipMeterFG_Dx12.h>
#include <framegen/flipmeter/FlipMeterFG_Vk.h>
#include <framegen/flipmeter/FlipMeterSwapChain.h>

#include <nvapi/fakenvapi.h>
#include <hooks/Reflex_Hooks.h>
#include <hooks/FG_Hooks.h>
#include <hooks/Streamline_Hooks.h>
#include <resource_tracking/ResTrack_dx12.h>
#include <hooks/Vulkan_Hooks.h>
#include <hooks/LibraryLoad_Hooks.h>

#include <BuildInfo.h>
#include <version_check.h>

#include <imgui/imgui_internal.h>
#include <imgui/ImGuiNotify.hpp>
#include <imgui/imgui_impl_win32.h>
#include <imgui/imgui_impl_uwp.h>

#include <mutex>
#include <cstdarg>
#include <fstream>
#include <sstream>

#include <array>
#include <numeric>
#include <chrono>
#include <memory>
#include <type_traits>
#include <misc/IdentifyGpu.h>
#include <hooks/Amdxc64_Hooks.h>
#include <low_latency/input/input_common.h>
#include <plugins/PluginApi.h>
#include <hooks/Vulkan_Hooks.h>
#include <low_latency/input/input_xell.h>
#include <plugins/PluginApi.h>

#include "i18n/MenuLocaleImGui.h"

enum class UiTargetMode
{
    SDR,
    LinearHDR,
    ScRGB,
    PQ,
    HLG
};

#define MARK_ALL_BACKENDS_CHANGED() MenuCommon::RequestBackends(false)
#define MARK_SHOWN_BACKENDS_CHANGED() MenuCommon::RequestBackends(true)

static float fontSize = 14.0f; // just changing this doesn't make other elements scale ideally
static ImVec2 overlaySize(0.0f, 0.0f);
static ImVec2 overlayPosition(-1000.0f, -1000.0f);
static bool _hdrTonemapApplied = false;
static ImVec4 SdrColors[ImGuiCol_COUNT];

static bool inputMenu = false;
static bool inputFG = false;
static bool fgHotkeyLeftDefault = false; // FG hotkey temporarily overrode Default (follow game)
static int fgHotkeySavedOverride = -1;   // Override DLSSG Ratio with value before Off, -1 = Default
static bool inputFps = false;
static bool inputFpsCycle = false;
static uint64_t lastInputTick = 0;
constexpr uint64_t debounceThreshold = 1000;

static bool hasGamepad = false;
static bool ffxInitTried = false;
static bool ffxVkInitTried = false;
static bool xefgInitTried = false;
static std::string windowTitle;
static std::string selectedUpscalerName = "";
static Upscaler currentBackend = Upscaler::Reset;
static std::string currentBackendName = "";
static int refreshRate = 0;
static ImVec2 lastPosition(-1000.0f, -1000.0f);
// The menu's dock side (MenuDockSide) the dock layout was built for or last seen in; -1 builds it again.
static int menuDockBuilt = -1;

// MenuAnchor as a dock side: 0 floating, 1 left, 2 right, 5 top, 6 bottom. 3 and 4, bottom left and right when the
// menu was held to a corner, are the left and right.
static int MenuDockSide(int anchor)
{
    switch (anchor)
    {
    case 1:
    case 3:
        return 1;
    case 2:
    case 4:
        return 2;
    case 5:
    case 6:
        return anchor;
    default:
        return 0;
    }
}

static ImVec2 splashPosition(-1000.0f, -1000.0f);
static ImVec2 splashSize(0.0f, 0.0f);
static double splashStart = 0.0;
static double splashLimit = 0.0;
static std::vector<std::string> splashText = { "Cope smarter, not harder",
                                               "Coping is strong with this one...",
                                               "This is where the fun begins...",
                                               "Got any more of them scalers?...",
                                               "Fake pixels and even faker frames...",
                                               "Fake frames, get your fake frames...",
                                               "I'm here to kick pixels and chew frames...",
                                               "I find your lack of supersampling disturbing...",
                                               "Frame by frame, I scale-up!",
                                               "Resistance is futile. Your pixels will be upscaled.",
                                               "I've got 99 problems, but low-res ain't one.",
                                               "It's over, DLSS, I have the higher ground!",
                                               "This isn't the resolution you're looking for",
                                               "To infinity and beyond... with ray tracing off",
                                               "I have a bad feeling about this frame pacing",
                                               "It's Dangerous to Go Alone-Take This Upscaler",
                                               "Upscaled beyond recognition.",
                                               "Trust the process. Ignore the shimmer.",
                                               "Real fake frames. Certified.",
                                               "The illusion of performance",
                                               "This upscaler belongs in a museum!",
                                               "Because native rendering is overrated.",
                                               "The more you upscaler, the more you save",
                                               "It's never too late to buy a better GPU",
                                               "We don't need real pixels where we're going",
                                               "Did you know that Intel released XeFG for everyone?",
                                               "MFG totally works with Nukem's 100%% no scam",
                                               "Some of those pixels might even be real!",
                                               "Just don't look too closely at the image",
                                               "Even supports \"software\" XeSS!",
                                               "It's too blurry to go alone, take RCAS with you",
                                               "Thanks nitec, back to you nitec",
                                               "Tested and approved by By-U",
                                               "0.8 was an inside job",
                                               "FSR4 DP4a wenETA, AMD plz",
                                               "OptiCopers, assemble!",
                                               "The Way It's Meant To Be Upscaled",
                                               "Your game may not even crash today",
                                               "Expanded and Enhanced",
                                               "It's only my 5th crash today",
                                               "Latency with FG? But I have good internet",
                                               "Console peasants can't do that",
                                               "Hope you don't have a good eyesight",
                                               "Such an aggressive upscaling? A bold move",
                                               "I almost don't feel the input lag",
                                               "And that's how you get to 60 FPS",
                                               "Together We Upscale",
                                               "For upscalers, by upscalers",
                                               "Opti Sports, it's in the sampling",
                                               "Render in your world. Upscale in ours",
                                               "All your pixels are belong to us",
                                               "Upscaling for the masses, not the classes",
                                               "Generating discord since 2023",
                                               "Enabling DLSS since 2023",
                                               "[REDACTED] never looked better",
                                               "Free and always free",
                                               "Getting unshackled from green chains in progress...",
                                               "Who's Nukem anyway?",
                                               "Compiling shaders... ETA: 05h:49m",
                                               "Did you really just pay 70 EUR for this game?!",
                                               "Guess who forgot about a nullptr check again",
                                               "AI can't outslop this",
                                               "Guess we're pre-alpha build demos now",
                                               "New app on the block - TH",
                                               "One more stutter and I might lose it",
                                               "Mostly stable, unlike the driver",
                                               "Vul... what? ~AMD",
                                               "My 8 points are floating",
                                               "No floating here - I'm strictly between -128 and 127",
                                               "Fake it til you bake it",
                                               "Worst case just turn it off and on",
                                               "*On a generative damage control mode at geometry level*",
                                               "Deep Learning Slop Sampling 5",
                                               "2D AI filters, now powered by just 2x 5090s",
                                               "Neural Slop Sampling with DLSS5",
                                               "DLSS 5 - the way it's meant to be slopped",
                                               "Just when I think I'm out, they scale me back in",
                                               "Like going in the first gear on the highway",
                                               "Nitec's Bizarre Upscaling",
                                               "\"Framegen really attracts some strange clientelle\"",
                                               "How to remove those corny messages?!",
                                               "I don't even know what I'm doing here",
                                               "Stop tweaking settings and play already",
                                               "Oh great, another potato PC",
                                               "XeFG is King but who's the Queen?",
                                               "Native resolution? You must be joking",
                                               "Enjoy your fake frames",
                                               "Don't read this",
                                               "You know I can see your GPU?",
                                               "Frame gen will be working overtime in this one",
                                               "Hi",
                                               "Good to see you",
                                               "How are you doing?",
                                               "If the game crashes then it's NOT our fault",
                                               "<Your funny text goes here>" };

static std::string updateNoticeTag;
static std::string updateNoticeUrl;
static float lastMenuScale = 0.0f;
static CustomOptional<uint32_t> comboPreset { 0 };
static int lastKey = 0;
static bool inputDlssNr = false;
static bool inputScreenshot = false;
static bool capturingKey = false;
static int selectedMenuTab = 0;
static const char* requestedMenuTab = nullptr; // Label of a tab to switch to on the next frame

template <typename T, size_t N> struct RingBuffer
{
    std::array<T, N> data {};
    size_t head { 0 };
    size_t count { N };
    double sum { 0.0 };

    RingBuffer() { data.fill(static_cast<T>(0)); }

    void Push(T v)
    {
        if (count == N)
        {
            sum -= data[head];
        }
        else
        {
            ++count;
        }
        data[head] = v;
        sum += v;
        head = (head + 1) % N;
    }

    size_t Size() const { return N; }

    T At(size_t i) const
    {
        size_t start = head;
        return data[(start + i) % N];
    }

    float Average() const { return static_cast<float>(sum / static_cast<double>(N)); }
};

const int plotWidth = 360;
static RingBuffer<float, plotWidth> gFrameTimes;
static RingBuffer<float, plotWidth> gUpscalerTimes;
static RingBuffer<float, plotWidth> gNeuralTimes;

// FPS overlay fonts offered in the menu, from the Windows fonts folder
static const std::pair<const char*, const char*> overlayFonts[] = {
    { "Segoe UI", "segoeui.ttf" },
    { "Segoe UI Semilight", "segoeuisl.ttf" },
    { "Segoe UI Semibold", "seguisb.ttf" },
    { "Segoe UI Bold", "segoeuib.ttf" },
    { "Segoe UI Italic", "segoeuii.ttf" },
    { "Segoe UI Black", "seguibl.ttf" },
    { "Segoe UI Variable", "SegUIVar.ttf" },
    { "Bahnschrift", "bahnschrift.ttf" },
    { "Consolas", "consola.ttf" },
    { "Consolas Bold", "consolab.ttf" },
    { "Consolas Italic", "consolai.ttf" },
    { "Cascadia Mono", "CascadiaMono.ttf" },
    { "Cascadia Code", "CascadiaCode.ttf" },
    { "Unispace Bold", "unispace bd.ttf" },
    { "Lucida Console", "lucon.ttf" },
    { "Lucida Sans Unicode", "l_10646.ttf" },
    { "Courier New", "cour.ttf" },
    { "Courier New Bold", "courbd.ttf" },
    { "Arial", "arial.ttf" },
    { "Arial Bold", "arialbd.ttf" },
    { "Arial Black", "ariblk.ttf" },
    { "Verdana", "verdana.ttf" },
    { "Verdana Bold", "verdanab.ttf" },
    { "Tahoma", "tahoma.ttf" },
    { "Tahoma Bold", "tahomabd.ttf" },
    { "Calibri", "calibri.ttf" },
    { "Calibri Bold", "calibrib.ttf" },
    { "Trebuchet MS", "trebuc.ttf" },
    { "Trebuchet MS Bold", "trebucbd.ttf" },
    { "Century Gothic", "GOTHIC.TTF" },
    { "Century Gothic Bold", "GOTHICB.TTF" },
    { "Franklin Gothic Medium", "framd.ttf" },
    { "Franklin Gothic Demi", "FRADM.TTF" },
    { "Corbel", "corbel.ttf" },
    { "Corbel Bold", "corbelb.ttf" },
    { "Candara", "Candara.ttf" },
    { "Candara Bold", "Candarab.ttf" },
    { "Constantia", "constan.ttf" },
    { "Constantia Bold", "constanb.ttf" },
    { "Palatino Linotype", "pala.ttf" },
    { "Palatino Linotype Bold", "palab.ttf" },
    { "Georgia", "georgia.ttf" },
    { "Georgia Bold", "georgiab.ttf" },
    { "Garamond", "GARA.TTF" },
    { "Garamond Bold", "GARABD.TTF" },
    { "Sitka Text", "Sitka.ttc" },
    { "Sylfaen", "sylfaen.ttf" },
    { "Times New Roman", "times.ttf" },
    { "Times New Roman Bold", "timesbd.ttf" },
    { "Comic Sans MS", "comic.ttf" },
    { "Comic Sans MS Bold", "comicbd.ttf" },
    { "Impact", "impact.ttf" },
};

// FPS overlay rows, FpsOverlayRows lists their keys. A graph row follows its text row.
enum OverlayRow : int
{
    OverlayRow_Fps,
    OverlayRow_Upscale,
    OverlayRow_FrameTime,
    OverlayRow_FrameTimeGraph,
    OverlayRow_UpscalerTime,
    OverlayRow_UpscalerTimeGraph,
    OverlayRow_LowLatency,
    OverlayRow_COUNT,
};

template <> struct EnumConfig<OverlayRow>
{
    // Unknown keys are skipped
    static constexpr auto default_value = OverlayRow_COUNT;

    static constexpr std::pair<OverlayRow, std::string_view> mapping[] = {
        { OverlayRow_Fps, "fps" },
        { OverlayRow_Upscale, "upscale" },
        { OverlayRow_FrameTime, "frametime" },
        { OverlayRow_FrameTimeGraph, "frametimegraph" },
        { OverlayRow_UpscalerTime, "upscaler" },
        { OverlayRow_UpscalerTimeGraph, "upscalergraph" },
        { OverlayRow_LowLatency, "lowlatency" },
    };
};

static const char* overlayRowNames[] = {
    "FPS",           "Upscale Ratio",       "Frame Time",         "Frame Time Graph",
    "Upscaler Time", "Upscaler Time Graph", "Low Latency Timings"
};
static const char* overlayRowTips[] = {
    "The FPS, the frame generation and the upscaler, FPS Row below sets what's shown",
    "Render -> output resolution and upscale ratio, while upscaling",
    "The last frame time and the average",
    "The frame times of the last frames",
    "The upscaler's last time and the average",
    "The upscaler's times of the last frames",
    "Timings of the frame from the low latency markers, while there are any",
};

struct OverlayRowEntry
{
    int row;
    bool shown;
};

// An overlay type's rows from top to bottom (left to right when horizontal), the hidden ones too so Custom keeps
// their place
static std::vector<OverlayRowEntry> OverlayRows(FpsOverlay type)
{
    auto config = Config::Instance();

    if (type != FpsOverlay_Custom)
    {
        // The lowest type that shows the row, each type shows more than the one before
        static constexpr FpsOverlay shownFrom[] = {
            FpsOverlay_JustFPS, FpsOverlay_Simple,    FpsOverlay_Detailed,         FpsOverlay_DetailedGraph,
            FpsOverlay_Full,    FpsOverlay_FullGraph, FpsOverlay_LowLatencyTimings
        };
        static_assert(std::size(shownFrom) == OverlayRow_COUNT);

        std::vector<OverlayRowEntry> rows;

        for (int row = 0; row < OverlayRow_COUNT; row++)
        {
            bool shown = type >= shownFrom[row];

            if (row == OverlayRow_Upscale)
                shown = shown && config->FpsOverlayShowRatio.value_or_default();

            rows.push_back({ row, shown });
        }

        return rows;
    }

    if (!config->FpsOverlayRows.has_value())
        return OverlayRows(FpsOverlay_FullGraph);

    std::vector<OverlayRowEntry> rows;
    std::stringstream keys(config->FpsOverlayRows.value());
    std::string key;

    auto listed = [&](int row)
    { return std::any_of(rows.begin(), rows.end(), [row](const OverlayRowEntry& entry) { return entry.row == row; }); };

    while (std::getline(keys, key, ','))
    {
        std::string_view name = key;
        while (!name.empty() && std::isspace((unsigned char) name.front()))
            name.remove_prefix(1);
        while (!name.empty() && std::isspace((unsigned char) name.back()))
            name.remove_suffix(1);

        const bool shown = !name.starts_with('-');
        if (!shown)
            name.remove_prefix(1);

        if (const auto row = CodeToEnum<OverlayRow>(name); row != OverlayRow_COUNT && !listed(row))
            rows.push_back({ row, shown });
    }

    for (int row = 0; row < OverlayRow_COUNT; row++)
    {
        if (!listed(row))
            rows.push_back({ row, false });
    }

    return rows;
}

static void SetOverlayRows(const std::vector<OverlayRowEntry>& rows)
{
    std::string keys;

    for (const auto& entry : rows)
        keys += (keys.empty() ? "" : ",") + std::string(entry.shown ? "" : "-") + EnumToCode((OverlayRow) entry.row);

    Config::Instance()->FpsOverlayRows = keys;
}

static FpsOverlayFpsRow OverlayFpsRow(FpsOverlay type)
{
    switch (type)
    {
    case FpsOverlay_JustFPS:
        return FpsOverlayFpsRow_JustFps;

    case FpsOverlay_Simple:
        return FpsOverlayFpsRow_FrameTime;

    case FpsOverlay_Custom:
        return Config::Instance()->FpsOverlayFpsRowType.value_or_default();

    default:
        return FpsOverlayFpsRow_Average;
    }
}

// The digits each number of an FPS overlay value needs to keep the most it had this session, so values start as far
// left as they can and don't move back and forth as they change
static std::vector<int> OverlayValuePadding(const char* id, std::string_view text)
{
    static std::unordered_map<std::string, std::vector<int>> mostDigits;
    auto& most = mostDigits[id];

    std::vector<int> padding;
    size_t i = 0;

    while (i < text.size())
    {
        if (text[i] < '0' || text[i] > '9')
        {
            i++;
            continue;
        }

        const size_t start = i;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9')
            i++;

        const int digits = static_cast<int>(i - start);
        const size_t number = padding.size();

        if (number == most.size())
            most.push_back(digits);
        else
            most[number] = std::max(most[number], digits);

        padding.push_back(most[number] - digits);
    }

    return padding;
}

// FPS overlay font, loaded between frames when FpsOverlayFont or its rasterizer settings change
static ImFont* gOverlayFont = nullptr;
static std::string gOverlayFontName;
static float gOverlayLetterSpacing = 0.0f;

static std::filesystem::path OverlayFontPath(const std::string& name)
{
    std::filesystem::path path(name);

    if (path.has_parent_path())
        return path;

    static const std::filesystem::path fontsDir = []()
    {
        wchar_t windowsDir[MAX_PATH] {};
        GetWindowsDirectoryW(windowsDir, MAX_PATH);
        return std::filesystem::path(windowsDir) / L"Fonts";
    }();

    return fontsDir / path;
}

static void UpdateOverlayFont()
{
    auto config = Config::Instance();
    auto wanted = config->FpsOverlayFont.value_or("");
    const float letterSpacing = config->FpsOverlayLetterSpacing.value_or_default();

    if (wanted == gOverlayFontName && std::abs(letterSpacing - gOverlayLetterSpacing) < 0.001f)
    {
        return;
    }

    gOverlayFontName = wanted;
    gOverlayLetterSpacing = letterSpacing;

    auto& io = ImGui::GetIO();

    if (gOverlayFont != nullptr)
    {
        io.Fonts->RemoveFont(gOverlayFont);
        gOverlayFont = nullptr;
    }

    if (wanted.empty() && std::abs(letterSpacing) < 0.01f)
        return;

    // The menu keeps its font, the first one added would become the default
    if (io.FontDefault == nullptr)
        io.FontDefault = io.Fonts->Fonts.empty() ? io.Fonts->AddFontDefault() : io.Fonts->Fonts[0];

    ImFontConfig fontConfig;
    fontConfig.GlyphExtraAdvanceX = letterSpacing;

    if (!wanted.empty())
    {
        auto path = OverlayFontPath(wanted);

        if (!std::filesystem::exists(path))
        {
            LOG_WARN("FPS overlay font not found: {}", wstring_to_string(path.wstring()));
            return;
        }

        gOverlayFont = io.Fonts->AddFontFromFileTTF(wstring_to_string(path.wstring()).c_str(), fontSize, &fontConfig);
    }
    else if (config->UseHQFont.value_or_default())
    {
        if (config->TTFFontPath.has_value())
        {
            gOverlayFont = io.Fonts->AddFontFromFileTTF(wstring_to_string(config->TTFFontPath.value()).c_str(),
                                                        fontSize, &fontConfig, io.Fonts->GetGlyphRangesDefault());
        }
        else
        {
            gOverlayFont = io.Fonts->AddFontFromMemoryCompressedBase85TTF(hack_compressed_compressed_data_base85,
                                                                          fontSize, &fontConfig);
        }
    }
}

// FPS overlay colors are stored as 0xRRGGBB
static ImVec4 RgbToColor(uint32_t rgb)
{
    return ImVec4(((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, 1.0f);
}

static uint32_t ColorToRgb(const float* color)
{
    auto channel = [](float c) { return (uint32_t) std::lround(std::clamp(c, 0.0f, 1.0f) * 255.0f); };
    return (channel(color[0]) << 16) | (channel(color[1]) << 8) | channel(color[2]);
}

struct FsExistsCache
{
    std::wstring lastPath;
    bool cached { false };
    std::chrono::steady_clock::time_point nextRefresh { std::chrono::steady_clock::time_point::min() };
    std::chrono::milliseconds interval { 2000 };

    bool Get(const std::filesystem::path& path)
    {
        auto now = std::chrono::steady_clock::now();
        if (path != lastPath || now >= nextRefresh)
        {
            lastPath = path;
            cached = std::filesystem::exists(path);
            nextRefresh = now + interval;
        }
        return cached;
    }
};

static FsExistsCache nukemsExists;
static FsExistsCache enablerExists;

struct FlagDefinition
{
    std::string name;
    uint32_t mask;
    std::string description;
};

inline std::string StrFmt(const char* fmt, ...)
{
    fmt = MenuLocale::Format(fmt);
    va_list args;
    va_start(args, fmt);
    int len = std::vsnprintf(nullptr, 0, fmt, args);
    va_end(args);
    std::string out(len, '\0');
    va_start(args, fmt);
    std::vsnprintf(out.data(), len + 1, fmt, args);
    va_end(args);
    return out;
}

// The modifiers held now, as ShortcutKeys flags.
static int HeldModifiers()
{
    int held = 0;
    auto down = [](int a, int b, int c)
    { return OptiInput::IsKeyDown(a) || OptiInput::IsKeyDown(b) || OptiInput::IsKeyDown(c); };

    if (down(VK_CONTROL, VK_LCONTROL, VK_RCONTROL))
        held |= ShortcutKeys::Ctrl;
    if (down(VK_SHIFT, VK_LSHIFT, VK_RSHIFT))
        held |= ShortcutKeys::Shift;
    if (down(VK_MENU, VK_LMENU, VK_RMENU))
        held |= ShortcutKeys::Alt;
    if (OptiInput::IsKeyDown(VK_TAB))
        held |= ShortcutKeys::Tab;

    return held;
}

// The text for a binding, e.g. "Ctrl+Shift+Home".
static std::string ShortcutName(int binding);
static std::string NameWithVersion(IFeature* feature)
{
    const auto version = feature->Version();
    return StrFmt("%s %u.%u.%u", feature->ShortName().c_str(), version.major, version.minor, version.patch);
}

// CARDS -----------------------------
static void DrawCardTitle(const char* label)
{
    ImGui::TextUnformatted(label, ImGui::FindRenderedTextEnd(label));

    // Spacing below is not an item the tooltips should attach to
    const ImRect titleRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    const ImGuiID titleId = ImGui::GetItemID();

    ImGui::Spacing();

    // HoveredRect has to reflect the mouse, IsItemHovered trusts it
    const ImGuiItemStatusFlags hovered =
        ImGui::IsMouseHoveringRect(titleRect.Min, titleRect.Max) ? ImGuiItemStatusFlags_HoveredRect : 0;
    ImGui::SetLastItemData(titleId, 0, hovered, titleRect);
}

// Used instead of ImGui::SeparatorText. The first one in a card becomes the title of the card
static void SectionTitle(const char* label)
{
    if (!ScopedCard::TryTitle(label))
        ImGui::SeparatorText(label);
}

ScopedCard::ScopedCard(const char* title)
{
    // Cards don't nest, an inner one only gives a title to the outer one
    if (_current != nullptr)
    {
        if (title != nullptr)
            SectionTitle(title);

        return;
    }

    const ImGuiStyle& style = ImGui::GetStyle();

    _window = ImGui::GetCurrentWindow();
    _pad = ImVec2(style.WindowPadding.x, style.WindowPadding.y * 0.75f);
    _min = _window->DC.CursorPos;
    _width = ImGui::GetContentRegionAvail().x;

    // Content goes to the channel 1, the background is added to the channel 0 once the height is known
    _splitter.Split(_window->DrawList, 2);
    _splitter.SetCurrentChannel(_window->DrawList, 1);

    _window->DC.CursorPos.y += _pad.y;
    ImGui::Indent(_pad.x);

    // GetContentRegionAvail (used by child windows) reads ContentRegionRect, so both need the padding
    _oldWorkRectMaxX = _window->WorkRect.Max.x;
    _oldContentRectMaxX = _window->ContentRegionRect.Max.x;
    _window->WorkRect.Max.x -= _pad.x;
    _window->ContentRegionRect.Max.x -= _pad.x;

    _contentStartY = _window->DC.CursorPos.y;
    _active = true;
    _current = this;

    if (title != nullptr)
        DrawTitle(title);
}

void ScopedCard::DrawTitle(const char* label)
{
    // Title sits on the top border, like a group box
    _window->DC.CursorPos.y = _min.y;
    DrawCardTitle(label);

    _titleMin = ImGui::GetItemRectMin();
    _titleMax = ImGui::GetItemRectMax();
    _hasTitle = true;
}

ScopedCard::~ScopedCard()
{
    if (!_active)
        return;

    _current = nullptr;

    const ImGuiStyle& style = ImGui::GetStyle();
    ImDrawList* drawList = _window->DrawList;

    ImGui::Unindent(_pad.x);
    _window->WorkRect.Max.x = _oldWorkRectMaxX;
    _window->ContentRegionRect.Max.x = _oldContentRectMaxX;

    // Nothing was drawn, skip the rectangle
    if (_window->DC.CursorPos.y <= _contentStartY)
    {
        _splitter.Merge(drawList);
        _window->DC.CursorPos.y = _min.y;
        return;
    }

    const float bottom = _window->DC.CursorPos.y - style.ItemSpacing.y + _pad.y;
    const ImVec2 max(_min.x + _width, bottom);

    _splitter.SetCurrentChannel(drawList, 0);

    const ImU32 borderColor = ImGui::GetColorU32(ImGuiCol_Separator);

    if (_hasTitle)
    {
        // Same half pixel offsets as AddRect. Top line goes through the middle of the title, with a gap for it
        const float r = style.ChildRounding;
        const float gap = style.ItemInnerSpacing.x;
        const ImVec2 a(_min.x + 0.5f, std::floor((_titleMin.y + _titleMax.y) * 0.5f) + 0.5f);
        const ImVec2 b(max.x - 0.49f, max.y - 0.49f);

        drawList->PathLineTo(ImVec2(_titleMax.x + gap, a.y));
        drawList->PathArcToFast(ImVec2(b.x - r, a.y + r), r, 9, 12);
        drawList->PathArcToFast(ImVec2(b.x - r, b.y - r), r, 0, 3);
        drawList->PathArcToFast(ImVec2(a.x + r, b.y - r), r, 3, 6);
        drawList->PathArcToFast(ImVec2(a.x + r, a.y + r), r, 6, 9);
        drawList->PathLineTo(ImVec2(_titleMin.x - gap, a.y));
        drawList->PathStroke(borderColor, ImDrawFlags_None, 1.0f);
    }
    else
    {
        drawList->AddRect(_min, max, borderColor, style.ChildRounding);
    }

    _splitter.Merge(drawList);

    // Registers the size of the card and leaves a gap before the next one
    _window->DC.CursorPos.y = bottom;
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
}

bool ScopedCard::TryTitle(const char* label)
{
    if (_current == nullptr || _current->_hasTitle)
        return false;

    // Only when it's the very first thing in the card
    if (ImGui::GetCurrentWindow() != _current->_window || _current->_window->DC.CursorPos.y != _current->_contentStartY)
        return false;

    _current->DrawTitle(label);

    return true;
}

bool ScopedCard::Shows(const char* id)
{
    // Inside of a card everything belongs to that card
    return _filter == nullptr || _current != nullptr || strcmp(_filter, id) == 0;
}

void ScopedCard::SetFilter(const char* id) { _filter = id; }

void MenuCommon::RenderCard(RenderMenuContext& ctx, void (*render)(RenderMenuContext&))
{
    ScopedCard card;
    render(ctx);
}

void MenuCommon::UpdateManualInput(HWND targetHwnd)
{
    OptiInput::BeginFrame(targetHwnd);

    const auto config = Config::Instance();
    const int held = HeldModifiers();

    // The modifiers held when each key went down: a chord still counts when a modifier is let go before the key.
    static std::array<int, 256> pressModifiers = []
    {
        std::array<int, 256> a;
        a.fill(-1);
        return a;
    }();

    std::vector<int> released;

    auto CheckShortcut = [&](int binding, bool& inputFlag, const char* logMessage)
    {
        if (!ShortcutKeys::Bound(binding))
            return;

        const int vk = ShortcutKeys::Key(binding);

        if (OptiInput::IsKeyPressed(vk))
            pressModifiers[vk] = held;

        if (!OptiInput::IsKeyReleased(vk))
            return;

        // Print Screen may come as a key-up alone; then the modifiers held now count.
        const int modifiers = pressModifiers[vk] >= 0 ? pressModifiers[vk] : held;
        released.push_back(vk);

        if (inputFlag || capturingKey || lastInputTick + debounceThreshold >= GetTickCount64() ||
            !ShortcutKeys::Matches(binding, vk, modifiers))
            return;

        lastKey = vk;
        // receivingWmInputs = false;
        inputFlag = true;
        // The same release can arrive by message and by polling; without this the menu toggles twice.
        lastInputTick = GetTickCount64();
        LOG_DEBUG("{}", logMessage);
    };

    CheckShortcut(config->ShortcutKey.value_or_default(), inputMenu, "Menu key pressed, will be switching menu");
    CheckShortcut(config->FpsShortcutKey.value_or_default(), inputFps, "Menu key pressed, will be switching FPS");
    CheckShortcut(config->FGShortcutKey.value_or_default(), inputFG, "Menu key pressed, will be switching FG mode");
    CheckShortcut(config->FpsCycleShortcutKey.value_or_default(), inputFpsCycle,
                  "Menu key pressed, will be switching FPS mode");
    CheckShortcut(config->DlssNrToggleKey.value_or_default(), inputDlssNr,
                  "Neural Rendering key pressed, will be toggling the pass");
    CheckShortcut(config->ScreenshotKey.value_or_default(), inputScreenshot,
                  "Screenshot key pressed, will be saving the next frame");

    for (int vk : released)
        pressModifiers[vk] = -1;

    if (capturingKey)
        lastInputTick = GetTickCount64();

    // Taken here rather than with the other keys in the menu frame: the capture point of the next present comes
    // before OptiScaler's overlay is drawn on it.
    if (inputScreenshot)
    {
        inputScreenshot = false;
        Screenshot::Request();
    }

    // The folder chosen in the picker, which runs on a thread of its own.
    if (auto picked = Screenshot::Picked())
    {
        config->ScreenshotPath = *picked;
        LOG_INFO("Screenshot folder: {}", wstring_to_string(*picked));
    }

    lastKey = OptiInput::GetLastPressedKey();
}

void MenuCommon::ShowHelpMarker(const char* tip)
{
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    ShowTooltip(tip);
}

void MenuCommon::ShowTooltip(const char* tip)
{
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    {
        ImGui::BeginTooltip();
        ImGui::TextUnformatted(tip);
        ImGui::EndTooltip();
    }
}

template <typename TOption>
bool MenuCommon::ConfigCheckbox(const char* label, TOption& option, const char* tip, bool needsRestart)
{
    bool value = option.value_or_default();
    const bool changed = ImGui::Checkbox(label, &value);

    if (changed)
        option = value;

    if (tip != nullptr)
    {
        if (needsRestart)
            ShowTooltip((std::string(MenuLocale::Text(tip)) +
                         MenuLocale::Text("\n\nAfter changing this option, please Save Settings.\n"
                                          "It will be applied on next launch."))
                            .c_str());
        else
            ShowTooltip(tip);
    }

    return changed;
}

void MenuCommon::ShowResetButton(CustomOptional<bool, NoDefault>* initFlag, std::string buttonName)
{
    ImGui::SameLine();

    ImGui::BeginDisabled(!initFlag->has_value());

    if (ImGui::Button(buttonName.c_str()))
    {
        initFlag->reset();
        ReInitUpscaler();
    }

    ImGui::EndDisabled();
}

void MenuCommon::RequestBackends(bool shownOnly)
{
    auto& state = State::Instance();
    const auto picked = state.newBackend;
    const auto* shown = state.currentFeature;
    const bool shownIsRr = shown != nullptr && state.rrHandles.contains(shown->Handle()->Id);

    for (auto& [handleId, change] : state.changeBackend)
    {
        if (shown == nullptr || state.rrHandles.contains(handleId) == shownIsRr)
            state.RequestBackend(handleId, picked);
        else if (!shownOnly)
            state.RequestBackend(handleId, Upscaler::Reset);
    }

    state.newBackend = picked;
}

inline void MenuCommon::ReInitUpscaler()
{
    if (!State::Instance().currentFeature)
        return;

    // currentBackend is only updated while the menu is drawn, ray reconstruction keeps its DLSSD
    auto feature = State::Instance().currentFeature;
    State::Instance().newBackend =
        State::Instance().rrHandles.contains(feature->Handle()->Id) ? Upscaler::Reset : feature->GetUpscalerType();

    MARK_ALL_BACKENDS_CHANGED();
}

void MenuCommon::SeparatorWithHelpMarker(const char* label, const char* tip)
{
    SectionTitle(label);
    ShowTooltip(tip);
}

bool MenuCommon::SliderUInt(const char* label, uint32_t* v, uint32_t v_min, uint32_t v_max, const char* format,
                            ImGuiSliderFlags flags)
{
    return ImGui::SliderScalar(label, ImGuiDataType_U32, v, &v_min, &v_max, format, flags);
}

class Keybind
{
    std::string name;
    int id;
    bool waitingForKey = false;
    // A modifier pressed while recording: let go with no other key, it is bound alone.
    int pendingModifier = 0;

  public:
    Keybind(std::string name, int id) : name(name), id(id) {}

    static std::string KeyNameFromVirtualKeyCode(USHORT virtualKey)
    {
        if (virtualKey == (USHORT) UnboundKey)
            return "Unbound";

        UINT scanCode = MapVirtualKeyW(virtualKey, MAPVK_VK_TO_VSC);

        // Keys like Home would display as Num 0 without this fix
        switch (virtualKey)
        {
        case VK_INSERT:
        case VK_DELETE:
        case VK_HOME:
        case VK_END:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_LEFT:
        case VK_RIGHT:
        case VK_UP:
        case VK_DOWN:
        case VK_NUMLOCK:
        case VK_DIVIDE:
        case VK_RCONTROL:
        case VK_RMENU:
            scanCode |= 0xE000;
            break;
        }

        LONG lParam = (scanCode & 0xFF) << 16;
        if (scanCode & 0xE000)
            lParam |= 1 << 24;

        wchar_t buf[64] = {};
        if (GetKeyNameTextW(lParam, buf, static_cast<int>(std::size(buf))) != 0)
            return wstring_to_string(buf);

        return "Unknown";
    }

    void Render(CustomOptional<int>& configKey)
    {
        ImGui::PushID(id);
        if (ImGui::Button(name.c_str()))
        {
            waitingForKey = true;
            capturingKey = true;
            pendingModifier = 0;
            lastKey = 0;
        }
        ImGui::PopID();

        if (waitingForKey)
        {
            const int held = HeldModifiers();
            ImGui::SameLine();
            ImGui::Text("%sPress any key...", ShortcutKeys::ModifierText(held).c_str());

            if (lastKey == 0 || lastKey == VK_LBUTTON || lastKey == VK_RBUTTON || lastKey == VK_MBUTTON)
            {
                if (pendingModifier != 0 && OptiInput::IsKeyReleased(pendingModifier))
                {
                    configKey = pendingModifier;
                    waitingForKey = false;
                    capturingKey = false;
                    pendingModifier = 0;
                }
                return;
            }

            if (lastKey == VK_ESCAPE)
            {
                waitingForKey = false;
                capturingKey = false;
                pendingModifier = 0;
                return;
            }

            // Ctrl, Shift, Alt and Tab wait for the key they go with.
            if (ShortcutKeys::ModifierOf(lastKey) != 0)
            {
                pendingModifier = lastKey;
                return;
            }

            if (lastKey == VK_BACK)
                configKey = UnboundKey;
            else
                configKey = lastKey | held;

            waitingForKey = false;
            capturingKey = false;
            pendingModifier = 0;
            return;
        }

        ImGui::SameLine();
        ImGui::Text(ShortcutName(configKey.value_or_default()).c_str());

        ImGui::SameLine();
        ImGui::PushID(id);
        if (ImGui::Button("R"))
        {
            configKey.reset();
        }
        ImGui::PopID();
    }
};

static std::string ShortcutName(int binding)
{
    if (!ShortcutKeys::Bound(binding))
        return "Unbound";

    return ShortcutKeys::ModifierText(ShortcutKeys::Modifiers(binding)) +
           Keybind::KeyNameFromVirtualKeyCode(static_cast<USHORT>(ShortcutKeys::Key(binding)));
}

Upscaler MenuCommon::GetBackendCode(const API api)
{
    if (auto feature = State::Instance().currentFeature)
        return feature->GetUpscalerType();

    Upscaler upscaler;

    if (api == DX11)
        upscaler = Config::Instance()->Dx11Upscaler.value_or_default();
    else if (api == DX12)
        upscaler = Config::Instance()->Dx12Upscaler.value_or_default();
    else
        upscaler = Config::Instance()->VulkanUpscaler.value_or_default();

    return upscaler;
}

void MenuCommon::GetCurrentBackendInfo(const API api, Upscaler& upscaler, std::string* name)
{
    upscaler = GetBackendCode(api);
    *name = UpscalerDisplayName(upscaler, api);
}

// Backend that recreates the current feature, ray reconstruction keeps its DLSSD and the upscalers their own
static Upscaler SameBackend(Upscaler currentBackend)
{
    auto feature = State::Instance().currentFeature;

    if (feature != nullptr && State::Instance().rrHandles.contains(feature->Handle()->Id))
        return Upscaler::Reset;

    return currentBackend;
}

// Loaded custom FFX upscaler, nullptr for the regular ones. Only native Vulkan FFX runs the Vulkan dll.
static CustomFfxModule* SelectedCustomFfx(const std::string& name, Upscaler upscaler, API api)
{
    if (name.empty())
        return nullptr;

    return api == API::Vulkan && upscaler == Upscaler::FFX ? FfxApiProxy::FindCustomUpscalerVk(name)
                                                           : FfxApiProxy::FindCustomUpscalerDx12(name);
}

// List of upscalers reported by FFX for a given backend, nullptr if the backend doesn't use FFX
static State::FfxVersionList* GetFfxVersionList(Upscaler upscaler, API api)
{
    if (upscaler == Upscaler::FFX_on12 || (upscaler == Upscaler::FFX && api == API::DX12))
        return &State::Instance().ffxUpscalerVersionsDx12;

    if (upscaler == Upscaler::FFX && api == API::Vulkan)
        return &State::Instance().ffxUpscalerVersionsVk;

    return nullptr;
}

static bool IsOn12(Upscaler upscaler)
{
    switch (upscaler)
    {
    case Upscaler::XeSS_on12:
    case Upscaler::FSR21_on12:
    case Upscaler::FSR22_on12:
    case Upscaler::FFX_on12:
    case Upscaler::DLSS_on12:
        return true;
    default:
        return false;
    }
}

// Name without the w/Dx12 suffix, that one is shown as a tag in the list instead
static std::string ShortUpscalerName(Upscaler upscaler, API api, int ffxIndex)
{
    if (auto versions = GetFfxVersionList(upscaler, api);
        versions != nullptr && ffxIndex >= 0 && ffxIndex < versions->names.size())
    {
        // WrongGPU lists NVIDIA DLSS models as FFX versions ("WrongGPU Model K", "WrongGPU Model M")
        const std::string name = versions->names[ffxIndex];
        if (name.find("Model K") != std::string::npos)
            return "DLSS Model K";
        if (name.find("Model M") != std::string::npos)
            return IdentifyGpu::getPrimaryGpu().amdHwGeneration == device_info::HwGeneration::kGfx10_3
                       ? "DLSS Model M (slow on RDNA2)"
                       : "DLSS Model M";
        return StrFmt("FSR %s", name.c_str());
    }

    switch (upscaler)
    {
    case Upscaler::XeSS_on12:
        return UpscalerDisplayName(Upscaler::XeSS);
    case Upscaler::FSR21_on12:
        return UpscalerDisplayName(Upscaler::FSR21);
    case Upscaler::FSR22_on12:
        return UpscalerDisplayName(Upscaler::FSR22);
    case Upscaler::FFX_on12:
        return UpscalerDisplayName(Upscaler::FFX, API::DX12);
    case Upscaler::DLSS_on12:
        return UpscalerDisplayName(Upscaler::DLSS);
    default:
        return UpscalerDisplayName(upscaler, api);
    }
}

static feature_version UpscalerSortVersion(Upscaler upscaler)
{
    switch (upscaler)
    {
    case Upscaler::FSR21:
    case Upscaler::FSR21_on12:
        return { 2, 1, 2 };
    case Upscaler::FSR22:
    case Upscaler::FSR22_on12:
        return { 2, 2, 1 };
    case Upscaler::FSR31:
        return { 3, 1, 2 };
    case Upscaler::FFX:
    case Upscaler::FFX_on12:
        return { 3, 1, 0 };
    default:
        return {};
    }
}

// Indices into the FFX version list, newest first
static std::vector<int> FfxVersionsNewestFirst(const State::FfxVersionList& versions)
{
    std::vector<int> order(versions.names.size());
    std::iota(order.begin(), order.end(), 0);

    std::stable_sort(order.begin(), order.end(), [&versions](int a, int b)
                     { return feature_version(versions.names[b]) < feature_version(versions.names[a]); });

    return order;
}

void MenuCommon::RenderUpscalerCombo(const API api, Upscaler currentUpscaler, const std::vector<Upscaler>& options,
                                     bool rrFeature)
{
    auto primaryGpu = IdentifyGpu::getPrimaryGpu();
    auto config = Config::Instance();
    const int ffxIndex = config->FfxUpscalerIndex.value_or_default();

    Upscaler targetBackend = State::Instance().newBackend;
    if (targetBackend == Upscaler::Reset)
        targetBackend = currentUpscaler;

    // FSR names already include the version, others only know theirs once running
    auto upscalerName = [&](Upscaler upscaler, int index)
    {
        auto feature = State::Instance().currentFeature;

        if (upscaler == currentUpscaler && !IsFsr(upscaler) && feature != nullptr)
            return NameWithVersion(feature);

        return ShortUpscalerName(upscaler, api, index);
    };

    // On a Ray Reconstruction feature only OpenRR denoises, the others run Super Resolution alone
    auto noDenoiser = [rrFeature](Upscaler upscaler) { return rrFeature && upscaler != Upscaler::OpenNrRr; };
    const auto currentCustom = CustomProviders::Selected(api, currentUpscaler);

    // Interop is only shown here, the list uses a tag for it
    auto selectedName = upscalerName(targetBackend, ffxIndex);
    if (auto custom = CustomProviders::Selected(api, targetBackend); !custom.empty())
        selectedName = custom;
    else if (IsOn12(targetBackend))
        selectedName += " (Dx12)";
    if (noDenoiser(targetBackend))
        selectedName += " (no denoiser)";

    if (!ImGui::BeginCombo("##UpscalerCombo", selectedName.c_str(), ImGuiComboFlags_HeightLargest))
        return;

    struct Entry
    {
        Upscaler upscaler;
        int ffxIndex; // Newest upscaler reported by FFX, -1 when not using FFX
        feature_version version;
        std::string custom; // Custom FFX or DLSS upscaler name
    };

    std::vector<Entry> entries;
    bool wrongGpu = false; // FFX list has DLSS models: FFX entries are told apart by index

    for (auto opt : options)
    {
        // Check if GPU is capable of a given backend; the AmdPreSr NeuralHub host makes DLSS-SR/DLSS-RR a live
        // provider on an AMD GPU once armed. On Vulkan and D3D11 it is armed when a DLSS feature is made, so an
        // installed host is enough, and it serves D3D12 only: DLSS is offered there as DLSS w/Dx12 alone. On D3D12 a host
        // left out beside another NR runtime is loaded when DLSS is picked.
        const bool bridgedHost = api == API::Vulkan || api == API::DX11;
        if ((opt == Upscaler::DLSS || opt == Upscaler::DLSS_on12) && !primaryGpu.dlssCapable &&
            !(bridgedHost ? DlssNr::AmdBridge::NgxHostInstalled()
                          : State::Instance().NeuralHubArmOk || DlssNr::AmdBridge::NgxHostDeferred()))
            continue;
        if (opt == Upscaler::DLSS && bridgedHost && !primaryGpu.dlssCapable)
            continue;

        // Not all Intel GPUs support native DX11 XeSS but don't think we have a good way to check exactly
        if (opt == Upscaler::XeSS && api == API::DX11 && primaryGpu.vendorId != VendorId::Intel)
            continue;

        // Only the newest FFX upscaler is listed here, the rest are in the FFX Upscaler combo
        if (auto versions = GetFfxVersionList(opt, api); versions != nullptr)
        {
            if (versions == &State::Instance().ffxUpscalerVersionsVk)
                FFXFeature::EnsureVersionsVulkan();
            else
                FFXFeature::EnsureVersionsDx12();

            // Fall back to a generic entry if FFX couldn't be queried
            if (!versions->names.empty())
            {
                // Labelled with the remembered upscaler, sorted by the newest one so picking another FFX version
                // doesn't move the entry. Model names parse as version 0, so the newest is a real FSR even with
                // WrongGPU loaded
                auto newest = FfxVersionsNewestFirst(*versions)[0];
                // WrongGPU: its DLSS models get their own entries, after FSR
                auto isModel = [versions](int n)
                { return std::string(versions->names[n]).find("Model ") != std::string::npos; };

                auto index = ffxIndex >= 0 && ffxIndex < (int) versions->names.size() && !isModel(ffxIndex)
                                 ? ffxIndex
                                 : newest;
                entries.push_back({ opt, index, feature_version(versions->names[newest]) });

                for (int n = 0; n < (int) versions->names.size(); n++)
                {
                    if (isModel(n))
                    {
                        entries.push_back({ opt, n, feature_version() });
                        wrongGpu = true;
                    }
                }
                continue;
            }
        }

        entries.push_back({ opt, -1, UpscalerSortVersion(opt) });
    }

    // Custom ones are sorted after the regular ones, their names don't need versions
    // DLSS ones don't need a DLSS capable GPU
    std::vector<std::string> customNames;

    for (auto kind : { CustomProviders::Kind::Ffx, CustomProviders::Kind::FfxVk, CustomProviders::Kind::Dlss })
    {
        for (auto& name : CustomProviders::List(kind))
        {
            if (!CustomProviders::Contains(customNames, name))
                customNames.push_back(name);
        }
    }

    for (auto& name : customNames)
    {
        for (auto upscaler : CustomProviders::Upscalers(name, api))
        {
            const bool ffx = upscaler == Upscaler::FFX || upscaler == Upscaler::FFX_on12;
            entries.push_back({ upscaler, ffx ? config->FfxUpscalerIndexFor(name).value_or_default() : -1, {}, name });
        }
    }

    // Upscaler of the GPU vendor goes first, FSRs are sorted by version, newest first
    // Stable sort keeps native ahead of w/Dx12
    auto group = [&primaryGpu](Upscaler upscaler)
    {
        int family = IsFsr(upscaler) ? 1 : (upscaler == Upscaler::DLSS || upscaler == Upscaler::DLSS_on12) ? 2 : 0;

        const int vendorFamily = primaryGpu.vendorId == VendorId::AMD      ? 1
                                 : primaryGpu.vendorId == VendorId::Nvidia ? 2
                                                                           : 0;

        return family == vendorFamily ? -1 : family;
    };

    std::stable_sort(entries.begin(), entries.end(),
                     [&group](const Entry& a, const Entry& b)
                     {
                         if (group(a.upscaler) != group(b.upscaler))
                             return group(a.upscaler) < group(b.upscaler);

                         return b.version < a.version;
                     });

    for (size_t i = 0; i < entries.size(); i++)
    {
        const auto& entry = entries[i];

        if (i > 0 && group(entry.upscaler) != group(entries[i - 1].upscaler))
            ImGui::Separator();

        auto name = entry.custom.empty() ? upscalerName(entry.upscaler, entry.ffxIndex) : entry.custom;
        auto label = StrFmt("%s##%d_%d%s", name.c_str(), (int) entry.upscaler, entry.ffxIndex, entry.custom.c_str());
        // With WrongGPU each FFX entry is its own FFX version
        const bool byIndex = wrongGpu && entry.ffxIndex >= 0 && entry.custom.empty();
        // Folder names in Dx12Upscaler aren't case sensitive
        const bool selected = currentUpscaler == entry.upscaler &&
                              _stricmp(currentCustom.c_str(), entry.custom.c_str()) == 0 &&
                              (!byIndex || ffxIndex == entry.ffxIndex);

        if (ImGui::Selectable(label.c_str(), selected))
        {
            State::Instance().newBackend = entry.upscaler;

            // WrongGPU: each FFX entry is its own FFX version
            if (byIndex && !selected)
            {
                config->FfxUpscalerIndex = entry.ffxIndex;
                MARK_ALL_BACKENDS_CHANGED();
            }

            // Regular and custom entries share an upscaler type, which the backend change check compares,
            // so a switch between them is marked here. A regular entry always clears the custom name, which the
            // ini would otherwise save in place of it.
            if (auto& customSetting = CustomProviders::NameSetting(api);
                !selected && entry.custom != customSetting.value_or(""))
            {
                const bool typeUnchanged =
                    !entry.custom.empty() || CustomProviders::Runs(customSetting.value_or(""), api, entry.upscaler);

                if (entry.custom.empty())
                    customSetting.reset();
                else
                    customSetting = entry.custom;

                if (typeUnchanged)
                    MARK_ALL_BACKENDS_CHANGED();
            }
        }

        if (noDenoiser(entry.upscaler) && ImGui::IsItemHovered())
            ImGui::SetTooltip("No denoiser (Ray Reconstruction off): the game's path-traced image is only upscaled "
                              "and stays noisy. Pick OpenRR to denoise it again.");

        // Dimmed tags aligned to the right
        const char* tag = nullptr;

        if (noDenoiser(entry.upscaler))
            tag = "no denoiser";
        else if (entry.ffxIndex >= 0)
            tag = IsOn12(entry.upscaler) ? "FFX Dx12" : "FFX";
        else if (!entry.custom.empty())
            tag = IsOn12(entry.upscaler) ? "DLSS Dx12" : "DLSS";
        else if (IsOn12(entry.upscaler))
            tag = "Dx12";

        if (tag != nullptr)
        {
            auto& style = ImGui::GetStyle();

            ImGui::SameLine();
            ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowWidth() - style.WindowPadding.x -
                                                                      ImGui::CalcTextSize(tag).x));
            ImGui::TextDisabled(tag);
        }
    }

    ImGui::EndCombo();
}

void MenuCommon::AddDx11Backends(Upscaler upscaler)
{
    RenderUpscalerCombo(API::DX11, upscaler,
                        { Upscaler::XeSS, Upscaler::FSR22, Upscaler::FSR31, Upscaler::XeSS_on12, Upscaler::FSR21_on12,
                          Upscaler::FSR22_on12, Upscaler::FFX_on12, Upscaler::DLSS, Upscaler::DLSS_on12 });
}

// Whether OpenRR can take over this game's Ray Reconstruction; reason says why not. Asks the runtime once.
static bool OpenNrRrOffered(std::string* reason)
{
    if (!OpenNrRr::SplitReady())
    {
        *reason = "set Enabled=true under [OpenNR-RR] and restart the game";
        return false;
    }

    if (!OpenNrRr::Checked())
        OpenNrRr::Usable(IdentifyGpu::getPrimaryGpu().luid);

    *reason = OpenNrRr::Reason();
    return reason->empty();
}

// Vulkan: whether OpenRR runs on the game's device (made for it at vkCreateDevice); reason says why not
static bool OpenNrRrOfferedVk(std::string* reason) { return OpenNrRr::VkUsable(VK_NULL_HANDLE, VK_NULL_HANDLE, reason); }

// Whether OpenSR can run this game's Super Resolution; reason says why not. Asks the runtime once.
static bool OpenSrOffered(std::string* reason)
{
    if (!OpenSr::Checked())
        OpenSr::Usable(IdentifyGpu::getPrimaryGpu().luid);

    *reason = OpenSr::Reason();
    return reason->empty();
}

// Vulkan: whether OpenSR runs on the game's device (made for it at vkCreateDevice); reason says why not
static bool OpenSrOfferedVk(std::string* reason) { return OpenSr::VkUsable(VK_NULL_HANDLE, VK_NULL_HANDLE, reason); }

void MenuCommon::AddDx12Backends(Upscaler upscaler, bool rr)
{
    std::vector<Upscaler> options { Upscaler::XeSS, Upscaler::FSR21, Upscaler::FSR22, Upscaler::FFX, Upscaler::DLSS };
    std::string reason;

    // Super Resolution is running: OpenSR is one more upscaler for it
    if (upscaler == Upscaler::OpenSr ||
        (!rr && IdentifyGpu::getPrimaryGpu().vendorId != VendorId::Nvidia && OpenSrOffered(&reason)))
        options.push_back(Upscaler::OpenSr);

    // Ray Reconstruction is running: OpenRR is one more provider for it
    if (rr && OpenNrRrOffered(&reason))
        options.push_back(Upscaler::OpenNrRr);

    RenderUpscalerCombo(API::DX12, upscaler, options);
}

void MenuCommon::AddVulkanBackends(Upscaler upscaler)
{
    // No FSR w/Dx12 on Vulkan: FFX runs FSR 4 natively there now, and the w/Dx12 copies crashed RDR2. DLSS w/Dx12 stays,
    // it is how NeuralHub's DLSS reaches a Vulkan game.
    std::vector<Upscaler> options { Upscaler::XeSS, Upscaler::FSR21, Upscaler::FSR22,
                                    Upscaler::FFX,  Upscaler::DLSS,  Upscaler::DLSS_on12 };

    // The game runs Ray Reconstruction: OpenRR is its denoiser, the others only upscale
    const bool rr = State::Instance().vkFeatureIsRr;
    std::string reason;
    if (upscaler == Upscaler::OpenNrRr || (rr && OpenNrRrOfferedVk(&reason)))
        options.push_back(Upscaler::OpenNrRr);

    // Super Resolution is running: OpenSR is one more upscaler for it
    if (upscaler == Upscaler::OpenSr ||
        (!rr && IdentifyGpu::getPrimaryGpu().vendorId != VendorId::Nvidia && OpenSrOfferedVk(&reason)))
        options.push_back(Upscaler::OpenSr);

    RenderUpscalerCombo(API::Vulkan, upscaler, options, rr);
}

// Upscaler for the game's ray reconstruction: DLSSDs first, NVIDIA's then custom ones, regular upscalers after.
// Feature is the running one, nullptr before the game starts ray reconstruction
static void RenderRRUpscalerCombo(API api, IFeature* feature, const char* label = "##RRUpscalerCombo")
{
    auto& state = State::Instance();
    auto config = Config::Instance();

    // Empty for NVIDIA's, custom ones until they turn out not to run on the api
    std::vector<std::string> entries;

    if (Nvngx_RR::NativeAvailable())
        entries.push_back({});

    for (auto& name : CustomProviders::List(CustomProviders::Kind::Dlssd))
    {
        if (Nvngx_RR::Listable(name, api))
            entries.push_back(name);
    }

    auto entryName = [](const std::string& entry) { return entry.empty() ? std::string("DLSSD") : entry; };

    // Regular upscalers take ray reconstruction without denoising it, when allowed
    const bool allowRegulars = config->RRAllowRegularUpscalers.value_or_default();
    std::vector<Upscaler> regulars;

    if (allowRegulars)
    {
        regulars = { Upscaler::XeSS, Upscaler::FSR21, Upscaler::FSR22, Upscaler::FFX };

        if (IdentifyGpu::getPrimaryGpu().dlssCapable)
            regulars.push_back(Upscaler::DLSS);
    }

    const auto picked = Nvngx_RR::Regular();

    // Running: the FSR fallback isn't one of them. Not running yet: the configured one, a DLSSD unless a regular
    // upscaler is picked, Off when no DLSSD can run
    auto* dlssd = dynamic_cast<DLSSDFeature*>(feature);
    const bool runsDlssd = feature != nullptr ? dlssd != nullptr : !picked.has_value() && !entries.empty();
    const auto current = dlssd != nullptr ? dlssd->CustomName() : config->CustomRRUpscaler.value_or("");

    std::string preview;

    if (runsDlssd)
        preview = entryName(current);
    else if (feature != nullptr)
        preview = NameWithVersion(feature);
    else if (picked.has_value())
        preview = UpscalerDisplayName(picked.value(), api);
    else
        preview = "Off";

    if (!ImGui::BeginCombo(label, preview.c_str(), ImGuiComboFlags_HeightLargest))
        return;

    auto changeAll = [&state]()
    {
        Nvngx_RR::ResetFailures();

        for (auto handle : state.rrHandles)
            state.changeBackend[handle] = true;
    };

    for (const auto& entry : entries)
    {
        // Folder names in RRUpscaler aren't case sensitive
        const bool selected = runsDlssd && _stricmp(current.c_str(), entry.c_str()) == 0;
        auto label = StrFmt("%s##rr%s", entryName(entry).c_str(), entry.c_str());

        if (ImGui::Selectable(label.c_str(), selected) && !selected)
        {
            // NVIDIA's is auto, it's picked when the gpu can run it
            if (entry.empty())
                config->CustomRRUpscaler.reset();
            else
                config->CustomRRUpscaler = entry;

            config->RRRegularUpscaler.reset();
            changeAll();
        }
    }

    // Without a DLSSD ray reconstruction is only offered to the game for a regular upscaler
    if (allowRegulars && entries.empty())
    {
        if (ImGui::Selectable("Off##rrOff", !picked.has_value()))
            config->RRRegularUpscaler.reset();
    }

    if (allowRegulars)
        ImGui::Separator();

    for (auto upscaler : regulars)
    {
        const bool selected = !runsDlssd && picked == upscaler;
        auto label = StrFmt("%s##rrRegular%d", UpscalerDisplayName(upscaler, api).c_str(), (int) upscaler);

        if (ImGui::Selectable(label.c_str(), selected) && !selected)
        {
            config->RRRegularUpscaler = upscaler;
            changeAll();
        }

        ImGui::SameLine();
        ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowWidth() -
                                                                  ImGui::GetStyle().WindowPadding.x -
                                                                  ImGui::CalcTextSize("No denoise").x));
        ImGui::TextDisabled("No denoise");
    }

    ImGui::EndCombo();
}

static ImVec4 StatusWarn();

// Ray reconstruction's upscaler before the game starts it. Without a DLSSD the game checks at start whether it's
// offered, so changing that needs a restart
static void RenderRROfferCombo(API api)
{
    const auto picked = Nvngx_RR::Regular();
    static const bool pickedAtStart = picked.has_value();
    const bool dlssdAvailable = Nvngx_RR::DlssdAvailable();

    RenderRRUpscalerCombo(api, nullptr, "Ray Reconstruction##RROfferCombo");

    if (ImGui::IsItemHovered())
    {
        if (dlssdAvailable)
            ImGui::SetTooltip("Upscaler used when Ray Reconstruction is turned on in the game.");
        else
            ImGui::SetTooltip("No DLSSD can run on this GPU, so the game doesn't offer Ray Reconstruction.\n"
                              "Picking an upscaler here lets you turn it on in the game.");
    }

    if (picked.has_value())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, StatusWarn());
        ImGui::TextWrapped("This upscaler can't denoise.\nWith DLSSD on in the game, image may look grainy or noisy.");
        ImGui::PopStyleColor();
    }

    if (!dlssdAvailable && picked.has_value() != pickedAtStart)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, StatusWarn());
        ImGui::TextWrapped("Save Settings and restart the game to apply");
        ImGui::PopStyleColor();
    }
}

template <HasDefaultValue B> void MenuCommon::AddResourceBarrier(std::string name, CustomOptional<int32_t, B>* value)
{
    const char* states[] = { "AUTO",
                             "COMMON",
                             "VERTEX_AND_CONSTANT_BUFFER",
                             "INDEX_BUFFER",
                             "RENDER_TARGET",
                             "UNORDERED_ACCESS",
                             "DEPTH_WRITE",
                             "DEPTH_READ",
                             "NON_PIXEL_SHADER_RESOURCE",
                             "PIXEL_SHADER_RESOURCE",
                             "STREAM_OUT",
                             "INDIRECT_ARGUMENT",
                             "COPY_DEST",
                             "COPY_SOURCE",
                             "RESOLVE_DEST",
                             "RESOLVE_SOURCE",
                             "RAYTRACING_ACCELERATION_STRUCTURE",
                             "SHADING_RATE_SOURCE",
                             "GENERIC_READ",
                             "ALL_SHADER_RESOURCE",
                             "PRESENT",
                             "PREDICATION",
                             "VIDEO_DECODE_READ",
                             "VIDEO_DECODE_WRITE",
                             "VIDEO_PROCESS_READ",
                             "VIDEO_PROCESS_WRITE",
                             "VIDEO_ENCODE_READ",
                             "VIDEO_ENCODE_WRITE" };
    const int values[] = { -1,  0,   1,     2,      4,      8,      16,      32,       64,   128,
                           256, 512, 1024,  2048,   4096,   8192,   4194304, 16777216, 2755, 192,
                           0,   310, 65536, 131072, 262144, 524288, 2097152, 8388608 };

    int selected = value->value_or(-1);

    const char* selectedName = "";

    for (int n = 0; n < 28; n++)
    {
        if (values[n] == selected)
        {
            selectedName = states[n];
            break;
        }
    }

    if (ImGui::BeginCombo(name.c_str(), selectedName))
    {
        if (ImGui::Selectable(states[0], !value->has_value()))
            value->reset();

        for (int n = 1; n < 28; n++)
        {
            if (ImGui::Selectable(states[n], selected == values[n]))
                *value = values[n];
        }

        ImGui::EndCombo();
    }
}

static uint32_t GetPresetIndex(IFeature* feature, bool dlssd = false)
{
    auto ratio = (float) feature->TargetWidth() / (float) feature->RenderWidth();

    if (!dlssd)
    {
        if (State::Instance().dlssPresetsOverridenByOpti)
        {
            LOG_DEBUG("DLSS Presets overridden by Opti, using Opti preset indices with ratio: {}", ratio);

            if (ratio <= (Config::Instance()->QualityRatio_UltraPerformance.value_or_default() + 0.01f))
            {
                return Config::Instance()->RenderPresetForAll.value_or(
                    Config::Instance()->RenderPresetUltraPerformance.value_or_default());
            }
            else if (ratio <= (Config::Instance()->QualityRatio_Performance.value_or_default() + 0.01f))
            {
                return Config::Instance()->RenderPresetForAll.value_or(
                    Config::Instance()->RenderPresetPerformance.value_or_default());
            }
            else if (ratio <= (Config::Instance()->QualityRatio_Balanced.value_or_default() + 0.01f))
            {
                return Config::Instance()->RenderPresetForAll.value_or(
                    Config::Instance()->RenderPresetBalanced.value_or_default());
            }
            else if (ratio <= (Config::Instance()->QualityRatio_Quality.value_or_default() + 0.01f))
            {
                return Config::Instance()->RenderPresetForAll.value_or(
                    Config::Instance()->RenderPresetQuality.value_or_default());
            }
            else if (ratio <= (Config::Instance()->QualityRatio_UltraQuality.value_or_default() + 0.01f))
            {
                return Config::Instance()->RenderPresetForAll.value_or(
                    Config::Instance()->RenderPresetUltraQuality.value_or_default());
            }
            else
            {
                return Config::Instance()->RenderPresetForAll.value_or(
                    Config::Instance()->RenderPresetDLAA.value_or_default());
            }
        }
        else if (State::Instance().dlssPresetsOverriddenExternally)
        {
            LOG_DEBUG("DLSS Presets overridden externally, using external preset index: {}",
                      State::Instance().dlssRenderPresetExternal);

            return State::Instance().dlssRenderPresetExternal;
        }
        else
        {
            if (ratio <= (Config::Instance()->QualityRatio_UltraPerformance.value_or_default() + 0.01f))
            {
                return State::Instance().dlssRenderPresetUltraPerformance;
            }
            else if (ratio <= (Config::Instance()->QualityRatio_Performance.value_or_default() + 0.01f))
            {
                return State::Instance().dlssRenderPresetPerformance;
            }
            else if (ratio <= (Config::Instance()->QualityRatio_Balanced.value_or_default() + 0.01f))
            {
                return State::Instance().dlssRenderPresetBalanced;
            }
            else if (ratio <= (Config::Instance()->QualityRatio_Quality.value_or_default() + 0.01f))
            {
                return State::Instance().dlssRenderPresetQuality;
            }
            else if (ratio <= (Config::Instance()->QualityRatio_UltraQuality.value_or_default() + 0.01f))
            {
                return State::Instance().dlssRenderPresetUltraQuality;
            }
            else
            {
                return State::Instance().dlssRenderPresetDLAA;
            }
        }
    }
    else
    {
        if (State::Instance().dlssdPresetsOverridenByOpti)
        {
            if (ratio <= (Config::Instance()->QualityRatio_UltraPerformance.value_or_default() + 0.01f))
            {
                return Config::Instance()->DLSSDRenderPresetForAll.value_or(
                    Config::Instance()->DLSSDRenderPresetUltraPerformance.value_or_default());
            }
            else if (ratio <= (Config::Instance()->QualityRatio_Performance.value_or_default() + 0.01f))
            {
                return Config::Instance()->DLSSDRenderPresetForAll.value_or(
                    Config::Instance()->DLSSDRenderPresetPerformance.value_or_default());
            }
            else if (ratio <= (Config::Instance()->QualityRatio_Balanced.value_or_default() + 0.01f))
            {
                return Config::Instance()->DLSSDRenderPresetForAll.value_or(
                    Config::Instance()->DLSSDRenderPresetBalanced.value_or_default());
            }
            else if (ratio <= (Config::Instance()->QualityRatio_Quality.value_or_default() + 0.01f))
            {
                return Config::Instance()->DLSSDRenderPresetForAll.value_or(
                    Config::Instance()->DLSSDRenderPresetQuality.value_or_default());
            }
            else if (ratio <= (Config::Instance()->QualityRatio_UltraQuality.value_or_default() + 0.01f))
            {
                return Config::Instance()->DLSSDRenderPresetForAll.value_or(
                    Config::Instance()->DLSSDRenderPresetUltraQuality.value_or_default());
            }
            else
            {
                return Config::Instance()->DLSSDRenderPresetForAll.value_or(
                    Config::Instance()->DLSSDRenderPresetDLAA.value_or_default());
            }
        }
        else if (State::Instance().dlssdPresetsOverriddenExternally)
        {
            return State::Instance().dlssdRenderPresetExternal;
        }
        else
        {
            if (ratio <= (Config::Instance()->QualityRatio_UltraPerformance.value_or_default() + 0.01f))
            {
                return State::Instance().dlssdRenderPresetUltraPerformance;
            }
            else if (ratio <= (Config::Instance()->QualityRatio_Performance.value_or_default() + 0.01f))
            {
                return State::Instance().dlssdRenderPresetPerformance;
            }
            else if (ratio <= (Config::Instance()->QualityRatio_Balanced.value_or_default() + 0.01f))
            {
                return State::Instance().dlssdRenderPresetBalanced;
            }
            else if (ratio <= (Config::Instance()->QualityRatio_Quality.value_or_default() + 0.01f))
            {
                return State::Instance().dlssdRenderPresetQuality;
            }
            else if (ratio <= (Config::Instance()->QualityRatio_UltraQuality.value_or_default() + 0.01f))
            {
                return State::Instance().dlssdRenderPresetUltraQuality;
            }
            else
            {
                return State::Instance().dlssdRenderPresetDLAA;
            }
        }
    }

    return 0;
}

// TODO: disable presets based on the detected DLSS version
template <HasDefaultValue B> void MenuCommon::AddDLSSRenderPreset(std::string name, CustomOptional<uint32_t, B>* value)
{
    // clang-format off
    static const std::vector<MenuOption<uint32_t>> presets = {
        { NVSDK_NGX_DLSS_Hint_Render_Preset_Default, "DEFAULT", 
            "Whatever the game uses" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_A, "PRESET A",
            "Intended for Performance/Balanced/Quality modes.\nAn older variant best suited to combat ghosting...\nRemoved on recent versions!" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_B, "PRESET B",
            "Intended for Ultra Performance mode.\nSimilar to Preset A...\nRemoved on recent versions!" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_C, "PRESET C",
            "Intended for Performance/Balanced/Quality modes.\nGenerally favors current frame information...\nRemoved on recent versions!" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_D, "PRESET D",
            "Default preset for Performance/Balanced/Quality modes;\ngenerally favors image stability.\nRemoved on recent versions!" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_E, "PRESET E",
            "DLSS 3.7+, a better D preset\nRemoved on recent versions!" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_F, "PRESET F",
            "Default preset for Ultra Performance and DLAA modes\nRemoved on recent versions!" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_G, "PRESET G",
            "Unused" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_H_Reserved, "PRESET H",
            "Unused" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_I_Reserved, "PRESET I",
            "Unused" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_J, "PRESET J",
            "Similar to preset K. Preset J might exhibit slightly\nless ghosting...\n1st Gen Transformer" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_K, "PRESET K",
            "Default preset for DLAA/Balanced/Quality modes...\n1st Gen Transformer" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_L, "PRESET L",
            "Default for Ultra Perf mode\n2nd Gen Transformers" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_M, "PRESET M",
            "Default for Perf mode\n2nd Gen Transformer" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_N, "PRESET N",
            "Unused" },
        { NVSDK_NGX_DLSS_Hint_Render_Preset_O, "PRESET O",
            "Unused" },
        { NV_PRESET_LATEST, "Latest",
            "Latest supported by the dll" }
    };
    // clang-format on

    PopulateCombo(name, *value, presets);
}

template <HasDefaultValue B> void MenuCommon::AddDLSSDRenderPreset(std::string name, CustomOptional<uint32_t, B>* value)
{
    // We don't have DLSSD definitions so using raw values
    static const std::vector<MenuOption<uint32_t>> presets = {
        { 0, "DEFAULT", "Whatever the game uses" },
        { 1, "PRESET A", "Preset A\nRemoved on recent versions!" },
        { 2, "PRESET B", "Preset B\nRemoved on recent versions!" },
        { 3, "PRESET C", "Preset C\nRemoved on recent versions!" },
        { 4, "PRESET D", "Default model, Transformer" },
        { 5, "PRESET E", "Latest Transformer model\nMust use if DoF guide is needed" },
        { 6, "PRESET F", "Latest Transformer model\nMust use if DoF guide is needed" },
        { NV_PRESET_LATEST, "Latest", "Latest supported by the dll" }
    };

    PopulateCombo(name, *value, presets);
}

template <typename TStorage, typename T>
void MenuCommon::PopulateCombo(const std::string& name, TStorage& currentValue,
                               const std::vector<MenuOption<T>>& options)
{
    if (options.empty())
        return;

    // Assumes that different types mean that TStorage is std::optional
    T currentVal;
    if constexpr (std::is_same_v<TStorage, T>)
        currentVal = currentValue;
    else
        currentVal = currentValue.value_or(options[0].value);

    // Find the label for the currently selected item
    std::string preview = "Unknown";
    for (const auto& opt : options)
    {
        if (opt.value == currentVal)
        {
            preview = opt.label;
            break;
        }
    }

    if (ImGui::BeginCombo(name.c_str(), preview.c_str()))
    {
        for (const auto& opt : options)
        {
            if (opt.hidden)
                continue;

            if (opt.disabled)
                ImGui::BeginDisabled();

            bool isSelected = (currentVal == opt.value);
            if (ImGui::Selectable(opt.label.c_str(), isSelected))
                currentValue = opt.value;

            // Show tooltip for the individual item if it exists
            if (!opt.tooltip.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("%s", opt.tooltip.c_str());

            if (opt.disabled)
                ImGui::EndDisabled();
        }
        ImGui::EndCombo();
    }
}

static UiTargetMode getUiTargetMode()
{
    const auto& state = State::Instance();

    const bool fallback = !Config::Instance()->OverlayMenu.value_or_default();

    if (fallback)
    {
        // We have no reliable swapchain/output color-space information here.
        // Only classify the upscaled working image.
        if (state.currentFeature && state.currentFeature->IsHdr())
            return UiTargetMode::LinearHDR;

        return UiTargetMode::SDR;
    }

    // sRGB target encodes on write, colors need to be linear
    if (state.menuTargetSrgb)
        return UiTargetMode::LinearHDR;

    const auto& output = state.outputColorSpace;

    // If SetColorSpace1 has not provided a known/valid color space,
    // fall back conservatively.
    if (!output.valid)
        return UiTargetMode::SDR;

    switch (output.transfer)
    {
    case ColorTransfer::Linear:
        // scRGB: linear Rec.709 RGB.
        //
        // hdrOutputActive is intentionally NOT required here.
        // A scRGB swapchain is still linear even when the physical output
        // is currently SDR. hdrOutputActive only affects the desired
        // reference-white scaling in toneMapColor().
        if (output.model == ColorModel::RGB && output.primaries == ColorPrimaries::Rec709)
        {
            return UiTargetMode::ScRGB;
        }

        break;

    case ColorTransfer::PQ:
        // Direct PQ UI rendering currently assumes RGB PQ / Rec.2020.
        //
        // Do not treat YCbCr PQ as an RGB render target.
        if (output.model == ColorModel::RGB && output.primaries == ColorPrimaries::Rec2020)
        {
            return UiTargetMode::PQ;
        }

        break;

    case ColorTransfer::HLG:
        // Current HLG UI path assumes an RGB render target.
        //
        // DXGI HLG modes are commonly YCbCr, so reject unsupported
        // combinations rather than applying an RGB HLG transform blindly.
        if (output.model == ColorModel::RGB && output.primaries == ColorPrimaries::Rec2020)
        {
            return UiTargetMode::HLG;
        }

        break;

    case ColorTransfer::SRGB:
        return UiTargetMode::SDR;

    case ColorTransfer::Unknown:
    default:
        break;
    }

    // Unsupported model / primaries / transfer combination.
    return UiTargetMode::SDR;
}

static float srgbToLinear(float x)
{
    x = std::clamp(x, 0.0f, 1.0f);

    if (x <= 0.04045f)
        return x / 12.92f;

    return std::pow((x + 0.055f) / 1.055f, 2.4f);
}

static float linearToPQ(float nits)
{
    // SMPTE ST.2084
    constexpr float m1 = 2610.0f / 16384.0f;
    constexpr float m2 = 2523.0f / 32.0f;
    constexpr float c1 = 3424.0f / 4096.0f;
    constexpr float c2 = 2413.0f / 128.0f;
    constexpr float c3 = 2392.0f / 128.0f;

    const float y = std::clamp(nits / 10000.0f, 0.0f, 1.0f);
    const float ym1 = std::pow(y, m1);

    return std::pow((c1 + c2 * ym1) / (1.0f + c3 * ym1), m2);
}

static float linearToHLG(float x)
{
    // BT.2100 HLG OETF
    constexpr float a = 0.17883277f;
    constexpr float b = 0.28466892f;
    constexpr float c = 0.55991073f;

    x = std::max(x, 0.0f);

    if (x <= (1.0f / 12.0f))
        return std::sqrt(3.0f * x);

    return a * std::log(12.0f * x - b) + c;
}

static ImVec4 linear709To2020(float r, float g, float b)
{
    return ImVec4(0.6274040f * r + 0.3292820f * g + 0.0433136f * b, 0.0690970f * r + 0.9195400f * g + 0.0113612f * b,
                  0.0163916f * r + 0.0880132f * g + 0.8955950f * b, 0.0f);
}

static ImVec4 legacyHdrToneMap(const ImVec4& color)
{
    constexpr float exposure = 1.0f;
    constexpr float strength = 1.0f;

    const float peak = std::max(color.x, std::max(color.y, color.z));

    if (peak <= 0.0f)
        return color;

    const float exposedPeak = peak * exposure;
    const float mappedPeak = exposedPeak / (1.0f + exposedPeak);

    const float reinhardScale = mappedPeak / peak;
    const float scale = 1.0f + (reinhardScale - 1.0f) * strength;

    return ImVec4(color.x * scale, color.y * scale, color.z * scale, color.w);
}

static ImVec4 toneMapColor(const ImVec4& color);

// Status colors shared by the whole menu
static ImVec4 StatusOk() { return toneMapColor(ImVec4(0.35f, 0.85f, 0.45f, 1.f)); }
static ImVec4 StatusWarn() { return toneMapColor(ImVec4(1.f, 0.8f, 0.f, 1.f)); }
static ImVec4 StatusError() { return toneMapColor(ImVec4(1.f, 0.f, 0.f, 1.f)); }

static ImVec4 toneMapColor(const ImVec4& color)
{
    const auto mode = getUiTargetMode();

    switch (mode)
    {
    case UiTargetMode::SDR:
        return color;

    case UiTargetMode::LinearHDR:
        return ImVec4(srgbToLinear(color.x), srgbToLinear(color.y), srgbToLinear(color.z), color.w);

    case UiTargetMode::ScRGB:
    {
        constexpr float scRgbReferenceWhiteNits = 80.0f;
        constexpr float hdrUiWhiteNits = 203.0f;

        const float uiWhiteNits = State::Instance().hdrOutputActive ? hdrUiWhiteNits : scRgbReferenceWhiteNits;

        const float scale = uiWhiteNits / scRgbReferenceWhiteNits;

        return ImVec4(srgbToLinear(color.x) * scale, srgbToLinear(color.y) * scale, srgbToLinear(color.z) * scale,
                      color.w);
    }

    case UiTargetMode::PQ:
        // Direct ImGui rendering into a nonlinear PQ target.
        //
        // Proper PQ encoding of vertex colors produces incorrect results
        // with the standard ImGui alpha blend state because blending then
        // happens in PQ space.
        //
        // Keep the known-good legacy compression until PQ rendering is
        // moved to a linear intermediate/composite pass.
        return legacyHdrToneMap(color);

    case UiTargetMode::HLG:
        // Same fundamental nonlinear-blending problem as PQ.
        // Conservative compatibility behavior for now.
        return legacyHdrToneMap(color);

    default:
        return color;
    }
}

static void MenuHdrCheck(ImGuiIO io)
{
    if (!_hdrTonemapApplied)
    {
        ImGuiStyle& style = ImGui::GetStyle();
        const auto mode = getUiTargetMode();

        LOG_INFO("Output HDR: {}, UI Mode: {}", State::Instance().hdrOutputActive, magic_enum::enum_name(mode));

        CopyMemory(SdrColors, style.Colors, sizeof(style.Colors));

        // Apply tone mapping to the ImGui style
        for (int i = 0; i < ImGuiCol_COUNT; ++i)
        {
            ImVec4 color = style.Colors[i];
            style.Colors[i] = toneMapColor(color);
        }

        _hdrTonemapApplied = true;
    }
}

static float MenuResolutionScale(ImGuiIO io)
{
    if (Config::Instance()->MenuScale.has_value())
        return Config::Instance()->MenuScale.value();

    // Calculate menu scale according to display resolution
    float y = State::Instance().screenHeight;

    if (io.DisplaySize.y != 0)
        y = (float) io.DisplaySize.y;

    // 1000p is minimum for 1.0 menu ratio
    float result = (float) ((int) (y / 108.0f)) / 10.0f;

    result = std::round(result * 10.0f) / 10.0f;

    if (result < 0.5f)
        result = 0.5f;

    if (result > 2.0f)
        result = 2.0f;

    return result;
}

inline static std::string GetSourceString(UINT source)
{
    switch (source)
    {
    case 1:
        return "RTV";
    case 2:
        return "SRV";
    case 4:
        return "UAV";
    case 8:
        return "OM";
    case 16:
        return "Ups";
    case 32:
        return "SCR";
    case 64:
        return "SGR";
    case 128:
        return "OMUAV";
    default:
        return std::format("{}", source);
    }
}

inline static std::string GetDispatchString(UINT source)
{
    switch (source)
    {
    case 0:
        return "-";
    case 512:
        return "DI";
    case 1024:
        return "DII";
    case 256:
        return "Disp";
    default:
        return std::format("{}", source);
    }
}

void MenuCommon::ApplyThemeStyle()
{
    if (ImGui::GetCurrentContext() == nullptr)
        return;

    ImGuiStyle& style = ImGui::GetStyle();

    auto conf = Config::Instance();
    bool lightTheme = conf->LightTheme.value_or_default();

    style.WindowRounding = conf->MenuRounding.value_or_default();
    style.ChildRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.PopupRounding = 6.0f;
    style.ScrollbarRounding = 6.0f;
    style.GrabRounding = 4.0f;
    style.TabRounding = 4.0f;

    style.WindowBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;

    style.FrameBorderSize = lightTheme ? 1.0f : 0.0f;
    style.TabBorderSize = lightTheme ? 1.0f : 0.0f;

    style.ScrollbarSize = 10.0f;
    style.GrabMinSize = 10.0f;

    auto Clamp01 = [](float v) { return std::max(0.0f, std::min(v, 1.0f)); };

    auto Mix = [](const ImVec4& a, const ImVec4& b, float t, float alpha = 1.0f)
    { return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, alpha); };

    auto Luminance = [](const ImVec4& c) { return c.x * 0.2126f + c.y * 0.7152f + c.z * 0.0722f; };

    auto Saturate = [&](const ImVec4& color, float amount)
    {
        float lum = Luminance(color);

        return ImVec4(Clamp01(lum + (color.x - lum) * amount), Clamp01(lum + (color.y - lum) * amount),
                      Clamp01(lum + (color.z - lum) * amount), color.w);
    };

    ImVec4 accent = ImVec4(conf->MenuAccentColorR.value_or_default(), conf->MenuAccentColorG.value_or_default(),
                           conf->MenuAccentColorB.value_or_default(), 1.0f);

    ImVec4 bgAccent = ImVec4(conf->MenuBGColorR.value_or_default(), conf->MenuBGColorG.value_or_default(),
                             conf->MenuBGColorB.value_or_default(), 1.0f);

    float luminance = Luminance(accent);

    const ImVec4 bgDark = lightTheme ? ImVec4(0.80f, 0.82f, 0.86f, 1.00f) : ImVec4(0.09f, 0.09f, 0.09f, 1.00f);
    const ImVec4 bgMid = lightTheme ? ImVec4(0.89f, 0.91f, 0.95f, 1.00f) : ImVec4(0.11f, 0.11f, 0.11f, 1.00f);
    const ImVec4 bgLight = lightTheme ? ImVec4(0.96f, 0.97f, 0.99f, 1.00f) : ImVec4(0.14f, 0.14f, 0.14f, 1.00f);

    const ImVec4 textPrimary = lightTheme ? ImVec4(0.05f, 0.06f, 0.08f, 1.00f) : ImVec4(0.93f, 0.93f, 0.93f, 1.00f);
    const ImVec4 textDim = lightTheme ? ImVec4(0.22f, 0.25f, 0.31f, 1.00f) : ImVec4(0.58f, 0.58f, 0.58f, 1.00f);

    const ImVec4 borderCol = lightTheme ? ImVec4(0.35f, 0.40f, 0.50f, 1.00f) : ImVec4(0.25f, 0.25f, 0.25f, 1.00f);
    const ImVec4 dimBg = lightTheme ? ImVec4(0.30f, 0.33f, 0.38f, 0.20f) : ImVec4(0.09f, 0.09f, 0.09f, 0.20f);
    const ImVec4 modalDimBg = lightTheme ? ImVec4(0.22f, 0.24f, 0.28f, 0.55f) : ImVec4(0.04f, 0.04f, 0.04f, 0.55f);

    // MenuBGColor: only background/surface tint.
    auto BgTint = [&](const ImVec4& base, float strength = 1.0f, float alpha = 1.0f)
    {
        float t = lightTheme ? (0.180f * strength) : (0.120f * strength);
        return Mix(base, bgAccent, t, alpha);
    };

    // MenuAccentColor: all visible interactive accent colors.
    auto AccentSoft = [&](float alpha = 1.0f)
    { return lightTheme ? Mix(bgLight, accent, 0.14f, alpha) : Mix(bgDark, accent, 0.32f, alpha); };

    auto AccentMed = [&](float alpha = 1.0f)
    { return lightTheme ? Mix(bgLight, accent, 0.42f, alpha) : Mix(bgDark, accent, 0.55f, alpha); };

    auto AccentStrong = [&](float alpha = 1.0f) { return ImVec4(accent.x, accent.y, accent.z, alpha); };

    const ImVec4 bgTitle = AccentSoft();

    auto SurfaceHover = [&](float alpha = 1.0f)
    { return lightTheme ? Mix(bgLight, accent, 0.12f, alpha) : Mix(bgLight, accent, 0.18f, alpha); };

    auto SurfaceActive = [&](float alpha = 1.0f)
    { return lightTheme ? Mix(bgLight, accent, 0.20f, alpha) : Mix(bgLight, accent, 0.28f, alpha); };

    auto TitleActive = [&](float alpha = 1.0f)
    { return lightTheme ? Mix(bgTitle, accent, 0.18f, alpha) : Mix(bgTitle, accent, 0.16f, alpha); };

    auto PlotAccent = [&](float alpha = 1.0f)
    {
        if (lightTheme)
        {
            // Darken slightly for contrast on light bg — no channel floors
            return Mix(accent, ImVec4(0.00f, 0.00f, 0.00f, 1.00f), 0.20f, alpha);
        }

        // Brighten slightly for visibility on dark bg — no channel floors
        return Mix(accent, ImVec4(1.00f, 1.00f, 1.00f, 1.00f), 0.35f, alpha);
    };

    auto PlotAccentHovered = [&](float alpha = 1.0f)
    {
        if (lightTheme)
        {
            return Mix(PlotAccent(alpha), ImVec4(0.00f, 0.00f, 0.00f, 1.00f), 0.15f, alpha);
        }

        return Mix(PlotAccent(alpha), ImVec4(1.00f, 1.00f, 1.00f, 1.00f), 0.25f, alpha);
    };

    auto AccentReadable = [&](float alpha = 1.0f)
    {
        // Apply saturation boost and luminance correction only here,
        // so AccentStrong / AccentMed / AccentSoft stay true to the user's pick.
        ImVec4 a = Saturate(accent, lightTheme ? 1.35f : 1.25f);
        float lum = Luminance(a);

        if (lightTheme && lum > 0.72f)
            a = Mix(a, ImVec4(0.0f, 0.0f, 0.0f, 1.0f), 0.35f, 1.0f);

        if (!lightTheme && lum < 0.25f)
            a = Mix(a, ImVec4(1.0f, 1.0f, 1.0f, 1.0f), 0.30f, 1.0f);

        return ImVec4(a.x, a.y, a.z, alpha);
    };

    ImVec4* c = ImGui::GetStyle().Colors;

    float minAlpha = Config::Instance()->MenuBGColorA.value_or_default() >= 0.5f
                         ? Config::Instance()->MenuBGColorA.value_or_default()
                         : 0.5f;

    c[ImGuiCol_Text] = textPrimary;
    c[ImGuiCol_TextDisabled] = textDim;
    c[ImGuiCol_TextLink] = AccentReadable();

    // MenuBGColor only.
    c[ImGuiCol_WindowBg] = BgTint(bgDark, 1.00f, Config::Instance()->MenuBGColorA.value_or_default());
    c[ImGuiCol_ChildBg] = BgTint(bgMid, 1.10f, minAlpha + 0.1f);
    c[ImGuiCol_PopupBg] =
        lightTheme ? BgTint(bgLight, 0.90f) : BgTint(ImVec4(0.09f, 0.09f, 0.09f, 0.97f), 0.90f, 0.97f);
    c[ImGuiCol_MenuBarBg] = BgTint(bgDark, 0.85f);
    c[ImGuiCol_DockingEmptyBg] = BgTint(bgDark, 0.75f);

    c[ImGuiCol_Border] = borderCol;
    c[ImGuiCol_BorderShadow] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);

    // Neutral background, not MenuBGColor.
    c[ImGuiCol_FrameBg] = BgTint(bgLight, 0.50f, minAlpha + 0.15f);
    c[ImGuiCol_FrameBgHovered] = SurfaceHover();
    c[ImGuiCol_FrameBgActive] = SurfaceActive();

    c[ImGuiCol_TitleBg] = BgTint(bgTitle, 0.40f);
    c[ImGuiCol_TitleBgActive] = TitleActive();
    c[ImGuiCol_TitleBgCollapsed] = ImVec4(bgTitle.x, bgTitle.y, bgTitle.z, 0.75f);

    c[ImGuiCol_ScrollbarBg] = BgTint(bgDark, 0.60f, minAlpha + 0.2f);
    c[ImGuiCol_ScrollbarGrab] = AccentSoft();
    c[ImGuiCol_ScrollbarGrabHovered] = AccentMed();
    c[ImGuiCol_ScrollbarGrabActive] = AccentStrong();

    c[ImGuiCol_CheckMark] = AccentReadable();
    c[ImGuiCol_SliderGrab] = AccentMed();
    c[ImGuiCol_SliderGrabActive] = AccentReadable();
    c[ImGuiCol_InputTextCursor] = AccentReadable();

    c[ImGuiCol_Button] = AccentSoft();
    c[ImGuiCol_ButtonHovered] = AccentMed();
    c[ImGuiCol_ButtonActive] = AccentStrong();

    c[ImGuiCol_Header] = AccentSoft(0.90f);
    c[ImGuiCol_HeaderHovered] = AccentMed(0.95f);
    c[ImGuiCol_HeaderActive] = AccentStrong();

    c[ImGuiCol_Separator] = borderCol;
    c[ImGuiCol_SeparatorHovered] = AccentMed(0.85f);
    c[ImGuiCol_SeparatorActive] = AccentStrong();

    c[ImGuiCol_ResizeGrip] = AccentSoft(0.30f);
    c[ImGuiCol_ResizeGripHovered] = AccentStrong(0.70f);
    c[ImGuiCol_ResizeGripActive] = AccentStrong(0.95f);

    // Unselected tabs stay neutral so the selected one reads as the accent.
    c[ImGuiCol_Tab] = BgTint(bgLight);
    c[ImGuiCol_TabHovered] = AccentSoft();
    c[ImGuiCol_TabSelected] = AccentMed();
    c[ImGuiCol_TabSelectedOverline] = AccentStrong();
    c[ImGuiCol_TabDimmed] = BgTint(bgDark, 0.60f);
    c[ImGuiCol_TabDimmedSelected] = AccentSoft(0.75f);
    c[ImGuiCol_TabDimmedSelectedOverline] = borderCol;

    c[ImGuiCol_DockingPreview] = AccentStrong(0.70f);

    c[ImGuiCol_PlotLines] = PlotAccent();
    c[ImGuiCol_PlotLinesHovered] = PlotAccentHovered();
    c[ImGuiCol_PlotHistogram] = PlotAccent(0.85f);
    c[ImGuiCol_PlotHistogramHovered] = PlotAccentHovered();

    c[ImGuiCol_TableHeaderBg] = BgTint(bgMid, 0.80f, minAlpha + 0.25f);
    c[ImGuiCol_TableBorderStrong] = borderCol;
    c[ImGuiCol_TableBorderLight] = lightTheme ? ImVec4(0.68f, 0.72f, 0.80f, 1.00f) : AccentSoft();
    c[ImGuiCol_TableRowBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.0f);
    c[ImGuiCol_TableRowBgAlt] = lightTheme ? ImVec4(0.00f, 0.00f, 0.00f, 0.045f) : ImVec4(1.00f, 1.00f, 1.00f, 0.03f);

    c[ImGuiCol_TreeLines] = borderCol;
    c[ImGuiCol_TextSelectedBg] = AccentMed(0.38f);
    c[ImGuiCol_DragDropTarget] = AccentStrong(0.90f);
    c[ImGuiCol_NavCursor] = AccentReadable();
    c[ImGuiCol_NavWindowingHighlight] = AccentStrong(0.70f);
    c[ImGuiCol_NavWindowingDimBg] = dimBg;
    c[ImGuiCol_ModalWindowDimBg] = modalDimBg;

    _hdrTonemapApplied = false;
    MenuHdrCheck(ImGui::GetIO());
}

static double lastTime = 0.0;
static double lastFrameTime = 0.0;
static UINT64 uwpTargetFrame = 0;

void MenuCommon::Present()
{
    _frameCount++;

    auto now = Util::MillisecondsNow();

    if (lastTime > 0.0)
        lastFrameTime = now - lastTime;

    lastTime = now;

    // A game that presents for a while without ever handing Opti an upscaler (DLSS, FSR or XeSS) runs
    // its own path, or a native one straight to the driver: nothing to upscale and no Neural Rendering.
    // Said once, so a report shows it without guessing from what is missing.
    static double firstPresent = 0.0;
    static bool sawUpscaler = false, warned = false;
    if (firstPresent == 0.0)
        firstPresent = now;
    if (State::Instance().currentFeature != nullptr)
        sawUpscaler = true;
    else if (!sawUpscaler && !warned && now - firstPresent > 30000.0)
    {
        warned = true;
        LOG_WARN("No upscaler has reached OptiScaler after 30 s of presented frames ({} frames). The game is not "
                 "using DLSS, FSR or XeSS through Opti: pick one of them in the game's settings (a restart may be "
                 "needed); a game whose own FSR goes straight to the driver is not seen. Neural Rendering needs it.",
                 _frameCount);
    }

    if (_handle != nullptr)
        UpdateManualInput(_handle);
}

// A whole 500 ms window: OpenFG 3X+ presents in bursts
static PresentRateMeter fgOutputPresentRate { 500.0 };

// Streamline can present real and generated frames from different threads.
// Measure the actual output-present cadence, not the number of presents
// observed between two (independently paced) menu frames.
void MenuCommon::FGOutputPresent() { fgOutputPresentRate.Present(Util::MillisecondsNow()); }

void MenuCommon::FGOutputPresents(bool presents) { fgOutputPresentRate.SetEnabled(presents); }

struct VersionCheckStatus
{
    bool completed = false;
    bool updateAvailable = false;
    std::string latestTag;
    std::string latestUrl;
    std::string error;
};

struct MenuCommon::RenderMenuContext
{
    State& state;
    decltype(Config::Instance()) config;
    ImGuiIO& io;
    IFeature* currentFeature = nullptr;

    double now = 0.0;
    double frameTime = 0.0;
    double frameRate = 0.0;
    // Current Vulkan FG output rate, kept separate from the long-term history.
    double fgOutputFrameTimeMs = 0.0;
    // The game's own frame time with an FG input, 0 when it isn't measured
    double baseFrameTimeMs = 0.0;
    float menuResScale = 1.0f;
    float fpsScale = 1.0f;
    float averageFrameTime = 0.0f;
    float averageUpscalerFT = 0.0f;
    float averageNeuralFT = 0.0f;

    bool frameTimesCalculated = false;
    bool newFrame = false;

    VersionCheckStatus versionStatus;
    std::string currentVersionText;

    // Cached when the menu is visible and shared by RenderMainMenuWindow section helpers.
    std::unique_ptr<std::decay_t<decltype(IdentifyGpu::getPrimaryGpu())>> primaryGpu;
};

static std::string splashMessage;

static Benchmark::Run bench;
static bool BenchmarkShown(double now, bool menuVisible)
{
    return bench.phase == Benchmark::Phase::Running ||
           (bench.phase != Benchmark::Phase::Idle && (menuVisible || now - bench.start < Benchmark::ShownMs));
}

void MenuCommon::UpdateRenderTiming(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& now = ctx.now;
    auto& frameTime = ctx.frameTime;
    auto& frameRate = ctx.frameRate;

    if (config->OverlayMenu.value_or_default())
    {
        _frameCount++;

        // FPS & frame time calculation
        if (lastTime > 0.0)
        {
            frameTime = now - lastTime;
            frameRate = 1000.0 / frameTime;
        }

        lastTime = now;

        if (_handle != nullptr)
            UpdateManualInput(_handle);
    }
    else
    {
        if (state.activeFgInput == FGInput::NoFG || state.activeFgOutput == FGOutput::NoFG)
            MenuCommon::Present();

        frameTime = lastFrameTime;
        frameRate = 1000.0 / frameTime;
    }

    ctx.fgOutputFrameTimeMs = fgOutputPresentRate.FrameTime(now);

    state.gameFrameRate.SetEnabled(state.activeFgInput != FGInput::NoFG && state.activeFgInput != FGInput::ForceXeLL);
    ctx.baseFrameTimeMs = state.gameFrameRate.FrameTime(now);
    if (ctx.fgOutputFrameTimeMs > 0.0)
    {
        frameTime = ctx.fgOutputFrameTimeMs;
        frameRate = 1000.0 / frameTime;
    }

    state.frameTimes.pop_front();
    state.frameTimes.push_back(frameTime);
}

void MenuCommon::UpdateMenuInputMode(RenderMenuContext& ctx)
{
    auto& io = ctx.io;

    // Moved here to prevent gamepad key replay
    if (_isVisible)
    {
        if (hasGamepad)
            io.BackendFlags |= ImGuiBackendFlags_HasGamepad;

        io.ConfigFlags =
            ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_DockingEnable;
    }
    else
    {
        capturingKey = false;
        hasGamepad = (io.BackendFlags & ImGuiBackendFlags_HasGamepad) != 0;
        io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
        io.ConfigFlags = ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoMouseCursorChange | ImGuiConfigFlags_NoKeyboard |
                          ImGuiConfigFlags_DockingEnable;
    }
}

// XeFG on the Vulkan or OpenGL final image, in a D3D12 child window: the FG key and the menu section that switch it.
// Both keep XeFG running on its guides with NR off.
static bool ChildWindowFinalImageFG(State& state, Config* config)
{
    return (state.swapchainApi == API::Vulkan || state.swapchainApi == API::OpenGL) &&
           config->DlssNrPresent.value_or_default() && DlssNr::Backend::PresentRuntimeSupported() &&
           state.activeFgInput == FGInput::Upscaler && state.activeFgOutput == FGOutput::XeFG;
}

void MenuCommon::HandleMenuShortcuts(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& io = ctx.io;

    // Handle Inputs
    {
        if (inputFG)
        {
            inputFG = false;

            // DLSSG via Nvngx - activeFgOutput is NoFG, game's DLSSG is controlled by Override DLSSG Ratio.
            // Same for the game's DLSS-FG on NeuralHub, where our DLSSG output is blocked.
            if (state.activeFgInput == FGInput::NvngxFG || state.GameDlssgBlocksOwnFG())
            {
                if (state.dlssgMfgMax.has_value() && state.dlssgMfgMax.value() >= 1)
                {
                    auto& ratio = config->FGDLSSGOverrideInterpolationCount;
                    if (ratio.has_value() && ratio.value() == 0)
                    {
                        // Off by the override, go back to what it was
                        if (fgHotkeySavedOverride > 0)
                            ratio = fgHotkeySavedOverride;
                        else
                            ratio.reset();
                        LOG_DEBUG("FG toggle key pressed, DLSSG ratio override back to {}",
                                  ratio.has_value() ? std::to_string(ratio.value()) : std::string("Default"));
                    }
                    else
                    {
                        fgHotkeySavedOverride = ratio.has_value() ? ratio.value() : -1;
                        ratio = 0;
                        LOG_DEBUG("FG toggle key pressed, turning DLSSG off with the ratio override");
                    }
                    StreamlineHooks::updateDlssgOptions();
                }
                else
                {
                    LOG_DEBUG("FG toggle key pressed, DLSSG ratio override isn't available yet");
                }
            }

            else if (state.activeFgInput != FGInput::NoFG && state.activeFgOutput != FGOutput::NoFG &&
                     (state.FGSwapchainExists() || state.activeFgInput == FGInput::NvngxFG ||
                      ChildWindowFinalImageFG(state, config)))
            {
                if (state.openFgActive && state.activeFgOutput == FGOutput::FSRFG)
                {
                    config->OpenFGEnabled = !config->OpenFGEnabled.value_or_default();
                    LOG_DEBUG("FG toggle key pressed, setting OpenFGEnabled to {}", config->OpenFGEnabled.value());
                }
                else if (fgHotkeyLeftDefault)
                {
                    // Second press goes back to following the game
                    fgHotkeyLeftDefault = false;
                    config->FGEnabled = std::optional<bool> {};
                    LOG_DEBUG("FG toggle key pressed, following the game again");
                }
                else if (config->FGFollowsGame())
                {
                    // Volatile so the ini keeps auto
                    fgHotkeyLeftDefault = true;
                    config->FGEnabled.set_volatile_value(!config->IsFGEnabled());
                    LOG_DEBUG("FG toggle key pressed, overriding the game with {}", config->FGEnabled.value());
                }
                else
                {
                    config->FGEnabled = !config->IsFGEnabled();
                    LOG_DEBUG("FG toggle key pressed, setting FGEnabled to {}", config->FGEnabled.value());
                }

                if (config->IsFGEnabled())
                    state.fgChanged = true;
            }
        }

        if (inputFps)
        {
            inputFps = false;
            config->ShowFps = !config->ShowFps.value_or_default();
        }

        if (inputDlssNr)
        {
            inputDlssNr = false;
            config->DlssNrEnabled = !config->DlssNrEnabled.value_or_default();
            LOG_DEBUG("Neural Rendering toggle key pressed, setting DlssNrEnabled to {}",
                      config->DlssNrEnabled.value_or_default());

            if (config->NrToggleNotice.value_or_default())
            {
                ImGuiToast toast { ImGuiToastType::Info, 2000 };
                toast.setTitle("DLSS Neural Rendering");
                toast.setContent(config->DlssNrEnabled.value_or_default() ? "On" : "Off");
                ImGui::InsertNotification(toast);
            }
        }

        // The stall watch switched NR off: say so once, since the menu may be closed.
        static std::string shownStandDown;
        if (auto note = DlssNr::AmdBridge::StandDownNote(); note != shownStandDown)
        {
            if (!note.empty())
            {
                ImGuiToast toast { ImGuiToastType::Warning, 8000 };
                toast.setTitle("DLSS Neural Rendering turned off");
                toast.setContent("%s", MenuLocale::Status(note).c_str());
                ImGui::InsertNotification(toast);
            }
            shownStandDown = std::move(note);
        }

        // NR switched on in a game it can only start with: every time, since nothing changes on the screen.
        static bool shownRestart = false;
        const std::string restart = DlssNr::AmdBridge::RestartNote();
        if (!restart.empty() && !shownRestart)
        {
            ImGuiToast toast { ImGuiToastType::Warning, 15000 };
            toast.setTitle("Restart the game to use NR");
            toast.setContent("%s", MenuLocale::Status(restart).c_str());
            ImGui::InsertNotification(toast);
        }
        shownRestart = !restart.empty();

        if (inputFpsCycle && config->ShowFps.value_or_default())
            config->FpsOverlayType = (FpsOverlay) ((config->FpsOverlayType.value_or_default() + 1) % FpsOverlay_COUNT);

        if (inputMenu)
        {
            inputMenu = false;
            _isVisible = !_isVisible;

            LOG_INFO("Menu key pressed, {0}", _isVisible ? "opening ImGui" : "closing ImGui");

            if (_isVisible)
            {
                io.ClearEventsQueue();
                io.ClearInputKeys();
                io.ClearInputMouse();

                OptiInput::ResetMenuInputTransientState();

                ApplyThemeStyle();

                refreshRate = Util::GetActiveRefreshRate(_handle);

                auto optiPath = std::filesystem::path(Config::Instance()->MainDllPath.value());
                state.artursFgFileAvailable = enablerExists.Get(optiPath / L"dlss-enabler-headless.dll");
                state.nukemsFgFileAvailable = nukemsExists.Get(optiPath / L"dlssg_to_fsr3_amd_is_better.dll");

                if (State::Instance().currentFeature != nullptr)
                {
                    auto upscalerType = State::Instance().currentFeature->GetUpscalerType();

                    if (upscalerType == Upscaler::DLSSD)
                        comboPreset = config->DLSSDRenderPresetForAll.value_or_default();
                    else if (upscalerType == Upscaler::DLSS || upscalerType == Upscaler::DLSS_on12)
                        comboPreset = config->RenderPresetForAll.value_or_default();
                }
            }
            else
            {
                ImGui::CloseCurrentPopup();

                _showMipmapCalcWindow = false;
                _showHudlessWindow = false;
            }

            io.MouseDrawCursor = _isVisible;
            io.WantCaptureKeyboard = _isVisible;
            io.WantCaptureMouse = _isVisible;
        }

        inputFpsCycle = false;
    }
}

void MenuCommon::UpdateVersionAndStartupNotifications(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& now = ctx.now;
    auto& versionStatus = ctx.versionStatus;

    constexpr double splashTime = 7000.0;
    constexpr int updateNoticeTime = 10000;

    // Version check state is copied while locked, then consumed by the UI render pass.
    {
        std::scoped_lock lock(state.versionCheckMutex);
        versionStatus.completed = state.versionCheckCompleted;
        versionStatus.updateAvailable = state.updateAvailable;
        versionStatus.latestTag = state.latestVersionTag;
        versionStatus.latestUrl = state.latestVersionUrl;
        versionStatus.error = state.versionCheckError;
    }

    ctx.currentVersionText = VersionCheck::CurrentVersionString();

    if (versionStatus.completed && versionStatus.updateAvailable && !versionStatus.latestTag.empty())
    {
        if (updateNoticeTag != versionStatus.latestTag)
        {
            updateNoticeTag = versionStatus.latestTag;
            updateNoticeUrl = versionStatus.latestUrl;
            const auto notice = [&]()
            {
                ImGuiToast updateNotification { ImGuiToastType::Error, updateNoticeTime };
                updateNotification.setTitle("OptiScaler Update available");
                updateNotification.setContent("Press %s for more info",
                                              ShortcutName(config->ShortcutKey.value_or_default()).c_str());
                ImGui::InsertNotification(updateNotification);
                return true;
            };
            static auto res = notice();
        }
    }

    // One-shot startup warning notifications.
    if (!state.postDone)
    {
        if (state.postCodes & PostCode::SlPluginsAlreadyInMemory)
        {
            auto filename = Util::DllPath().filename().string();
            to_lower_in_place(filename);

            ImGuiToast notification { ImGuiToastType::Warning, 10000 };
            notification.setTitle("Late Streamline hook detected");
            notification.setContent(
                "Consider renaming OptiScaler from %s to other supported name.\nYou may experience issues otherwise.",
                filename.c_str());
            ImGui::InsertNotification(notification);
        }

        if (state.postCodes & PostCode::TryingFsr4Fp8OnUnsupported)
        {
            ImGuiToast notification { ImGuiToastType::Warning, 10000 };
            notification.setTitle("Silly goose detected");
            notification.setContent("FSR 4 FP8 only works on AMD");
            ImGui::InsertNotification(notification);
        }

        state.postDone = true;
    }

    static bool macTypeNoticeShown = false;
    if (!macTypeNoticeShown && LibraryLoadHooks::macTypeRejections.load(std::memory_order_relaxed) >= 20)
    {
        macTypeNoticeShown = true;

        ImGuiToast notification { ImGuiToastType::Warning, 20000 };
        notification.setTitle("MacType detected");
        notification.setContent("MacType is known to cause performance issues,\n"
                                "especially with high polling rate mice.\n"
                                "Please disable it while playing.");
        ImGui::InsertNotification(notification);
    }

    // Initialize splash timing and select the splash text once per process.
    if (splashLimit < 1.0f)
    {
        splashStart = now + 100.0;
        splashLimit = splashStart + splashTime;

        std::srand(static_cast<unsigned>(std::time(nullptr)));
        splashMessage = splashText[std::rand() % splashText.size()];
    }
}

// The "NR ON" badge shows only while the model has run in the last second, so it goes when NR is switched off
// or stops, and the setting takes effect the next frame.
static bool NrBadgeShown()
{
    auto* config = Config::Instance();
    return config->DlssNrBadge.value_or_default() && config->DlssNrEnabled.value_or_default() &&
           DlssNr::AmdBridge::NeuralMsLast() > 0.f;
}

// The AMD runtimes' divider: the overlay draws its line. The NVIDIA pass draws its own comparison, so only the labels
// are left to draw there.
static bool NrDividerShown()
{
    auto* config = Config::Instance();
    return config->DlssNrCompare.value_or_default() == 2 && config->DlssNrEnabled.value_or_default() &&
           DlssNr::AmdBridge::NeuralMsLast() > 0.f;
}

static bool NrCompareTagsShown()
{
    auto* config = Config::Instance();
    return config->DlssNrCompareTags.value_or_default() &&
           (NrDividerShown() || (config->DlssNrCompare.value_or_default() != 0 &&
                                (DlssNr::IsRunning() || DlssNr::IsRunningVk())));
}

void MenuCommon::BeginMenuFrameIfNeeded(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& io = ctx.io;
    auto& now = ctx.now;
    auto& newFrame = ctx.newFrame;

    // New frame check
    // The lamp is drawn while the menu is closed, which is the whole point of it. Tied to its own
    // setting and nothing else: an overlay that appears because a scan is running, rather than
    // because someone asked for it, is an overlay nobody asked for.
    const bool scanIndicator = config->DlssNrScanMeter.value_or_default() &&
                               DlssNr::ExposureScan::Where() != DlssNr::ExposureScan::Verdict::Off;

    if ((!config->DisableSplash.value_or_default() && now > splashStart && now < splashLimit) ||
        config->ShowFps.value_or_default() || _isVisible || ImGui::notifications.size() > 0 || scanIndicator ||
        NrBadgeShown() || BenchmarkShown(now, _isVisible) || NrDividerShown() || NrCompareTagsShown())
    {
        if (!_isUWP)
        {
            ImGui_ImplWin32_NewFrame();
        }
        else
        {
            ImVec2 displaySize { state.screenWidth, state.screenHeight };
            ImGui_ImplUwp_NewFrame(displaySize);
        }

        OptiInput::FeedImGui(_isVisible);

        MenuHdrCheck(io);
        MenuLocale::ApplyPending(io.Fonts);
        UpdateOverlayFont();
        ImGui::NewFrame();

        newFrame = true;
    }
}

void MenuCommon::RenderSplashWindow(RenderMenuContext& ctx)
{
    auto config = ctx.config;
    auto& io = ctx.io;
    auto& now = ctx.now;

    constexpr double fadeTime = 1000.0;

    // Splash screen
    if (!config->DisableSplash.value_or_default())
    {
        if (now > splashStart && now < splashLimit)
        {

            ImGui::SetNextWindowSize({ 0.0f, 0.0f });
            ImGui::SetNextWindowBgAlpha(config->FpsOverlayAlpha.value_or_default());
            ImGui::SetNextWindowPos(splashPosition, ImGuiCond_Always);

            float windowAlpha = 1.0f;
            if (auto diff = now - splashStart; diff < fadeTime)
                windowAlpha = static_cast<float>(diff / fadeTime);
            else if (auto diff = splashLimit - now; diff < fadeTime)
                windowAlpha = static_cast<float>(diff / fadeTime);

            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, windowAlpha);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 8));
            ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0));

            if (!config->OverlaysUseTheme.value_or_default())
            {
                ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Text, toneMapColor(ImVec4(1.0f, 1.0f, 1.0f, 1.0f)));
            }

            if (ImGui::Begin("Splash", nullptr,
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDecoration |
                                 ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing |
                                 ImGuiWindowFlags_NoNav))
            {
                float splashScale = 1.0f;
                float baseScaleHeight = 720.0f;

                if (io.DisplaySize.y > baseScaleHeight)
                    splashScale = io.DisplaySize.y / baseScaleHeight;

                if (config->UseHQFont.value_or_default())
                    ImGui::PushFontSize(std::round(splashScale * fontSize));
                else
                    ImGui::SetWindowFontScale(splashScale);

                ImGui::Text("OptiScaler - %s for menu", ShortcutName(config->ShortcutKey.value_or_default()).c_str());
                ImGui::TextColored(toneMapColor(ImVec4(1.0f, 1.0f, 1.0f, 0.7f)), splashMessage.c_str());

                splashSize = ImGui::GetWindowSize();

                if (config->UseHQFont.value_or_default())
                    ImGui::PopFontSize();

                ImGui::End();

                splashPosition.x = 0.0f; // io.DisplaySize.x - splashWinSize.x;
                splashPosition.y = io.DisplaySize.y - splashSize.y;
            }

            if (!config->OverlaysUseTheme.value_or_default())
                ImGui::PopStyleColor(4);
            else
                ImGui::PopStyleColor(2);

            ImGui::PopStyleVar(2);
        }
    }
}

void MenuCommon::RenderNotifications(RenderMenuContext& ctx)
{
    auto config = ctx.config;
    auto& io = ctx.io;

    // Notifications
    const UiTargetMode uiTargetMode = getUiTargetMode();
    const bool tonemapRequired = uiTargetMode != UiTargetMode::SDR;

    float screenHeight = State::Instance().screenHeight;
    if (io.DisplaySize.y != 0)
        screenHeight = io.DisplaySize.y;

    // Map resolution height to scale, 0.5 for 480p, 2.0 for 1440p
    constexpr float slope = (2.0f - 0.5f) / (1440.f - 480.f);
    float notificationScale = 0.5f + slope * (screenHeight - 480.f);
    notificationScale = std::clamp(notificationScale, 0.5f, 2.0f);

    if (config->UseHQFont.value_or_default())
        ImGui::PushFontSize(std::round(notificationScale * fontSize));

    // No fallback font, SetWindowFontScale needs to be called after Begin()

    ImGui::RenderNotifications(ImGuiToastPos::TopCenter, notificationScale, tonemapRequired);

    if (config->UseHQFont.value_or_default())
        ImGui::PopFontSize();
}

void MenuCommon::UpdateFrameTimeAverages(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& frameTime = ctx.frameTime;
    auto& frameRate = ctx.frameRate;
    auto& frameTimesCalculated = ctx.frameTimesCalculated;
    auto& menuResScale = ctx.menuResScale;
    auto& fpsScale = ctx.fpsScale;
    auto& averageFrameTime = ctx.averageFrameTime;
    auto& averageUpscalerFT = ctx.averageUpscalerFT;
    auto& averageNeuralFT = ctx.averageNeuralFT;

    // FPS Overlay font
    fpsScale = config->FpsScale.value_or(menuResScale);

    // Update frame time & upscaler time averages
    averageFrameTime = 0.0f;
    averageUpscalerFT = 0.0f;

    if (config->ShowFps.value_or_default() || _isVisible || bench.phase == Benchmark::Phase::Running)
    {
        float frameCnt = 0;
        frameTime = 0;
        for (size_t i = 299; i > 199; i--)
        {
            if (state.frameTimes[i] > 0.0)
            {
                frameTime += state.frameTimes[i];
                frameCnt++;
            }
        }

        frameTime /= frameCnt;
        frameRate = 1000.0 / frameTime;
        frameTimesCalculated = true;

        // Vulkan FG output timing is already averaged across the last 500 ms.
        // Use it directly for the current FPS readout; preserve the shared
        // history for the separately labelled average and frame-time graph.
        if (ctx.fgOutputFrameTimeMs > 0.0)
        {
            frameTime = ctx.fgOutputFrameTimeMs;
            frameRate = 1000.0 / frameTime;
        }

        float lastFT = static_cast<float>(state.frameTimes.empty() ? 0.0f : state.frameTimes.back());
        float lastUT = static_cast<float>(state.upscaleTimes.empty() ? 0.0f : state.upscaleTimes.back());

        auto push = [](double ms)
        {
            gFrameTimes.Push(static_cast<float>(ms));
            if (bench.phase == Benchmark::Phase::Running)
                bench.shown.Add(ms);
        };
        if (!fgOutputPresentRate.TakeIntervals(push))
            push(lastFT);

        gUpscalerTimes.Push(lastUT);
        gNeuralTimes.Push(DlssNr::AmdBridge::NeuralMsLast());

        averageFrameTime = gFrameTimes.Average();
        averageUpscalerFT = gUpscalerTimes.Average();
        averageNeuralFT = gNeuralTimes.Average();
    }
}

// Labels for the comparison views.
//
// Drawn straight onto the foreground draw list, not as ImGui windows -- the last attempt made them
// draggable windows and the clamping fought the split. Here each label is clipped to its own side of
// the comparison, so in the wipe the moving split reveals and hides it exactly as it does the
// pictures, and there is nothing to drag. Both wipe labels sit in the same top-left corner, each
// clipped to its side, so whichever picture currently owns that corner is the one whose label shows.
void MenuCommon::RenderNrCompareTags()
{
    auto* config = Config::Instance();

    const uint32_t mode = config->DlssNrCompare.value_or_default();
    const bool line = NrDividerShown();
    const bool tags = NrCompareTagsShown();

    if (!line && !tags)
        return;

    const ImVec2 screen = ImGui::GetIO().DisplaySize;

    if (screen.x < 1.0f || screen.y < 1.0f)
        return;

    const bool swap = config->DlssNrCompareSwap.value_or_default();
    const float split = mode == 1 ? 0.5f : std::clamp(config->DlssNrCompareSplit.value_or_default(), 0.0f, 1.0f);
    const float splitX = std::round(split * screen.x);

    if (line)
    {
        // With the menu open the line follows the mouse, unless a window is under it.
        static bool dragging = false;
        const auto& io = ImGui::GetIO();
        const bool over = _isVisible && !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow) &&
                          std::abs(io.MousePos.x - splitX) < std::max(8.0f, screen.y / 100.0f);

        if (over && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
            dragging = true;
        else if (!_isVisible || !ImGui::IsMouseDown(ImGuiMouseButton_Left))
            dragging = false;

        if (dragging)
            config->DlssNrCompareSplit = std::clamp(io.MousePos.x / screen.x, 0.0f, 1.0f);
        if (over || dragging)
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);

        const float half = std::max(1.0f, std::round(screen.y / 1080.0f));
        ImDrawList* dl = ImGui::GetBackgroundDrawList(); // under the menu
        dl->AddRectFilled({ splitX - 2 * half, 0.0f }, { splitX + 2 * half, screen.y }, IM_COL32(0, 0, 0, 110));
        dl->AddRectFilled({ splitX - half, 0.0f }, { splitX + half, screen.y },
                          ImGui::ColorConvertFloat4ToU32(toneMapColor(ImVec4(1.0f, 1.0f, 1.0f, 0.85f))));
    }

    if (!tags)
        return;

    const float scale = std::clamp(config->DlssNrTagScale.value_or_default(), 0.5f, 5.0f);

    // The left side is the untouched frame unless swapped -- matching the shader's
    // showOriginal = (uv.x < split) != swap.
    const char* leftText = swap ? "DLSS NR : ON" : "DLSS NR : OFF";
    const char* rightText = swap ? "DLSS NR : OFF" : "DLSS NR : ON";

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float fontSize = ImGui::GetFontSize() * scale;
    const float margin = 10.0f * scale;

    // Both labels flank the divider along the top: the left picture's label is right-aligned just
    // left of the split, the right picture's is left-aligned just right of it. Each is clipped to its
    // own side, so in the wipe the split reveals and hides them along with the images.
    auto drawTag = [&](const char* text, float x, ImVec2 clipMin, ImVec2 clipMax)
    {
        const ImVec2 size = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text);

        // Never let a label run off the visible frame as it grows.
        x = std::min(std::max(x, 0.0f), screen.x - size.x);
        float y = std::min(margin, screen.y - size.y - margin);
        y = std::max(y, 0.0f);

        dl->PushClipRect(clipMin, clipMax, true);
        dl->AddText(font, fontSize, ImVec2(x + 2.0f, y + 2.0f), IM_COL32(0, 0, 0, 210), text);
        dl->AddText(font, fontSize, ImVec2(x, y),
                    ImGui::ColorConvertFloat4ToU32(toneMapColor(ImVec4(1.0f, 1.0f, 1.0f, 1.0f))), text);
        dl->PopClipRect();
    };

    const ImVec2 leftSize = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, leftText);

    // Left picture's label: right edge a margin in from the split. Right picture's: left edge a margin
    // out from the split.
    drawTag(leftText, splitX - margin - leftSize.x, ImVec2(0.0f, 0.0f), ImVec2(splitX, screen.y));
    drawTag(rightText, splitX + margin, ImVec2(splitX, 0.0f), ImVec2(screen.x, screen.y));
}

// The badge's pixels live in a rectangle of the font atlas, which every backend (DX9, DX11, DX12, Vulkan,
// OpenGL) already uploads, so it needs no texture of its own. The rectangle is added again whenever the
// current atlas no longer has it.
void MenuCommon::RenderNrBadge()
{
    if (!NrBadgeShown())
        return;

    const ImVec2 screen = ImGui::GetIO().DisplaySize;

    if (screen.x < 1.0f || screen.y < 1.0f)
        return;

    static ImFontAtlas* owner = nullptr;
    static ImFontAtlasRectId id = ImFontAtlasRectId_Invalid;
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    ImFontAtlasRect r;

    if (owner != atlas || !atlas->GetCustomRect(id, &r))
    {
        if (atlas->TexData == nullptr || atlas->TexData->Format != ImTextureFormat_RGBA32)
            return;

        id = atlas->AddCustomRect(NrOnBadgeWidth, NrOnBadgeHeight, &r);

        if (id == ImFontAtlasRectId_Invalid)
            return;

        owner = atlas;
        atlas->TexPixelsUseColors = true;

        int x = 0, y = 0;

        for (size_t i = 0; i + 1 < IM_ARRAYSIZE(NrOnBadgeRuns); i += 2)
        {
            for (unsigned int n = NrOnBadgeRuns[i]; n > 0; n--)
            {
                *(ImU32*) atlas->TexData->GetPixelsAt(r.x + x, r.y + y) = NrOnBadgeRuns[i + 1];

                if (++x == NrOnBadgeWidth)
                {
                    x = 0;
                    y++;
                }
            }
        }
    }

    auto* config = Config::Instance();
    const float scale = std::clamp(config->DlssNrBadgeScale.value_or_default(), 0.5f, 3.0f);
    const float h = screen.y * 0.04f * scale;
    const float w = h * NrOnBadgeWidth / NrOnBadgeHeight;
    const float margin = screen.y * 0.02f;
    const uint32_t corner = config->DlssNrBadgeCorner.value_or_default();
    const float x = (corner & 1) ? screen.x - margin - w : margin;
    const float y = (corner & 2) ? screen.y - margin - h : margin;

    ImGui::GetForegroundDrawList()->AddImage(atlas->TexRef, ImVec2(x, y), ImVec2(x + w, y + h), r.uv0, r.uv1);
}

void MenuCommon::RenderPerformanceOverlay(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& io = ctx.io;
    auto& currentFeature = ctx.currentFeature;
    auto& now = ctx.now;
    auto& frameTime = ctx.frameTime;
    auto& frameRate = ctx.frameRate;
    auto& menuResScale = ctx.menuResScale;
    auto& fpsScale = ctx.fpsScale;
    auto& averageFrameTime = ctx.averageFrameTime;
    auto& averageUpscalerFT = ctx.averageUpscalerFT;
    auto& averageNeuralFT = ctx.averageNeuralFT;

    RenderNrCompareTags();
    RenderNrBadge();

    // If Fps overlay is visible
    if (config->ShowFps.value_or_default())
    {
        bool stylePushed = false;

        const static auto defaultStyle = ImGuiStyle();

        // Rescale the fps overlay every frame because it shares style with the main menu
        if (config->FpsScale.has_value() && config->FpsScale.value() != menuResScale)
        {
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, defaultStyle.WindowPadding * fpsScale);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, defaultStyle.FramePadding * fpsScale);
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, defaultStyle.CellPadding * fpsScale);
            ImGui::PushStyleVar(ImGuiStyleVar_SeparatorTextPadding, defaultStyle.SeparatorTextPadding * fpsScale);

            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, defaultStyle.ItemSpacing * fpsScale);
            ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, defaultStyle.ItemInnerSpacing * fpsScale);
            ImGui::PushStyleVar(ImGuiStyleVar_IndentSpacing, defaultStyle.IndentSpacing * fpsScale);

            stylePushed = true;
        }

        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, config->FpsOverlayRounding.value_or_default() * fpsScale);

        // Set overlay position
        ImGui::SetNextWindowPos(overlayPosition, ImGuiCond_Always);

        // Set overlay window properties
        ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));  // Transparent border
        ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0)); // Transparent frame background

        if (!config->OverlaysUseTheme.value_or_default())
        {
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  toneMapColor(RgbToColor(config->FpsOverlayLabelColor.value_or_default())));
            ImGui::PushStyleColor(ImGuiCol_WindowBg,
                                  toneMapColor(RgbToColor(config->FpsOverlayBGColor.value_or_default())));
        }

        // The background is drawn below, so a corner can stay square
        ImGui::SetNextWindowBgAlpha(0.0f);

        if (!config->OverlaysUseTheme.value_or_default())
        {
            ImGui::PushStyleColor(ImGuiCol_PlotLines,
                                  toneMapColor(RgbToColor(config->FpsOverlayGraphColor.value_or_default())));
        }

        if (ImGui::Begin("Performance Overlay", nullptr,
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDecoration |
                             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing |
                             ImGuiWindowFlags_NoNav))
        {
            // Rounded corners, except one that touches two edges of the screen
            {
                const ImVec2 min = ImGui::GetWindowPos();
                const ImVec2 max = min + ImGui::GetWindowSize();
                const bool left = min.x <= 0.5f;
                const bool right = max.x >= io.DisplaySize.x - 0.5f;
                const bool top = min.y <= 0.5f;
                const bool bottom = max.y >= io.DisplaySize.y - 0.5f;

                ImDrawFlags corners = 0;
                if (!(top && left))
                    corners |= ImDrawFlags_RoundCornersTopLeft;
                if (!(top && right))
                    corners |= ImDrawFlags_RoundCornersTopRight;
                if (!(bottom && left))
                    corners |= ImDrawFlags_RoundCornersBottomLeft;
                if (!(bottom && right))
                    corners |= ImDrawFlags_RoundCornersBottomRight;

                auto background = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
                background.w = config->FpsOverlayAlpha.value_or_default() * ImGui::GetStyle().Alpha;

                // The whole window, its content is clipped inside the padding
                auto drawList = ImGui::GetWindowDrawList();
                drawList->PushClipRect(min, max, false);
                drawList->AddRectFilled(min, max, ImGui::ColorConvertFloat4ToU32(background),
                                        ImGui::GetStyle().WindowRounding,
                                        corners != 0 ? corners : ImDrawFlags_RoundCornersNone);
                drawList->PopClipRect();
            }

            std::string api;
            if (IdentifyGpu::gameUsesDxvk())
            {
                if (state.swapchainInteropApi == SwapchainInteropApi::None)
                    api = "DXVK";
                else
                    api = "DXVK w/Dx12";
            }
            else if (IdentifyGpu::gameUsesVkd3dProton())
            {
                api = "VKD3D";
            }
            else
            {
                switch (state.swapchainApi)
                {
                case Vulkan:
                    api = "VLK";
                    break;

                case OpenGL:
                    api = "OGL";
                    break;

                case DX11:
                    api = "D3D11";
                    break;

                case DX12:
                    if (state.swapchainInteropApi == SwapchainInteropApi::Dx11wDx12)
                        api = "D3D11 w/DX12";
                    else if (state.swapchainInteropApi == SwapchainInteropApi::Dx9wDx12)
                        api = "D3D9 w/DX12";
                    else
                        api = "D3D12";

                    break;

                case DX9:
                    api = "D3D9";
                    break;

                default:
                    switch (state.api)
                    {
                    case Vulkan:
                        api = "VLK";
                        break;

                    case DX11:
                        api = "D3D11";
                        break;

                    case DX12:
                        api = "D3D12";
                        break;

                    default:
                        api = "???";
                        break;
                    }

                    break;
                }
            }

            // Overlay font and size, the menu's unless set
            const float overlayFontPx = std::round(fpsScale * config->FpsOverlayFontSize.value_or(fontSize));

            if (gOverlayFont != nullptr)
                ImGui::PushFont(gOverlayFont, overlayFontPx);
            else
                ImGui::PushFontSize(overlayFontPx);

            auto fg = state.CurrentFG();
            std::string fgText;

            // OpenFG's pacer under the FFX swapchain: the multiplier it presents
            uint32_t fgCount = fg != nullptr ? fg->GetInterpolatedFrameCount() : 0;
            if (fgCount > 0 && OpenFG::PacerFed() && OpenFG::PacerOwnFrames() > 0)
                fgCount = OpenFG::PacerOwnFrames();

            // Reprojection as the output generates no frames
            if (fg != nullptr && fg->IsGenerating())
                fgText = state.activeFgOutput == FGOutput::Reprojection ? std::string(fg->Name())
                                                                        : std::format("{} x{}", fg->Name(), fgCount + 1);

            // The Vulkan and OpenGL routes show XeFG in a window of their own; the rate measured here is the game's.
            const int childGenerated =
                AmdPresentExperimental::childFgShown ? AmdPresentExperimental::childFgInterpolated.load() : 0;
            if (childGenerated > 0)
                fgText = std::format("XeFG x{}", childGenerated + 1);

            const int fakeFramesCount = state.DlssgDetectedInterpolationCount();

            // Nvngx/DLSSG paths report generation through the game's DLSSG frame count, not IsGenerating()
            bool nvngxFgGenerating = false;

            auto formatFg = [&](std::string_view name, int maxFakeFrames)
            {
                nvngxFgGenerating = fakeFramesCount > 0 && fakeFramesCount <= maxFakeFrames;

                if (fakeFramesCount > maxFakeFrames)
                    return std::vformat(MenuLocale::Text("{} Doesn't support more than {}x"),
                                        std::make_format_args(name, maxFakeFrames));

                else if (fakeFramesCount == 0)
                    return std::vformat(MenuLocale::Text("{} off"), std::make_format_args(name));

                return std::format("{} x{}", name, fakeFramesCount + 1);
            };

            const FGNvngxReplacement activeNvngxFg = state.activeFgNvngx;

            // Its frames come from the replacement, but the count is its own, not the game's DLSSG one
            if (state.activeFgOutput == FGOutput::FlipMeter)
            {
                if (fgText.empty())
                    fgText = "Flip Meter off";
            }
            else if (activeNvngxFg == FGNvngxReplacement::Arturs)
            {
                fgText = formatFg("Enabler", Nvngx_FG::getMaxFakeFramesCount());
            }
            else if (activeNvngxFg == FGNvngxReplacement::Nukems)
            {
                fgText = formatFg("Nukems", Nvngx_FG::getMaxFakeFramesCount());
            }
            else if (activeNvngxFg == FGNvngxReplacement::FFX)
            {
                fgText = formatFg("FFX", Nvngx_FG::getMaxFakeFramesCount());
            }
            else if (activeNvngxFg == FGNvngxReplacement::Combo)
            {
                fgText = formatFg("Combo", Nvngx_FG::getMaxFakeFramesCount());
            }
            else if (activeNvngxFg == FGNvngxReplacement::Custom)
            {
                fgText = formatFg(state.activeFgNvngxCustom, Nvngx_FG::getMaxFakeFramesCount());
            }
            else if (activeNvngxFg == FGNvngxReplacement::OpenFG)
            {
                fgText = fakeFramesCount > 0 && !Nvngx_OpenFG::Generating()
                             ? std::string("OpenFG not running")
                             : formatFg("OpenFG", Nvngx_FG::getMaxFakeFramesCount());
            }
            else if (state.GameDlssgBlocksOwnFG())
            {
                fgText = state.GameDlssgGenerating() ? std::format("Game DLSS-FG x{}", state.dlssgLastSetFrames + 1)
                                                     : std::string(MenuLocale::Text("Game DLSS-FG off"));
            }
            else if (state.activeFgOutput == FGOutput::DLSSG && fg)
            {
                fgText = formatFg("DLSSG", fg->GetMaxInterpolationCount());
            }

            const auto overlayType = config->FpsOverlayType.value_or_default();

            // Neural Rendering, while a model has run in the last second: the runtime on the FPS row, its GPU
            // time and graph with the upscaler's.
            const float neuralMs = config->DlssNrEnabled.value_or_default() ? DlssNr::AmdBridge::NeuralMsLast() : 0.f;
            const std::string neuralRuntime = neuralMs > 0 ? DlssNr::AmdBridge::NeuralRuntime() : std::string();
            const bool hasFeature = currentFeature && !currentFeature->IsFrozen();

            // Lines are made of labels (names, separators, info) and values, each with its own color and size
            struct OverlayPart
            {
                std::string text;
                bool value = false;
                float width = 0.0f;
                std::vector<int> padding; // Digits in front of each number of a value
            };

            struct OverlayLine
            {
                std::vector<OverlayPart> parts;
                ImVec2 size { 0.0f, 0.0f };
                int row = OverlayRow_Fps;
                // A graph row has no parts, nor the low latency row
                const char* graphId = nullptr;
                RingBuffer<float, plotWidth>* graphData = nullptr;
                float graphMax = 0.0f;
                bool lowLatency = false;

                OverlayLine& Label(std::string text)
                {
                    if (!text.empty())
                        parts.push_back({ std::move(text), false });

                    return *this;
                }

                // The id keeps the value's widest width across frames
                OverlayLine& Value(const char* id, std::string text)
                {
                    auto padding = OverlayValuePadding(id, text);
                    parts.push_back({ std::move(text), true, 0.0f, std::move(padding) });
                    return *this;
                }
            };

            const bool compact = config->FpsOverlayCompactLabels.value_or_default();
            auto L = [compact](const char* full, const char* shorter) { return std::string(compact ? shorter : full); };
            const bool averages = !config->FpsOverlayHideAverages.value_or_default();
            const bool hideApi = config->FpsOverlayHideApi.value_or_default();
            const bool hideUpscaler = config->FpsOverlayHideUpscaler.value_or_default();

            std::string featureText;

            if (hasFeature)
            {
                const bool usesDx12CompatLayer = currentFeature->IsWithDx12();

                featureText = StrFmt("%s -> %s%s", ApiUpscalerInputName(state.currentInputApiName).c_str(),
                                     NameWithVersion(currentFeature).c_str(), usesDx12CompatLayer ? " w/Dx12" : "");
            }

            // The values that change every frame, as their average over the update interval so they can be read
            struct ShownTimes
            {
                double frameRate = 0.0;
                double frameTime = 0.0;
                double averageFrameTime = 0.0;
                double lastFrameTime = 0.0;
                double lastUpscalerTime = 0.0;
                double averageUpscalerTime = 0.0;
                double baseFrameTime = 0.0;
            };

            static ShownTimes shown;
            static ShownTimes summed;
            static uint32_t summedFrames = 0;
            static uint32_t summedBaseFrames = 0;
            static double shownAt = 0.0;

            summed.frameRate += frameRate;
            summed.frameTime += frameTime;
            summed.averageFrameTime += averageFrameTime;
            summed.lastFrameTime += state.frameTimes.empty() ? 0.0 : state.frameTimes.back();
            summed.lastUpscalerTime += state.upscaleTimes.empty() ? 0.0 : state.upscaleTimes.back();
            summed.averageUpscalerTime += averageUpscalerFT;
            summedFrames++;

            if (ctx.baseFrameTimeMs > 0.0)
            {
                summed.baseFrameTime += ctx.baseFrameTimeMs;
                summedBaseFrames++;
            }

            const float updateIntervalMs = config->FpsOverlayUpdateInterval.value_or_default();

            if (updateIntervalMs < 1.0f || shownAt <= 0.001 || now < shownAt || now - shownAt >= updateIntervalMs)
            {
                const double frames = static_cast<double>(summedFrames);
                shown = { summed.frameRate / frames,
                          summed.frameTime / frames,
                          summed.averageFrameTime / frames,
                          summed.lastFrameTime / frames,
                          summed.lastUpscalerTime / frames,
                          summed.averageUpscalerTime / frames,
                          summedBaseFrames > 0 ? summed.baseFrameTime / summedBaseFrames : 0.0 };

                summed = {};
                summedFrames = 0;
                summedBaseFrames = 0;
                shownAt = now;
            }

            // With an FG input also the measured base frame rate, but only while FG is generating frames
            const bool fgGenerating = (fg != nullptr && fg->IsGenerating()) || nvngxFgGenerating;
            double outputFps = shown.frameRate;
            double baseFps = (shown.baseFrameTime > 0.0 && fgGenerating) ? 1000.0 / shown.baseFrameTime : 0.0;

            // OpenFG under the game's DLSS-FG counts its real frames itself (presents that would wait are dropped)
            if (activeNvngxFg == FGNvngxReplacement::OpenFG && nvngxFgGenerating && Nvngx_OpenFG::RealFps() > 0.0f)
                baseFps = Nvngx_OpenFG::RealFps();

            // XeFG in the child window: the rate measured here is the game's, the window's is measured there
            if (childGenerated > 0)
            {
                const float measured = AmdPresentExperimental::childFgOutputFps;
                outputFps = measured > 0 ? measured : shown.frameRate * (childGenerated + 1);
                baseFps = shown.frameRate;
            }

            shownFps = (float) outputFps;
            shownBaseFps = (float) (baseFps > 0.0 ? baseFps : outputFps);

            const std::string fpsValue =
                baseFps > 0.0 ? StrFmt("%.1f/%.1f", outputFps, baseFps) : StrFmt("%.1f", outputFps);

            const auto overlayRows = OverlayRows(overlayType);
            std::array<bool, OverlayRow_COUNT> rowShown {};

            for (const auto& entry : overlayRows)
                rowShown[entry.row] = entry.shown;

            // Low latency timings, polled while their row is shown
            constexpr auto delayBetweenPollsMs = 500;
            static auto previousPoll = 0.0;
            static bool gotData = false;
            static TimingData timingData {};

            if (rowShown[OverlayRow_LowLatency] && (previousPoll <= 0.001 || previousPoll + delayBetweenPollsMs < now))
            {
                gotData = InputCommon::get_timing_data(timingData);
                previousPoll = now;
            }

            std::array<std::optional<OverlayLine>, OverlayRow_COUNT> rows;

            const auto fpsRow = OverlayFpsRow(overlayType);

            if (fpsRow == FpsOverlayFpsRow_JustFps)
            {
                rows[OverlayRow_Fps] = OverlayLine().Value("fps", fpsValue).Label(" ");
            }
            else
            {
                OverlayLine line;
                line.Label((hideApi ? std::string() : api + " | ") + L("FPS: ", "FPS ")).Value("fps", fpsValue);

                if (fpsRow == FpsOverlayFpsRow_FrameTime)
                    line.Label(", ").Value("fpsFrameTime", StrFmt("%.2f ms", shown.frameTime));
                else if (averages)
                    line.Label(L(", Avg: ", " Avg "))
                        .Value("fpsAverage", StrFmt("%.1f", 1000.0 / shown.averageFrameTime));

                if (!fgText.empty())
                    line.Label(" (" + fgText + ")");

                if (!featureText.empty() && !hideUpscaler)
                    line.Label(" | " + featureText);

                if (!neuralRuntime.empty())
                    line.Label(" | NR " + neuralRuntime);

                rows[OverlayRow_Fps] = std::move(line);
            }

            if (hasFeature && currentFeature->RenderWidth() > 0)
            {
                const float ratio = (float) currentFeature->TargetWidth() / (float) currentFeature->RenderWidth();

                OverlayLine line;
                line.Label(L("Upscale: ", "UPS "))
                    .Value("upscale", StrFmt("%ux%u -> %ux%u (%.2fx)", currentFeature->RenderWidth(),
                                             currentFeature->RenderHeight(), currentFeature->TargetWidth(),
                                             currentFeature->TargetHeight(), ratio));

                rows[OverlayRow_Upscale] = std::move(line);
            }

            auto graphRow = [](const char* id, RingBuffer<float, plotWidth>* data, float max)
            {
                OverlayLine line;
                line.graphId = id;
                line.graphData = data;
                line.graphMax = max;

                return line;
            };

            rows[OverlayRow_FrameTime] = OverlayLine()
                                             .Label(L("Frame Time: ", "FT "))
                                             .Value("frameTime", StrFmt("%.2f ms", shown.lastFrameTime));

            if (averages)
                rows[OverlayRow_FrameTime]
                    ->Label(L(", Avg: ", " Avg "))
                    .Value("frameTimeAverage", StrFmt("%.2f ms", shown.averageFrameTime));

            rows[OverlayRow_FrameTimeGraph] = graphRow("##FrameTimeGraph", &gFrameTimes, 66.6f);

            rows[OverlayRow_UpscalerTime] = OverlayLine()
                                                .Label(L("Upscaler Time: ", "UT "))
                                                .Value("upscalerTime", StrFmt("%.2f ms", shown.lastUpscalerTime));

            if (averages)
                rows[OverlayRow_UpscalerTime]
                    ->Label(L(", Avg: ", " Avg "))
                    .Value("upscalerTimeAverage", StrFmt("%.2f ms", shown.averageUpscalerTime));

            rows[OverlayRow_UpscalerTimeGraph] = graphRow("##UpscalerFrameTimeGraph", &gUpscalerTimes, 20.0f);

            if (gotData && timingData.timeRange.has_value())
            {
                rows[OverlayRow_LowLatency] = OverlayLine();
                rows[OverlayRow_LowLatency]->lowLatency = true;
            }

            // Neural Rendering's GPU time and graph, right after the upscaler's rows while those are shown
            std::optional<OverlayLine> neuralLine;
            std::optional<OverlayLine> neuralGraph;

            if (neuralMs > 0 && rowShown[OverlayRow_UpscalerTime])
            {
                neuralLine = OverlayLine()
                                 .Label(StrFmt("Neural Time (%s): ", neuralRuntime.c_str()))
                                 .Value("neuralTime", StrFmt("%.2f ms", neuralMs));

                if (averages)
                    neuralLine->Label(L(", Avg: ", " Avg ")).Value("neuralTimeAverage",
                                                                   StrFmt("%.2f ms", averageNeuralFT));

                if (rowShown[OverlayRow_UpscalerTimeGraph])
                    neuralGraph = graphRow("##NeuralFrameTimeGraph", &gNeuralTimes, 20.0f);
            }

            std::vector<OverlayLine> lines;
            for (const auto& entry : overlayRows)
            {
                if (entry.shown && rows[entry.row].has_value())
                {
                    lines.push_back(std::move(rows[entry.row].value()));
                    lines.back().row = entry.row;
                }

                // After the upscaler's graph, or its time when the graph is hidden
                const bool lastUpscalerRow =
                    entry.row == OverlayRow_UpscalerTimeGraph ||
                    (entry.row == OverlayRow_UpscalerTime && !rowShown[OverlayRow_UpscalerTimeGraph]);

                if (lastUpscalerRow && neuralLine.has_value())
                {
                    lines.push_back(std::move(neuralLine.value()));
                    lines.back().row = OverlayRow_UpscalerTime;
                    neuralLine.reset();

                    if (neuralGraph.has_value())
                    {
                        lines.push_back(std::move(neuralGraph.value()));
                        lines.back().row = OverlayRow_UpscalerTimeGraph;
                        neuralGraph.reset();
                    }
                }
            }

            for (auto& text : HwMonitor::Lines(config->FpsOverlayGpu.value_or_default(),
                                               config->FpsOverlayCpu.value_or_default(),
                                               config->FpsOverlayRam.value_or_default()))
            {
                lines.push_back(OverlayLine().Label(std::move(text)));
                lines.back().row = OverlayRow_COUNT;
            }

            ImFont* font = ImGui::GetFont();
            const float basePx = ImGui::GetFontSize();
            const float labelPx = std::round(basePx * config->FpsOverlayLabelScale.value_or_default());
            const float valuePx = std::round(basePx * config->FpsOverlayValueScale.value_or_default());

            const ImU32 labelColor = ImGui::GetColorU32(ImGuiCol_Text);
            const ImU32 valueColor = config->OverlaysUseTheme.value_or_default()
                                         ? labelColor
                                         : ImGui::ColorConvertFloat4ToU32(toneMapColor(
                                               RgbToColor(config->FpsOverlayValueColor.value_or_default())));

            // A stronger shadow is thicker and darker
            const auto shadowType = config->FpsOverlayShadowType.value_or_default();
            const float shadowStrength = config->FpsOverlayShadowStrength.value_or_default();
            const float shadowSize = std::max(1.0f, std::round(basePx / 14.0f * (0.5f + shadowStrength * 1.5f)));
            auto shadowVec = toneMapColor(RgbToColor(config->FpsOverlayShadowColor.value_or_default()));
            shadowVec.w = 0.35f + 0.65f * shadowStrength;
            const ImU32 shadowColor = ImGui::ColorConvertFloat4ToU32(shadowVec);

            // The outline is a filled circle of opaque copies around the text, translucent ones would add up unevenly
            std::vector<ImVec2> outlineOffsets;

            if (shadowType == FpsOverlayShadow_Outline)
            {
                const int radius = static_cast<int>(shadowSize);
                const int limit = radius * radius + radius;

                for (int dy = -radius; dy <= radius; dy++)
                {
                    for (int dx = -radius; dx <= radius; dx++)
                    {
                        if ((dx != 0 || dy != 0) && dx * dx + dy * dy <= limit)
                            outlineOffsets.emplace_back(static_cast<float>(dx), static_cast<float>(dy));
                    }
                }

                shadowVec.w = 1.0f;
            }

            const ImU32 outlineColor = ImGui::ColorConvertFloat4ToU32(shadowVec);

            auto partPx = [&](const OverlayPart& part) { return part.value ? valuePx : labelPx; };

            // Digits of the values take the widest digit's width, so changing numbers don't shift with fonts whose
            // digits differ in width
            float digitWidth = 0.0f;
            for (char digit = '0'; digit <= '9'; digit++)
                digitWidth = std::max(digitWidth, font->CalcTextSizeA(valuePx, FLT_MAX, 0.0f, &digit, &digit + 1).x);

            // Calls place(begin, end, x) for the part's text, the value's digits one at a time centered in their
            // width and each number after its padding. The part's width.
            auto layoutPart = [&](const OverlayPart& part, auto&& place)
            {
                const float px = partPx(part);
                const char* begin = part.text.c_str();
                const char* text = begin;
                const char* end = text + part.text.size();
                float x = 0.0f;
                size_t number = 0;

                auto isDigit = [&](const char* c) { return part.value && *c >= '0' && *c <= '9'; };

                while (text < end)
                {
                    if (isDigit(text))
                    {
                        if ((text == begin || !isDigit(text - 1)) && number < part.padding.size())
                            x += part.padding[number++] * digitWidth;

                        const float width = font->CalcTextSizeA(px, FLT_MAX, 0.0f, text, text + 1).x;
                        place(text, text + 1, x + std::round((digitWidth - width) * 0.5f));
                        x += digitWidth;
                        text++;
                        continue;
                    }

                    const char* runEnd = text;
                    while (runEnd < end && !isDigit(runEnd))
                        runEnd++;

                    place(text, runEnd, x);
                    x += font->CalcTextSizeA(px, FLT_MAX, 0.0f, text, runEnd).x;
                    text = runEnd;
                }

                return x;
            };

            auto measureLine = [&](OverlayLine& line)
            {
                ImVec2 size { 0.0f, 0.0f };

                for (auto& part : line.parts)
                {
                    const float px = partPx(part);
                    part.width = layoutPart(part, [](const char*, const char*, float) {});
                    size.x += part.width;
                    size.y = std::max(size.y, px);
                }

                line.size = size;
            };

            for (auto& line : lines)
                measureLine(line);

            // On whole pixels, the shadows of a line under all its text so they don't cover the next part
            auto drawText = [&](ImDrawList* drawList, float px, ImVec2 pos, ImU32 color, const char* text,
                                const char* end, bool shadowPass)
            {
                pos = ImVec2(std::round(pos.x), std::round(pos.y));

                if (!shadowPass)
                {
                    drawList->AddText(font, px, pos, color, text, end);
                }
                else if (shadowType == FpsOverlayShadow_Shadow)
                {
                    for (float d = 1.0f; d <= shadowSize; d++)
                        drawList->AddText(font, px, ImVec2(pos.x + d, pos.y + d), shadowColor, text, end);
                }
                else if (shadowType == FpsOverlayShadow_Outline)
                {
                    for (const auto& offset : outlineOffsets)
                        drawList->AddText(font, px, pos + offset, outlineColor, text, end);
                }
            };

            auto lineAscent = [&](const OverlayLine& line)
            {
                float ascent = 0.0f;
                for (const auto& part : line.parts)
                    ascent = std::max(ascent, font->GetFontBaked(partPx(part))->Ascent);

                return ascent;
            };

            // For a horizontal overlay, where the lines side by side share one baseline
            float sharedAscent = 0.0f;

            // Parts of different sizes share the baseline
            auto drawLine = [&](OverlayLine& line)
            {
                if (line.size.y == 0.0f && !line.parts.empty())
                    measureLine(line);

                const float maxAscent = std::max(lineAscent(line), sharedAscent);

                auto drawList = ImGui::GetWindowDrawList();
                const auto start = ImGui::GetCursorScreenPos();

                for (const bool shadowPass : { true, false })
                {
                    if (shadowPass && shadowType == FpsOverlayShadow_Off)
                        continue;

                    auto pos = start;

                    for (const auto& part : line.parts)
                    {
                        const float px = partPx(part);
                        const float y = pos.y + maxAscent - font->GetFontBaked(px)->Ascent;
                        const ImU32 color = part.value ? valueColor : labelColor;

                        layoutPart(part, [&](const char* text, const char* end, float x)
                                   { drawText(drawList, px, ImVec2(pos.x + x, y), color, text, end, shadowPass); });

                        pos.x += part.width;
                    }
                }

                ImGui::Dummy(ImVec2(line.size.x, line.size.y + maxAscent - lineAscent(line)));
            };

            const bool horizontal = config->FpsOverlayHorizontal.value_or_default();
            const float graphHeight = config->FpsOverlayGraphHeight.value_or_default();

            ImVec2 plotSize;
            if (horizontal)
            {
                plotSize = { fpsScale * 150, fpsScale * 16 * graphHeight };
            }
            else
            {
                // Graphs match the widest text line
                auto textWidth = 0.0f;
                for (const auto& line : lines)
                    textWidth = std::max(textWidth, line.size.x);

                plotSize = { std::max(textWidth, fpsScale * 300.0f), fpsScale * 30 * graphHeight };
            }

            // Rows are apart by the row spacing, by default as ImGui::Spacing() puts them
            const float itemSpacingY = ImGui::GetStyle().ItemSpacing.y;
            const float rowSpacing = config->FpsOverlayRowSpacing.has_value()
                                         ? config->FpsOverlayRowSpacing.value() * fpsScale
                                         : itemSpacingY * 2.0f;

            // The timings as lines of text, as wide as the graphs so their bars fit
            const ImVec2 itemSpacing = ImGui::GetStyle().ItemSpacing;

            auto drawLowLatency = [&]()
            {
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, itemSpacing);
                ImGui::BeginGroup();

                ImDrawList* drawList = ImGui::GetWindowDrawList();
                constexpr float offsetForText = 155;

                const auto& rangeInNs = timingData.timeRange.value().length;

                UINT64 localFrameCount = 0;

                if (fg != nullptr)
                    localFrameCount = fg->FrameCount();

                // Text lines with the overlay's shadow or outline under them
                auto shadowedText = [&](ImU32 color, const std::string& text)
                {
                    const char* begin = text.c_str();
                    const char* end = begin + text.size();
                    drawText(drawList, ImGui::GetFontSize(), ImGui::GetCursorScreenPos(), color, begin, end, true);

                    ImGui::PushStyleColor(ImGuiCol_Text, color);
                    ImGui::TextUnformatted(begin, end);
                    ImGui::PopStyleColor();
                };

                // OverlayLine frameIds;
                // frameIds.Label("FGId: ")
                //     .Value("lowLatencyFgId", StrFmt("%llu", localFrameCount))
                //     .Label(", RfxId: ")
                //     .Value("lowLatencyRfxId", StrFmt("%llu", state.reflexFrameId));
                // drawLine(frameIds);
                OverlayLine wholeFrame;
                wholeFrame.Label("Low latency timings, whole frame: ")
                    .Value("lowLatencyFrame", StrFmt("%.1fms", rangeInNs / 1000.0));
                drawLine(wholeFrame);

                const auto maxWidth = horizontal ? fpsScale * 300.0f : plotSize.x;

                const auto drawTiming = [&](const auto& timingOpt, const char* desc, ImVec4 color)
                {
                    if (!timingOpt.has_value())
                        return;

                    auto toneMappedColor = toneMapColor(color);

                    const auto& timing = timingOpt.value();
                    float duration = static_cast<float>(timing.length * rangeInNs / 1000.0);

                    shadowedText(ImGui::ColorConvertFloat4ToU32(toneMappedColor),
                                 StrFmt("%-12s %4.1fms", desc, duration));

                    auto leftLimit = ImGui::GetItemRectMin().x + offsetForText * fpsScale;

                    auto start = static_cast<float>(leftLimit + (ImGui::GetItemRectMin().x + maxWidth - leftLimit) *
                                                                    timing.position);

                    auto end =
                        static_cast<float>(start + (ImGui::GetItemRectMin().x + maxWidth - leftLimit) * timing.length);

                    auto pos = ImVec2(start, ImGui::GetItemRectMin().y);
                    auto size = ImVec2(end, ImGui::GetItemRectMax().y);

                    drawList->AddRectFilled(pos, size, ImGui::ColorConvertFloat4ToU32(toneMappedColor));
                };

                drawTiming(timingData.simulation, "Simulation", ImVec4(0.768f, 0.169f, 0.169f, 1.0f));
                drawTiming(timingData.renderSubmit, "RenderSubmit", ImVec4(0.235f, 0.705f, 0.294f, 1.0f));
                drawTiming(timingData.present, "Present", ImVec4(1.0f, 0.88f, 0.098f, 1.0f));
                drawTiming(timingData.driver, "Driver", ImVec4(0.263f, 0.388f, 0.847f, 1.0f));
                drawTiming(timingData.osRenderQueue, "RenderQueue", ImVec4(0.76f, 0.51f, 0.188f, 1.0f));
                drawTiming(timingData.gpuRender, "GpuRender", ImVec4(0.569f, 0.117f, 0.705f, 1.0f));

                // The bars are drawn without taking space
                ImGui::Dummy(ImVec2(maxWidth, 0.0f));

                ImGui::EndGroup();
                ImGui::PopStyleVar();
            };

            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(itemSpacing.x, 0.0f));

            OverlayLine sepLine;
            if (horizontal)
            {
                sepLine.Label(" | ");
                measureLine(sepLine);

                for (const auto& line : lines)
                    sharedAscent = std::max(sharedAscent, lineAscent(line));
            }

            // Draw the overlay
            for (size_t i = 0; i < lines.size(); i++)
            {
                auto& line = lines[i];

                // A graph right after its text row stays with it
                const bool attached = line.graphData != nullptr && i > 0 && lines[i - 1].row == line.row - 1;

                if (i > 0)
                {
                    if (horizontal)
                    {
                        ImGui::SameLine(0.0f, 0.0f);

                        if (!attached)
                        {
                            drawLine(sepLine);
                            ImGui::SameLine(0.0f, 0.0f);
                        }
                    }
                    else
                    {
                        ImGui::Dummy(ImVec2(0.0f, attached ? itemSpacingY : rowSpacing));
                    }
                }

                if (line.graphData != nullptr)
                {
                    ImGui::PlotLines(
                        line.graphId, [](void* rb, int idx) -> float
                        { return static_cast<RingBuffer<float, plotWidth>*>(rb)->At(idx); }, line.graphData, plotWidth,
                        0, nullptr, 0.0f, line.graphMax, plotSize);
                }
                else if (line.lowLatency)
                {
                    drawLowLatency();
                }
                else
                {
                    drawLine(line);
                }
            }

            ImGui::PopStyleVar();

            if (gOverlayFont != nullptr)
                ImGui::PopFont();
            else
                ImGui::PopFontSize();
        }

        // Restore the style
        if (!config->OverlaysUseTheme.value_or_default())
            ImGui::PopStyleColor(5);
        else
            ImGui::PopStyleColor(2);

        // Get size for postioning
        overlaySize = ImGui::GetWindowSize();

        ImGui::End();

        ImGui::PopStyleVar(); // Rounding

        if (stylePushed)
            ImGui::PopStyleVar(7);

        // Where the overlay sits in the free space for each FpsOverlayPos, 0 left/top to 1 right/bottom
        static constexpr ImVec2 alignments[] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 0.0f, 1.0f },
                                                 { 1.0f, 1.0f }, { 0.5f, 0.0f }, { 0.5f, 1.0f } };

        const auto position = config->FpsOverlayPosition.value_or_default();
        const float alignX =
            position == FpsOverlayPos_Custom ? config->FpsOverlayPosX.value_or_default() : alignments[position].x;
        const float alignY =
            position == FpsOverlayPos_Custom ? config->FpsOverlayPosY.value_or_default() : alignments[position].y;

        // Prevent overlapping with splash message at the bottom
        auto freeHeight = io.DisplaySize.y - overlaySize.y;
        if (alignY > 0.5f && !config->DisableSplash.value_or_default() && now > splashStart && now < splashLimit)
            freeHeight -= splashSize.y;

        overlayPosition.x = std::round(std::max(0.0f, io.DisplaySize.x - overlaySize.x) * alignX);
        overlayPosition.y = std::round(std::max(0.0f, freeHeight) * alignY);
    }
}


void MenuCommon::RenderMainMenuHeaderMessages(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& menuResScale = ctx.menuResScale;
    auto& versionStatus = ctx.versionStatus;
    auto& currentVersionText = ctx.currentVersionText;

    if (!_showMipmapCalcWindow && !_showHudlessWindow && !ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow))
        ImGui::SetWindowFocus();

    if (config->MenuScale.has_value())
    {
        _selectedScale = ((int) (menuResScale * 10.0f)) - 4;
    }
    else
    {
        _selectedScale = 0;
    }

    if (versionStatus.completed)
    {
        if (versionStatus.updateAvailable && !versionStatus.latestTag.empty())
        {
            ImGui::Spacing();
            ImGui::TextColored(StatusWarn(), "Update available: %s (current %s)", versionStatus.latestTag.c_str(),
                               currentVersionText.c_str());

            if (!versionStatus.latestUrl.empty())
            {
                ImGui::SameLine();
                ImGui::TextLinkOpenURL("Open release page", versionStatus.latestUrl.c_str());
            }

            ImGui::Spacing();
        }
        else if (!versionStatus.error.empty())
        {
            static std::string s_lastLoggedVersionError;
            if (s_lastLoggedVersionError != versionStatus.error)
            {
                LOG_ERROR("Version check failed: {0}", versionStatus.error);
                s_lastLoggedVersionError = versionStatus.error;
            }
            versionStatus.error.clear();

            // The status is copied from State every frame
            std::scoped_lock lock(state.versionCheckMutex);
            state.versionCheckError.clear();
        }
        // Disabled error message
        // else if (!versionStatus.error.empty())
        //{
        //    ImGui::Spacing();
        //    ImGui::TextColored(toneMapColor(ImVec4(1.f, 0.4f, 0.f, 1.f)), "%s", versionStatus.error.c_str());
        //    ImGui::Spacing();
        //}
    }

    if (state.nvngxIniDetected)
    {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, StatusError());
        ImGui::TextWrapped("nvngx.ini detected, please move over to using OptiScaler.ini and delete the old config");
        ImGui::PopStyleColor();
        ImGui::Spacing();
    }
}

void MenuCommon::RenderUpscalerStateMessage(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& currentFeature = ctx.currentFeature;
    auto& menuResScale = ctx.menuResScale;
    auto& primaryGpu = *ctx.primaryGpu;

    // No active upscaler message
    if (currentFeature == nullptr || !currentFeature->IsInited())
    {
        ImGui::Spacing();

        if (config->UseHQFont.value_or_default())
            ImGui::PushFontSize(std::round(fontSize * menuResScale * 2.0f));
        else
            ImGui::SetWindowFontScale(menuResScale * 2.0f);

        if (state.nvngxExists || state.nvngxReplacement.has_value() ||
            (state.libxessExists || XeSSProxy::Module() != nullptr))
        {
            ImGui::Spacing();

            std::vector<std::string> upscalers;

            if (state.fsrHooks)
                upscalers.push_back("FSR");

            if (state.nvngxExists || state.nvngxReplacement.has_value() || primaryGpu.dlssCapable)
                upscalers.push_back("DLSS");

            if (state.libxessExists || XeSSProxy::Module() != nullptr)
                upscalers.push_back("XeSS");

            auto joined = upscalers | std::views::join_with(std::string { MenuLocale::Text(" or ") });

            std::string joinedUpscalers(joined.begin(), joined.end());

            ImGui::PushTextWrapPos(0.0f);
            ImGui::Text("Please select %s as upscaler from game options and load a save game to enable Opti settings.\n"
                        "Upscalers don't always work in menus.",
                        joinedUpscalers.c_str());
            ImGui::PopTextWrapPos();

            if (config->UseHQFont.value_or_default())
                ImGui::PopFontSize();
            else
                ImGui::SetWindowFontScale(menuResScale);

            // Which of those files exist is in the pill row above.
            ImGui::Spacing();
        }
        else
        {
            ImGui::Spacing();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::Text("Can't find nvngx.dll and libxess.dll and FSR inputs\nUpscaling support will NOT work.");
            ImGui::PopTextWrapPos();
            ImGui::Spacing();

            if (config->UseHQFont.value_or_default())
                ImGui::PopFont();
            else
                ImGui::SetWindowFontScale(menuResScale);

            RenderDetectedCard(ctx);
        }
    }
    else if (currentFeature->IsFrozen())
    {
        ImGui::Spacing();

        if (config->UseHQFont.value_or_default())
            ImGui::PushFontSize(std::round(fontSize * menuResScale * 2.0f));
        else
            ImGui::SetWindowFontScale(menuResScale * 2.0f);

        ImGui::PushTextWrapPos(0.0f);
        ImGui::Text("%s active, but currently not used by the game\nPlease load into the game",
                    currentFeature->Name().c_str());
        ImGui::PopTextWrapPos();

        if (config->UseHQFont.value_or_default())
            ImGui::PopFont();
        else
            ImGui::SetWindowFontScale(menuResScale);
    }
}

static const char* ApiName(API api);


void MenuCommon::RenderUpscalerPicker(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& currentFeature = ctx.currentFeature;
    auto& menuResScale = ctx.menuResScale;
    auto& primaryGpu = *ctx.primaryGpu;

    // UPSCALERS -----------------------------
    SectionTitle("Upscalers");

    GetCurrentBackendInfo(state.api, currentBackend, &currentBackendName);

    ImGui::PushItemWidth(150.0f * menuResScale);

    const bool usesDlssd = currentFeature->GetUpscalerType() == Upscaler::DLSSD;
    const bool rayReconstruction = state.rrHandles.contains(currentFeature->Handle()->Id);
    // Fell back to FSR 2.1.2 where nothing in Ray Reconstruction's own combo can take it
    const bool rrFellBack = rayReconstruction && !Nvngx_RR::DlssdAvailable() &&
                            !config->RRAllowRegularUpscalers.value_or_default();
    const bool usesRr = usesDlssd || rrFellBack || currentFeature->GetUpscalerType() == Upscaler::FSR_RR ||
                        currentFeature->GetUpscalerType() == Upscaler::OpenNrRr;
    // Vulkan keeps the game's Ray Reconstruction request in vkFeatureIsRr, also while FSR or XeSS runs it
    const bool vkRr = state.api == Vulkan && state.vkFeatureIsRr;
    const bool rrOnAmd =
        primaryGpu.vendorId != VendorId::Nvidia && ((state.api == DX12 && usesRr) || vkRr);
    std::string openNrRrReason;
    const bool openNrRrOffered =
        rrOnAmd && (state.api == DX12 ? OpenNrRrOffered(&openNrRrReason) : OpenNrRrOfferedVk(&openNrRrReason));
    // FSR-RR or OpenRR on DX12 can take over from DLSSD on a non-Nvidia GPU
    const bool canSwitchRrOnDx12 = state.api == DX12 && primaryGpu.vendorId != VendorId::Nvidia &&
                                   (FfxApiProxy::IsDenoiserApiImplementedDx12() || openNrRrOffered);
    // Off NVIDIA the upscaler list below offers FSR-RR, OpenRR and "no denoiser"; elsewhere ray reconstruction
    // picks its DLSSD (or a custom one) in its own combo
    const bool rrCombo = rayReconstruction && (state.api == DX12 || state.api == Vulkan) && !rrOnAmd;

    // Ray reconstruction picks its DLSSD, DX11's runs only on NVIDIA's
    if (rrCombo)
    {
        RenderRRUpscalerCombo(state.api, currentFeature);
    }
    // DLSSD can't be switched to another upscaler
    else if (usesDlssd && !canSwitchRrOnDx12)
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(NameWithVersion(currentFeature).c_str());
    }
    else
    {
        switch (state.api)
        {
        case DX11:
            AddDx11Backends(currentBackend);
            break;

        case DX12:
            AddDx12Backends(currentBackend, rayReconstruction);
            break;

        default:
            AddVulkanBackends(currentBackend);
        }
    }

    ImGui::PopItemWidth();

    ImGui::SameLine();
    ImGui::TextDisabled("%dx%d -> %dx%d (%.2fx)", currentFeature->RenderWidth(), currentFeature->RenderHeight(),
                        currentFeature->TargetWidth(), currentFeature->TargetHeight(),
                        (float) currentFeature->TargetWidth() / (float) currentFeature->RenderWidth());

    // The game leaves ray traced effects noisy for ray reconstruction to clean up
    if (rayReconstruction && !usesDlssd && currentFeature->GetUpscalerType() != Upscaler::FSR_RR &&
        currentFeature->GetUpscalerType() != Upscaler::OpenNrRr && config->RRAllowRegularUpscalers.value_or_default())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, StatusWarn());
        ImGui::TextWrapped(
            "DLSSD is on in the game, but this upscaler can't denoise.\nImage may look grainy or noisy.");
        ImGui::PopStyleColor();
    }

    // Ray reconstruction's upscaler can be picked before the game starts it, shown for games that look for it
    // and OpenRR does not take by itself
    auto openRrTakes = [&]
    {
        std::string reason;
        return primaryGpu.vendorId != VendorId::Nvidia && !Nvngx_RR::Regular().has_value() &&
               (state.api == DX12 ? OpenNrRr::Checked() && OpenNrRrOffered(&reason) : OpenNrRrOfferedVk(&reason));
    };
    if (!rayReconstruction && state.rrRequested && config->RRAllowRegularUpscalers.value_or_default() &&
        (state.api == DX12 || state.api == Vulkan) && !openRrTakes())
    {
        ImGui::PushItemWidth(150.0f * menuResScale);
        RenderRROfferCombo(state.api);
        ImGui::PopItemWidth();
    }

    if (currentFeature->DynamicResolution())
    {
        ImGui::SameLine();
        ImGui::TextDisabled("(DRS)");
    }

    if ((!usesDlssd || canSwitchRrOnDx12) && !rrCombo)
    {
        static bool noDenoiserToasted = false;

        if (state.newBackend != Upscaler::Reset && state.newBackend != currentBackend)
        {
            if (state.newBackend == Upscaler::XeSS)
            {
                // Reseting them for xess
                config->DisableReactiveMask.reset();
                config->DlssReactiveMaskBias.reset();
            }

            // The Ray Reconstruction provider picked here is the one the next launch starts with
            if (((usesRr && state.api == DX12) || vkRr) &&
                (state.newBackend == Upscaler::OpenNrRr || currentBackend == Upscaler::OpenNrRr))
                config->OpenNrRrEnabled = state.newBackend == Upscaler::OpenNrRr;

            // Picking OpenSR, or leaving it, is what the next launch starts with
            if (!usesRr && !vkRr && (state.api == DX12 || state.api == Vulkan) &&
                (state.newBackend == Upscaler::OpenSr || currentBackend == Upscaler::OpenSr))
                config->OpenSrEnabled = state.newBackend == Upscaler::OpenSr;

            if (vkRr && state.newBackend != Upscaler::OpenNrRr && !noDenoiserToasted)
            {
                noDenoiserToasted = true;
                ImGui::InsertNotification({ ImGuiToastType::Warning, 8000,
                                            "%s has no denoiser: Ray Reconstruction is off",
                                            UpscalerDisplayName(state.newBackend, state.api).c_str() });
            }

            MARK_SHOWN_BACKENDS_CHANGED();
        }
        else
        {
            noDenoiserToasted = false;
        }
    }

    if (rrOnAmd && !openNrRrOffered)
    {
        ImGui::Spacing();
        ImGui::TextDisabled("OpenRR: %s", MenuLocale::Status(openNrRrReason).c_str());
    }

    if ((state.api == DX12 || state.api == Vulkan) && !usesRr && !vkRr && primaryGpu.vendorId != VendorId::Nvidia &&
        currentBackend != Upscaler::OpenSr)
    {
        if (std::string openSrReason; !(state.api == DX12 ? OpenSrOffered(&openSrReason) : OpenSrOfferedVk(&openSrReason)))
        {
            ImGui::Spacing();
            ImGui::TextDisabled("OpenSR: %s", MenuLocale::Status(openSrReason).c_str());
        }
    }

    if (primaryGpu.dlssCapable && !state.NVNGX_DLSS_Path.has_value())
    {
        ImGui::Spacing();
        ImGui::TextColored(StatusWarn(), "nvngx_dlss.dll not found, DLSS disabled!");
    }
}

// OpenRR's kernel set: New, Fast (experimental) or Legacy.
void MenuCommon::RenderOpenRrModeCombo(RenderMenuContext& ctx)
{
    auto config = ctx.config;
    const int fastState = OpenNrRr::FastModeState();
    if (fastState < 0)
        ImGui::BeginDisabled();
    const char* modes[] = { "New", "Fast (experimental)", "Legacy" };
    const std::string modeNow = config->OpenNrRrMode.value_or_default();
    int mode = modeNow == "legacy" ? 2 : modeNow == "fast" ? 1 : 0;
    if (ImGui::Combo("Mode", &mode, modes, 3))
        OpenNrRr::SetMode(mode == 2 ? "legacy" : mode == 1 ? "fast" : "new");
    if (fastState < 0)
        ImGui::EndDisabled();
    ShowTooltip(fastState < 0 ? "This OpenRR runtime does not have the New mode."
                              : "New: cheaper kernels for a lower GPU time (about 10%), at a small, measured loss\n"
                                "of image precision. Legacy: the kernels from before, closest to NVIDIA's output.\n"
                                "Fast (experimental): New with more cut, and the deepest levels of the network\n"
                                "read from the previous frame: faster than New (about 6%), at a larger loss. Look at\n"
                                "very bright points and at stability in motion; a runtime without it runs New.\n"
                                "Same network and histories, so it flips live and you can compare back and forth.\n"
                                "The first time, the kernels are built in the background (up to a minute), and\n"
                                "the image stays on Legacy until then.");
    if (fastState == 2 || fastState == 3)
    {
        ImGui::SameLine();
        ImGui::TextDisabled(fastState == 2 ? "building..." : "not available");
    }

    // FP8 rides on the New/Fast kernels; Legacy has nothing for it to change (left checked there, it can still be cleared).
    // The ACO set's New/Fast kernels are FP8 already: the box only switches the LLPC set's
    const int fp8State = OpenNrRr::Fp8State();
    OnrRrInfo running {};
    const bool acoRuns = OpenNrRr::Info(running) ? running.compiler != 0 : OpenNrRr::CompilerIsAco();
    const bool fp8Off = fastState < 0 || fp8State < 0 || acoRuns ||
                        (mode == 2 && !config->OpenNrRrFp8.value_or_default());
    if (fp8Off)
        ImGui::BeginDisabled();
    ConfigCheckbox("FP8 (experimental)", config->OpenNrRrFp8);
    if (fp8Off)
        ImGui::EndDisabled();
    ShowTooltip(fp8State < 0 ? "This OpenRR runtime does not have FP8."
                : acoRuns    ? "The ACO kernels run New and Fast in FP8 already, so this box changes nothing\n"
                               "with them (the same frames, measured). It switches the FP8 kernels of LLPC."
                             : "Runs part of the New/Fast network in FP8. Faster in some scenes; very bright\n"
                               "points (sparks, small lights) may look different. Only with New or Fast.\n"
                               "Flips live; the first time, its kernels are built in the background.\n"
                               "Experimental, off by default.");
    if (acoRuns && fp8State >= 0)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("always on with ACO (New/Fast)");
    }
    else if (fp8State >= 2 && fp8State <= 4)
    {
        ImGui::SameLine();
        ImGui::TextDisabled(fp8State == 2 ? "building..." : fp8State == 3 ? "not available" : "only New/Fast");
    }

    // On Linux Mesa's driver compiles every set with its own ACO: nothing to choose
    if (Util::IsWine())
        return;

    // the kernel set is picked when the runtime is created: a change recreates this feature, as OpenSR's preset does
    const std::string& acoMissing = OpenNrRr::AcoMissing();
    if (!acoMissing.empty())
        ImGui::BeginDisabled();
    const char* compilers[] = { "LLPC", "ACO" };
    int compiler = OpenNrRr::CompilerIsAco() ? 1 : 0;
    if (ImGui::Combo("Compiler", &compiler, compilers, 2) && (compiler == 1) != OpenNrRr::CompilerIsAco())
        OpenNrRr::SetCompiler(uint32_t(compiler), ctx.currentFeature->Handle()->Id);
    if (!acoMissing.empty())
        ImGui::EndDisabled();
    ShowTooltip(!acoMissing.empty() ? (MenuLocale::Text("ACO not available: ") + acoMissing + ".").c_str()
                                    : "ACO (default): TheAutomatic's kernel set with its offline ACO records. On a\n"
                                      "synthetic test its New mode is closer to an RTX 50 card's output, LLPC's to an\n"
                                      "RTX 30's, and New and Fast cost about 10% less GPU time. Legacy runs the LLPC\n"
                                      "kernels with either choice (the same image, and faster there).\n"
                                      "LLPC: the kernels of OpenRR 0.1.7, compiled by the driver. Vulkan games run LLPC.\n"
                                      "Switching recreates OpenRR: a short hitch, the kernels are built again (a few\n"
                                      "seconds the first time) and the image starts over without history.\n"
                                      "RX 9000 only; saved with the INI.");
}

// The preset is the network: picking another one rebuilds OpenSR (the feature is recreated as on a resolution
// change), and the INI keeps it for the next launch
void MenuCommon::RenderOpenSrPresetCombo(RenderMenuContext& ctx)
{
    const char* presets[] = { "K", "L", "M" };
    const uint32_t wanted = OpenSr::PresetFromConfig();
    int preset = wanted == OSR_PRESET_M ? 2 : wanted == OSR_PRESET_L ? 1 : 0;
    ImGui::PushItemWidth(80.0f * ctx.menuResScale);
    if (ImGui::Combo("Preset", &preset, presets, 3) && uint32_t(preset) != wanted)
    {
        ctx.config->OpenSrPreset = presets[preset];
        // only this feature: another one (a Ray Reconstruction on OpenRR) would leave its provider
        ctx.state.RequestBackend(ctx.currentFeature->Handle()->Id, Upscaler::OpenSr);
    }
    ImGui::PopItemWidth();
    ShowTooltip("K: the lightest network. L and M: the newer ones, heavier on the GPU (L the heaviest).\n"
                "Switching rebuilds OpenSR in place: a short hitch, a few seconds the first time a preset\n"
                "runs (its kernels are built), and the image starts over without history.\n"
                "Saved with the INI for the next launch.");

    if (const auto version = OpenSr::OnlyK(); !version.empty())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, StatusWarn());
        ImGui::TextWrapped("This nvngx_dlss.dll (%s) has preset K only.\nL and M need version 310.5.3 or newer.",
                           version.c_str());
        ImGui::PopStyleColor();
    }
}

void MenuCommon::RenderActiveUpscalerSettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& currentFeature = ctx.currentFeature;
    auto& menuResScale = ctx.menuResScale;

    RenderUpscalerPicker(ctx);
    const bool usesDlssd = currentFeature->GetUpscalerType() == Upscaler::DLSSD;
    const bool rayReconstruction = state.rrHandles.contains(currentFeature->Handle()->Id);

    // Dx11 with Dx12
    if (state.api == DX11 && currentFeature->IsWithDx12())
    {
        ImGui::Spacing();
        if (auto ch = ScopedCollapsingHeader("Dx11 with Dx12 Settings"); ch.IsHeaderOpen())
        {
            ScopedIndent indent {};
            ImGui::Spacing();

            if (bool dontUseNTShared = config->DontUseNTShared.value_or_default();
                ImGui::Checkbox("Don't Use NTShared", &dontUseNTShared))
                config->DontUseNTShared = dontUseNTShared;

            ImGui::Spacing();
            ImGui::Spacing();
        }
    }

    if (state.api == Vulkan && currentFeature->IsWithDx12())
    {
        ImGui::Spacing();
        if (auto ch = ScopedCollapsingHeader("Vulkan with Dx12 Settings"); ch.IsHeaderOpen())
        {
            ScopedIndent indent {};
            ImGui::Spacing();

            if (bool inputsUseCopy = config->VulkanUseCopyForInputs.value_or_default();
                ImGui::Checkbox("Use CopyResource for Inputs", &inputsUseCopy))
                config->VulkanUseCopyForInputs = inputsUseCopy;

            if (bool outputUseCopy = config->VulkanUseCopyForOutput.value_or_default();
                ImGui::Checkbox("Use CopyResource for Output", &outputUseCopy))
                config->VulkanUseCopyForOutput = outputUseCopy;

            ImGui::Spacing();
            ImGui::Spacing();
        }
    }

    // UPSCALER SPECIFIC -----------------------------

    // XeSS -----------------------------
    if (currentBackend == Upscaler::XeSS && !usesDlssd)
    {
        ImGui::Spacing();
        if (auto ch = ScopedCollapsingHeader("XeSS Settings"); ch.IsHeaderOpen())
        {
            ScopedIndent indent {};
            ImGui::Spacing();

            const char* models[] = { "KPSS", "SPLAT", "MODEL_3", "MODEL_4", "MODEL_5", "MODEL_6" };
            auto configModes = config->NetworkModel.value_or_default();

            if (configModes < 0 || configModes > 5)
                configModes = 0;

            const char* selectedModel = models[configModes];

            if (ImGui::BeginCombo("Network Models", selectedModel))
            {
                for (int n = 0; n < 6; n++)
                {
                    if (ImGui::Selectable(models[n], (config->NetworkModel.value_or_default() == n)))
                    {
                        config->NetworkModel = n;
                        state.newBackend = SameBackend(currentBackend);
                        MARK_ALL_BACKENDS_CHANGED();
                    }
                }

                ImGui::EndCombo();
            }
            ShowTooltip("Likely doesn't do much");

            if (bool dbg = state.xessDebug; ImGui::Checkbox("Dump (Shift+Del)", &dbg))
                state.xessDebug = dbg;

            ImGui::SameLine(0.0f, 6.0f);
            int dbgCount = state.xessDebugFrames;

            ImGui::PushItemWidth(95.0f * menuResScale);
            if (ImGui::InputInt("frames", &dbgCount))
            {
                if (dbgCount < 4)
                    dbgCount = 4;
                else if (dbgCount > 999)
                    dbgCount = 999;

                state.xessDebugFrames = dbgCount;
            }

            ImGui::PopItemWidth();

            ImGui::Spacing();
            ImGui::Spacing();
        }
    }

    // OpenSR -----------------------------
    if (currentFeature->GetUpscalerType() == Upscaler::OpenSr)
    {
        ImGui::Spacing();
        if (auto ch = ScopedCollapsingHeader("OpenSR"); ch.IsHeaderOpen())
        {
            ScopedIndent indent {};
            ImGui::Spacing();

            {
                RenderOpenSrPresetCombo(ctx);

                if (OpenSr::PresetFromConfig() != OSR_PRESET_K)
                {
                    if (bool hist = config->OpenSrHistoryFilter.value_or_default(); ImGui::Checkbox("History filter", &hist))
                    {
                        config->OpenSrHistoryFilter = hist;
                        state.RequestBackend(currentFeature->Handle()->Id, Upscaler::OpenSr);
                    }
                    ShowTooltip("L and M: a more precise filter for the previous frames, about 0.4 ms slower\n"
                                "at 1080p Quality on an RX 9070 XT. Off: the earlier, faster filter.\n"
                                "Rebuilds OpenSR as the preset does.");

                    if (bool fast = config->OpenSrFast.value_or_default(); ImGui::Checkbox("Fast mode", &fast))
                    {
                        config->OpenSrFast = fast;
                        state.RequestBackend(currentFeature->Handle()->Id, Upscaler::OpenSr);
                    }
                    ShowTooltip("L and M: simpler maths inside the network, about 0.25 ms faster with the same\n"
                                "look. Off: the standard maths. Rebuilds OpenSR as the preset does.");
                }
            }

            if (OsrInfo info {}; OpenSr::Info(info))
            {
                ImGui::Text("Preset %s, network %ux%u", info.preset == OSR_PRESET_M   ? "M"
                                                        : info.preset == OSR_PRESET_L ? "L"
                                                                                      : "K",
                            info.network_width, info.network_height);
                ImGui::Text("GPU %.2f ms (average): copies %.2f, input %.2f, network %.2f, output %.2f",
                            info.gpu_ms_average, info.gpu_ms_parts[0], info.gpu_ms_parts[1], info.gpu_ms_parts[2],
                            info.gpu_ms_parts[3]);
                if (info.message[0] != 0)
                    ImGui::TextWrapped("%s", info.message);
            }

            if (state.api == Vulkan)
                ImGui::TextDisabled("OpenSR: %s", "experimental on Vulkan, in some games it costs several times its D3D12 time");

            ImGui::TextDisabled("Weights: %s", OpenSr::DlssShown().c_str());
            ImGui::Spacing();
            ImGui::Spacing();
        }
    }

    // OpenRR -----------------------------
    if (currentFeature->GetUpscalerType() == Upscaler::OpenNrRr)
    {
        ImGui::Spacing();
        if (auto ch = ScopedCollapsingHeader("OpenRR"); ch.IsHeaderOpen())
        {
            ScopedIndent indent {};
            ImGui::Spacing();

            RenderOpenRrModeCombo(ctx);

            // the NR hop and the backend choice are D3D12's; a Vulkan game runs on its own device
            if (currentFeature->Api() != API::Vulkan)
            {
                if (bool nrOn = config->OpenNrRrNrOnDenoised.value_or_default() == "display";
                    ImGui::Checkbox("NR on denoised image", &nrOn))
                    config->OpenNrRrNrOnDenoised = nrOn ? "display" : "off";
                ShowTooltip("mochizuki NR (NrBackend=mochizuki and its settings) on the denoised render-size image.\n"
                            "The NR goes onto the shown image from the first frame and is accumulated over frames as the\n"
                            "image is; the RR keeps its own history.");

                const char* nrImages[] = { "Denoised", "Output (experiment)" };
                int nrImage = config->OpenNrRrNrImage.value_or_default() == "output" ? 1 : 0;
                ImGui::PushItemWidth(150.0f * menuResScale);
                if (ImGui::Combo("NR image", &nrImage, nrImages, 2))
                    config->OpenNrRrNrImage = nrImage == 1 ? "output" : "denoised";
                ImGui::PopItemWidth();
                ShowTooltip("What the NR reads, D3D12 backend.\n"
                            "Denoised: the network's image before its temporal post; the change is kept with RR's own\n"
                            "vectors and gates.\n"
                            "Output: RR's finished picture at the render size, without jitter; the change goes back on\n"
                            "that picture with a history on OptiScaler's side.");

                float deltaRate = config->OpenNrRrNrDeltaRate.value_or_default();
                ImGui::PushItemWidth(150.0f * menuResScale);
                if (ImGui::SliderFloat("NR delta rate", &deltaRate, .01f, 1.f, "%.2f"))
                    config->OpenNrRrNrDeltaRate = deltaRate;
                ImGui::PopItemWidth();
                ShowTooltip("Denoised: how fast the NR follows the frame while the camera moves.\n"
                            "Lower is steadier and slower to follow. 0.30 is the behaviour before 0.05.");

                const char* backends[] = { "Auto", "D3D12", "Vulkan" };
                const auto backendName = config->OpenNrRrBackend.value_or_default();
                int backend = backendName == "d3d12" ? 1 : backendName == "vulkan" ? 2 : 0;

                ImGui::PushItemWidth(150.0f * menuResScale);
                if (ImGui::Combo("Backend", &backend, backends, 3))
                {
                    config->OpenNrRrBackend = backend == 1 ? "d3d12" : backend == 2 ? "vulkan" : "auto";
                    // the runtime picks its backend at creation
                    state.newBackend = currentBackend;
                    MARK_SHOWN_BACKENDS_CHANGED();
                }
                ImGui::PopItemWidth();
                ShowTooltip("D3D12: the network runs on the game's own device, recorded into its command list\n"
                            "(no second device, no copies through shared memory, no queue crossings).\n"
                            "Vulkan: the network runs on a Vulkan device of its own beside the game.\n"
                            "Auto: D3D12 when the runtime's check on this GPU and driver passes, otherwise Vulkan.\n"
                            "Changing it recreates OpenRR.");
            }

            if (ImGui::TreeNode("Guides"))
            {
                if (bool useMask = config->OpenNrRrUseDisocclusionMask.value_or_default();
                    ImGui::Checkbox("Use disocclusion mask", &useMask))
                    config->OpenNrRrUseDisocclusionMask = useMask;
                ShowTooltip("Feeds the game's DLSS.DisocclusionMask to the network, as DLSS-RR does.\n"
                            "Diagnostic: turn it off to see whether trails or ghosting change.");

                if (bool invertMask = config->OpenNrRrInvertDisocclusionMask.value_or_default();
                    ImGui::Checkbox("Invert disocclusion mask", &invertMask))
                    config->OpenNrRrInvertDisocclusionMask = invertMask;
                ShowTooltip("Diagnostic: reads the mask as 1 - mask (DLSS-RR takes it as it is).\n"
                            "Only does something while the mask is in use.");

                if (bool clampMask = config->OpenNrRrClampDisocclusionMask.value_or_default();
                    ImGui::Checkbox("Clamp disocclusion mask to 0..1", &clampMask))
                    config->OpenNrRrClampDisocclusionMask = clampMask;
                ShowTooltip("Keeps the mask in 0..1 before the network sees it (after the invert).\n"
                            "Some games (Resident Evil Requiem) write values up to 3000, which DLSS-RR takes as they are\n"
                            "and which leave trails and shimmering here. Only does something while the mask is in use.");

                if (float maskScale = config->OpenNrRrDisocclusionMaskScale.value_or_default();
                    ImGui::SliderFloat("Mask scale", &maskScale, 1e-4f, 1.0f, "%.6f", ImGuiSliderFlags_Logarithmic))
                    config->OpenNrRrDisocclusionMaskScale = maskScale;
                ShowTooltip("Multiplies the disocclusion mask before the invert and the clamp (1 = as the game gives it).\n"
                            "Lower it until thin moving objects stay solid without rain trails.\n"
                            "Ctrl+click to type a value.");
                const std::pair<const char*, float> scalePresets[] = { { "1", 1.0f },
                                                                       { "0.1", 0.1f },
                                                                       { "0.01", 0.01f },
                                                                       { "1/3000", 1.0f / 3000.0f } };
                for (int i = 0; i < 4; i++)
                {
                    if (i)
                        ImGui::SameLine();
                    if (ImGui::SmallButton(scalePresets[i].first))
                        config->OpenNrRrDisocclusionMaskScale = scalePresets[i].second;
                }

                if (bool useSss = config->OpenNrRrUseSssGuide.value_or_default(); ImGui::Checkbox("Use SSS guide", &useSss))
                    config->OpenNrRrUseSssGuide = useSss;
                ShowTooltip("Feeds the game's subsurface scattering guide (or ColorBeforeFog) to the network, as DLSS-RR does.\n"
                            "Diagnostic: turn it off to see whether skin or trails change.\n"
                            "opennr_rr.log gets a summary of what the game puts in the mask and the guide every 3 s.");
                const char* sssClamps[] = { "As given", "Clamp negatives (max 0)", "Clamp to 0..1" };
                if (int sssClamp = std::clamp(config->OpenNrRrClampSssGuide.value_or_default(), 0, 2);
                    ImGui::Combo("SSS guide values", &sssClamp, sssClamps, 3))
                    config->OpenNrRrClampSssGuide = sssClamp;
                ShowTooltip("A workaround, not a fix: some games send negative values in the SSS guide on purpose (RE "
                            "Requiem on glass) and DLSS-RR takes them as they are.\n"
                            "Clamping can calm noise on that glass, and can also change skin.\n"
                            "Needs OpenRR with the SSS clamp (an older runtime ignores it).");

                // the other DLSS-D inputs rr2 reads, each used when the game gives it (the log's inventory says which)
                const struct { CustomOptional<bool>* opt; const char* label; const char* tip; } extras[] = {
                    { &config->OpenNrRrUseResponsivityMask, "Use responsivity mask",
                      "Feeds the game's DLSSD.ResponsivityMask to the network, as DLSS-RR does.\n"
                      "Diagnostic: turn it off to see whether ghosting or smearing change." },
                    { &config->OpenNrRrUseColorBeforeTransparency, "Use colour before transparency",
                      "Feeds the game's DLSSD.ColorBeforeTransparency to the network, as DLSS-RR does.\n"
                      "Diagnostic: turn it off to see whether glass, water or particles change." },
                    { &config->OpenNrRrUseDepthOfFieldGuide, "Use depth of field guide",
                      "Feeds the game's DLSSD.DepthOfFieldGuide to the network, as DLSS-RR does.\n"
                      "Diagnostic: turn it off to see whether out-of-focus areas change." },
                    { &config->OpenNrRrUseReflectionMotionVectors, "Use reflection motion vectors",
                      "Takes the game's GBuffer.SpecularMvec for how reflections move, as DLSS-RR does,\n"
                      "instead of deriving it from depth, normals and the hit distance.\n"
                      "Diagnostic: turn it off to see whether reflections smear or lag." },
                    { &config->OpenNrRrUseLayerOpacityAndMotion, "Use transparency layer opacity and motion",
                      "Takes the transparency layer's own opacity and motion vectors when the game gives them, as DLSS-RR does.\n"
                      "Diagnostic: turn it off to see whether particles or transparent effects change." },
                };
                for (const auto& e : extras)
                {
                    if (bool on = e.opt->value_or_default(); ImGui::Checkbox(e.label, &on))
                        *e.opt = on;
                    ShowTooltip(e.tip);
                }
                ImGui::TreePop();
            }

            if (const auto nrStatus = OpenNrRr::DenoisedNrStatus(); !nrStatus.empty())
                ImGui::TextWrapped("NR: %s", MenuLocale::Status(nrStatus).c_str());

            if (OnrRrInfo info {}; OpenNrRr::Info(info))
            {
                const char* stateName = info.state == ONR_RR_STATE_READY      ? "ready"
                                        : info.state == ONR_RR_STATE_BUILDING ? "building"
                                                                              : "failed";
                const int fastLine = OpenNrRr::FastModeState();
                ImGui::Text("State: %s, GPU %.2f ms (average), mode %s", MenuLocale::Text(stateName), info.gpu_ms_average,
                            MenuLocale::Text(fastLine == 1   ? "New"
                                             : fastLine == 4 ? "Fast (experimental)"
                                             : fastLine == 2 ? "New, building"
                                             : fastLine == 3 ? "New not available"
                                                             : "Legacy"));
                ImGui::Text("Running on: %s",
                            MenuLocale::Text(info.backend == ONR_RR_BACKEND_D3D12         ? "D3D12 (the game's command list)"
                                             : info.backend == ONR_RR_BACKEND_VULKAN_HOST ? "Vulkan (the game's command buffer)"
                                                                                          : "Vulkan"));
                if (info.backend == ONR_RR_BACKEND_VULKAN && info.backend_message[0] != 0)
                    ImGui::TextWrapped("D3D12 not used: %s", info.backend_message);
                ImGui::Text("Kernels: %s", info.compiler == 2   ? MenuLocale::Text("ACO (Legacy: LLPC)")
                                           : info.compiler == 1 ? "ACO"
                                                                : "LLPC");
                if (info.compiler_message[0] != 0)
                    ImGui::TextWrapped("ACO not used: %s", info.compiler_message);

                if (info.message[0] != 0)
                    ImGui::TextWrapped("%s", info.message);

                ImGui::TextDisabled("Weights: %s", info.weights_source);
            }

            ImGui::Spacing();
            ImGui::Spacing();
        }
    }

    // FSR Ray Regeneration version mismatch warning
    {
        const bool isDenoiserInstalled = FfxApiProxy::IsDenoiserReady();
        const feature_version rrVer = isDenoiserInstalled ? FfxApiProxy::VersionDx12_RR() : feature_version {};
        const feature_version rrImplemented = FfxApiProxy::VersionImplemented_RR();
        const bool isDenoiserReady = isDenoiserInstalled && rrVer.major > 0;

        if (isDenoiserReady && !FfxApiProxy::IsDenoiserApiImplementedDx12())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 180, 50, 255));

            ImGui::Text("[Warning] FSR-RR version mismatch | Installed: %d.%d.%d | Expected: %d.%d.%d", rrVer.major,
                        rrVer.minor, rrVer.patch, rrImplemented.major, rrImplemented.minor, rrImplemented.patch);

            ImGui::PopStyleColor();
        }
    }

    // FSR Ray Regeneration

    if (currentFeature->GetUpscalerType() == Upscaler::FSR_RR)

    {

        if (auto ch = ScopedCollapsingHeader("FSR-RR"); ch.IsHeaderOpen())

        {
            bool useAmdDefaults = config->FfxDenoiserUseAmdDefaults.value_or_default();

            if (ImGui::Checkbox("Use AMD Default Tuning", &useAmdDefaults))

                config->FfxDenoiserUseAmdDefaults = useAmdDefaults;

            if (ImGui::IsItemHovered())

                ImGui::SetTooltip(

                    "A/B reference. Pushes the baseline RR queries from AMD for the six\n"

                    "keys below instead of this fork's tuning. Takes effect immediately,\n"

                    "no context recreation. Your slider values are kept and restored when\n"

                    "you switch back.\n"

                    "AMD's actual numbers are printed to the log at context creation as\n"

                    "\"[RR_DIAG] configure baseline\".");

            ImGui::BeginDisabled(useAmdDefaults);

            if (float v = config->FfxDenoiserDisocThreshold.value_or_default();

                ImGui::SliderFloat("Disocclusion Threshold", &v, 1e-2f, 1.0f))

                config->FfxDenoiserDisocThreshold = v;

            if (ImGui::IsItemHovered())

                ImGui::SetTooltip(

                    "Controls how sensitive the denoiser is to newly revealed areas when objects "

                    "move.\n"

                    "Lower: More sensitive - better handles moving objects, but may cause flickering.\n"

                    "Higher: Less sensitive - reduces flickering, but may cause ghosting or light "

                    "smearing.");

            if (float v = config->FfxDenoiserCrossBlNormStr.value_or_default();

                ImGui::SliderFloat("Cross Bilateral Normal Strength", &v, 0, 1))

                config->FfxDenoiserCrossBlNormStr = v;

            if (ImGui::IsItemHovered())

                ImGui::SetTooltip(

                    "Controls how strongly the denoiser preserves edges based on surface angles.\n"

                    "Higher: Keeps edges sharper and prevents blurring across surface boundaries.\n"

                    "Too high: May introduce noise or artifacts on complex surfaces.");

            if (float v = config->FfxDenoiserStabilityBias.value_or_default();

                ImGui::SliderFloat("Temporal Stability Bias", &v, 0.1f, 0.9f))

                config->FfxDenoiserStabilityBias = v;

            if (ImGui::IsItemHovered())

                ImGui::SetTooltip(

                    "Controls how much the denoiser blends previous frames with the current frame.\n"

                    "Higher: Smoother, less noisy image, but may cause ghosting or loss of fine "

                    "detail.\n"

                    "Lower: More responsive and detailed, but may show noise or a boiling effect.");

            if (float v = config->FfxDenoiserMaxRadiance.value_or_default();

                ImGui::SliderFloat("Max Radiance", &v, 10, 65500.0f))

                config->FfxDenoiserMaxRadiance = v;

            if (ImGui::IsItemHovered())

                ImGui::SetTooltip(

                    "Lower: More aggressive firefly removal, but may dim bright highlights.\n"

                    "Higher: Preserves bright lights better, but may allow fireflies and noise "

                    "through.");

            if (float v = config->FfxDenoiserRadianceClip.value_or_default();

                ImGui::SliderFloat("Radiance Clip Deviation", &v, 1, 500))

                config->FfxDenoiserRadianceClip = v;

            if (ImGui::IsItemHovered())

                ImGui::SetTooltip(

                    "Controls tolerance for bright spots relative to their surroundings.\n"

                    "Lower: Aggressively removes fireflies and noise, but may dim small intense light "

                    "sources.\n"

                    "Higher: Better preserves specular highlights and glowing surfaces, but allows "

                    "more noise.");

            if (float v = config->FfxDenoiserGaussKernRelax.value_or_default();

                ImGui::SliderFloat("Gaussian Kernel Relaxation", &v, 0, 1))

                config->FfxDenoiserGaussKernRelax = v;

            if (ImGui::IsItemHovered())

                ImGui::SetTooltip(

                    "Controls how the smoothing filter adapts to surface details.\n"

                    "Higher: Filter stretches more to follow surface geometry, reducing rippling and "

                    "banding on smooth surfaces.\n"

                    "Lower: Slightly sharper with weaker smoothing on large surfaces, may increase banding and "
                    "rippling.\n");

            ImGui::EndDisabled();

            if (useAmdDefaults)

                ImGui::TextDisabled(

                    "AMD baseline active - sliders above show the fork values, not what is applied");

            if (float v = std::clamp(

                    config->FfxDenoiserDebugDepthMax.value_or_default(), 0.001f, 1024.0f);

                ImGui::SliderFloat("Debug Linear Depth Max", &v, 0.001f, 1024.0f, "%.3f",

                                   ImGuiSliderFlags_Logarithmic))

                config->FfxDenoiserDebugDepthMax = v;

            if (ImGui::IsItemHovered())

                ImGui::SetTooltip(

                    "RR 1.2 option controlling the maximum used to normalize AMD's linear-depth "

                    "debug view.\n"

                    "This does not change the dispatch passthrough depth bounds.");

            if (ImGui::Button("Reset"))
            {
                // Config owns the FSR-RR default profile and the
                // context-recreation rules; keeping an assignment
                // list here would silently miss every setting
                // added later.
                if (config->ResetFfxDenoiserSettings())
                {
                    state.newBackend = currentBackend;
                    MARK_SHOWN_BACKENDS_CHANGED();
                }
            }

            // The denoiser's own tunables, the debug views and the live resource
            // inspector are set once, or read while diagnosing a frame, and having
            // them on the page buried the handful of controls that are actually
            // tuned per title. They live in their own window now.
            if (ImGui::Button("Advanced Settings...", ImVec2(-FLT_MIN, 0.0f)))
                _showRRAdvancedWindow = true;

            if (_showRRAdvancedWindow)
            {
                ImGui::SetNextWindowSize(ImVec2(560.0f, 640.0f), ImGuiCond_FirstUseEver);
                if (ImGui::Begin("FSR-RR Advanced Settings", &_showRRAdvancedWindow,
                                 ImGuiWindowFlags_NoSavedSettings))
                {
                    ImGui::SeparatorText("Optional Inputs");

                    // Each of these binds a resource the title may or may not
                    // publish. All three are inert when it publishes nothing, which
                    // is why they sit here rather than behind another switch.
                    if (bool useTitleDepth = config->FfxDenoiserUseTitleLinearDepth.value_or_default();
                        ImGui::Checkbox("Use Title Linear Depth", &useTitleDepth))
                        config->FfxDenoiserUseTitleLinearDepth = useTitleDepth;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Prefer the title's own linearised view depth over the one\n"
                                          "derived from its depth buffer and projection. Off by\n"
                                          "default: the derived path is the one every title so far has\n"
                                          "been validated against. The TitleLinearDepthDiff view shows\n"
                                          "whether the title's field agrees; changing this resets\n"
                                          "temporal history.");

                    if (float v = config->FfxDenoiserResponsivityThreshold.value_or_default();
                        ImGui::SliderFloat("Responsivity Threshold", &v, 0.0f, 1.0f, "%.3f"))
                        config->FfxDenoiserResponsivityThreshold = v;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Where the title's per-pixel responsivity hint crosses this\n"
                                          "value, the pixel's specular radiance is published through the\n"
                                          "spatial path instead of being denoised temporally - the same\n"
                                          "exit the removed motion test used, driven by the title's own\n"
                                          "statement instead of a measurement. 0 (the default) disables\n"
                                          "the test. Check the InResponsivityMask view is not black\n"
                                          "before trusting a threshold; the probe prints the field's\n"
                                          "polarity.");

                    if (bool responsivityInvert = config->FfxDenoiserResponsivityInvert.value_or_default();
                        ImGui::Checkbox("Responsivity Invert", &responsivityInvert))
                        config->FfxDenoiserResponsivityInvert = responsivityInvert;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Which side of the threshold counts as unstable. Whether a\n"
                                          "title writes responsive as 0 or as 1 is its own property,\n"
                                          "not something this code can know. Inert while the threshold\n"
                                          "is 0.");

                    // Everything below is inert without this, and so are the two
                    // probe readbacks in the pipeline: they copy nine render
                    // targets between them and write a line per number.
                    if (bool diagnostics = config->FfxDenoiserDiagnostics.value_or_default();
                        ImGui::Checkbox("Diagnostics (probe readbacks)", &diagnostics))
                        config->FfxDenoiserDiagnostics = diagnostics;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip(
                            "Records the probe readbacks and their log lines: the conversion's inputs\n"
                            "and outputs, and the frame-wide shares reported\n"
                            "beside them. Off by default - seven render-target copies per probe, and an\n"
                            "always-on probe filled the log with a gigabyte of it in one session. The\n"
                            "numbers this reports are how every tuning decision in this fork was made,\n"
                            "so turn it on before changing a floor or handover parameter.");

                    ImGui::Separator();

                    constexpr const char* signalTypes[] = { "Auto", "Direct", "Indirect" };

                    if (int signalType = config->FfxDenoiserDiffuseSignalType.has_value()

                                             ? std::clamp(config->FfxDenoiserDiffuseSignalType.value(), 0, 1) + 1

                                             : 0;

                        ImGui::Combo("Diffuse Signal", &signalType, signalTypes, IM_ARRAYSIZE(signalTypes)))

                    {

                        if (signalType == 0)

                            config->FfxDenoiserDiffuseSignalType.reset();

                        else

                            config->FfxDenoiserDiffuseSignalType = signalType - 1;

                        state.newBackend = currentBackend;

                        MARK_SHOWN_BACKENDS_CHANGED();
                    }

                    if (ImGui::IsItemHovered())

                        ImGui::SetTooltip(

                            "Classifies the converted diffuse lighting for RR 1.2.\n"

                            "Changing this recreates the denoiser context.\n"

                            "Auto locks to Indirect when the first validated frame supplies a\n"

                            "diffuse ray length; otherwise it locks to Direct, since Indirect\n"

                            "Diffuse reads that length from its alpha and has nothing to work\n"

                            "from without it.\n"

                            "The source is combined lighting, so both explicit choices remain\n"

                            "experimental.");

                    constexpr const char* specularSignalTypes[] = {

                        "Auto", "Direct", "Indirect"

                    };

                    if (int signalType = config->FfxDenoiserSpecularSignalType.has_value()

                                             ? std::clamp(config->FfxDenoiserSpecularSignalType.value(), 0, 1) + 1

                                             : 0;

                        ImGui::Combo("Specular Signal", &signalType, specularSignalTypes,

                                     IM_ARRAYSIZE(specularSignalTypes)))

                    {

                        if (signalType == 0)

                            config->FfxDenoiserSpecularSignalType.reset();

                        else

                            config->FfxDenoiserSpecularSignalType = signalType - 1;

                        state.newBackend = currentBackend;

                        MARK_SHOWN_BACKENDS_CHANGED();
                    }

                    if (ImGui::IsItemHovered())

                        ImGui::SetTooltip(

                            "Classifies the converted specular lighting for RR 1.2.\n"

                            "Changing this recreates the denoiser context.\n"

                            "Auto locks to Indirect when the first validated frame has a specular\n"

                            "hit-distance guide; otherwise it locks to Direct.\n"

                            "Use this to compare Direct and Indirect handling of mirror reflections.\n"

                            "Indirect Specular consumes the available specular ray hit distance; Direct ignores "
                            "it.");

                    constexpr const char* depthInputTypes[] = {

                        "Auto (NGX)", "Linear", "Hardware"

                    };

                    if (int depthInput = config->FfxDenoiserHardwareDepth.has_value()

                                             ? (config->FfxDenoiserHardwareDepth.value() ? 2 : 1)

                                             : 0;

                        ImGui::Combo("Depth Input", &depthInput, depthInputTypes,

                                     IM_ARRAYSIZE(depthInputTypes)))

                    {

                        if (depthInput == 0)

                            config->FfxDenoiserHardwareDepth.reset();

                        else

                            config->FfxDenoiserHardwareDepth = depthInput == 2;
                    }

                    if (ImGui::IsItemHovered())

                        ImGui::SetTooltip(

                            "How the game's depth buffer is interpreted.\n"

                            "Auto trusts a depth-stencil resource over the title's declaration,\n"

                            "then the DLSS.Use.HW.Depth declaration, then the resource flags,\n"

                            "and finally assumes Hardware. The log reports which rule fired.\n\n"

                            "A title that supplies hardware depth without declaring it makes RR\n"

                            "see a scene about one unit deep: the linear-depth debug view goes\n"

                            "black and disocclusion stops working. Set Hardware if you see that.\n"

                            "Applied immediately; changing it resets temporal history.");

                    if (bool viewSpaceNormals =

                            config->FfxDenoiserNormalsInViewSpace.value_or_default();

                        ImGui::Checkbox("Input Normals Are View Space", &viewSpaceNormals))

                    {

                        config->FfxDenoiserNormalsInViewSpace = viewSpaceNormals;

                        state.newBackend = currentBackend;

                        MARK_SHOWN_BACKENDS_CHANGED();
                    }

                    if (ImGui::IsItemHovered())

                        ImGui::SetTooltip(

                            "Disabled (default): treats the supplied normal texture as world-space.\n"

                            "Enabled: converts view-space normals to world-space before RR.\n"

                            "Changing this recreates the active backend to discard temporal history.");

                    // Ambient and specular occlusion are hidden rather than

                    // removed. Both are already inert - AO defaults off and SO

                    // has no semantic Streamline tag to activate from - so the

                    // controls only added noise to a menu that is being used

                    // for panel tuning. The backend plumbing is untouched, so

                    // restoring them is a matter of putting this block back.

                    ImGui::SeparatorText("Debug");

                    bool internalDebugViews =

                        config->FfxDenoiserInternalDebugViews.value_or_default();

                    if (ImGui::Checkbox("Enable AMD Internal Debug Views", &internalDebugViews))

                    {

                        config->FfxDenoiserInternalDebugViews = internalDebugViews;

                        if (!internalDebugViews)

                            config->FfxDenoiserDebugMode = 0;

                        // FFX_DENOISER_ENABLE_DEBUGGING is a context-creation flag.

                        state.newBackend = currentBackend;

                        MARK_SHOWN_BACKENDS_CHANGED();
                    }

                    if (ImGui::IsItemHovered())

                        ImGui::SetTooltip(

                            "Recreates the RR context with AMD's internal diagnostics enabled.\n"

                            "Debug output uses a dedicated RGBA16_FLOAT UAV and may increase VRAM use.\n"

                            "Leave this disabled during normal play.");

                    if (!state.ffxDenoiserDebugModes.empty())

                    {

                        uint64_t ffxDenoiseDebugMode = config->FfxDenoiserDebugMode.value_or_default();

                        const char* currentEnum = state.ffxDenoiserDebugModeNames[ffxDenoiseDebugMode];

                        if (ImGui::BeginCombo("Debug View", currentEnum))

                        {

                            static char filter[255] = "";

                            // Auto focus search

                            if (ImGui::IsWindowAppearing())

                                ImGui::SetKeyboardFocusHere();

                            ImGui::InputTextWithHint("##Filter", "Search...", filter, IM_ARRAYSIZE(filter));

                            ImGui::Separator();

                            // Checks if the entry with the given name matches the filter - case insensitive

                            const auto GetIsInFilter = [](std::string_view haystack,
                                                          std::string_view needle) -> bool

                            {
                                if (needle.empty())

                                    return true;

                                else

                                {

                                    const auto charPredicate = [](unsigned char a, unsigned char b)

                                    { return std::tolower(a) == std::tolower(b); };

                                    const auto& result = std::search

                                        (

                                            haystack.begin(), haystack.end(),

                                            needle.begin(), needle.end(),

                                            charPredicate

                                        );

                                    return result != haystack.end();
                                }
                            };

                            // Debug view list - these are getting slightly out of hand

                            for (const uint64_t dbgMode : state.ffxDenoiserDebugModes)

                            {

                                const char* name = state.ffxDenoiserDebugModeNames[dbgMode];

                                // If it's not in the filter, don't show it

                                if (!GetIsInFilter(name, filter))

                                    continue;

                                bool isSelected = (dbgMode == ffxDenoiseDebugMode);

                                const bool needsInternalDebugViews =

                                    std::string_view(name) == "DebugOverview";

                                ImGui::BeginDisabled(needsInternalDebugViews && !internalDebugViews);

                                if (ImGui::Selectable(name, isSelected))

                                    config->FfxDenoiserDebugMode = dbgMode;

                                ImGui::EndDisabled();

                                if (isSelected)

                                    ImGui::SetItemDefaultFocus();
                            }

                            ImGui::EndCombo();
                        }

                        if (currentEnum && std::string_view(currentEnum) == "DebugOverview")

                        {

                            constexpr const char* rrDebugViewports[] = {

                                "Overview",

                                "0 - Motion Vectors",

                                "1 - Motion Vectors Z",

                                "2 - Linear Depth",

                                "3 - Normals",

                                "4 - Reprojected Confidence",

                                "5 - Reprojected UV",

                                "6 - View Centered Position",

                                "7 - Virtual Hit Position",

                                "8 - NN Input 0",

                                "9 - NN Input 1",

                                "10 - NN Input 2",

                                "11 - Composed Luma",

                            };

                            int viewport =

                                std::clamp(config->FfxDenoiserDebugViewport.value_or_default(), -1, 11);

                            int selection = viewport + 1;

                            if (ImGui::Combo("AMD Debug Layout", &selection, rrDebugViewports,

                                             IM_ARRAYSIZE(rrDebugViewports)))

                                config->FfxDenoiserDebugViewport = selection - 1;

                            if (ImGui::IsItemHovered())

                                ImGui::SetTooltip(

                                    "Select Overview or one of AMD's fullscreen RR 1.2 diagnostics.\n"

                                    "Virtual Hit Position validates camera data and specular ray distance\n"

                                    "for low-roughness reflections.");
                        }

                        if (currentEnum &&

                            (std::string_view(currentEnum) == "DenoisedDirectDiffuseSignal" ||

                             std::string_view(currentEnum) == "DenoisedIndirectDiffuseSignal"))

                        {

                            ShowHelpMarker(

                                "Select the matching Direct or Indirect option under Diffuse Signal.\n"

                                "A magenta view means the debug view and active diffuse signal type do not match.");
                        }

                        if (currentEnum &&

                            (std::string_view(currentEnum) == "DenoisedDirectSpecSignal" ||

                             std::string_view(currentEnum) == "DenoisedIndirectSpecSignal"))

                        {

                            ShowHelpMarker(

                                "RR specular-network output remodulated with the actual bounded,\n"

                                "surface-stabilized type-1 material split supplied to the denoiser.");
                        }
                    }

                    if (ImGui::TreeNode("Streamline RR Signal Probe"))

                    {

                        const uint32_t renderWidth = currentFeature ? currentFeature->RenderWidth() : 0;

                        const uint32_t renderHeight = currentFeature ? currentFeature->RenderHeight() : 0;

                        const RRSignalTagDiagnostics diagnostics =

                            StreamlineHooks::getRRSignalTagDiagnostics();

                        ImGui::TextWrapped(

                            "Read-only probe for Streamline emissive, diffuse, specular, shadow, "

                            "ambient-occlusion and hint tags. A half-width candidate confirms only the "

                            "layout, not its phase. Shadow tags still need light metadata; hints are not "

                            "RR signals.");

                        if (diagnostics.generation == 0)

                            ImGui::TextDisabled("No matching Streamline resource tags observed yet.");

                        for (size_t i = 0; i < diagnostics.resources.size(); ++i)

                        {

                            const auto signal = static_cast<RRTaggedSignal>(i);

                            const auto& diagnostic = diagnostics.resources[i];

                            const char* signalName = StreamlineHooks::getRRTaggedSignalName(signal);

                            if (!diagnostic.observed)

                            {

                                ImGui::TextDisabled("%s: not observed", signalName);

                                continue;
                            }

                            if (!diagnostic.present)

                            {

                                ImGui::TextDisabled("%s: cleared (updates: %llu)", signalName,

                                                    static_cast<unsigned long long>(diagnostic.updateCount));

                                continue;
                            }

                            const std::string formatName =

                                std::string(magic_enum::enum_name(diagnostic.format));

                            const char* checkerboard =

                                StreamlineHooks::getRRCheckerboardAssessment(

                                    signal, diagnostic, renderWidth, renderHeight);

                            const bool preferredFormat =

                                StreamlineHooks::isRRPreferredTagFormat(signal, diagnostic.format);

                            ImGui::Text(

                                "%s: %ux%u, %s (%u), %s",

                                signalName, diagnostic.effectiveWidth, diagnostic.effectiveHeight,

                                formatName.empty() ? "UNKNOWN" : formatName.c_str(),

                                static_cast<uint32_t>(diagnostic.format), checkerboard);

                            if (ImGui::IsItemHovered())

                            {

                                ImGui::SetTooltip(

                                    "Debug name: %s\n"

                                    "Pointer: %p\n"

                                    "Native size: %llux%u\n"

                                    "Effective extent: [%u,%u] %ux%u\n"

                                    "State: 0x%X | Flags: 0x%X\n"

                                    "Mips: %u | Arrays: %u | Samples: %u\n"

                                    "Frame: %u | Updates: %llu\n"

                                    "Preferred RR format: %s (%s)",

                                    diagnostic.debugName.empty() ? "(unnamed)" :

                                                                 diagnostic.debugName.c_str(),

                                    diagnostic.resourceAddress,

                                    static_cast<unsigned long long>(diagnostic.nativeWidth),

                                    diagnostic.nativeHeight,

                                    diagnostic.extentLeft, diagnostic.extentTop,

                                    diagnostic.effectiveWidth, diagnostic.effectiveHeight,

                                    diagnostic.state, static_cast<uint32_t>(diagnostic.resourceFlags),

                                    diagnostic.mipLevels, diagnostic.arraySize, diagnostic.sampleCount,

                                    diagnostic.frameIndex,

                                    static_cast<unsigned long long>(diagnostic.updateCount),

                                    StreamlineHooks::getRRPreferredTagFormat(signal),

                                    preferredFormat ? "match" : "different");
                            }
                        }

                        if (ImGui::TreeNode("Complete Streamline Tag Inventory"))

                        {

                            const SLTagInventoryDiagnostics inventory =

                                StreamlineHooks::getSLTagInventoryDiagnostics();

                            ImGui::TextWrapped(

                                "Every Streamline resource tag observed by OptiScaler. Unknown/custom IDs "

                                "are retained numerically. This is useful for finding signals that are not "

                                "covered by the named RR candidates above.");

                            if (inventory.resources.empty())

                            {

                                ImGui::TextDisabled("No Streamline resource tags observed yet.");
                            }

                            else

                            {

                                ImGui::Text("Observed tag types: %zu", inventory.resources.size());
                            }

                            for (const auto& entry : inventory.resources)

                            {

                                const auto& resource = entry.resource;

                                const char* typeName =

                                    StreamlineHooks::getSLBufferTypeName(entry.type);

                                if (!resource.present)

                                {

                                    ImGui::TextDisabled(

                                        "%u (%s): cleared", entry.type, typeName);

                                    continue;
                                }

                                const std::string formatName =

                                    std::string(magic_enum::enum_name(resource.format));

                                ImGui::Text(

                                    "%u (%s): %ux%u, %s",

                                    entry.type, typeName,

                                    resource.effectiveWidth, resource.effectiveHeight,

                                    formatName.empty() ? "UNKNOWN" : formatName.c_str());

                                if (ImGui::IsItemHovered())

                                {

                                    ImGui::SetTooltip(

                                        "Debug name: %s\n"

                                        "Pointer: %p\n"

                                        "Native size: %llux%u\n"

                                        "Effective extent: [%u,%u] %ux%u\n"

                                        "State: 0x%X | Flags: 0x%X\n"

                                        "Mips: %u | Arrays: %u | Samples: %u\n"

                                        "Frame: %u | Updates: %llu",

                                        resource.debugName.empty() ? "(unnamed)" :

                                                                   resource.debugName.c_str(),

                                        resource.resourceAddress,

                                        static_cast<unsigned long long>(resource.nativeWidth),

                                        resource.nativeHeight,

                                        resource.extentLeft, resource.extentTop,

                                        resource.effectiveWidth, resource.effectiveHeight,

                                        resource.state,

                                        static_cast<uint32_t>(resource.resourceFlags),

                                        resource.mipLevels, resource.arraySize, resource.sampleCount,

                                        resource.frameIndex,

                                        static_cast<unsigned long long>(resource.updateCount));
                                }
                            }

                            ImGui::TreePop();
                        }

                        if (ImGui::TreeNode("NGX Pointer Inventory"))

                        {

                            const RRNGXPointerDiagnostics ngxInventory =

                                StreamlineHooks::getRRNGXPointerDiagnostics();

                            ImGui::TextWrapped(

                                "Pointer-valued NGX parameters visible to the RR backend. Exact D3D12 "

                                "resources include texture metadata. Opaque pointers are listed by key and "

                                "address only because they may be matrices, callbacks, or other objects.");

                            if (!ngxInventory.tableInspectable)

                            {

                                ImGui::TextDisabled(

                                    "The current NGX parameter table cannot be safely enumerated.");
                            }

                            else if (ngxInventory.parameters.empty())

                            {

                                ImGui::TextDisabled("No pointer-valued NGX parameters observed.");
                            }

                            else

                            {

                                ImGui::Text(

                                    "Pointer parameters: %zu", ngxInventory.parameters.size());
                            }

                            for (const auto& parameter : ngxInventory.parameters)

                            {

                                const char* kind = "opaque pointer";

                                if (parameter.kind == RRNGXPointerKind::D3D12Resource)

                                    kind = "D3D12 resource";

                                else if (parameter.kind == RRNGXPointerKind::D3D11Resource)

                                    kind = "D3D11 resource";

                                if (!parameter.present)

                                {

                                    ImGui::TextDisabled(

                                        "%s: null (%s)", parameter.name.c_str(), kind);

                                    continue;
                                }

                                if (parameter.kind != RRNGXPointerKind::D3D12Resource)

                                {

                                    ImGui::Text(

                                        "%s: %s (not dereferenced)",

                                        parameter.name.c_str(), kind);
                                }

                                else

                                {

                                    const std::string formatName =

                                        std::string(magic_enum::enum_name(parameter.format));

                                    ImGui::Text(

                                        "%s: %llux%u, %s",

                                        parameter.name.c_str(),

                                        static_cast<unsigned long long>(parameter.nativeWidth),

                                        parameter.nativeHeight,

                                        formatName.empty() ? "UNKNOWN" : formatName.c_str());
                                }

                                if (ImGui::IsItemHovered())

                                {

                                    ImGui::SetTooltip(

                                        "Kind: %s\n"

                                        "Pointer: %p\n"

                                        "Dimension: %u | Flags: 0x%X\n"

                                        "Mips: %u | Arrays: %u | Samples: %u\n"

                                        "Updates: %llu",

                                        kind, parameter.address,

                                        static_cast<uint32_t>(parameter.dimension),

                                        static_cast<uint32_t>(parameter.resourceFlags),

                                        parameter.mipLevels, parameter.arraySize,

                                        parameter.sampleCount,

                                        static_cast<unsigned long long>(

                                            parameter.updateCount));
                                }
                            }

                            ImGui::TreePop();
                        }

                        if (ImGui::TreeNode("RR Resource Inspector"))

                        {

                            ImGui::TextWrapped(

                                "Live diagnostic browser for full-resolution shader-readable textures. "

                                "It tracks completed GPU write transitions and keeps selection attached to "

                                "the resource pointer across refreshes. D3D12 event names identify the "

                                "nearest producing pass when the game emits markers; this is correlation "

                                "evidence, not a semantic guarantee. Producer PSO IDs correlate resources "

                                "with the graphics or compute pipeline that wrote them. It never inserts "

                                "resource barriers.");

                            bool inspectorEnabled = ResTrack_Dx12::IsRRResourceInspectorEnabled();

                            if (ImGui::Checkbox("Enable Resource Inspector", &inspectorEnabled))

                            {

                                ResTrack_Dx12::SetRRResourceInspectorEnabled(inspectorEnabled);

                                if (inspectorEnabled && renderWidth > 0 && renderHeight > 0)

                                    ResTrack_Dx12::RefreshRRResourceCandidates(renderWidth, renderHeight);
                            }

                            if (inspectorEnabled)

                            {

                                std::vector<RRResourceCandidate> candidates =

                                    ResTrack_Dx12::GetRRResourceCandidates();

                                const auto isRecentlyWritten =

                                    [](const RRResourceCandidate& candidate, int maxAge)
                                {
                                    return candidate.writeObserved &&

                                           candidate.writeAgeFrames <=

                                               static_cast<uint64_t>(std::max(maxAge, 0));
                                };

                                const size_t activeCount = static_cast<size_t>(std::count_if(

                                    candidates.begin(), candidates.end(),

                                    [&](const RRResourceCandidate& candidate)
                                    {
                                        return isRecentlyWritten(

                                            candidate, _rrInspectorMaxWriteAge);
                                    }));

                                ImGui::Text(

                                    "Live: %zu / %zu", activeCount, candidates.size());

                                ImGui::SameLine();

                                if (ImGui::Button("Open Large Live Inspector"))

                                    _showRRResourceInspectorWindow = true;

                                ImGui::Checkbox(

                                    "Active only", &_rrInspectorActiveOnly);

                                ImGui::SameLine();

                                ImGui::Checkbox(

                                    "Emissive pass only", &_rrInspectorEmissivePassOnly);

                                ImGui::SameLine();

                                ImGui::SetNextItemWidth(130.0f);

                                ImGui::SliderInt(

                                    "Max write age", &_rrInspectorMaxWriteAge, 1, 30,

                                    "%d frames");

                                if (_rrInspectorPsoFilter != 0)

                                {

                                    ImGui::Text(

                                        "Producer filter: PSO #%llu",

                                        static_cast<unsigned long long>(

                                            _rrInspectorPsoFilter));

                                    ImGui::SameLine();

                                    if (ImGui::SmallButton("Clear PSO Filter"))

                                        _rrInspectorPsoFilter = 0;
                                }

                                int selectedIndex = ResTrack_Dx12::GetRRResourceCandidateIndex();

                                if (!candidates.empty())

                                    selectedIndex = std::clamp(

                                        selectedIndex, 0, static_cast<int>(candidates.size()) - 1);

                                else

                                    selectedIndex = 0;

                                const char* previewLabel = "No candidates observed";

                                std::string selectedLabel;

                                if (!candidates.empty())

                                {

                                    const RRResourceCandidate& selected = candidates[selectedIndex];

                                    const auto formatName = magic_enum::enum_name(selected.format);

                                    selectedLabel = std::format(

                                        "[{}] {:X} | {} | {}ch",

                                        selectedIndex,

                                        reinterpret_cast<uintptr_t>(selected.resourceAddress),

                                        formatName.empty() ? "UNKNOWN" : formatName,

                                        selected.channelCount);

                                    previewLabel = selectedLabel.c_str();
                                }

                                if (ImGui::BeginCombo("Candidate Texture", previewLabel))

                                {

                                    for (int index = 0; index < static_cast<int>(candidates.size()); ++index)

                                    {

                                        const RRResourceCandidate& candidate = candidates[index];

                                        const auto formatName = magic_enum::enum_name(candidate.format);

                                        if (_rrInspectorActiveOnly &&

                                            !isRecentlyWritten(

                                                candidate, _rrInspectorMaxWriteAge))

                                        {

                                            continue;
                                        }

                                        if (_rrInspectorEmissivePassOnly &&

                                            !candidate.emissivePassMatch)

                                        {

                                            continue;
                                        }

                                        if (_rrInspectorPsoFilter != 0 &&

                                            candidate.producerPsoId !=

                                                _rrInspectorPsoFilter)

                                        {

                                            continue;
                                        }

                                        const std::string activity =

                                            candidate.writeObserved

                                                ? std::format(

                                                      "age {} / interval {}",

                                                      candidate.writeAgeFrames,

                                                      candidate.lastWriteInterval)

                                                : "never written";

                                        const std::string label = std::format(

                                            "[{}] {:X} | {} | {}ch | PSO #{} | {} | {}",

                                            index,

                                            reinterpret_cast<uintptr_t>(candidate.resourceAddress),

                                            formatName.empty() ? "UNKNOWN" : formatName,

                                            candidate.channelCount,

                                            candidate.producerPsoId,

                                            candidate.computeReadable ? "ready" :

                                                                      (candidate.stateKnown ? "not readable"
                                                                                            : "state unknown"),

                                            activity);

                                        const bool selected = index == selectedIndex;

                                        if (ImGui::Selectable(label.c_str(), selected))

                                        {

                                            selectedIndex = index;

                                            ResTrack_Dx12::SetRRResourceCandidateIndex(index);
                                        }

                                        if (selected)

                                            ImGui::SetItemDefaultFocus();
                                    }

                                    ImGui::EndCombo();
                                }

                                static constexpr const char* kChannels[] = { "R", "G", "B", "A" };

                                const uint32_t currentChannel =

                                    ResTrack_Dx12::GetRRResourceChannel();

                                int channel = static_cast<int>(currentChannel);

                                int availableChannels = 4;

                                if (!candidates.empty())

                                    availableChannels = static_cast<int>(

                                        std::max(candidates[selectedIndex].channelCount, 1u));

                                channel = std::clamp(channel, 0, availableChannels - 1);

                                if (channel != static_cast<int>(currentChannel))

                                    ResTrack_Dx12::SetRRResourceChannel(

                                        static_cast<uint32_t>(channel));

                                if (ImGui::Combo("Preview Channel", &channel, kChannels, availableChannels))

                                    ResTrack_Dx12::SetRRResourceChannel(static_cast<uint32_t>(channel));

                                float viewScale = ResTrack_Dx12::GetRRResourceViewScale();

                                if (ImGui::SliderFloat(

                                        "Preview Scale", &viewScale, 0.01f, 16.0f, "%.2fx",

                                        ImGuiSliderFlags_Logarithmic))

                                {

                                    ResTrack_Dx12::SetRRResourceViewScale(viewScale);
                                }

                                if (!candidates.empty())

                                {

                                    const RRResourceCandidate& selected = candidates[selectedIndex];

                                    ImGui::Text(

                                        "Size: %llux%u | SRV/UAV/RTV: %u/%u/%u",

                                        static_cast<unsigned long long>(selected.width), selected.height,

                                        selected.srvViews, selected.uavViews, selected.rtvViews);

                                    if (selected.writeObserved)

                                    {

                                        ImGui::Text(

                                            "Last write: %llu frames ago | cadence: %llu | "

                                            "written frames: %llu",

                                            static_cast<unsigned long long>(

                                                selected.writeAgeFrames),

                                            static_cast<unsigned long long>(

                                                selected.lastWriteInterval),

                                            static_cast<unsigned long long>(

                                                selected.writtenFrameCount));
                                    }

                                    else

                                    {

                                        ImGui::TextDisabled(

                                            "No completed write observed since tracking began.");
                                    }

                                    if (!selected.stateKnown)

                                    {

                                        ImGui::TextDisabled(

                                            "Preview unavailable: state not observed yet. Move the camera "

                                            "or change graphics settings to make the texture transition.");
                                    }

                                    else if (!selected.computeReadable)

                                    {

                                        ImGui::TextDisabled(

                                            "Preview unavailable: state 0x%X is not readable by the compute pass "
                                            "that builds the preview.",

                                            static_cast<uint32_t>(selected.state));
                                    }

                                    else

                                    {

                                        ImGui::TextColored(

                                            ImVec4(0.4f, 1.0f, 0.4f, 1.0f),

                                            "Preview ready (state 0x%X)",

                                            static_cast<uint32_t>(selected.state));
                                    }

                                    if (selected.lastWritePass.empty())

                                    {

                                        ImGui::TextDisabled(

                                            "Producing pass: no D3D12 marker associated yet.");
                                    }

                                    else if (selected.emissivePassMatch)

                                    {

                                        ImGui::TextColored(

                                            ImVec4(1.0f, 0.45f, 0.9f, 1.0f),

                                            "Producing pass (emissive match): %s",

                                            selected.lastWritePass.c_str());
                                    }

                                    else

                                    {

                                        ImGui::TextWrapped(

                                            "Producing pass: %s",

                                            selected.lastWritePass.c_str());
                                    }

                                    if (selected.producerPsoId == 0)

                                    {

                                        ImGui::TextDisabled(

                                            "Producer PSO: unresolved.");
                                    }

                                    else

                                    {

                                        const char* producerKind =

                                            selected.producerKind == 1 ? "Graphics" :

                                            selected.producerKind == 2 ? "Compute"
                                            :

                                            selected.producerKind == 3 ? "Stream"
                                                                       :

                                                                       "Unknown";

                                        if (selected.producerAmbiguous)

                                        {

                                            ImGui::TextColored(

                                                ImVec4(1.0f, 0.7f, 0.25f, 1.0f),

                                                "Producer PSO: %s #%llu, hash 0x%llX, "

                                                "%llu hits (%u candidates, ambiguous)",

                                                producerKind,

                                                static_cast<unsigned long long>(

                                                    selected.producerPsoId),

                                                static_cast<unsigned long long>(

                                                    selected.producerPsoHash),

                                                static_cast<unsigned long long>(

                                                    selected.producerHitCount),

                                                selected.producerCount);
                                        }

                                        else

                                        {

                                            ImGui::Text(

                                                "Producer PSO: %s #%llu, hash 0x%llX, "

                                                "%llu hits (%u candidates)",

                                                producerKind,

                                                static_cast<unsigned long long>(

                                                    selected.producerPsoId),

                                                static_cast<unsigned long long>(

                                                    selected.producerPsoHash),

                                                static_cast<unsigned long long>(

                                                    selected.producerHitCount),

                                                selected.producerCount);
                                        }

                                        if (ImGui::SmallButton("Filter Selected PSO"))

                                            _rrInspectorPsoFilter =

                                                selected.producerPsoId;
                                    }
                                }

                                if (ImGui::Button("Refresh Candidates") &&

                                    renderWidth > 0 && renderHeight > 0)

                                {

                                    ResTrack_Dx12::RefreshRRResourceCandidates(

                                        renderWidth, renderHeight);
                                }

                                ImGui::SameLine();

                                if (ImGui::Button("Preview Selected"))

                                {

                                    for (const uint64_t mode : state.ffxDenoiserDebugModes)

                                    {

                                        const char* name = state.ffxDenoiserDebugModeNames[mode];

                                        if (name && std::string_view(name) == "ResourceInspector")

                                        {

                                            config->FfxDenoiserDebugMode = mode;

                                            break;
                                        }
                                    }
                                }

                                ImGui::SameLine();

                                if (ImGui::Button("Log Resource Snapshot"))

                                {

                                    ResTrack_Dx12::LogRRScalarResourceCandidates(

                                        renderWidth, renderHeight);
                                }

                                ImGui::SameLine();

                                if (ImGui::Button("Log Emissive Pass Snapshot"))

                                {

                                    ResTrack_Dx12::LogRREmissivePassSnapshot(

                                        renderWidth, renderHeight);
                                }

                                ImGui::SameLine();

                                if (ImGui::Button("Log PSO Snapshot"))

                                {

                                    ResTrack_Dx12::LogRRPsoProducerSnapshot(

                                        renderWidth, renderHeight);
                                }
                            }

                            ImGui::TreePop();
                        }

                        if (ImGui::Button("Log Probe Snapshot"))

                        {

                            StreamlineHooks::logRRSignalTagDiagnostics(renderWidth, renderHeight);

                            StreamlineHooks::logSLTagInventoryDiagnostics(renderWidth, renderHeight);

                            StreamlineHooks::logRRNGXPointerDiagnostics();
                        }

                        ImGui::SameLine();

                        if (ImGui::Button("Reset Probe"))

                        {

                            StreamlineHooks::resetRRSignalTagDiagnostics();

                            StreamlineHooks::resetRRInputInventoryDiagnostics();
                        }

                        ImGui::TreePop();
                    }

                    ImGui::SeparatorText("Floor Filter");

                    if (float v = config->FfxDenoiserFloorClampSmoothing.value_or_default();
                        ImGui::SliderFloat("Floor Ceiling Clamp", &v, 0, 1))
                        config->FfxDenoiserFloorClampSmoothing = v;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Opt-in energy guard on the floor/raw clamp: the floor may not\n"
                                          "exceed the raw, so the share that does is replaced with a low\n"
                                          "pass of the raw sample. That replacement is the raw's own\n"
                                          "noise, and the skip signal publishes it unfiltered - so this\n"
                                          "puts grain back on exactly the pixels it clamps. Averaging the\n"
                                          "ceiling attenuates it but cannot remove it, because an average\n"
                                          "of the raw still carries the raw's noise. 0.0 - the default -\n"
                                          "leaves the floor unclamped and closes the residual instead,\n"
                                          "which removes the grain rather than reducing it. Watch\n"
                                          "SkipRawInject to see the pixels the clamp takes.");

                    if (float v = config->FfxDenoiserFloorNormalSharpness.value_or_default();
                        ImGui::SliderFloat("Floor Normal Sharpness", &v, 0, 64))
                        config->FfxDenoiserFloorNormalSharpness = v;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Exponent on the floor filter's normal edge-stopping weight. Higher\n"
                                          "stops harder at creases and silhouettes; 0.0 disables the term.");

                    if (float v = config->FfxDenoiserFloorAlbedoGuide.value_or_default();
                        ImGui::SliderFloat("Floor Albedo Guide", &v, 0, 1))
                        config->FfxDenoiserFloorAlbedoGuide = v;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Releases the floor's luminance edge stop where diffuse albedo says\n"
                                          "two taps share a material, so shadows and reflections reach the\n"
                                          "denoiser instead of being captured into the floor and returned\n"
                                          "blurred. 0.0 restores the previous behaviour.");

                    if (float v = config->FfxDenoiserFloorLumSymmetry.value_or_default();
                        ImGui::SliderFloat("Floor Luma Symmetry", &v, 0, 1))
                        config->FfxDenoiserFloorLumSymmetry = v;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Makes the floor's luminance test symmetric between centre and tap.\n"
                                          "The centre-only form routes the two sides of one bright edge\n"
                                          "differently, one into the skip path and one into the denoiser.\n"
                                          "0.0 restores the previous behaviour.");

                    if (float v = config->FfxDenoiserFloorGrazingSharpness.value_or_default();
                        ImGui::SliderFloat("Floor Grazing Sharpness", &v, 0, 32))
                        config->FfxDenoiserFloorGrazingSharpness = v;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Extra normal edge stop in proportion to screen-space surface slope,\n"
                                          "where the one-pixel depth gradient is least reliable.\n"
                                          "0.0 disables the term.");

                    if (float v = config->FfxDenoiserFloorEnvelopeBias.value_or_default();
                        ImGui::SliderFloat("Floor Envelope Bias", &v, 0, 1))
                        config->FfxDenoiserFloorEnvelopeBias = v;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s",
                                          "How far each a-trous pass returns a downward-biased estimate\n"
                                          "instead of the bilateral mean, which bounds the floor below the\n"
                                          "raw colour rather than letting it drift above it. Off by default:\n"
                                          "the crossing it removes measures about 0.1% of a typical frame,\n"
                                          "with spikes in views where detail boost lifts the floor.\n"
                                          "Floor Detail Boost is the knob that fixes a soft floor.");

                    ImGui::SeparatorText("Floor Correction");

                    if (float v = config->FfxDenoiserCorrelationBias.value_or_default();

                        ImGui::SliderFloat("Correlation Bias", &v, 0, 1))

                        config->FfxDenoiserCorrelationBias = v;

                    // Supplying the diffuse ray length is no longer a user

                    // decision: the diffuse signal's Auto mode resolves from

                    // whether that length exists, so exposing a switch that

                    // could contradict the classification only invited a

                    // configuration where Indirect Diffuse was selected and

                    // then starved of the input it reads.

                    if (float v = config->FfxDenoiserFloorIsolation.value_or_default();

                        ImGui::SliderFloat("Floor Isolation", &v, 0, 1))

                        config->FfxDenoiserFloorIsolation = v;

                    if (float v = config->FfxDenoiserBiasMaskStrength.value_or_default();
                        ImGui::SliderFloat("Bias Mask Strength", &v, 0, 1))
                        config->FfxDenoiserBiasMaskStrength = v;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Routes pixels flagged by the DLSS bias mask (particles, alpha\n"
                                          "layers, animated and video textures) around the denoiser via the\n"
                                          "floor and skip signal. 0.0 restores the previous behaviour.\n"
                                          "Has no effect on titles that provide no mask.");

                    if (float v = config->FfxDenoiserFloorDetailBoost.value_or_default();
                        ImGui::SliderFloat("Floor Detail Boost", &v, 0, 1))
                        config->FfxDenoiserFloorDetailBoost = v;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Pushes the floor filter's high-frequency luminance residual back\n"
                                          "into the floor on its final pass, so texture microcontrast reaches\n"
                                          "the output through the skip signal instead of the denoiser.\n"
                                          "0.0 restores the previous behaviour.");

                    if (float v = std::clamp(

                            config->FfxDenoiserRoughnessFloor.value_or_default(), 0.0f, 1.0f);

                        ImGui::SliderFloat("Roughness Addition", &v, 0.0f, 1.0f, "%.4f"))

                        config->FfxDenoiserRoughnessFloor = v;

                    if (ImGui::IsItemHovered())

                        ImGui::SetTooltip(

                            "Roughness added privately for exact-zero (type-1) surfaces only.\n"

                            "RR reads exact zero as a perfect mirror and reprojects it through a\n"

                            "virtual hit position it cannot reconstruct; lifting the value gives the\n"

                            "denoiser something it can filter instead. 0.0000 disables the addition.\n"

                            "The game G-buffer and the exact-zero classification are unchanged - this\n"

                            "value never leaves the RR input.");

                    const char* floorHandoverModes[] = { "Off", "Zero Roughness", "Full Image" };

                    int floorHandover = std::clamp(config->FfxDenoiserFloorHandover.value_or_default(), 0, 2);

                    if (ImGui::Combo("Floor Handover", &floorHandover, floorHandoverModes, 3))

                        config->FfxDenoiserFloorHandover = floorHandover;

                    if (ImGui::IsItemHovered())

                        ImGui::SetTooltip(

                            "Grafts the floor's high frequency detail onto RR's low frequencies,\n"

                            "in composition, for the pixels the mode selects. Because the two paths\n"

                            "are combined after denoising, nothing is removed from the denoiser's\n"

                            "input - which is what lets this widen past the zero-roughness pixels\n"

                            "it was written for.\n"

                            "  Zero Roughness: exact-zero (type-1) surfaces only. RR reads exact\n"

                            "zero roughness as a perfect mirror and reprojects it through a virtual\n"

                            "hit position it cannot reconstruct without a specular ray length.\n"

                            "  Full Image: every pixel. Keeps spatial detail that the denoiser\n"

                            "attenuates, at the cost of the detail filter running everywhere.");

                    if (float v = std::clamp(

                            config->FfxDenoiserFloorHandoverStrength.value_or_default(), 0.0f, 1.0f);

                        ImGui::SliderFloat("Handover Strength", &v, 0.0f, 1.0f, "%.3f"))

                        config->FfxDenoiserFloorHandoverStrength = v;

                    if (ImGui::IsItemHovered())

                        ImGui::SetTooltip(

                            "Scales the graft weight, so the handover can be applied partially.\n"

                            "1.000 is the full graft and 0.000 is inert.");

                    ImGui::BeginDisabled(floorHandover == 0);

                    if (float v = std::clamp(

                            config->FfxDenoiserFloorHandoverDetail.value_or_default(), 0.0f, 1.0f);

                        ImGui::SliderFloat("Handover Detail", &v, 0.0f, 1.0f, "%.3f"))

                        config->FfxDenoiserFloorHandoverDetail = v;

                    if (ImGui::IsItemHovered())

                        ImGui::SetTooltip(

                            "How far the handover moves from the floor toward the detail filter.\n"

                            "0.0: the floor's 5x5 full median and a-trous result. Isotropic, so it\n"

                            "erases strokes thinner than about 3 pixels - this is what removes panel\n"

                            "text and blends the original colours.\n"

                            "1.0: entirely the filter selected below.");

                    if (float v = std::clamp(

                            config->FfxDenoiserFloorHandoverAnchorClamp.value_or_default(), 0.0f, 4.0f);

                        ImGui::SliderFloat("Handover Anchor", &v, 0.0f, 4.0f, "%.2f"))

                        config->FfxDenoiserFloorHandoverAnchorClamp = v;

                    if (ImGui::IsItemHovered())

                        ImGui::SetTooltip(

                            "Bounds the handover to RR's local distribution, in standard deviations.\n"

                            "The handover path is purely spatial, so it filters a fresh noise\n"

                            "realization every frame and flickers even on a static scene - no blend\n"

                            "can fix that, since a mix inherits the instability of whichever side is\n"

                            "unstable. RR's output is temporally stable, so clamping to its\n"

                            "neighbourhood lends that stability without lending its blur: values\n"

                            "already inside the range pass untouched.\n"

                            "Lower clamps harder. 0 is off.");

                    if (float v = std::clamp(

                            config->FfxDenoiserFloorHandoverCorrelationMix.value_or_default(), 0.0f, 1.0f);

                        ImGui::SliderFloat("Handover Agreement", &v, 0.0f, 1.0f, "%.2f"))

                        config->FfxDenoiserFloorHandoverCorrelationMix = v;

                    if (ImGui::IsItemHovered())

                        ImGui::SetTooltip(

                            "Follows per-pixel agreement between the two paths instead of handing\n"

                            "over every type-1 pixel equally. Whether RR damaged a pixel is a\n"

                            "per-pixel fact, so one flat weight is the wrong instrument for it.\n"

                            "Where the two agree structurally the choice is moot and RR wins on\n"

                            "stability; where they diverge, RR removed something the floor kept,\n"

                            "which is the case the handover exists for. 0 is off.");

                    ImGui::EndDisabled();
                }
                ImGui::End();
            }
        }
    }
    constexpr auto fsr3DebugViewTooltip = "Top left: Dilated Motion Vectors\n"
                                          "Top middle: Protected Areas\n"
                                          "Top right: Dilated Depth\n"
                                          "Middle: Upscaled frame\n"
                                          "Bottom left: Disocclusion mask\n"
                                          "Bottom middle: Reactiveness\n"
                                          "Bottom right: Detail Protection Takedown";

    // FFX -----------------
    if (!usesDlssd && (currentBackend == Upscaler::FFX || currentBackend == Upscaler::FFX_on12))
    {
        const auto customName = CustomProviders::Selected(state.api, currentBackend);
        const auto customUpscaler = SelectedCustomFfx(customName, currentBackend, state.api);
        auto& upscalerIndex = config->FfxUpscalerIndexFor(customName);

        // A custom upscaler only has a list once it got loaded
        if (auto versions = customName.empty()          ? GetFfxVersionList(currentBackend, state.api)
                            : customUpscaler != nullptr ? &customUpscaler->versions
                                                        : nullptr;
            versions != nullptr && !versions->names.empty())
        {
            ImGui::Spacing();

            const int ffxIndex = upscalerIndex.value_or_default();
            auto currentName =
                ffxIndex >= 0 && ffxIndex < versions->names.size() ? StrFmt("FSR %s", versions->names[ffxIndex]) : "";

            ImGui::PushItemWidth(150.0f * menuResScale);

            if (ImGui::BeginCombo("FFX Upscaler", currentName.c_str()))
            {
                for (auto n : FfxVersionsNewestFirst(*versions))
                {
                    if (ImGui::Selectable(StrFmt("FSR %s##%d", versions->names[n], n).c_str(), ffxIndex == n) &&
                        ffxIndex != n)
                    {
                        upscalerIndex = n;
                        state.newBackend = SameBackend(currentBackend);
                        MARK_ALL_BACKENDS_CHANGED();
                    }
                }

                ImGui::EndCombo();
            }

            ImGui::PopItemWidth();

            ShowTooltip("List of upscalers reported by FFX SDK");
        }

        auto majorFsrVersion = currentFeature->Version().major;

        if (majorFsrVersion >= 4)
        {
            ImGui::Spacing();

            // Colorspaces
            const char* colorSpaces[] = { "Linear (Default)", "Non-Linear", "Non-Linear sRGB", "Non-Linear PQ" };
            int currentColorSpace = 0;
            if (config->FsrNonLinearPQ.value_or_default())
                currentColorSpace = 3;
            else if (config->FsrNonLinearSRGB.value_or_default())
                currentColorSpace = 2;
            else if (config->FsrNonLinearColorSpace.value_or_default())
                currentColorSpace = 1;

            ImGui::SetNextItemWidth(150.0f * menuResScale);
            if (ImGui::Combo("Input Color Space", &currentColorSpace, colorSpaces, IM_ARRAYSIZE(colorSpaces)))
            {
                bool isSrgb = (currentColorSpace == 2);
                bool isPq = (currentColorSpace == 3);

                config->FsrNonLinearSRGB = isSrgb;
                config->FsrNonLinearPQ = isPq;

                if (isSrgb || isPq)
                {
                    config->FsrNonLinearColorSpace.set_volatile_value(true);
                }
                else if (currentColorSpace == 1) // Just non-Linear
                {
                    config->FsrNonLinearColorSpace = true;
                }
                else // Linear
                {
                    config->FsrNonLinearColorSpace = false;
                }

                state.newBackend = SameBackend(currentBackend);
                MARK_ALL_BACKENDS_CHANGED();
            }
            ShowTooltip("Select the input color space that the game uses.\n"
                        "Non-Linear / sRGB: Might improve FSR4 upscaling quality, might increase ghosting.\n"
                        "PQ: Rarest, might increase ghosting and break lights.");

            // FSR 4 Presets
            const char* presets[] = {
                "Default", "Preset 0", "Preset 1", "Preset 2", "Preset 3", "Preset 4", "Preset 5"
            };
            int currentPresetIdx = config->Fsr4Preset.has_value() ? config->Fsr4Preset.value() + 1 : 0;

            if (currentPresetIdx < 0 || currentPresetIdx >= IM_ARRAYSIZE(presets))
                currentPresetIdx = 0;

            ImGui::SetNextItemWidth(150.0f * menuResScale);
            if (ImGui::Combo("FSR4 Preset", &currentPresetIdx, presets, IM_ARRAYSIZE(presets)))
            {
                if (currentPresetIdx == 0)
                    config->Fsr4Preset.reset();
                else
                    config->Fsr4Preset = currentPresetIdx - 1;

                state.newBackend = SameBackend(currentBackend);
                MARK_ALL_BACKENDS_CHANGED();
            }
            ShowTooltip("Each internal FSR4 preset is tuned for a specific resolution.\n"
                        "Selecting an FSR4 preset won't change the in-game\nupscaler preset!!!\n\n"
                        "Preset 0 is meant for FSR Native AA\n"
                        "Preset 1 is meant for Quality/Ultra Quality\n"
                        "Preset 2 is meant for Balanced\n"
                        "Preset 3 is meant for Performance\n"
                        "Preset 4 is meant for DRS\n"
                        "Preset 5 is meant for Ultra Performance");

            // Display the active preset right next to the combo box instead of using a table
            // The active preset can be left over from another module, so a custom one checks its own hook
            ImGui::SameLine();
            if (customUpscaler != nullptr && !FSR4Presets::IsModuleHooked(customUpscaler->module.dll))
                ImGui::TextDisabled("(Failed to hook)");
            else if (state.currentFsr4Preset.has_value())
                ImGui::TextDisabled("(Active: %d)", state.currentFsr4Preset.value());
            else if (FSR4Presets::IsAnyModuleHooked())
                ImGui::TextColored(StatusWarn(), "(Potential FSR3 fallback)");
            else
                ImGui::TextDisabled("(Failed to hook)");

            // FSR 4 Models of the module running the selected upscaler, only listed when the GPU can run more than one
            HMODULE upscalerModule = nullptr;
            if (customUpscaler != nullptr)
                upscalerModule = customUpscaler->module.dll;
            else if (auto versions = GetFfxVersionList(currentBackend, state.api);
                     versions != nullptr && config->FfxUpscalerIndex.value_or_default() >= 0 &&
                     config->FfxUpscalerIndex.value_or_default() < versions->ids.size())
            {
                auto versionId = versions->ids[config->FfxUpscalerIndex.value_or_default()];

                if (versions == &state.ffxUpscalerVersionsDx12)
                    upscalerModule = FfxApiProxy::UpscalerModule(versionId);
                else if (versions == &state.ffxUpscalerVersionsVk)
                    upscalerModule = FfxApiProxy::UpscalerModuleVk(versionId);
            }

            if (auto models = FSR4Models::SelectableModels(upscalerModule); !models.empty())
            {
                auto& selectedModel = config->Fsr4Model;
                auto selectedName = selectedModel.has_value() ? FSR4Models::Name(selectedModel.value()) : "Auto";
                bool modelChanged = false;

                ImGui::SetNextItemWidth(150.0f * menuResScale);
                if (ImGui::BeginCombo("FSR4 Model", selectedName))
                {
                    if (ImGui::Selectable("Auto", !selectedModel.has_value()) && selectedModel.has_value())
                    {
                        selectedModel.reset();
                        modelChanged = true;
                    }

                    for (auto model : models)
                    {
                        if (ImGui::Selectable(FSR4Models::Name(model), selectedModel == model) &&
                            selectedModel != model)
                        {
                            selectedModel = model;
                            modelChanged = true;
                        }
                    }

                    ImGui::EndCombo();
                }

                if (modelChanged)
                {
                    state.newBackend = SameBackend(currentBackend);
                    MARK_ALL_BACKENDS_CHANGED();
                }

                ShowTooltip("FSR 4 network to run.\n"
                            "Auto lets FFX pick the best one the GPU supports.");

                ImGui::SameLine();
                if (auto activeModel = FSR4Models::ActiveModel(upscalerModule))
                    ImGui::TextDisabled("(Active: %s)", FSR4Models::Name(*activeModel));
                else
                    ImGui::TextColored(StatusWarn(), "(Potential FSR3 fallback)");
            }
        }

        if (majorFsrVersion >= 3)
        {
            ImGui::Spacing();

            bool debugView = config->FsrDebugView.value_or_default();
            if (ImGui::Checkbox("Upscaler Debug View", &debugView))
            {
                config->FsrDebugView = debugView;

                // FSR 4's debug view requires backend reinit
                if (majorFsrVersion > 3)
                {
                    state.newBackend = SameBackend(currentBackend);
                    MARK_ALL_BACKENDS_CHANGED();
                }
            }

            if (majorFsrVersion > 3)
            {
                ShowTooltip("Top left: Dilated Motion Vectors\n"
                            "Top right: Predicted Blend Factor");
            }
            else
            {
                ShowTooltip(fsr3DebugViewTooltip);
            }

            if (majorFsrVersion > 3)
            {
                ImGui::SameLine(0.0f, 20.0f * menuResScale);
                bool fsr4wm = config->Fsr4EnableWatermark.value_or_default();
                if (ImGui::Checkbox("Watermark", &fsr4wm))
                {
                    LOG_DEBUG("FSR4 Watermark set to {}", fsr4wm);
                    config->Fsr4EnableWatermark = fsr4wm;
                    Util::SetFlagEnvVar(L"MLSR-WATERMARK", fsr4wm);

                    // The driver reads the variable on context creation
                    state.newBackend = SameBackend(currentBackend);
                    MARK_ALL_BACKENDS_CHANGED();
                }
            }
        }

        if (currentFeature->Version() >= feature_version { 3, 1, 1 } &&
            currentFeature->Version() < feature_version { 4, 0, 0 })
        {
            ImGui::Spacing();

            if (currentFeature != nullptr)
            {
                ImGui::Text("FSR 3.1 Presets:");

                ImGui::SameLine(0.0f, 6.0f);

                // This will be applied by default
                if (ImGui::Button("Stability"))
                {
                    config->FsrVelocity = 0.5f;
                    config->FsrReactiveScale = 0.333f;
                    config->FsrShadingScale = 0.5f;
                    config->FsrAccAddPerFrame = 0.333f;
                    config->FsrMinDisOccAcc = 0.0f;
                }

                ImGui::SameLine(0.0f, 6.0f);

                if (ImGui::Button("Motion"))
                {
                    config->FsrVelocity = 1.0f;
                    config->FsrReactiveScale = 0.666f;
                    config->FsrShadingScale = 1.0f;
                    config->FsrAccAddPerFrame = 0.166f;
                    config->FsrMinDisOccAcc = 0.0f;
                }

                ImGui::SameLine(0.0f, 6.0f);

                if (ImGui::Button("Default"))
                {
                    config->FsrVelocity = 1.0f;
                    config->FsrReactiveScale = 1.0f;
                    config->FsrShadingScale = 1.0f;
                    config->FsrAccAddPerFrame = 0.333f;
                    config->FsrMinDisOccAcc = -0.333f;
                }
            }

            ImGui::Spacing();

            if (auto ch = ScopedCollapsingHeader("FSR 3 Upscaler Manual Tuning"); ch.IsHeaderOpen())
            {
                ScopedIndent indent {};
                ImGui::Spacing();
                ImGui::Spacing();

                ImGui::PushItemWidth(220.0f * menuResScale);

                float velocity = config->FsrVelocity.value_or_default();
                if (ImGui::SliderFloat("Velocity Factor", &velocity, 0.00f, 1.0f, "%.2f"))
                    config->FsrVelocity = velocity;

                ShowTooltip("Value of 0.0f can improve temporal stability of bright pixels\n"
                            "Lower values are more stable with ghosting\n"
                            "Higher values are more pixelly, but less ghosting");

                if (currentFeature->Version() >= feature_version { 3, 1, 4 })
                {
                    // Reactive Scale
                    float reactiveScale = config->FsrReactiveScale.value_or_default();
                    if (ImGui::SliderFloat("Reactive Scale", &reactiveScale, 0.0f, 1.0f, "%.3f"))
                        config->FsrReactiveScale = reactiveScale;

                    ShowTooltip("Meant for development purpose to test if\n"
                                "writing a larger value to reactive mask, reduces ghosting.");

                    // Shading Scale
                    float shadingScale = config->FsrShadingScale.value_or_default();
                    if (ImGui::SliderFloat("Shading Scale", &shadingScale, 0.0f, 1.0f, "%.3f"))
                        config->FsrShadingScale = shadingScale;

                    ShowTooltip("Increasing this scales FSR3.1 computed shading\n"
                                "change value at read to have higher reactiveness.");

                    // Accumulation Added Per Frame
                    float accAddPerFrame = config->FsrAccAddPerFrame.value_or_default();
                    if (ImGui::SliderFloat("Acc. Added Per Frame", &accAddPerFrame, 0.0f, 1.0f, "%.3f"))
                        config->FsrAccAddPerFrame = accAddPerFrame;

                    ShowTooltip("Corresponds to amount of accumulation added per frame\n"
                                "at pixel coordinate where disocclusion occured or when\n"
                                "reactive mask value is > 0.0f. Decreasing this and \n"
                                "drawing the ghosting object (IE no mv) to reactive mask \n"
                                "with value close to 1.0f can decrease temporal ghosting.\n"
                                "Decreasing this could result in more thin feature pixels flickering.");

                    // Min Disocclusion Accumulation
                    float minDisOccAcc = config->FsrMinDisOccAcc.value_or_default();
                    if (ImGui::SliderFloat("Min. Disocclusion Acc.", &minDisOccAcc, -1.0f, 1.0f, "%.3f"))
                        config->FsrMinDisOccAcc = minDisOccAcc;

                    ShowTooltip("Increasing this value may reduce white pixel temporal\n"
                                "flickering around swaying thin objects that are disoccluding \n"
                                "one another often. Too high value may increase ghosting.");
                }

                ImGui::PopItemWidth();

                ImGui::Spacing();
                ImGui::Spacing();
            }
        }
    }

    // FSR 3.1 Dx11 -----------------
    if (!usesDlssd && currentBackend == Upscaler::FSR31)
    {
        ImGui::Spacing();

        bool debugView = config->FsrDebugView.value_or_default();
        if (ImGui::Checkbox("Upscaler Debug View", &debugView))
            config->FsrDebugView = debugView;

        ShowTooltip(fsr3DebugViewTooltip);
    }

    // DLSS -----------------
    if ((config->DLSSEnabled.value_or_default() &&
         (currentBackend == Upscaler::DLSS || currentBackend == Upscaler::DLSS_on12) &&
         currentFeature->Version().major > 2) ||
        usesDlssd)
    {
        ImGui::Spacing();

        auto overridden = usesDlssd ? state.dlssdPresetsOverriddenExternally : state.dlssPresetsOverriddenExternally;

        if (overridden)
        {
            ImGui::TextColored(StatusWarn(), "Presets are overridden externally");
            ShowTooltip("This usually happens due to using tools\n"
                        "such as Nvidia App or Nvidia Inspector");
            // ImGui::Text("Selecting setting below will disable that external override\n"
            //             "but you need to Save Settings and restart the game");

            ImGui::Spacing();
        }

        if (usesDlssd)
        {
            if (bool pOverride = config->DLSSDRenderPresetOverride.value_or_default();
                ImGui::Checkbox("Render Presets Override", &pOverride))
                config->DLSSDRenderPresetOverride = pOverride;

            ShowTooltip("Each render preset has it strengths and weaknesses\n"
                        "Override to potentially improve image quality\n"
                        "Press apply after enable/disable");

            /*
            auto currentPresetIndex = GetPresetIndex(currentFeature, true);

            if (currentPresetIndex == 0)
                ImGui::Text("Current Preset: Default");
            else
                ImGui::Text("Current Preset: %c", 64 + currentPresetIndex);
            */

            ImGui::BeginDisabled(!config->DLSSDRenderPresetOverride.value_or_default() /*|| overridden*/);
            ImGui::PushItemWidth(135.0f * menuResScale);

            AddDLSSDRenderPreset("Override Preset", &comboPreset);

            ImGui::PopItemWidth();
            ImGui::EndDisabled();
        }
        else
        {
            if (bool pOverride = config->RenderPresetOverride.value_or_default();
                ImGui::Checkbox("Render Presets Override", &pOverride))
                config->RenderPresetOverride = pOverride;

            ShowTooltip("Each render preset has it strengths and weaknesses\n"
                        "Override to potentially improve image quality\n"
                        "Press Apply after enable/disable");

            /*
            auto currentPresetIndex = GetPresetIndex(currentFeature, false);

            if (currentPresetIndex == 0)
                ImGui::Text("Current Preset: Default");
            else
                ImGui::Text("Current Preset: %c", 64 + currentPresetIndex);
            */

            ImGui::BeginDisabled(!config->RenderPresetOverride.value_or_default() /*|| overridden*/);

            ImGui::PushItemWidth(135.0f * menuResScale);

            AddDLSSRenderPreset("Override Preset", &comboPreset);

            ImGui::PopItemWidth();
            ImGui::EndDisabled();
        }

        ImGui::SameLine(0.0f, 6.0f);

        if (ImGui::Button("Apply Changes"))
        {
            LOG_DEBUG("Applying DLSS/DLSSD preset override changes, preset index: {}", comboPreset.value_or_default());

            if (usesDlssd)
            {
                config->DLSSDRenderPresetForAll = comboPreset.value_or_default();

                // Ray reconstruction keeps its DLSSD, the upscalers their configured one
                state.newBackend = rayReconstruction ? Upscaler::Reset : Upscaler::DLSSD;
            }
            else
            {
                config->RenderPresetForAll = comboPreset.value_or_default();
                state.newBackend = SameBackend(currentBackend);
            }

            MARK_ALL_BACKENDS_CHANGED();
        }

        ImGui::Spacing();

        if (auto ch = ScopedCollapsingHeader(usesDlssd ? "Advanced DLSSD Settings" : "Advanced DLSS Settings");
            ch.IsHeaderOpen())
        {
            ScopedIndent indent {};
            ImGui::Spacing();

            bool appIdOverride = config->UseGenericAppIdWithDlss.value_or_default();
            if (ImGui::Checkbox("Use Generic App Id with DLSS", &appIdOverride))
                config->UseGenericAppIdWithDlss = appIdOverride;

            ShowTooltip("Use generic appid with NGX\n"
                        "Fixes OptiScaler preset override not working with certain games\n"
                        "Requires a game restart");

            ImGui::BeginDisabled(!config->RenderPresetOverride.value_or_default() || overridden);
            ImGui::Spacing();
            ImGui::PushItemWidth(135.0f * menuResScale);

            if (usesDlssd)
            {
                AddDLSSDRenderPreset("DLAA Preset", &config->DLSSDRenderPresetDLAA);
                AddDLSSDRenderPreset("UltraQ Preset", &config->DLSSDRenderPresetUltraQuality);
                AddDLSSDRenderPreset("Quality Preset", &config->DLSSDRenderPresetQuality);
                AddDLSSDRenderPreset("Balanced Preset", &config->DLSSDRenderPresetBalanced);
                AddDLSSDRenderPreset("Perf Preset", &config->DLSSDRenderPresetPerformance);
                AddDLSSDRenderPreset("UltraP Preset", &config->DLSSDRenderPresetUltraPerformance);
            }
            else
            {
                AddDLSSRenderPreset("DLAA Preset", &config->RenderPresetDLAA);
                AddDLSSRenderPreset("UltraQ Preset", &config->RenderPresetUltraQuality);
                AddDLSSRenderPreset("Quality Preset", &config->RenderPresetQuality);
                AddDLSSRenderPreset("Balanced Preset", &config->RenderPresetBalanced);
                AddDLSSRenderPreset("Perf Preset", &config->RenderPresetPerformance);
                AddDLSSRenderPreset("UltraP Preset", &config->RenderPresetUltraPerformance);
            }
            ImGui::PopItemWidth();
            ImGui::EndDisabled();

            ImGui::Spacing();
            ImGui::Spacing();
        }
    }
}

// Draws a line wherever an integer slider switches to the next step, so it's visible where to click
static void DrawSliderStepMarks(const ImVec2& framePos, float frameWidth, float frameHeight, int stepCount)
{
    if (stepCount < 2)
        return;

    constexpr float grabPadding = 2.0f; // Hardcoded in ImGui as well
    const float sliderSize = frameWidth - grabPadding * 2.0f;
    const float grabSize =
        std::min(std::max(sliderSize / (float) stepCount, ImGui::GetStyle().GrabMinSize), sliderSize);
    const float firstGrabCenter = framePos.x + grabPadding + grabSize * 0.5f;
    const float grabTravel = (sliderSize - grabSize) / (float) (stepCount - 1);
    const float inset = frameHeight * 0.2f;
    const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text, 0.35f);
    auto drawList = ImGui::GetWindowDrawList();

    for (int step = 1; step < stepCount; step++)
    {
        // Snapped to the pixel grid to keep the 1 px line sharp, AddLine already centers it on the pixel
        const float x = std::floor(firstGrabCenter + grabTravel * ((float) step - 0.5f));
        drawList->AddLine(ImVec2(x, framePos.y + inset), ImVec2(x, framePos.y + frameHeight - inset), color);
    }
}

// Integer slider over [0, stepCount) with step marks and stepName(step) as the shown text
// Clicking a step applies it right away, while dragging only applies the step it's released on,
// so switching e.g. from Off to 4X doesn't go through every mode in between
// Returns true when step got changed
static bool RenderStepSlider(const char* label, int& step, int stepCount,
                             const std::function<std::string(int)>& stepName)
{
    // Step under the grab during a drag, -1 when not dragging
    auto storage = ImGui::GetStateStorage();
    const ImGuiID id = ImGui::GetID(label);
    const int draggedStep = storage->GetInt(id, -1);
    int shownStep = draggedStep >= 0 ? draggedStep : step;

    const ImVec2 sliderPos = ImGui::GetCursorScreenPos();
    const float sliderWidth = ImGui::CalcItemWidth();
    const float sliderHeight = ImGui::GetFrameHeight();
    ImGui::SliderInt(label, &shownStep, 0, stepCount - 1, stepName(shownStep).c_str(), ImGuiSliderFlags_NoInput);
    DrawSliderStepMarks(sliderPos, sliderWidth, sliderHeight, stepCount);

    // The click itself moves the grab on the activation frame, that's the only change applied immediately
    const bool apply = (ImGui::IsItemActivated() || ImGui::IsItemDeactivated()) && shownStep != step;

    if (ImGui::IsItemActive())
        storage->SetInt(id, shownStep);
    else if (draggedStep >= 0)
        storage->SetInt(id, -1);

    if (!apply)
        return false;

    step = shownStep;
    return true;
}

// Slider for overriding the game's FG ratio: Off, Default (no override), 2X, 3X... up to maxInterpolationCount
static bool RenderRatioOverrideSlider(const char* label, CustomOptional<int, NoDefault>& setting,
                                      int maxInterpolationCount)
{
    // 0 = Off, 1 = Default, 2+ = ratio (interpolated frame count + 1)
    int index = 1;
    if (setting.has_value())
        index = setting.value() == 0 ? 0 : std::min(setting.value(), maxInterpolationCount) + 1;

    auto stepName = [](int step) -> std::string
    {
        return step == 0 ? "Off" : step == 1 ? "Default" : std::format("{}X", step);
    };

    if (!RenderStepSlider(label, index, maxInterpolationCount + 2, stepName))
        return false;

    if (index == 1)
        setting.reset();
    else
        setting = index == 0 ? 0 : index - 1;

    return true;
}

// Generated frames per game frame, nullopt while FG is off. 0 is Dynamic MFG's 1X
static std::optional<int> FGGeneratedFrames(State& state)
{
    // Frames of the Nvngx replacements and DLSSG come from the game's DLSSG calls,
    // Flip Meter calls the replacement itself and has its own count
    if (state.activeFgOutput != FGOutput::FlipMeter &&
        (state.activeFgNvngx != FGNvngxReplacement::None || state.activeFgOutput == FGOutput::DLSSG))
    {
        if (state.DlssgDetectedInterpolationCount() > 0)
            return state.DlssgDetectedInterpolationCount();

        return std::nullopt;
    }

    if (auto fg = state.CurrentFG(); fg != nullptr && fg->IsGenerating())
        return (int) fg->GetInterpolatedFrameCount();

    return std::nullopt;
}

static void RenderFGStatus(State& state, Config* config)
{
    const auto input = state.activeFgInput;
    const bool dlssgInput = input == FGInput::DLSSG || input == FGInput::NvngxFG;

    if (dlssgInput && !ReflexHooks::isReflexHooked())
    {
        ImGui::TextColored(StatusError(), "Reflex not hooked");
        ImGui::Text("If you are using an AMD/Intel GPU, then make sure you have fakenvapi");
        return;
    }

    const auto generated = FGGeneratedFrames(state);

    ImGui::Text("Status:");
    ImGui::SameLine();

    if (generated.has_value())
    {
        // The game's DLSSG count can be above what the Nvngx replacement generates
        const int replacementMax = Nvngx_FG::getMaxFakeFramesCount();
        const bool overReplacement = state.activeFgNvngx != FGNvngxReplacement::None &&
                                     state.activeFgOutput != FGOutput::FlipMeter && *generated > replacementMax;

        ImGui::TextColored(*generated > 0 && !overReplacement ? StatusOk() : StatusWarn(), "ON %dx", *generated + 1);

        if (overReplacement)
        {
            ImGui::SameLine();
            ImGui::TextColored(StatusWarn(), "(the replacement supports up to %dx)", replacementMax + 1);
        }

        return;
    }

    ImGui::TextColored(StatusError(), "OFF");

    // Game side FG that isn't being sent
    bool gameSends = true;
    if (input == FGInput::DLSSG)
        gameSends = (state.fgLastFrame - state.dlssgLastFrame) < 3;
    else if (input == FGInput::NvngxFG)
        gameSends = ReflexHooks::dlssgFrameCountToGenerate() != 0 ||
                    (state.dlssgGameDMFGSupported && config->FGDLSSGOverrideForceDMFG.value_or_default());
    else if (input == FGInput::FSRFG || input == FGInput::FSRFG30)
        gameSends = state.fsrfgInputActive;

    if (!gameSends)
    {
        const char* name = dlssgInput ? "DLSS" : "FSR";
        ImGui::Text("Please select %s Frame Generation in the game options\n"
                    "You might need to select %s first",
                    name, name);
    }
}

void MenuCommon::RenderFrameGenerationSelection(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& menuResScale = ctx.menuResScale;
    auto& primaryGpu = *ctx.primaryGpu;

    /// FG INPUTS

    static std::vector<MenuOption<FGInput>> inputOptions;
    inputOptions.clear();

    // clang-format off

    inputOptions = {
        { FGInput::NoFG, "None" },
        { FGInput::Upscaler, "OptiFG (Upscaler)",
            "Requires an upscaler, or NR without upscaling with XeFG\n\nCan be used with any FG Output, but might be imperfect with some\nTo prevent UI glitching, HUDfix required" },
        { FGInput::DLSSG, "DLSSG via Streamline",
            "Can be used with any FG Output\n\nRequires enabling DLSS-FG in game settings\nSupports HUDless out of the box\n\nLimited to games that use Streamline" },
        { FGInput::NvngxFG, "DLSSG via Nvngx",
            "Limited to variants of FSR FG\n\nRequires enabling DLSS-FG in game settings\nSupports HUDless out of the box\nUses Streamline swapchain for pacing" },
        { FGInput::FSRFG, "FSR 3.1 FG",
            "Can be used with any FG Output\n\nRequires enabling FSR-FG in game settings\nSupports HUDless out of the box" },
        { FGInput::FSRFG30, "FSR 3.0 FG",
            "Can be used with any FG Output\n\nRequires enabling FSR-FG in game settings\nSupports HUDless out of the box" },
        { FGInput::XeFG, "XeFG",
            "Can be used with any FG Output\n\nRequires enabling XeSS-FG in game settings\nSupports HUDless out of the box" }
    };

    // clang-format on

    auto constexpr nvngxInputIndex = (uint32_t) FGInput::NvngxFG;

    // XeFG input requirements
    auto constexpr xefgInputIndex = (uint32_t) FGInput::XeFG;
    inputOptions[xefgInputIndex].set_disabled(state.swapchainApi != API::DX12, "Unsupported API");

    // OptiFG requirements
    auto constexpr optiFgIndex = (uint32_t) FGInput::Upscaler;
    // OpenGL games get XeFG only through NR without upscaling, in a D3D12 child window; a Vulkan game with NR without
    // upscaling takes the same route
    const bool childWindowFgApi = state.swapchainApi == API::Vulkan || state.swapchainApi == API::OpenGL;
    const bool childWindowFinalImageFg =
        childWindowFgApi && config->DlssNrPresent.value_or_default() && DlssNr::Backend::PresentRuntimeSupported();
    inputOptions[optiFgIndex].set_disabled(
        state.swapchainApi == API::OpenGL && !childWindowFinalImageFg,
        "XeFG on OpenGL requires NR without upscaling on the danielblnc or mochizuki runtime");
    // NR without upscaling feeds OptiFG to XeFG or the DLSSG output only; any other output switches to XeFG below.
    const bool finalImageOptiFg =
        config->DlssNrPresent.value_or_default() && config->FGInput.value_or_default() == FGInput::Upscaler;

    // FSR FG's Vulkan dll is loaded with the device
    if (state.swapchainApi != API::Vulkan && !inputOptions[optiFgIndex].disabled &&
        state.activeFgOutput == FGOutput::FSRFG && !FfxApiProxy::IsFsrFgReady() && !ffxInitTried)
    {
        ffxInitTried = true;
        FfxApiProxy::InitFfxDx12();
        inputOptions[optiFgIndex].set_disabled(!FfxApiProxy::IsFsrFgReady(), "amd_fidelityfx_dx12.dll is missing");
    }
    else if (!inputOptions[optiFgIndex].disabled && state.activeFgOutput == FGOutput::XeFG && !xefgInitTried &&
             XeFGProxy::Module() == nullptr)
    {
        xefgInitTried = true;
        XeFGProxy::InitXeFG();
        inputOptions[optiFgIndex].set_disabled(XeFGProxy::Module() == nullptr, "libxess_fg.dll is missing");
    }

    // DLSSG inputs requirements
    auto constexpr dlssgInputIndex = (uint32_t) FGInput::DLSSG;
    // inputOptions[dlssgInputIndex].set_disabled(state.streamlineVersion.major == 0, "Game doesn't use streamline");
    inputOptions[dlssgInputIndex].set_disabled(state.swapchainApi == API::DX11, "Unsupported API");

    // FSRFG inputs requirements
    auto constexpr fsrfgInputIndex = (uint32_t) FGInput::FSRFG;
    inputOptions[fsrfgInputIndex].set_disabled(state.swapchainApi != API::DX12, "Unsupported API");

    // FSRFG30 inputs requirements
    auto constexpr fsrfg30InputIndex = (uint32_t) FGInput::FSRFG30;
    inputOptions[fsrfg30InputIndex].set_disabled(state.swapchainApi != API::DX12, "Unsupported API");

    if (!config->FGInput.has_value())
        config->FGInput = config->FGInput.value_or_default(); // need to have a value before combo

    /// FG OUTPUTS

    static std::vector<MenuOption<FGOutput>> outputOptions;
    outputOptions.clear();

    // clang-format off

    outputOptions = {
        { FGOutput::NoFG, "None" },
        { FGOutput::FSRFG, "FSR FG", "FSR3/4-FG, RDNA4 autoupgrades to FSR4-FG\n\nFSR4-FG sometimes better/worse than XeFG" },
        { FGOutput::DLSSG, "DLSSG", "DLSSG output\nCan be used in conjuction with Nukem's for example" },
        { FGOutput::XeFG, "XeFG", "XeFG - heaviest, but best universal FG\n\nXeFG 3 overall deals best with HUD\n\nEnable UI Composition if HUD ghosting" },
        { FGOutput::Reprojection, "Reprojection (WIP)", "Reprojects the game image using new mouse data\nKinda like Reflex 2, perceived latency improvement\n\n- REQUIRES DLSSG VIA STREAMLINE AS INPUT\n- Only works with first person perspective games\n- Only mouse, no controller\n- If possible, disable any mouse/camera smoothing in the game\n" },
        { FGOutput::OpenFG, "OpenFG (experimental)", "OpenFG: our DLSS-FG reimplementation, RX 9000 and RX 7000 (RX 7000 experimental)\nNeeds nvngx_dlssg.dll in the game's folder (the weights come from it)\n\nFG Input DLSSG: runs as the game's DLSS Frame Generation, the game's own\nswitch and multiplier (up to 6X), Streamline paces\nOther inputs: on the FSR FG swapchain, 2X, or up to 6X with its Multiplier\n(OptiScaler paces them), OpenFG switch below" },
        { FGOutput::FlipMeter, "Flip Meter (WIP)", "Frames of a FG Nvngx Replacement, paced by AMD's driver flip metering\n\n- AMD only, needs driver support\n- Only generates in exclusive or borderless fullscreen\n- Works with Anti-Lag 2" },
    };

    // clang-format on

    // DLSSG output requirements
    auto constexpr dlssgOutputIndex = (uint32_t) FGOutput::DLSSG;
    // NeuralHub (0.8.0, 0.9.0) serves real DLSS-FG networks on AMD through the same Streamline path.
    const bool neuralHubDlssg = DlssNr::AmdBridge::NeuralHubFgInstalled();
    const bool maySupportDlssg = primaryGpu.vendorId == VendorId::Nvidia || neuralHubDlssg;
    const bool hasDlssgReplacement = state.nukemsFgFileAvailable || state.artursFgFileAvailable ||
                                     FfxApiProxy::IsFGReady(false) ||
                                     !CustomProviders::List(CustomProviders::Kind::Dlssg).empty();

    if (neuralHubDlssg && primaryGpu.vendorId != VendorId::Nvidia)
    {
        const char* hostBuild = DlssNr::AmdBridge::NgxHostBuild();
        outputOptions[dlssgOutputIndex].tooltip =
            hostBuild && strcmp(hostBuild, "0.9.0") == 0
                ? "DLSS-FG served by NeuralHub (danielblnc 0.9.0), up to 6X\nNeeds OptiScaler\\streamline (sl.interposer.dll etc.)"
                : "DLSS-FG served by NeuralHub (danielblnc 0.8.0)\nNeeds OptiScaler\\streamline (sl.interposer.dll etc.)";
    }
    else if (!maySupportDlssg && hasDlssgReplacement)
    {
        outputOptions[dlssgOutputIndex].tooltip =
            "No real DLSSG, unsupported hardware\nOnly Nvngx FG replacements available";
    }

    // The child window presents through XeFG only
    outputOptions[dlssgOutputIndex].set_disabled(state.swapchainApi == API::OpenGL ||
                                                     (childWindowFinalImageFg && finalImageOptiFg),
                                                 "Unsupported API");
    outputOptions[dlssgOutputIndex].set_disabled(!maySupportDlssg && !hasDlssgReplacement,
                                                 "Unsupported hardware and no replacements");
    // Off NVIDIA nothing creates DLSSG on Vulkan: NeuralHub's host and the Nvngx replacements are D3D12 only
    outputOptions[dlssgOutputIndex].set_disabled(state.swapchainApi == API::Vulkan &&
                                                     primaryGpu.vendorId != VendorId::Nvidia,
                                                 "No DLSSG on Vulkan without an NVIDIA GPU, use FSR FG");

    // For that one case of DX11 DLSSG
    const auto streamlineVersion = state.streamlineVersion;
    const bool nukemsUnsupportedApi =
        state.swapchainApi == API::DX11 &&
        (streamlineVersion == feature_version { 0, 0, 0 } || streamlineVersion > feature_version { 2, 0, 1 });
    inputOptions[nvngxInputIndex].set_disabled(nukemsUnsupportedApi, "Unsupported API");

    // XeFG output requirements
    auto constexpr xefgOutputIndex = (uint32_t) FGOutput::XeFG;
    outputOptions[xefgOutputIndex].set_disabled(
        childWindowFgApi && !childWindowFinalImageFg,
        "XeFG requires NR without upscaling on the danielblnc runtime on Vulkan and OpenGL");

    // FSR FG output requirements
    auto constexpr fsrfgOutputIndex = (uint32_t) FGOutput::FSRFG;
    outputOptions[fsrfgOutputIndex].set_disabled(state.swapchainApi == API::OpenGL, "Unsupported API");

    // D3D9 presents generated frames through its XeFG presenter only
    const bool d3d9Route = state.swapchainApi == API::DX9 || state.swapchainInteropApi == SwapchainInteropApi::Dx9wDx12;
    outputOptions[fsrfgOutputIndex].set_disabled(d3d9Route, "Unsupported API");

    // OpenFG output requirements: D3D12, or D3D11 on the D3D11 -> D3D12 bridge, through the FSR FG output, or Vulkan with
    // [FrameGen] OpenFGVulkan (experimental)
    auto constexpr openfgOutputIndex = (uint32_t) FGOutput::OpenFG;
    const bool openFgVulkan = state.swapchainApi == API::Vulkan && (config->OpenFGVulkan.value_or_default() ||
                                                                    config->OpenFGVulkanFinalImage.value_or_default() ||
                                                                    config->OpenFGVulkanNative.value_or_default());
    const bool openFgDx11 =
        state.swapchainApi == API::DX11 || state.swapchainInteropApi == SwapchainInteropApi::Dx11wDx12;
    outputOptions[openfgOutputIndex].set_disabled(
        (state.swapchainApi != API::DX12 && !openFgDx11 && !openFgVulkan) || d3d9Route,
        "D3D12 and D3D11 games, Vulkan with [FrameGen] OpenFGVulkan");
    outputOptions[dlssgOutputIndex].set_disabled(d3d9Route, "Unsupported API");

    // Flip meter output requirements, the driver is only asked once its swapchain gets created
    auto constexpr flipMeterOutputIndex = (uint32_t) FGOutput::FlipMeter;
    outputOptions[flipMeterOutputIndex].set_disabled(state.swapchainApi == API::DX11 ||
                                                         state.swapchainApi == API::OpenGL || d3d9Route,
                                                     "Unsupported API");
    outputOptions[flipMeterOutputIndex].set_disabled(primaryGpu.vendorId != VendorId::AMD, "Unsupported hardware");
    outputOptions[flipMeterOutputIndex].set_disabled(!state.amdFlipMeterSupported.value_or(true),
                                                     "Flip metering isn't supported by the driver");
    if (Util::IsWine()) // the flip meter belongs to AMD's Windows driver
        outputOptions[flipMeterOutputIndex].set_disabled(true, "Unsupported API").set_hidden(true);

    // [FrameGen] OpenFGFinalImage: native D3D12, and D3D11 through the D3D11 -> D3D12 bridge, which only exists when the
    // game started with frame generation. A D3D10 device gets no bridge.
    const bool openFgFinalImageRoute =
        DlssNr::Backend::PresentRuntimeSupported() &&
        (state.swapchainInteropApi == SwapchainInteropApi::Dx11wDx12 ||
         (state.swapchainInteropApi == SwapchainInteropApi::None &&
          (state.swapchainApi == API::DX12 ||
           (state.swapchainApi == API::DX11 && state.IsD3D11GameDevice(state.currentD3D11Device)))));

    if (finalImageOptiFg)
    {
        const std::string xefgOnly = "With NR without upscaling, OptiFG runs on XeFG or DLSSG only";
        outputOptions[fsrfgOutputIndex].set_disabled(true, xefgOnly);
        outputOptions[flipMeterOutputIndex].set_disabled(true, xefgOnly);
        // OpenFG takes the same guides on D3D12 and on the D3D11 -> D3D12 bridge with [FrameGen] OpenFGFinalImage
        // (experimental), and on Vulkan in the D3D12 child window with OpenFGVulkanFinalImage or on the game's swapchain
        // with OpenFGVulkanNative
        const bool openFgFinalImage =
            (config->OpenFGFinalImage.value_or_default() &&
             (openFgFinalImageRoute ||
              (state.swapchainApi == API::Vulkan && config->OpenFGVulkanFinalImage.value_or_default()))) ||
            (state.swapchainApi == API::Vulkan && config->OpenFGVulkanNative.value_or_default());
        outputOptions[openfgOutputIndex].set_disabled(
            !openFgFinalImage,
            openFgFinalImageRoute ? "Tick \"OpenFG without an upscaler\" below first" : xefgOnly.c_str());

        const auto output = config->FGOutput.value_or_default();
        const bool finalImageOutput =
            output == FGOutput::XeFG || (output == FGOutput::DLSSG && !outputOptions[dlssgOutputIndex].disabled) ||
            (output == FGOutput::OpenFG && !outputOptions[openfgOutputIndex].disabled);
        if (!finalImageOutput && !outputOptions[xefgOutputIndex].disabled)
            config->FGOutput = FGOutput::XeFG;
    }

    // Unsupported FG input selected
    const auto currentInputIndex = (uint32_t) state.activeFgInput;
    if (config->FGInput != FGInput::NoFG && inputOptions.size() > currentInputIndex &&
        inputOptions[currentInputIndex].disabled && state.activeFgInput == config->FGInput)
    {
        LOG_WARN("Resetting FGInput to NoFG: {}", inputOptions[currentInputIndex].label);
        config->FGInput = FGInput::NoFG;

        // Changing active can be dangerous but we are talking about an unsupported mode
        // which shouldn't even actually have taken affect
        state.activeFgInput = FGInput::NoFG;
    }

    // Unsupported FG output selected
    const auto currentOutputIndex = (uint32_t) state.activeFgOutput;
    if (config->FGOutput != FGOutput::NoFG && outputOptions.size() > currentOutputIndex &&
        outputOptions[currentOutputIndex].disabled && state.activeFgOutput == config->FGOutput)
    {
        LOG_WARN("Resetting FGOutput to NoFG: {}", outputOptions[currentOutputIndex].label);
        config->FGOutput = FGOutput::NoFG;
        state.activeFgOutput = FGOutput::NoFG;
    }

    if (!config->FGOutput.has_value())
        config->FGOutput = config->FGOutput.value_or_default(); // need to have a value before combo

    /// FG NVNGX REPLACEMENT

    static std::vector<MenuOption<FGNvngxReplacement>> nvngxOptions;
    nvngxOptions.clear();

    // clang-format off

    nvngxOptions = {
        { FGNvngxReplacement::None, "None (Real DLSSG)", "Real DLSSG, For RTX 40xx and above"},
        { FGNvngxReplacement::Nukems, "Nukem's", "FSR 3 FG" },
        { FGNvngxReplacement::Arturs, "Enabler", "FSR 3 MFG mod" },
        { FGNvngxReplacement::FFX, "FSR 3/4 FG", "FSR 3/4 FG using the FFX upgrade\n\n"
                                                 "Partially based on Nukems, uses SL swapchain\n"
                                                 "Possibly better performance and frame pacing compared to FSR-FG output"},
        { FGNvngxReplacement::Combo, "FFX + Enabler", "Use if FSR4-FG is supported, otherwise stick to Enabler\n\n"
                                                      "FFX used for the middle fake frame, Enabler for the rest\n\n"
                                                      "2x - FFX\n3x - Enabler\n4x - FFX + Enabler\n5x - Enabler\n6x - FFX + Enabler\n\n"
                                                      "Due to pacing, only odd number of fake frames are able to use FFX"},
        { FGNvngxReplacement::OpenFG, "OpenFG", "OpenFG, our DLSS-FG reimplementation (RX 9000; RX 7000 experimental)\n\n"
                                                "Uses the SL swapchain, MFG up to 6X\nNeeds OpenFgRuntime.dll and nvngx_dlssg.dll"},
    };

    // clang-format on

    // Custom ones go after the rest, each one is a value from FGNvngxReplacement::Custom on
    const auto customFgs = CustomProviders::List(CustomProviders::Kind::Dlssg);
    auto constexpr fgNvngxCustomIndex = (uint32_t) FGNvngxReplacement::Custom;

    for (uint32_t i = 0; i < customFgs.size(); i++)
    {
        const bool isAnr = _stricmp(customFgs[i].c_str(), "ANR") == 0;
        nvngxOptions.push_back({ (FGNvngxReplacement) (fgNvngxCustomIndex + i),
                                 isAnr ? "ANR 帧生成" : customFgs[i],
                                 isAnr ? "Apex Neural Rendering 帧生成；需要 custom\\ANR\\dlssg\\nvngx_dlssg.dll"
                                       : StrFmt("Custom DLSSG from custom\\%s\\dlssg", customFgs[i].c_str()) });
    }

    bool replaceFgOutputWithNvngx = false;
    bool showNvngxFgDowndown = false;

    if (config->FGInput == FGInput::NvngxFG)
    {
        config->FGOutput = FGOutput::NoFG;
        replaceFgOutputWithNvngx = true;
    }
    else if (config->FGOutput == FGOutput::DLSSG || config->FGOutput == FGOutput::FlipMeter)
    {
        showNvngxFgDowndown = true;
    }

    auto constexpr fgNvngxNoneIndex = (uint32_t) FGNvngxReplacement::None;
    nvngxOptions[fgNvngxNoneIndex].set_disabled(!maySupportDlssg, "Unsupported hardware");

    if (replaceFgOutputWithNvngx)
    {
        nvngxOptions[fgNvngxNoneIndex].label = "None";
        nvngxOptions[fgNvngxNoneIndex].set_hidden(true);
    }
    else if (config->FGOutput == FGOutput::FlipMeter)
    {
        // The flip meter output has no frames of its own
        nvngxOptions[fgNvngxNoneIndex].set_hidden(true);
    }

    auto constexpr fgNvngxNukemsIndex = (uint32_t) FGNvngxReplacement::Nukems;
    nvngxOptions[fgNvngxNukemsIndex].set_disabled(!state.nukemsFgFileAvailable,
                                                  "Missing dlssg_to_fsr3_amd_is_better.dll");

    auto constexpr fgNvngxArtursIndex = (uint32_t) FGNvngxReplacement::Arturs;
    nvngxOptions[fgNvngxArtursIndex].set_disabled(!state.artursFgFileAvailable, "Missing dlss-enabler-headless.dll");

    auto constexpr fgNvngxFfxIndex = (uint32_t) FGNvngxReplacement::FFX;
    if (state.swapchainApi == API::Vulkan)
    {
        // The Vulkan FFX dlls are only loaded with the device when FSR FG is the output
        if (!ffxVkInitTried && !FfxApiProxy::IsFGReadyVk())
        {
            ffxVkInitTried = true;
            FfxApiProxy::InitFfxVk();
        }
        nvngxOptions[fgNvngxFfxIndex].set_disabled(!FfxApiProxy::IsFGReadyVk() && !FSR4DriverProviderVk::InitFg(),
                                                   "Missing amd_fidelityfx_framegeneration_vk.dll");
    }
    else
        nvngxOptions[fgNvngxFfxIndex].set_disabled(!FfxApiProxy::IsFGReady(false),
                                                   "Missing amd_fidelityfx_framegeneration_dx12.dll");

    auto constexpr fgNvngxComboIndex = (uint32_t) FGNvngxReplacement::Combo;
    nvngxOptions[fgNvngxComboIndex].set_disabled(state.swapchainApi == API::Vulkan, "Unsupported API");
    nvngxOptions[fgNvngxComboIndex].set_disabled(
        !FfxApiProxy::IsFGReady(false) || !state.artursFgFileAvailable,
        "Missing amd_fidelityfx_framegeneration_dx12.dll\nor missing dlss-enabler-headless.dll");

    auto constexpr fgNvngxOpenFgIndex = (uint32_t) FGNvngxReplacement::OpenFG;
    nvngxOptions[fgNvngxOpenFgIndex].set_disabled(state.swapchainApi == API::Vulkan, "Unsupported API");

    // TODO: Automatically switch to any other option

    if (!config->FGNvngxReplacement.has_value())
        config->FGNvngxReplacement = config->FGNvngxReplacement.value_or_default(); // need to have a value before combo

    // Folder names in FGNvngxReplacement aren't case sensitive
    auto isActiveCustomFg = [&config, &state](const std::string& name)
    {
        return config->FGNvngxReplacement.value_or_default() == FGNvngxReplacement::Custom &&
               _stricmp(state.fgNvngxCustom.c_str(), name.c_str()) == 0;
    };

    auto nvngxCombo = [&](const char* label)
    {
        auto current = config->FGNvngxReplacement.value_or_default();

        if (current == FGNvngxReplacement::Custom)
            current = (FGNvngxReplacement) (fgNvngxCustomIndex +
                                            (std::ranges::find_if(customFgs, isActiveCustomFg) - customFgs.begin()));

        auto selected = current;
        PopulateCombo(label, selected, nvngxOptions);

        if (selected == current)
            return;

        if ((uint32_t) selected >= fgNvngxCustomIndex)
        {
            state.fgNvngxCustom = customFgs[(uint32_t) selected - fgNvngxCustomIndex];
            config->FGNvngxReplacement = FGNvngxReplacement::Custom;
        }
        else
        {
            state.fgNvngxCustom.clear();
            config->FGNvngxReplacement = selected;
        }
    };

    if (state.activeFgInput != FGInput::ForceXeLL)
    {
        SectionTitle("Frame Generation");
        ShowTooltip("Which copium do you choose?");

        if (ImGui::BeginTable("fgSelection", 1, ImGuiTableFlags_SizingStretchSame))
        {
            ImGui::TableNextColumn();

            PopulateCombo("FG Input", config->FGInput, inputOptions);
            ShowTooltip("The data source to be used for FG\n"
                        "The native FG which the game supports");

            ImGui::TableNextColumn();

            if (replaceFgOutputWithNvngx)
            {
                // Disable None?
                nvngxCombo("FG Nvngx");
                ShowTooltip("What backend to use instead of the real DLSSG");
            }
            else
            {
                PopulateCombo("FG Output", config->FGOutput, outputOptions);
                ShowTooltip("The FG that you will actually be using");
            }

            if (showNvngxFgDowndown)
            {
                ImGui::TableNextColumn();

                nvngxCombo("FG Nvngx Replacement");
                ShowTooltip(config->FGOutput == FGOutput::FlipMeter ? "What backend generates the frames"
                                                                    : "What backend to use instead of the real DLSSG");
            }

            // Custom FFX FGs of the swapchain API, DX11 runs the DX12 one
            const auto customFsrFgs = CustomProviders::List(
                state.swapchainApi == API::Vulkan ? CustomProviders::Kind::FfxFgVk : CustomProviders::Kind::FfxFg);

            if (config->FGOutput == FGOutput::FSRFG && !customFsrFgs.empty())
            {
                ImGui::TableNextColumn();

                auto provider = config->FSRFGProvider.value_or("");

                if (ImGui::BeginCombo("FSR FG Provider", provider.empty() ? "Default" : provider.c_str()))
                {
                    if (ImGui::Selectable("Default", provider.empty()))
                        config->FSRFGProvider.reset();

                    for (auto& name : customFsrFgs)
                    {
                        if (ImGui::Selectable(name.c_str(), _stricmp(provider.c_str(), name.c_str()) == 0))
                            config->FSRFGProvider = name;
                    }

                    ImGui::EndCombo();
                }

                ShowTooltip("FFX frame generation and swapchain used by FSR FG\n"
                            "Custom ones are from custom\\<name>\\ffx_fg(_vk) or plugins");
            }

            ImGui::EndTable();
        }

        // OpenFG picked in a game without an upscaler. The INI's own value counts too: with NR without upscaling on and
        // the key off, DllMain takes the output off for the session.
        const auto finalImageInput = config->FGInput.value_or_default();
        const bool openFgPicked = config->FGOutput.value_or_default() == FGOutput::OpenFG ||
                                  config->FGOutput.value_for_config() == FGOutput::OpenFG;
        const bool openFgNoUpscaler = ctx.currentFeature == nullptr && openFgPicked &&
                                      (finalImageInput == FGInput::NoFG || finalImageInput == FGInput::Upscaler);
        const char* openFgHint = nullptr;

        if (openFgFinalImageRoute && (finalImageInput == FGInput::NoFG || finalImageInput == FGInput::Upscaler) &&
            (openFgPicked || finalImageOptiFg) &&
            (ctx.currentFeature == nullptr || config->OpenFGFinalImage.value_or_default()))
        {
            if (ConfigCheckbox("OpenFG without an upscaler (experimental)", config->OpenFGFinalImage,
                               "For D3D12 and D3D11 games with no DLSS, FSR or XeSS; leave it off in the others\n"
                               "Motion is estimated from the finished picture: the HUD is generated too and can smear,\n"
                               "as can fast motion. Adds latency, as any frame generation. No HDR\n\n"
                               "Needs NR without upscaling (Neural page) ticked, NR itself can stay off",
                               true) &&
                config->OpenFGFinalImage.value_or_default() && openFgPicked)
                config->FGOutput = FGOutput::OpenFG;

            if (openFgNoUpscaler && !config->OpenFGFinalImage.value_or_default())
                openFgHint = "No upscaler is running: turn on the game's DLSS, FSR or XeSS,\n"
                             "or tick \"OpenFG without an upscaler\" if it has none";
            else if (openFgNoUpscaler && !config->DlssNrPresent.value_or_default())
                openFgHint = "OpenFG without an upscaler also needs NR without upscaling:\ntick it on the Neural page";
            else if (openFgNoUpscaler && state.outputColorSpace.transfer == ColorTransfer::PQ)
                openFgHint = "The game is in HDR: OpenFG without an upscaler only runs in SDR";
        }
        else if (openFgNoUpscaler && !DlssNr::Backend::PresentRuntimeSupported() &&
                 (state.swapchainApi == API::DX12 || state.swapchainApi == API::DX11))
            openFgHint = "No upscaler is running. Without one, OpenFG needs the danielblnc or\nmochizuki NR runtime";

        const bool openFgProvider = (replaceFgOutputWithNvngx || showNvngxFgDowndown) &&
                                    config->FGNvngxReplacement.value_or_default() == FGNvngxReplacement::OpenFG;
        if ((openFgPicked || openFgProvider) && !state.openFgActive && !OpenFG::Installed())
            openFgHint = OpenFG::kNotInstalled;

        // Beside OpenFG's status below when it has one
        if (openFgHint != nullptr && !state.openFgActive)
            ImGui::TextColored(StatusWarn(), "%s", MenuLocale::Text(openFgHint));

        // Try to avoid having None selected when the gpu doesn't support DLSSG + some fallbacks
        if (!maySupportDlssg && (replaceFgOutputWithNvngx || showNvngxFgDowndown) &&
            config->FGNvngxReplacement.value_or_default() == FGNvngxReplacement::None)
        {
            if (state.nukemsFgFileAvailable)
                config->FGNvngxReplacement.set_volatile_value(FGNvngxReplacement::Nukems);

            else if (state.artursFgFileAvailable)
                config->FGNvngxReplacement.set_volatile_value(FGNvngxReplacement::Arturs);

            else if (FfxApiProxy::IsFGReady(false))
                config->FGNvngxReplacement.set_volatile_value(FGNvngxReplacement::FFX);

            else if (!customFgs.empty())
            {
                state.fgNvngxCustom = customFgs[0];
                config->FGNvngxReplacement.set_volatile_value(FGNvngxReplacement::Custom);
            }
        }

        const bool nvngxFgChanged =
            (replaceFgOutputWithNvngx || showNvngxFgDowndown) &&
            (state.activeFgNvngx != config->FGNvngxReplacement.value_or_default() ||
             (state.activeFgNvngx == FGNvngxReplacement::Custom && !isActiveCustomFg(state.activeFgNvngxCustom)));
        // XeFG input to XeFG output runs without OptiScaler's FG output
        auto configFgOutput = config->FGOutput.value_or_default();

        if (config->FGInput.value_or_default() == FGInput::XeFG && configFgOutput == FGOutput::XeFG)
            configFgOutput = FGOutput::NoFG;

        // So does the DLSSG output without an FG input (the game's own DLSSG)
        if (config->FGInput.value_or_default() == FGInput::NoFG && configFgOutput == FGOutput::DLSSG &&
            state.activeFgInput == FGInput::NoFG)
            configFgOutput = FGOutput::NoFG;

        // OpenFG runs as the game's DLSS-FG provider (NvngxFG input) or on the FSR FG output, as DllMain sets it
        auto configFgInput = config->FGInput.value_or_default();
        bool configNvngxChanged = nvngxFgChanged;
        bool configOpenFg = (replaceFgOutputWithNvngx || showNvngxFgDowndown) &&
                            config->FGNvngxReplacement.value_or_default() == FGNvngxReplacement::OpenFG;

        if (configFgOutput == FGOutput::OpenFG)
        {
            configOpenFg = true;

            if (OpenFG::OnGameDlssg(configFgInput))
            {
                configFgInput = FGInput::NvngxFG;
                configFgOutput = FGOutput::NoFG;
                configNvngxChanged = state.activeFgNvngx != FGNvngxReplacement::OpenFG;
            }
            else
            {
                configFgOutput = FGOutput::FSRFG;

                if (configFgInput == FGInput::NoFG && config->DlssNrPresent.value_or_default() &&
                    config->OpenFGFinalImage.value_or_default())
                    configFgInput = FGInput::Upscaler;
            }
        }

        state.fgSettingsChanged = state.activeFgOutput != configFgOutput || state.openFgActive != configOpenFg ||
                                  state.activeFgInput != configFgInput || configNvngxChanged ||
                                  _stricmp(state.activeFsrFgProvider.c_str(),
                                           config->FSRFGProvider.value_or("").c_str()) != 0;

        if (state.fgSettingsChanged)
        {
            ImGui::Spacing();
            ImGui::TextColored(StatusError(), "Save Settings and restart to apply the changes");
            ImGui::Spacing();
        }

        if (state.openFgActive)
        {
            if (state.activeFgOutput == FGOutput::FSRFG)
            {
                bool openFgOn = config->OpenFGEnabled.value_or_default();

                if (ImGui::Checkbox("OpenFG", &openFgOn))
                {
                    config->OpenFGEnabled = openFgOn;

                    if (openFgOn)
                        state.fgChanged = true;
                }

                ShowTooltip("Generates frames between real ones on the FSR FG swapchain (Multiplier beside it)\n"
                            "With FG Input DLSSG, OpenFG follows the game's DLSS Frame Generation instead");

                // 3X and up: the OpenFG pacer under the FFX swapchain, only put there when the swapchain is created
                static std::vector<MenuOption<int>> multiplierOptions;
                multiplierOptions = { { 2, "2X", "" }, { 3, "3X", "" }, { 4, "4X", "" }, { 5, "5X", "" }, { 6, "6X", "" } };

                if (!config->OpenFGMultiplier.has_value())
                    config->OpenFGMultiplier = config->OpenFGMultiplier.value_or_default();

                ImGui::SameLine(0.0f, 12.0f);
                ImGui::PushItemWidth(80.0f * menuResScale);
                PopulateCombo("Multiplier", config->OpenFGMultiplier, multiplierOptions);
                ImGui::PopItemWidth();
                ShowTooltip("Frames shown per real one. 3X and up: OptiScaler presents and paces them itself\n"
                            "The first time above 2X needs Save Settings and a restart, then it changes live");

                if (config->OpenFGMultiplier.value_or_default() >= 3 && !OpenFG::PacerFed() && !OpenFG::VkMultiReady())
                    ImGui::TextColored(StatusError(), "Save Settings and restart for 3X and up");
            }
            else
            {
                ImGui::Text("OpenFG: follows the game's DLSS Frame Generation (on/off and multiplier)");
            }

            static std::vector<MenuOption<int>> presetOptions;
            presetOptions = { { 0, "Lite (C)", "FG Lite network, the cheapest" },
                              { 1, "Full (A)", "Second network on top, better quality, about 4x the cost per generated frame" } };

            if (!config->OpenFGPreset.has_value())
                config->OpenFGPreset = config->OpenFGPreset.value_or_default();

            ImGui::PushItemWidth(150.0f * menuResScale);
            PopulateCombo("Quality", config->OpenFGPreset, presetOptions);
            ImGui::PopItemWidth();
            ShowTooltip("Changing it rebuilds OpenFG (a few seconds the first time)");

            ConfigCheckbox("Sharper warp (experimental)", config->OpenFGSharpWarp,
                           "Sharper with a high base frame rate\n"
                           "Can leave trails in fast motion or with a low base frame rate");
            ImGui::SameLine(0.0f, 6.0f);
            // unset = auto: the box shows what the runtime does (on when the game gives a HUD-less and a UI texture)
            bool hudRecompose = config->OpenFGUiRecompose.has_value() ? config->OpenFGUiRecompose.value()
                                                                      : OpenFG::UiRecomposeActive();

            if (ImGui::Checkbox("HUD recompose", &hudRecompose))
                config->OpenFGUiRecompose = hudRecompose;

            ShowTooltip("Keeps the HUD from ghosting");
            ConfigCheckbox("Even spacing", config->OpenFGEvenSpacing,
                           "4X and up: keeps the frames evenly spaced\n"
                           "With the GPU at its limit the real frame shows a few ms later");
            ImGui::SameLine(0.0f, 6.0f);
            const bool sharpWarp = config->OpenFGSharpWarp.value_or_default();
            ImGui::BeginDisabled(!sharpWarp);
            ConfigCheckbox("Reflection guard", config->OpenFGReflectionGuard,
                           "With Sharper warp: reflections show once instead of twice (wet floors, glass, mirrors)\n"
                           "Changing it rebuilds OpenFG");
            ImGui::EndDisabled();

            if (!sharpWarp)
            {
                ImGui::SameLine(0.0f, 6.0f);
                ImGui::TextDisabled("(only with Sharper warp)");
            }

            ConfigCheckbox("Early start", config->OpenFGEarlyStart,
                           "4X and up: the first generated frame shows as soon as it is ready\n"
                           "The real frame shows a little sooner, same spacing");
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::BeginDisabled(!config->OpenFGEvenSpacing.value_or_default());
            float spacingRatio = config->OpenFGSpacingRatio.value_or_default();
            ImGui::PushItemWidth(110.0f * menuResScale);

            if (ImGui::SliderFloat("Longest gap", &spacingRatio, 1.0f, 2.0f, "%.1f"))
                config->OpenFGSpacingRatio = spacingRatio;

            ImGui::PopItemWidth();
            ShowTooltip("With Even spacing: 1.0 keeps the frames evenly spaced\n"
                        "Higher: the real frame shows sooner, one gap a little longer");
            ImGui::EndDisabled();

            if (const auto status = OpenFG::Status(); status.starts_with("not running"))
                ImGui::TextColored(StatusError(), "OpenFG %s", MenuLocale::Status(status).c_str());
            else
                ImGui::Text("OpenFG: %s", MenuLocale::Status(status).c_str());

            if (openFgHint != nullptr)
                ImGui::TextColored(StatusWarn(), "%s", MenuLocale::Text(openFgHint));

            float realMs = 0.0f, generatedMs = 0.0f;
            uint32_t count = 0;
            OpenFG::Timings(realMs, generatedMs, count);

            if (realMs > 0.0f)
                ImGui::Text("OpenFG GPU: %.2f ms per real frame + %.2f ms per generated (%uX)", realMs, generatedMs,
                            count + 1);
        }

        // One FG status for every input and output pair, Reprojection shows its own. Not while the game's DLSS-FG
        // runs on NeuralHub, the DLSSG card shows that
        if (((state.activeFgOutput != FGOutput::NoFG && state.activeFgOutput != FGOutput::Reprojection) ||
             state.activeFgInput == FGInput::NvngxFG) &&
            !state.GameDlssgBlocksOwnFG())
        {
            RenderFGStatus(state, config);
        }

        // XeFG input to XeFG output: the game's own XeFG, like Override DLSSG Ratio
        if (XeFGInputs::Passthrough() && XeFGInputs::MaxInterpolations() >= 1)
        {
            ImGui::PushItemWidth(150.0f * menuResScale);
            RenderRatioOverrideSlider("Override XeFG Ratio", config->FGXeFGOverrideInterpolationCount,
                                      (int) XeFGInputs::MaxInterpolations());
            ImGui::PopItemWidth();
        }

        const bool dlssgInputOrOutput =
            (state.activeFgOutput == FGOutput::DLSSG || state.activeFgInput == FGInput::DLSSG) &&
            !state.GameDlssgBlocksOwnFG();

        ImGui::BeginDisabled(state.dlssgGameDMFGSupported && config->FGDLSSGOverrideForceDMFG.value_or_default());
        if (state.dlssgMfgMax.has_value() && state.dlssgMfgMax.value() >= 1 && !dlssgInputOrOutput)
        {
            ImGui::PushItemWidth(150.0f * menuResScale);

            if (RenderRatioOverrideSlider("Override DLSSG Ratio", config->FGDLSSGOverrideInterpolationCount,
                                          state.dlssgMfgMax.value()))
            {
                LOG_DEBUG("DLSSG Interpolation Count set to: {}",
                          config->FGDLSSGOverrideInterpolationCount.has_value()
                              ? std::to_string(config->FGDLSSGOverrideInterpolationCount.value())
                              : std::string("Default"));

                StreamlineHooks::updateDlssgOptions();
            }

            ImGui::PopItemWidth();
        }

        ImGui::EndDisabled();

        // danielblnc 0.9.0's DLSS-FG options, which the host reads from neuralhub.ini while the game runs
        if (const char* hostBuild = DlssNr::AmdBridge::NgxHostBuild();
            hostBuild && strcmp(hostBuild, "0.9.0") == 0 && DlssNr::AmdBridge::NeuralHubFgServed() &&
            IdentifyGpu::getPrimaryGpu().vendorId != VendorId::Nvidia)
        {
            ImGui::Text("NeuralHub DLSS-FG (danielblnc 0.9.0)");
            static const std::vector<MenuOption<std::string>> hostMultipliers = {
                { "Game", "Game's choice", "The multiplier set in the game's menu" },
                { "2x", "2X", "" }, { "3x", "3X", "" }, { "4x", "4X", "" },
                { "5x", "5X", "Needs Streamline 2.14 or later" }, { "6x", "6X", "Needs Streamline 2.14 or later" },
                { "Dynamic", "Dynamic", "The largest multiplier that fits the display's refresh rate" }
            };
            static const std::vector<MenuOption<std::string>> hostPresets = {
                { "Auto", "Auto", "What the game asks for" },
                { "A", "A", "" },
                { "B", "B", "Needs the game's UI layers, otherwise it runs as A" },
                { "C", "C (Lite)", "About twice as fast" }
            };
            static const std::vector<MenuOption<std::string>> hostQualities = {
                { "Fast", "Fast", "Trades a little quality for speed" }, { "Reference", "Reference", "" }
            };
            const auto before = std::make_tuple(config->HostFgMultiplier.value_or_default(),
                                                config->HostFgPreset.value_or_default(),
                                                config->HostFgQuality.value_or_default());
            std::string multiplier = std::get<0>(before), preset = std::get<1>(before), quality = std::get<2>(before);
            ImGui::PushItemWidth(150.0f * menuResScale);
            PopulateCombo("NeuralHub multiplier", multiplier, hostMultipliers);
            ShowTooltip("Generated frames per rendered one; it changes while the game runs");
            PopulateCombo("NeuralHub preset", preset, hostPresets);
            PopulateCombo("NeuralHub quality", quality, hostQualities);
            ImGui::PopItemWidth();
            if (std::make_tuple(multiplier, preset, quality) != before)
            {
                config->HostFgMultiplier = multiplier;
                config->HostFgPreset = preset;
                config->HostFgQuality = quality;
                AmdPreSr::NgxHostFgSettingsChanged();
            }
        }

        if (state.dlssgGameDMFGSupported && !dlssgInputOrOutput)
        {
            ImGui::SameLine(0.0f, 16.0f);

            if (bool dynamicMFG = config->FGDLSSGOverrideForceDMFG.value_or_default();
                ImGui::Checkbox("Force Dynamic MFG", &dynamicMFG))
            {
                config->FGDLSSGOverrideForceDMFG = dynamicMFG;
                StreamlineHooks::updateDlssgOptions();
            }

            bool adaUnlock = config->FGDLSSGAdaMfgUnlock.value_or_default();

            if (ImGui::Checkbox("Unlock MFG on RTX 40", &adaUnlock))
                config->FGDLSSGAdaMfgUnlock = adaUnlock;

            // The patch is applied once, as nvngx_dlssg.dll loads, so the box moving does nothing
            // this session. Say so beside it rather than only in the tooltip.
            if (adaUnlock != (state.dlssgMfgMax.value_or(1) > 1))
            {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(1.f, 0.8f, 0.f, 1.f), "(restart to apply)");
            }

            // What the last attempt found.
            //
            // The signatures carry the shape of the code they patch, so a module nobody has looked at
            // is not recognised -- the expected outcome on an unexamined version, not a fault. Saying
            // which version that was is the difference between a report that can be acted on and "it
            // does not work".
            if (adaUnlock)
            {
                const auto& mfg = MfgUnlock::LastStatus();

                const ImVec4 good(0.4f, 0.9f, 0.5f, 1.f);
                const ImVec4 bad(1.f, 0.55f, 0.4f, 1.f);

                if (!mfg.ModuleFound)
                {
                    ImGui::TextColored(bad, "nvngx_dlssg.dll is not loaded -- this game is not running "
                                            "DLSS frame generation.");
                }
                else
                {
                    const char* version = mfg.SnippetVersion.empty() ? "version unknown" : mfg.SnippetVersion.c_str();

                    if (mfg.AdvertiseMatched && mfg.ValidateMatched)
                        ImGui::TextColored(good, "nvngx_dlssg %s: both gates patched.", version);
                    else
                        ImGui::TextColored(bad,
                                           "nvngx_dlssg %s: not recognised (advertise %s, validate %s)."
                                           " Report this version.",
                                           version, mfg.AdvertiseMatched ? "ok" : "no",
                                           mfg.ValidateMatched ? "ok" : "no");

                    if (mfg.KernelsRewritten > 0)
                        ImGui::TextColored(good, "%u kernel containers run the Blackwell image.", mfg.KernelsRewritten);
                }
            }

            ShowTooltip("Raises the generated frame maximum in nvngx_dlssg.dll and in the count Streamline "
                           "reports, so the ratio above offers up to 6X on pre-Blackwell cards. Patched in "
                           "memory; the file on disk is not touched. Takes effect on the next game start.\n\n"
                           "Pacing above 2X is uneven -- the module expects Blackwell's flip metering hardware. "
                           "Try DisableFlipMetering under [NvApi] alongside it.\n\n"
                           "Undocumented and unsupported by NVIDIA.");

            ImGui::BeginDisabled(state.dlssgLastSetMode != sl::DLSSGMode::eDynamic);
            static float fpsTarget = config->FGDLSSGFramerateTargetDMFG.value_or_default();
            const float fpsSliderMax = (float) std::max(200, refreshRate);
            ImGui::SliderFloat("DMFG FPS Target", &fpsTarget, 0, fpsSliderMax, "%.0f");

            ShowTooltip("An active limit of 0 means auto-detect the display refresh rate");

            if (ImGui::Button("Apply Target"))
            {
                config->FGDLSSGFramerateTargetDMFG = fpsTarget;
                StreamlineHooks::updateDlssgOptions();
            }

            ImGui::SameLine(0.0f, 16.0f);

            if (ImGui::Button("Reset Target"))
            {
                fpsTarget = 0.0f;
                config->FGDLSSGFramerateTargetDMFG.reset();
            }

            ImGui::EndDisabled();
        }

        auto fgOutput = state.CurrentFG();
        if (state.activeFgOutput != FGOutput::NoFG && state.activeFgInput != FGInput::NoFG &&
            state.activeFgInput != FGInput::NvngxFG && fgOutput)
        {
            // Reprojection has its own "Show static elements" for the same compare
            if (state.activeFgOutput != FGOutput::Reprojection)
            {
                ImGui::Checkbox("Show Detected UI", &state.fgHudlessCompare);
                ShowTooltip("Needs HUDless texture to compare with final image.\n"
                            "UI elements and ONLY UI elements should have a pink tint!");
            }

            const auto isUsingUIAny = fgOutput->IsUsingUIAny();

            ImGui::BeginDisabled(!isUsingUIAny);

            if (bool drawUIOverFG = config->FGDrawUIOverFG.value_or_default();
                ImGui::Checkbox("Draw UI over", &drawUIOverFG))
            {
                config->FGDrawUIOverFG = drawUIOverFG;
            }
            ShowTooltip("Draws UI resource over the final image\n"
                        "If no UI visible, enable this!");

            ImGui::EndDisabled();

            ImGui::SameLine(0.0f, 16.0f);

            ImGui::BeginDisabled(!isUsingUIAny || !config->FGDrawUIOverFG.value_or_default());

            if (bool uiPremultipliedAlpha = config->FGUIPremultipliedAlpha.value_or_default();
                ImGui::Checkbox("UI Premult. alpha", &uiPremultipliedAlpha))
            {
                config->FGUIPremultipliedAlpha = uiPremultipliedAlpha;
            }
            ShowTooltip("If UI is too bright, disable this option");

            ImGui::EndDisabled();
        }

        // Inputs where the game tags its own HUDless and UI for Opti's FG output
        const bool gameInput = state.activeFgInput == FGInput::DLSSG || state.activeFgInput == FGInput::FSRFG ||
                               state.activeFgInput == FGInput::FSRFG30 || state.activeFgInput == FGInput::XeFG;
        // The game calls the Nvngx replacement directly, there's no Opti FG output
        const bool nvngxInput = state.activeFgInput == FGInput::NvngxFG;
        const bool outputSettings = fgOutput != nullptr && state.activeFgInput != FGInput::NoFG;
        // FSR FG output and every Nvngx replacement run the HUD cutoff
        const bool showHudCutoff =
            nvngxInput || state.activeFgNvngx != FGNvngxReplacement::None || state.activeFgOutput == FGOutput::FSRFG;

        if (outputSettings || nvngxInput || showHudCutoff)
        {
            if (auto ch = ScopedCollapsingHeader("Advanced FG Settings"); ch.IsHeaderOpen())
            {
                ScopedIndent indent {};
                ImGui::Spacing();

                if ((outputSettings && gameInput) || nvngxInput)
                {
                    if (!nvngxInput)
                    {
                        bool disableUI = config->FGDisableUI.value_or_default();
                        ImGui::BeginDisabled(!fgOutput->IsUsingUIAny() && !disableUI);

                        if (ImGui::Checkbox("Disable UI texture", &disableUI))
                        {
                            config->FGDisableUI = disableUI;
                            fgOutput->UpdateTarget();
                        }

                        ShowTooltip("For when the game sends a UI texture, but you want to disable it\n"
                                    "Greyed out while the game doesn't send one");

                        ImGui::EndDisabled();
                        ImGui::SameLine(0.0f, 16.0f);
                    }

                    // With Nvngx as input there's no Opti FG output to tell if the game sends one
                    bool disableHudless = config->FGDisableHudless.value_or_default();
                    ImGui::BeginDisabled(!nvngxInput && !fgOutput->IsUsingHudlessAny() && !disableHudless);

                    if (ImGui::Checkbox("Disable HUDless", &disableHudless))
                        config->FGDisableHudless = disableHudless;

                    ShowTooltip(nvngxInput ? "For when the game sends HUDless, but you want to disable it\n"
                                             "Might be required for some sets of DispatchFlags"
                                           : "For when the game sends HUDless, but you want to disable it\n"
                                             "Greyed out while the game doesn't send one");

                    ImGui::EndDisabled();
                }

                if (outputSettings && gameInput)
                {
                    // Read by the Streamline and FSR FG inputs
                    const bool validNowInput = state.activeFgInput != FGInput::XeFG;

                    if (validNowInput)
                    {
                        bool depthValidNow = config->FGDepthValidNow.value_or_default();
                        if (ImGui::Checkbox("Depth as ValidNow", &depthValidNow))
                            config->FGDepthValidNow = depthValidNow;

                        ShowTooltip("Will use more VRAM, but Uniscaler needs this\n"
                                    "Maybe some other games might need too");

                        ImGui::SameLine(0.0f, 16.0f);

                        bool velocityValidNow = config->FGVelocityValidNow.value_or_default();
                        if (ImGui::Checkbox("Velocity as ValidNow", &velocityValidNow))
                            config->FGVelocityValidNow = velocityValidNow;

                        ShowTooltip("Will use more VRAM, but Uniscaler needs this\n"
                                    "Maybe some other games might need too");

                        bool hudlessValidNow = config->FGHudlessValidNow.value_or_default();
                        if (ImGui::Checkbox("HUDless as ValidNow", &hudlessValidNow))
                            config->FGHudlessValidNow = hudlessValidNow;

                        ShowTooltip("Will use more VRAM, but some games might need this");

                        ImGui::SameLine(0.0f, 16.0f);
                    }

                    bool firstHudless = config->FGOnlyAcceptFirstHudless.value_or_default();
                    if (ImGui::Checkbox("Accept First HUDless", &firstHudless))
                        config->FGOnlyAcceptFirstHudless = firstHudless;

                    ShowTooltip("If source tags more than one HUDless, only use the first one");

                    // FFX API inputs can tag HUDless at both config and dispatch
                    if (state.activeFgInput == FGInput::FSRFG)
                    {
                        bool skipConfig = config->FSRFGSkipConfigForHudless.value_or_default();
                        if (ImGui::Checkbox("Skip Config for HUDless", &skipConfig))
                            config->FSRFGSkipConfigForHudless = skipConfig;

                        ShowTooltip("Do not use HUDless set at ffxConfig");

                        ImGui::SameLine(0.0f, 16.0f);

                        bool skipDispatch = config->FSRFGSkipDispatchForHudless.value_or_default();
                        if (ImGui::Checkbox("Skip Dispatch for HUDless", &skipDispatch))
                            config->FSRFGSkipDispatchForHudless = skipDispatch;

                        ShowTooltip("Do not use HUDless set at ffxDispatch");
                    }
                }

                if (nvngxInput)
                {
                    // Issue mostly shows up on AMD on Windows on pre-RDNA3 in some non-UE games
                    // Hide to reduce confusion, config is still read
                    const auto activeNvngxFg = state.activeFgNvngx;
                    const bool isUnrealEngine = state.NVNGX_Engine == NVSDK_NGX_ENGINE_TYPE_UNREAL ||
                                                state.gameQuirks & GameQuirk::ForceUnrealEngine;
                    const bool isDllProxyNvngxType = activeNvngxFg == FGNvngxReplacement::Nukems ||
                                                     activeNvngxFg == FGNvngxReplacement::Arturs ||
                                                     activeNvngxFg == FGNvngxReplacement::Custom;

                    if (state.swapchainApi == DX12 && isDllProxyNvngxType && !primaryGpu.dlssCapable &&
                        primaryGpu.fsr4Support == FSR4Support::None && !primaryGpu.d3d12IsVkd3dProton &&
                        !isUnrealEngine)
                    {
                        if (bool makeDepthCopy = config->NvngxFGMakeDepthCopy.value_or_default();
                            ImGui::Checkbox("Fix broken visuals", &makeDepthCopy))
                        {
                            config->NvngxFGMakeDepthCopy = makeDepthCopy;
                        }
                        ShowTooltip("Makes a copy of the depth buffer\nCan fix broken visuals in some games on AMD "
                                    "GPUs under Windows\nCan cause stutters, so best to use only when necessary");
                    }
                }

                if (outputSettings)
                {
                    if (bool skipReset = config->FGSkipReset.value_or_default();
                        ImGui::Checkbox("Skip Reset", &skipReset))
                    {
                        config->FGSkipReset = skipReset;
                    }

                    ShowTooltip("Don't use reset signals from FG Inputs");

                    ImGui::PushItemWidth(80.0f * menuResScale);

                    auto frameAhead = config->FGAllowedFrameAhead.value_or_default();
                    if (ImGui::InputInt("Frame Ahead", &frameAhead, 1, 1) && frameAhead > 0 && frameAhead < 4)
                    {
                        config->FGAllowedFrameAhead = frameAhead;
                    }

                    ShowTooltip("Number of frames the FG is allowed to be ahead of the game\n"
                                "Might prevent FG on/off switching, but also might cause issues");

                    ImGui::PopItemWidth();

                    // Only FSR FG and XeFG take frame times
                    if (state.activeFgOutput == FGOutput::FSRFG || state.activeFgOutput == FGOutput::XeFG)
                    {
                        ImGui::SameLine(0.0f, 16.0f);

                        const char* ftSources[] = { "Input", "Opti", "Zero" };
                        const char* ftSourceInfos[] = { "Uses frametimes provided by\nDLSSG or FSR-FG ",
                                                        "Uses frametimes calculated by Opti",
                                                        "Let XeFG to handle frametimes" };

                        auto currentSet = (int) config->FTInput.value_or_default();
                        auto currentSourceCount = state.activeFgOutput == FGOutput::XeFG ? 3 : 2;

                        ImGui::PushItemWidth(95.0f * menuResScale);

                        if (ImGui::BeginCombo("FT Input", ftSources[currentSet]))
                        {
                            for (size_t i = 0; i < currentSourceCount; i++)
                            {
                                if (ImGui::Selectable(ftSources[i], currentSet == i))
                                {
                                    LOG_DEBUG("FTInput has changed {} -> {}", ftSources[currentSet], ftSources[i]);
                                    config->FTInput = (FrameTimeSource) i;
                                }

                                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                                    ImGui::SetTooltip(ftSourceInfos[i]);
                            }

                            ImGui::EndCombo();
                        }

                        ImGui::PopItemWidth();

                        ShowTooltip("Select source for frametime\n"
                                    "Might help frame pacing and stutter issues");
                    }
                }

                if (showHudCutoff)
                {
                    float fgHudCutoff = config->FGHudCutoff.value_or_default();
                    if (ImGui::SliderFloat("Hud Cutoff", &fgHudCutoff, 0.00f, 1.0f, "%.2f"))
                        config->FGHudCutoff = fgHudCutoff;

                    ShowTooltip(nvngxInput ? "Cutoffs transparency from UI to help with interpolation\n0.0 is auto"
                                           : "Cutoffs transparency from UI to help with interpolation\n"
                                             "You can use Show Detected UI to see the difference\n0.0 is auto");
                }
            }
        }
    }
}

// Replaces the Active checkbox + MFG combo of FG outputs with a single slider
// maxInterpolationCount of 0 means the output doesn't generate frames, "On" is shown instead of "2X"
void MenuCommon::RenderFGModeSlider(RenderMenuContext& ctx, const char* label, int maxInterpolationCount,
                                    CustomOptional<int>* countConfig, const char* tooltip, bool liveCountChange)
{
    auto& state = ctx.state;
    auto config = ctx.config;

    // -1 = Default (follow game), 0 = Off, >0 = interpolated frame count
    auto modeName = [&](int mode) -> std::string
    {
        if (mode < 0)
            return "Default";

        if (mode == 0)
            return "Off";

        if (maxInterpolationCount == 0)
            return "On";

        return std::format("{}X", mode + 1);
    };

    const int maxMode = std::max(maxInterpolationCount, 1);

    int current = 0;
    if (config->FGFollowsGame())
        current = -1;
    else if (config->FGEnabled.value_or_default())
        current = countConfig != nullptr ? std::clamp(countConfig->value_or_default(), 1, maxMode) : 1;

    // Slider order: Off, (Default), 2X, 3X... up to the output's max
    std::vector<int> modes { 0 };
    if (Config::FGCanFollowGame())
        modes.push_back(-1);

    for (int mode = 1; mode <= maxMode; mode++)
        modes.push_back(mode);

    int index = (int) (std::find(modes.begin(), modes.end(), current) - modes.begin());
    if (index >= (int) modes.size())
        index = 0;

    auto stepName = [&](int step) -> std::string
    {
        const int mode = modes[step];
        if (mode >= 0)
            return modeName(mode);

        const int gameMode =
            state.dlssgInputGameEnabled ? std::min(state.dlssgInputGameInterpolationCount, maxMode) : 0;
        return std::format("{} ({})", MenuLocale::Text(modeName(mode).c_str()),
                           MenuLocale::Text(modeName(gameMode).c_str()));
    };

    ImGui::PushItemWidth(150.0f * ctx.menuResScale);

    if (RenderStepSlider(label, index, (int) modes.size(), stepName) && modes[index] != current)
    {
        const int mode = modes[index];
        fgHotkeyLeftDefault = false;

        if (mode < 0)
        {
            config->FGEnabled = std::optional<bool> {};
        }
        else
        {
            config->FGEnabled = mode > 0;

            if (mode > 0 && countConfig != nullptr)
                *countConfig = mode;
        }

        LOG_DEBUG("FG mode set to: {}", modeName(mode));

        // Between two counts the output can take the new one without a restart
        if (config->IsFGEnabled() && !(liveCountChange && current > 0 && mode > 0))
            state.fgChanged = true;
    }

    ImGui::PopItemWidth();

    if (tooltip != nullptr)
        ShowTooltip(tooltip);
    else if (Config::FGCanFollowGame())
        ShowTooltip("Frame Generation mode\nDefault follows the game's DLSS FG setting");
    else
        ShowTooltip("Frame Generation mode");
}


void MenuCommon::RenderFrameGenerationRuntimeSettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& currentFeature = ctx.currentFeature;
    auto& menuResScale = ctx.menuResScale;
    auto& primaryGpu = *ctx.primaryGpu;
    auto fgOutput = state.currentFG;

    const UiTargetMode uiTargetMode = getUiTargetMode();
    const bool outputIsHdr = uiTargetMode != UiTargetMode::SDR;

    // FSR FG controls
    if (ScopedCard::Shows("fg_fsrfg") && state.activeFgOutput == FGOutput::FSRFG &&
        state.activeFgInput != FGInput::NoFG && state.FGSwapchainExists())
    {
        if (state.activeFgInput != FGInput::Upscaler ||
            (currentFeature != nullptr && !currentFeature->IsFrozen()) &&
                (state.currentVkFG != nullptr || FfxApiProxy::IsFsrFgReady()))
        {
            ScopedCard card { "FSR FG Settings" };

            // The output resets an index from a game with more FFX versions
            if (_ffxFGIndex < 0 || _ffxFGIndex >= (int) state.ffxFGVersionNames.size())
                _ffxFGIndex = config->FfxFGIndex.value_or_default();

            if (state.ffxFGVersionNames.size() > 0)
            {
                ImGui::PushItemWidth(115.0f * menuResScale);

                auto currentName = StrFmt("FSR %s", state.ffxFGVersionNames[_ffxFGIndex]);
                if (ImGui::BeginCombo("FFX FG Version", currentName.c_str()))
                {
                    for (int n = 0; n < state.ffxFGVersionIds.size(); n++)
                    {
                        auto name = StrFmt("FSR %s", state.ffxFGVersionNames[n]);
                        if (ImGui::Selectable(name.c_str(), config->FfxFGIndex.value_or_default() == n))
                        {
                            _ffxFGIndex = n;
                            config->FfxFGIndex = _ffxFGIndex;
                            state.fgChanged = true;
                            state.scChanged = true;
                        }
                    }

                    ImGui::EndCombo();
                }
                ImGui::PopItemWidth();

                ShowTooltip("List of FGs reported by FFX SDK");
            }

            // OpenFG has its own switch beside FG Output
            if (!state.openFgActive)
                RenderFGModeSlider(ctx, "Frame Gen##fsrfg", 1, nullptr);

            bool fgAsync = config->FGAsync.value_or_default();
            if (ImGui::Checkbox("Allow Async", &fgAsync))
            {
                config->FGAsync = fgAsync;

                if (config->IsFGEnabled())
                {
                    state.fgChanged = true;
                    state.scChanged = true;
                    LOG_DEBUG("Async set FGChanged");
                }
            }
            ShowTooltip("Enable Async for better FG performance\nMight cause crashes, especially with HUD Fix!");

            if (state.amdFlipMeterCreated)
            {
                ImGui::SameLine(0.0f, 16.0f);

                bool disableFlipMetering = config->FSRFGDisableFlipMetering.value_or_default();
                if (ImGui::Checkbox("Disable HW Flip Metering", &disableFlipMetering))
                {
                    config->FSRFGDisableFlipMetering = disableFlipMetering;
                    Amdxc64Hooks::ApplyFlipMeterOverride();
                }
                ShowTooltip("Overrides the AMD hardware flip metering requested by FSR");

                ImGui::SameLine(0.0f, 16.0f);

                if (state.amdFlipMeterMode != 0)
                    ImGui::TextDisabled("(Mode %u)", state.amdFlipMeterMode);
                else
                    ImGui::TextDisabled("(Off)");

                ShowTooltip("Flip metering mode applied in the driver\nFSR only requests it in exclusive or "
                            "borderless fullscreen");
            }

            ImGui::Spacing();

            if (auto ch = ScopedCollapsingHeader("Advanced FSR FG Settings"); ch.IsHeaderOpen())
            {
                ScopedIndent indent {};
                ImGui::Spacing();

                if (ImGui::BeginTable("fsrfgAdvanced", 2, ImGuiTableFlags_SizingStretchSame))
                {
                    ImGui::TableNextColumn();
                    if (ConfigCheckbox("Debug View##2", config->FGDebugView,
                                       "Enable FSR3.1-FG Debug view\n\n"
                                       "Top left: Game Motion Vectors\n"
                                       "Top middle: GMV Depth\n"
                                       "Top right: Optical Flow MV\n"
                                       "Middle: Interpolated frame only\n"
                                       "Bottom left: Disocclusion mask\n"
                                       "Bottom middle: Interpolation source (w/o UI)\n"
                                       "Bottom right: HUDless resource") &&
                        config->IsFGEnabled())
                    {
                        state.fgChanged = true;
                        LOG_DEBUG("DebugView set FGChanged");
                    }

                    if (state.currentFG && state.currentFG->Version().major > 3)
                    {
                        ImGui::TableNextColumn();
                        if (ConfigCheckbox("Enable Watermark", config->FSRFGEnableWatermark,
                                           "Enables the FSR FG watermark"))
                        {
                            Util::SetFlagEnvVar(L"MLFI-WATERMARK", config->FSRFGEnableWatermark.value_or_default());

                            // The driver reads the variable on context creation, SCchanged also required
                            if (config->IsFGEnabled())
                            {
                                state.fgChanged = true;
                                state.scChanged = true;
                            }
                        }
                    }

                    ImGui::TableNextColumn();
                    ImGui::Checkbox("FG Only Generated", &state.fgOnlyGenerated);
                    ShowTooltip("Display only FSR 3.1 Generated frames");

                    ImGui::TableNextColumn();
                    ConfigCheckbox("Debug Reset Lines", config->FGDebugResetLines,
                                   "Enables drawing of Interpolation skip lines");

                    ImGui::TableNextColumn();
                    ConfigCheckbox("Debug Tear Lines", config->FGDebugTearLines,
                                   "Enables drawing of Tear and Interpolation skip lines");

                    ImGui::TableNextColumn();
                    ConfigCheckbox("Debug Pacing Lines", config->FGDebugPacingLines, "Enables drawing of Pacing lines");

                    ImGui::EndTable();
                }

                ImGui::Spacing();
                if (ImGui::TreeNode("FG Rectangle Settings"))
                {
                    ImGui::PushItemWidth(95.0f * menuResScale);
                    int rectLeft = config->FGRectLeft.value_or(0);
                    if (ImGui::InputInt("Rect Left", &rectLeft))
                        config->FGRectLeft = rectLeft;

                    ImGui::SameLine(0.0f, 16.0f);
                    int rectTop = config->FGRectTop.value_or(0);
                    if (ImGui::InputInt("Rect Top", &rectTop))
                        config->FGRectTop = rectTop;

                    int rectWidth = config->FGRectWidth.value_or(0);
                    if (ImGui::InputInt("Rect Width", &rectWidth))
                        config->FGRectWidth = rectWidth;

                    ImGui::SameLine(0.0f, 16.0f);
                    int rectHeight = config->FGRectHeight.value_or(0);
                    if (ImGui::InputInt("Rect Height", &rectHeight))
                        config->FGRectHeight = rectHeight;

                    ImGui::PopItemWidth();
                    ShowTooltip("Frame generation rectangle, adjust for letterboxed content");

                    ImGui::BeginDisabled(!config->FGRectLeft.has_value() && !config->FGRectTop.has_value() &&
                                         !config->FGRectWidth.has_value() && !config->FGRectHeight.has_value());

                    if (ImGui::Button("Reset FG Rect"))
                    {
                        config->FGRectLeft.reset();
                        config->FGRectTop.reset();
                        config->FGRectWidth.reset();
                        config->FGRectHeight.reset();
                    }

                    ShowTooltip("Resets Frame generation rectangle");

                    ImGui::EndDisabled();
                    ImGui::TreePop();
                }

                // Vulkan FSR-FG reports FFX SDK versions, SDK 1.1.3 is FSR 3.1.3
                auto fg = state.CurrentFG();
                auto fptMinVersion =
                    state.currentVkFG != nullptr ? feature_version { 1, 1, 3 } : feature_version { 3, 1, 3 };
                if (fg != nullptr && (strcmp(fg->Name(), "FSR-FG") == 0 || strcmp(fg->Name(), "OpenFG") == 0) &&
                    fg->Version() >= fptMinVersion)
                {
                    ImGui::Spacing();

                    if (ImGui::TreeNode("Frame Pacing Tuning"))
                    {
                        auto fptEnabled = config->FGFramePacingTuning.value_or_default();
                        if (ImGui::Checkbox("Enable Tuning", &fptEnabled))
                        {
                            config->FGFramePacingTuning = fptEnabled;
                            state.fsrfgFramePaceTuningChanged = true;
                        }

                        ImGui::BeginDisabled(!config->FGFramePacingTuning.value_or_default());

                        ImGui::PushItemWidth(115.0f * menuResScale);
                        auto fptSafetyMargin = config->FGFPTSafetyMarginInMs.value_or_default();
                        if (ImGui::InputFloat("Safety Margins in ms", &fptSafetyMargin, 0.01f, 0.1f, "%.2f"))
                            config->FGFPTSafetyMarginInMs = fptSafetyMargin;
                        ShowTooltip("Safety margins in millisecons\n"
                                    "FSR default value: 0.1ms\n"
                                    "Opti default value: 0.01ms");

                        auto fptVarianceFactor = config->FGFPTVarianceFactor.value_or_default();
                        if (ImGui::SliderFloat("Variance Factor", &fptVarianceFactor, 0.0f, 1.0f, "%.2f"))
                            config->FGFPTVarianceFactor = fptVarianceFactor;
                        ShowTooltip("Variance factor\n"
                                    "FSR default value: 0.1\n"
                                    "Opti default value: 0.3");
                        ImGui::PopItemWidth();

                        // FFX's Vulkan swapchain only reads the safety margin and variance factor
                        ImGui::BeginDisabled(state.currentVkFG != nullptr);

                        auto fpHybridSpin = config->FGFPTAllowHybridSpin.value_or_default();
                        if (ImGui::Checkbox("Enable Hybrid Spin", &fpHybridSpin))
                            config->FGFPTAllowHybridSpin = fpHybridSpin;
                        ShowTooltip("Allows pacing spinlock to sleep, should reduce CPU usage\n"
                                    "Might cause slow ramp up of FPS");

                        ImGui::PushItemWidth(115.0f * menuResScale);
                        auto fptHybridSpinTime = config->FGFPTHybridSpinTime.value_or_default();
                        if (ImGui::SliderInt("Hybrid Spin Time", &fptHybridSpinTime, 0, 100))
                            config->FGFPTHybridSpinTime = fptHybridSpinTime;
                        ShowTooltip("How long to spin if FPTHybridSpin is true. Measured in timer "
                                    "resolution units.\n"
                                    "Not recommended to go below 2. Will result in frequent overshoots");
                        ImGui::PopItemWidth();

                        auto fpWaitForSingleObjectOnFence =
                            config->FGFPTAllowWaitForSingleObjectOnFence.value_or_default();
                        if (ImGui::Checkbox("Enable WaitForSingleObjectOnFence", &fpWaitForSingleObjectOnFence))
                        {
                            config->FGFPTAllowWaitForSingleObjectOnFence = fpWaitForSingleObjectOnFence;
                        }
                        ShowTooltip("Allows WaitForSingleObject instead of spinning for fence value");

                        ImGui::EndDisabled();

                        if (ImGui::Button("Apply Timing Changes"))
                            state.fsrfgFramePaceTuningChanged = true;

                        ImGui::EndDisabled();
                        ImGui::TreePop();
                    }
                }

                ImGui::Spacing();
                ImGui::Spacing();
            }
        }
    }

    if (ChildWindowFinalImageFG(state, config))
    {
        ImGui::SeparatorText(state.swapchainApi == API::OpenGL ? "Frame Generation (OpenGL XeFG)"
                                                               : "Frame Generation (Vulkan XeFG)");
        bool enabled = config->FGEnabled.value_or_default();
        if (ImGui::Checkbox("Active##VulkanXeFG", &enabled))
            config->FGEnabled = enabled;

        // The provider's maximum is known once the presenter runs; until then the list stops at 3X.
        const int maximum = std::max(2, AmdPresentExperimental::childFgMaximum.load());
        const int live = AmdPresentExperimental::childFgInterpolated.load();
        const bool autoMode = !config->FGXeFGInterpolationCount.has_value();
        const int chosen = config->FGXeFGInterpolationCount.value_or(2);
        char label[64];
        if (autoMode)
            std::snprintf(label, sizeof(label), MenuLocale::Text("Auto (%dX)"), (live > 0 ? live : 2) + 1);
        else
            std::snprintf(label, sizeof(label), "%dX", chosen + 1);
        ImGui::SameLine(0.0f, 16.0f);
        ImGui::PushItemWidth(95.0f * menuResScale);
        if (ImGui::BeginCombo("MFG##VulkanXeFG", label))
        {
            if (ImGui::Selectable("Auto", autoMode))
                config->FGXeFGInterpolationCount = std::nullopt;
            for (int count = 1; count <= maximum; count++)
            {
                char item[8];
                std::snprintf(item, sizeof(item), "%dX", count + 1);
                if (ImGui::Selectable(item, !autoMode && chosen == count))
                    config->FGXeFGInterpolationCount = count;
            }
            ImGui::EndCombo();
        }
        ImGui::PopItemWidth();
        ShowHelpMarker("Frames shown per rendered frame\n\n"
                       "Auto is 3X, or 2X when the XeFG provider allows no MFG.\n"
                       "Above 4X the generated frames come faster than the display\n"
                       "refreshes, so VSync or a frame rate cap is needed.");

        bool debugView = config->FGXeFGDebugView.value_or_default();
        if (ImGui::Checkbox("Debug View##VulkanXeFG", &debugView))
            config->FGXeFGDebugView = debugView;
        ShowHelpMarker("Enable XeFG Debug view");
        ImGui::SameLine(0.0f, 16.0f);
        ImGui::Checkbox("Only FG##VulkanXeFG", &state.fgOnlyGenerated);
        ShowHelpMarker("Enable XeFG Debug Feature Only FG");
        if (live > 0)
            ImGui::TextDisabled("Output: %dX", live + 1);
    }

    // XeFG controls
    if (ScopedCard::Shows("fg_xefg") && state.activeFgOutput == FGOutput::XeFG &&
        state.activeFgInput != FGInput::NoFG && state.activeFgInput != FGInput::ForceXeLL &&
        state.currentFGSwapchain != nullptr && XeFGProxy::InitXeFG() && fgOutput)
    {
        ScopedCard card { "XeFG Settings" };

        bool ignoreChecks = config->FGXeFGIgnoreInitChecks.value_or_default();

        bool nativeAA = false;
        if (state.activeFgInput == FGInput::Upscaler && currentFeature != nullptr)
            nativeAA = currentFeature->RenderWidth() == currentFeature->DisplayWidth();

        const bool finalImageFlow = config->DlssNrPresent.value_or_default() &&
                                    state.activeFgInput == FGInput::Upscaler && currentFeature == nullptr;
        const bool correctMVs = fgOutput->IsLowResMV() || nativeAA || finalImageFlow ||
                                (State::Instance().gameQuirks & GameQuirk::ForceFGRenderSizeMVs) || ignoreChecks;

        if (!correctMVs || state.realExclusiveFullscreen)
        {
            config->FGEnabled.set_volatile_value(false);
            config->FGXeFGDebugView.reset();
        }

        // The final image hands XeFG its own optical-flow motion and depth, whatever these keys say.
        const bool restartNeeded =
            !finalImageFlow && (config->FGXeFGDepthInverted.value_or_default() != fgOutput->IsInvertedDepth() ||
                                config->FGXeFGJitteredMV.value_or_default() != fgOutput->IsJitteredMVs() ||
                                config->FGXeFGHighResMV.value_or_default() == fgOutput->IsLowResMV());

        bool cantActivate = false;
        if (restartNeeded)
        {
            ImGui::TextColored(StatusWarn(), "Restart the game to apply correct XeFG settings!");
        }
        else
        {
            if (!correctMVs)
                ImGui::TextColored(StatusError(), "Requires disabling dilated motion vectors");

            if (!ignoreChecks && state.realExclusiveFullscreen)
            {
                cantActivate = true;
                ImGui::TextColored(StatusError(), "Borderless display mode required!");
            }

            if (!ignoreChecks && outputIsHdr)
            {
                if (state.currentSwapchainDesc.BufferDesc.Format >= DXGI_FORMAT_R32G32B32A32_TYPELESS &&
                    state.currentSwapchainDesc.BufferDesc.Format <= DXGI_FORMAT_R16G16B16A16_SINT)
                {
                    cantActivate = true;
                    ImGui::TextColored(StatusError(), "XeFG only supports HDR10");
                }
            }
        }

        if (!correctMVs || cantActivate || ignoreChecks)
        {
            if (ImGui::Checkbox("Ignore Init Checks", &ignoreChecks))
                config->FGXeFGIgnoreInitChecks = ignoreChecks;

            ShowTooltip("Ignores all prechecks for XeFG\n"
                        "Don't use this option to skip MV size warning for UE games!\n"
                        "It might cause crashes and bad IQ!");
        }

        const int maxCount = fgOutput->GetMaxInterpolationCount();
        const bool dynamicMFG = maxCount >= 1 && config->FGXeFGDynamicMFG.value_or_default();

        // Frame Gen at 2X: Dynamic MFG only switches between off and 2X
        const bool dynamicOnOff =
            std::clamp(config->FGXeFGInterpolationCount.value_or_default(), 1, std::max(maxCount, 1)) == 1;

        ImGui::BeginDisabled(!correctMVs || cantActivate);

        // Dynamic MFG: the Frame Gen setting is the most, the multiplier follows the game's frame rate
        if (dynamicMFG)
            RenderFGModeSlider(ctx, "Max Frame Gen###xefgMode", maxCount, &config->FGXeFGInterpolationCount,
                               "The highest multiplier Dynamic MFG may use");
        else
            RenderFGModeSlider(ctx, "Frame Gen###xefgMode", maxCount, &config->FGXeFGInterpolationCount);

        if (maxCount >= 1)
        {
            ImGui::SameLine(0.0f, 16.0f);

            if (bool dynamic = dynamicMFG; ImGui::Checkbox("Dynamic MFG##xefg", &dynamic))
                config->FGXeFGDynamicMFG = dynamic;

            ShowTooltip("Changes the multiplier on the fly to hit the target FPS,\n"
                        "up to the Frame Gen setting (at 2X: FG on or off).");
        }

        if (dynamicMFG)
        {
            // Applied on release, dragging doesn't restart Dynamic MFG every frame.
            // The slider's lowest step (9) is Auto, the lowest target is 10.
            constexpr float autoStep = 9.0f;
            static float xefgFpsTarget = std::max(config->FGXeFGFramerateTargetDMFG.value_or_default(), autoStep);
            const float fpsSliderMax = (float) std::max(200, refreshRate);

            ImGui::SetNextItemWidth(150.0f * menuResScale);
            ImGui::SliderFloat("Target FPS##xefg", &xefgFpsTarget, autoStep, fpsSliderMax,
                               xefgFpsTarget < autoStep + 0.5f ? "Auto" : "%.0f", ImGuiSliderFlags_AlwaysClamp);

            if (ImGui::IsItemDeactivatedAfterEdit())
            {
                if (xefgFpsTarget < autoStep + 0.5f)
                    config->FGXeFGFramerateTargetDMFG.reset();
                else
                    config->FGXeFGFramerateTargetDMFG = xefgFpsTarget;
            }

            ShowTooltip("Presented FPS to aim for, never above the FPS limit.\n"
                        "Auto: the FPS limit, or just under the refresh rate.");

            // The cap picks from 2X up, it needs a higher Frame Gen setting
            const bool targetAsCap = config->FGXeFGTargetAsCapDMFG.value_or_default() && !dynamicOnOff;

            if (!dynamicOnOff)
            {
                ImGui::SameLine(0.0f, 16.0f);

                if (bool cap = targetAsCap; ImGui::Checkbox("Use as FPS limit##xefg", &cap))
                    config->FGXeFGTargetAsCapDMFG = cap;

                ShowTooltip("Also limits FPS to the target and uses the lowest\n"
                            "multiplier that reaches it.");
            }

            // The cap holds the target with its own count logic
            ImGui::BeginDisabled(targetAsCap);

            const char* roundings[] = { "At most target", "Around target", "At least target" };
            int rounding = std::clamp(config->FGXeFGRoundingDMFG.value_or_default(), 0, 2);

            ImGui::SetNextItemWidth(150.0f * menuResScale);
            if (ImGui::Combo("##xefgRounding", &rounding, roundings, IM_ARRAYSIZE(roundings)))
                config->FGXeFGRoundingDMFG = rounding;

            ShowTooltip("Where FPS may land, as multipliers only come in steps:\n"
                        "at most, around or at least the target FPS.");

            // At 2X, 1X is the only other step
            if (!dynamicOnOff)
            {
                ImGui::SameLine(0.0f, 16.0f);

                if (bool allow1X = config->FGXeFGDynamicAllow1X.value_or_default();
                    ImGui::Checkbox("Allow 1X##xefg", &allow1X))
                {
                    config->FGXeFGDynamicAllow1X = allow1X;
                }

                ShowTooltip("Turns frame generation off when the game\n"
                            "alone gets close enough to the target.");
            }

            ImGui::EndDisabled();
        }

        bool fgDV = config->FGXeFGDebugView.value_or_default();
        if (ImGui::Checkbox("Debug View##2", &fgDV))
        {
            config->FGXeFGDebugView = fgDV;

            if (config->FGXeFGDebugView.value_or_default())
            {
                state.fgChanged = true;
                LOG_DEBUG("DebugView set FGChanged");
            }
        }
        ShowTooltip("Enable XeFG Debug view");

        ImGui::SameLine(0.0f, 16.0f);
        ImGui::Checkbox("Only FG", &state.fgOnlyGenerated);
        ShowTooltip("Enable XeFG Debug Feature Only FG");

        ImGui::EndDisabled();

        ImGui::SameLine(0.0f, 16.0f);
        bool fgBorderless = config->FGXeFGForceBorderless.value_or_default();
        if (ImGui::Checkbox("Force Borderless", &fgBorderless))
            config->FGXeFGForceBorderless = fgBorderless;

        ShowTooltip("Forces Borderless display mode\n\n"
                    "For best results, set fullscreen \n"
                    "resolution to your display resolution\n"
                    "Might cause some instability issues.\n\n"
                    "NEEDS GAME RESTART TO BE ACTIVE!");

        ImGui::SameLine(0.0f, 16.0f);
        ImGui::BeginDisabled(!fgOutput->IsUsingHudlessAny() || XeFGProxy::SetUiCompositionState() == nullptr);
        bool fgCompositeUI = config->FGXeFGUIComposition.value_or_default();
        if (ImGui::Checkbox("UI Composition", &fgCompositeUI))
            config->FGXeFGUIComposition = fgCompositeUI;

        ShowTooltip("Disable HUD/UI interpolation\n"
                    "Reverts back to previous XeFG 2 behaviour\n\n"
                    "Fixes artifacting transparent HUD/UI");
        ImGui::EndDisabled();

        // Takes effect once, at XeFG init: the pacing hook rewrites the present
        // thunk, so this cannot be toggled while the game is running.
        ImGui::SameLine(0.0f, 16.0f);
        bool fgExtraPacing = config->FGXeFGExtraPacing.value_or_default();
        if (ImGui::Checkbox("Extra Pacing", &fgExtraPacing))
            config->FGXeFGExtraPacing = fgExtraPacing;

        ShowTooltip("Pace every generated frame above 2X\n\n"
                    "Without it the provider hands the whole burst of generated\n"
                    "frames over at once and only spaces out the last one, which\n"
                    "reads as judder at 4X and above\n\n"
                    "NEEDS GAME RESTART TO BE ACTIVE!");

        if (config->IsFGEnabled() && FGHooks::RtssLoaded())
        {
            // Two lines: the menu is as wide as its widest row.
            ImGui::TextColored(StatusWarn(), "RivaTuner (RTSS) is running: with frame generation it causes");
            ImGui::TextColored(StatusWarn(), "stutter and a lower base frame rate. Close it for the best results.");
            ShowTooltip("RTSS hooks every present, including the ones frame generation makes,\n"
                        "and holds them back. Close RivaTuner Statistics Server (and MSI\n"
                        "Afterburner, which starts it), or turn off its hooking for this game.\n\n"
                        "The FPS limit below also goes through RTSS and counts the generated\n"
                        "frames: with frame generation on, cap the frame rate another way.");
        }

        // Disable this for now
        // ImGui::SameLine(0.0f, 16.0f);
        // ImGui::Checkbox("Only Generated##2", &state.fgOnlyGenerated);
        // ShowTooltip("Display only XeFG generated frames");

        ImGui::Spacing();
        if (auto ch = ScopedCollapsingHeader("Extended XeFG Settings"); ch.IsHeaderOpen())
        {
            ImGui::Spacing();
            if (ImGui::TreeNode("Rectangle Settings"))
            {
                ImGui::PushItemWidth(95.0f * menuResScale);
                int rectLeft = config->FGRectLeft.value_or(0);
                if (ImGui::InputInt("Rect Left##2", &rectLeft))
                    config->FGRectLeft = rectLeft;

                ImGui::SameLine(0.0f, 16.0f);
                int rectTop = config->FGRectTop.value_or(0);
                if (ImGui::InputInt("Rect Top##2", &rectTop))
                    config->FGRectTop = rectTop;

                int rectWidth = config->FGRectWidth.value_or(0);
                if (ImGui::InputInt("Rect Width##2", &rectWidth))
                    config->FGRectWidth = rectWidth;

                ImGui::SameLine(0.0f, 16.0f);
                int rectHeight = config->FGRectHeight.value_or(0);
                if (ImGui::InputInt("Rect Height##2", &rectHeight))
                    config->FGRectHeight = rectHeight;

                ImGui::PopItemWidth();
                ShowTooltip("Frame generation rectangle, adjust for letterboxed content##2");

                ImGui::BeginDisabled(!config->FGRectLeft.has_value() && !config->FGRectTop.has_value() &&
                                     !config->FGRectWidth.has_value() && !config->FGRectHeight.has_value());

                if (ImGui::Button("Reset FG Rect##2"))
                {
                    config->FGRectLeft.reset();
                    config->FGRectTop.reset();
                    config->FGRectWidth.reset();
                    config->FGRectHeight.reset();
                }

                ShowTooltip("Resets Frame generation rectangle##2");

                ImGui::EndDisabled();
                ImGui::TreePop();
            }

            ImGui::Spacing();
            ImGui::Spacing();
        }
    }

    // DLSSG controls
    if (auto dlssg = state.CurrentFG(); ScopedCard::Shows("fg_dlssg") && state.activeFgOutput == FGOutput::DLSSG &&
                                        state.activeFgInput != FGInput::NoFG && state.FGSwapchainExists() &&
                                        StreamlineProxy::LoadStreamline() && dlssg)
    {
        ScopedCard card { "DLSSG Settings" };

        if (state.activeFgNvngx == FGNvngxReplacement::None && (state.hdrOutputActive && outputIsHdr))
        {
            if (state.currentSwapchainDesc.BufferDesc.Format >= DXGI_FORMAT_R32G32B32A32_TYPELESS &&
                state.currentSwapchainDesc.BufferDesc.Format <= DXGI_FORMAT_R16G16B16A16_SINT)
            {
                ImGui::TextColored(StatusError(), "DLSSG only supports HDR10");
            }
        }

        const bool gameDlssg = state.GameDlssgBlocksOwnFG();

        // The FG status above covers our DLSSG, the game's own DLSS-FG gets its own line
        if (gameDlssg)
        {
            ImGui::Text("Game's DLSS-FG:");
            ImGui::SameLine();
            if (auto count = state.GameDlssgGenerating() ? state.dlssgLastSetFrames : 0; count > 0)
                ImGui::TextColored(toneMapColor(ImVec4(0.f, 1.f, 0.25f, 1.f)), "ON %dx", (int) count + 1);
            else
                ImGui::TextColored(StatusError(), "OFF");
        }

        // Restarting Vulkan FG for a count change could leave custom providers (XeFG) without frame generation
        const bool liveCountChange = state.currentVkFG != nullptr && dlssg == state.currentVkFG &&
                                     state.activeFgNvngx == FGNvngxReplacement::Custom && dlssg->IsActive() &&
                                     !dlssg->IsPaused() && !config->FGDLSSGForceDMFG.value_or_default();

        // The game sets its DLSS-FG, so our DLSSG controls are left out: they repeated the ratio override, disabled
        if (gameDlssg)
        {
            ImGui::TextColored(StatusWarn(), "The game's DLSS-FG is running; set it in the game");
        }
        else
        {
            RenderFGModeSlider(ctx, "Frame Gen##dlssg", dlssg->GetMaxInterpolationCount(),
                               &config->FGDLSSGInterpolationCount, nullptr, liveCountChange);

            if (dlssg->GetMaxInterpolationCount() > 1)
            {
                if (dlssg->GetDMFGSupport())
                {
                    ImGui::SameLine(0.0f, 16.0f);

                    if (bool dynamicMFG = config->FGDLSSGForceDMFG.value_or_default();
                        ImGui::Checkbox("Force Dynamic MFG", &dynamicMFG))
                    {
                        config->FGDLSSGForceDMFG = dynamicMFG;
                        state.fgChanged = true;
                    }

                    ImGui::BeginDisabled(!config->FGDLSSGForceDMFG.value_or_default());
                    static float fpsTarget = config->FGDLSSGFramerateTargetDMFG.value_or_default();
                    float fpsSliderMax = (float) std::max(200, refreshRate);
                    ImGui::SliderFloat("DMFG FPS Target", &fpsTarget, 0, fpsSliderMax, "%.0f");

                    ShowTooltip("An active limit of 0 means auto-detect the display refresh rate");

                    if (ImGui::Button("Apply Target"))
                    {
                        config->FGDLSSGFramerateTargetDMFG = fpsTarget;
                    }

                    ImGui::SameLine(0.0f, 16.0f);

                    if (ImGui::Button("Reset Target"))
                    {
                        fpsTarget = 0.0f;
                        config->FGDLSSGFramerateTargetDMFG.reset();
                    }

                    ImGui::EndDisabled();
                }
            }

            bool useGamesMarkers = config->FGDLSSGUseGamesReflexMarkers.value_or_default();
            // Vulkan games' markers don't reach OptiScaler's Streamline
            ImGui::BeginDisabled(!ReflexHooks::gameIsSendingMarkers() || state.swapchainApi == API::Vulkan);
            if (ImGui::Checkbox("Use Game's Reflex Markers", &useGamesMarkers))
            {
                config->FGDLSSGUseGamesReflexMarkers = useGamesMarkers;
                LOG_DEBUG("Changed set FGDLSSGUseGamesReflexMarkers: {}", useGamesMarkers);
            }
            ImGui::EndDisabled();
        }
    }

    // Flip meter controls, the generated frames come from the Nvngx replacement
    if (ScopedCard::Shows("fg_flipmeter") && state.activeFgOutput == FGOutput::FlipMeter &&
        state.activeFgInput != FGInput::NoFG && state.FGSwapchainExists() && state.CurrentFG() != nullptr)
    {
        ScopedCard card { "Flip Meter Settings" };

        auto flipMeter = dynamic_cast<FlipMeterFG_Dx12*>(state.CurrentFG());
        auto swapChain = flipMeter != nullptr ? flipMeter->SwapChain() : nullptr;
        auto flipMeterVk = dynamic_cast<FlipMeterFG_Vk*>(state.CurrentFG());

        float targetFps = config->FGFlipMeterTargetFps.value_or_default();
        const bool constantSupported = Nvngx_FG::supportsInterpolationTime() && flipMeterVk == nullptr;

        const int maxCount = flipMeter != nullptr     ? flipMeter->MaxInterpolationCount()
                             : flipMeterVk != nullptr ? flipMeterVk->MaxInterpolationCount()
                                                      : 1;

        ImGui::BeginDisabled(targetFps > 0.0f && constantSupported);
        RenderFGModeSlider(ctx, "Frame Gen##flipmeter", maxCount, &config->FGFlipMeterInterpolationCount);
        ImGui::EndDisabled();

        ImGui::BeginDisabled(!constantSupported);

        if (ImGui::SliderFloat("Constant FPS##flipmeter", &targetFps, 0.0f, 480.0f, targetFps > 0.0f ? "%.0f" : "Off"))
        {
            config->FGFlipMeterTargetFps = std::max(targetFps, 0.0f);
        }

        ImGui::EndDisabled();

        ShowTooltip("Fixed output frame rate: frame generation adds as many frames\n"
                    "as needed, also while the game's frame rate changes.\n"
                    "Works best with DLSS Enabler as the FG replacement.\n"
                    "Needs VRR, set it a bit below the display's refresh rate.\n"
                    "Replaces the Frame Gen multiplier while on.");

        if (flipMeterVk != nullptr)
        {
            const auto status = flipMeterVk->GetStatus();

            if (!status.supported)
            {
                ImGui::TextColored(StatusError(), "The Vulkan driver has no frame pacing");
            }
            else if (status.metering && status.markResult != VK_SUCCESS)
            {
                ImGui::TextColored(StatusError(), "Driver pacing: the driver doesn't pace the presents (%d)",
                                   (int) status.markResult);
            }
            else if (status.metering)
            {
                ImGui::TextColored(StatusOk(), "Driver pacing: %s",
                                   MenuLocale::Text(status.mode == AmdExtFlipMeterMode_FrameIndex ? "frame index mode"
                                                                                                 : "adaptive mode"));
            }
            else if (status.generatedFrames != 0)
            {
                ImGui::TextColored(StatusError(), "Driver pacing: off, only the game's frames are shown");
            }

            if (!status.coversOutput)
                ImGui::TextColored(StatusError(), "Needs a window covering the whole display");

            if (!status.presentModePaced)
            {
                ImGui::TextColored(StatusWarn(), "V-Sync is on, the display paces the frames instead of the driver");
                ShowTooltip("The swapchain's present mode is FIFO, turn V-Sync off in the game");
            }

            if (status.configResult != VK_SUCCESS)
            {
                ImGui::TextColored(StatusError(), "The driver rejected the config: %d, status %u",
                                   (int) status.configResult, status.configStatus);
            }

            if (status.supported && (int) status.maxGeneratedFrames < FlipMeterFG_Dx12::ProviderMaxInterpolationCount())
            {
                ImGui::TextColored(StatusWarn(),
                                   "The driver allows up to %uX, see the DX12 output for the registry file",
                                   status.maxGeneratedFrames + 1);
            }
        }

        if (swapChain != nullptr)
        {
            const auto status = swapChain->GetStatus();

            // While no frames are generated the FG status already says it's off
            if (status.metering && FAILED(status.presentResult))
            {
                ImGui::TextColored(StatusError(), "Driver pacing: the driver doesn't pace the flips (%08X, status %u)",
                                   (UINT) status.presentResult, status.presentStatus);

                switch (status.presentStatus)
                {
                case AmdExtFlipMeterStatus_WindowNotEligible:
                    ImGui::TextWrapped("The driver doesn't see the game as a fullscreen app flipped straight to the "
                                       "display. Try exclusive fullscreen and closing overlays (Discord, Steam, Game "
                                       "Bar, RTSS) and windows on top of the game.");
                    ShowTooltip("Status 7: the driver's window manager doesn't report the swapchain's window\n"
                                "in its fullscreen state, the window is likely composed by DWM\n"
                                "or shown on an overlay plane");
                    break;

                case AmdExtFlipMeterStatus_NoPacingInfo:
                    ImGui::TextWrapped("The driver got flips without usable pacing info.");
                    ShowTooltip("Status 8: a flip came without a flip meter Present, with a target time of 0\n"
                                "or with more generated frames than configured");
                    break;

                case AmdExtFlipMeterStatus_Retry:
                    ImGui::TextWrapped("The driver has no pacing config for the swapchain.");
                    break;

                case AmdExtFlipMeterStatus_NotAvailable:
                    ImGui::TextWrapped("The driver refuses to pace the flips. When this stays, VSync is likely forced "
                                       "in the driver.");
                    ShowTooltip("Status 11: the window is fine but the flips aren't eligible. The driver doesn't\n"
                                "pace flips it VSyncs itself unless Gmx_DriverFramePacingSupportedModes has bit 0x20.\n"
                                "Also what it reports right after a config change, before the first flip.");
                    break;

                default:
                    ImGui::TextWrapped("The driver hasn't reported on the flips yet.");
                    break;
                }
            }
            else if (targetFps > 0.0f && constantSupported)
            {
                ImGui::TextColored(StatusOk(), "Constant %.0f FPS, paced by %s", targetFps,
                                   status.metering ? MenuLocale::Text("the driver") : "OptiScaler");

                ImGui::Text("Latency: %.1f ms", status.latencyMs);
                ShowTooltip("Time from when the game started a frame until it's shown.\n"
                            "Rises after a hitch and comes back down within seconds.");
            }
            else if (status.metering)
            {
                ImGui::TextColored(StatusOk(), "Driver pacing: %s",
                                   MenuLocale::Text(status.mode == AmdExtFlipMeterMode_FrameIndex ? "frame index mode"
                                                                                                 : "adaptive mode"));
                ShowTooltip("AMD driver flip metering holds the flips of the generated frames\n"
                            "Adaptive mode is FSR's and paces one generated frame,\n"
                            "frame index mode paces more");
            }
            else if (status.generatedFrames != 0)
            {
                ImGui::TextColored(StatusError(), "Driver pacing: off, only the game's frames are shown");
            }

            if (!status.coversOutput)
                ImGui::TextColored(StatusError(), "Needs exclusive fullscreen or a window covering the whole display");

            if (FAILED(status.configResult))
            {
                ImGui::TextColored(StatusError(), "The driver rejected the config: %08X, status %u",
                                   (UINT) status.configResult, status.configStatus);
            }

            const int providerMax = FlipMeterFG_Dx12::ProviderMaxInterpolationCount();
            const int driverMax = (int) swapChain->MaxGeneratedFrames();

            if (driverMax < providerMax)
            {
                // The file's path or why it couldn't be written, kept while the menu is open
                static std::optional<std::expected<std::filesystem::path, std::string>> regFile;

                // At least 6X, like DLSSG, so other FG replacements don't need a new one. The driver allows 15.
                const UINT regFrames = (UINT) std::clamp(std::max(providerMax, 5), 1, 15);

                ImGui::TextColored(StatusWarn(), "The driver allows up to %dX, the FG replacement %dX", driverMax + 1,
                                   providerMax + 1);
                ImGui::TextWrapped("AMD's driver only paces 2X by default. More needs a registry setting.\n"
                                   "Button below creates a .reg file next to the game's exe.\n"
                                   "Run it and restart your computer.");

                if (ImGui::Button("Create .reg file##flipmeter"))
                    regFile = swapChain->WriteMaxGenFramesRegFile(regFrames);

                const UINT regMultiplier = regFrames + 1;
                ShowTooltip(std::vformat(MenuLocale::Text("Sets the DWORD Gmx_DriverFramePacingMaxGenFrames to {} ({}X) in the GPU's\n"
                                        "driver key under HKLM\\SYSTEM\\CurrentControlSet\\Control\\Class\\\n"
                                        "{{4d36e968-e325-11ce-bfc1-08002be10318}}"),
                                         std::make_format_args(regFrames, regMultiplier))
                                .c_str());

                if (regFile.has_value() && regFile->has_value())
                {
                    ImGui::TextColored(StatusOk(), "Saved %s", wstring_to_string(regFile->value().wstring()).c_str());
                    ImGui::TextWrapped("Double-click it and allow the change (needs admin), then restart Windows. "
                                       "The file says how to undo it.");
                }
                else if (regFile.has_value())
                {
                    ImGui::TextColored(StatusError(), "Couldn't create it: %s",
                                       MenuLocale::Status(regFile->error()).c_str());
                }
            }
        }
    }

    if (auto reprojectionOutput = state.CurrentFG();
        ScopedCard::Shows("fg_reprojection") && reprojectionOutput && reprojectionOutput->HasReprojection())
    {
        ScopedCard card { "Reprojection Settings" };

        if (reprojectionOutput->IsActive() && reprojectionOutput->IsReprojectionActive())
        {
            ImGui::Text("Updated camera rotation by: %.1fms",
                        (float) reprojectionOutput->GetLastTimeSinceSimStartNs() / 1'000'000.f);
        }
        else if (reprojectionOutput->IsActive() && reprojectionOutput->GetReproject() &&
                 reprojectionOutput->GetReproject()->IsBypassed())
        {
            ImGui::TextColored(StatusWarn(), "Paused, 3rd person detected");
        }
        else
        {
            ImGui::TextDisabled("Not updating camera rotation");
        }

        if (state.activeFgOutput == FGOutput::Reprojection)
        {
            RenderFGModeSlider(ctx, "Reprojection##mode", 0, nullptr);
        }
        else
        {
            bool reprojectionActive = config->FGReprojectionEnabled.value_or_default();
            if (ImGui::Checkbox("Active##5", &reprojectionActive))
            {
                config->FGReprojectionEnabled = reprojectionActive;
                LOG_DEBUG("Reprojection enabled: {}", reprojectionActive);
            }
            ShowTooltip("Enable reprojection");
        }

        ImGui::SameLine();

        ImGui::Checkbox("Show static elements", &state.fgHudlessCompare);
        ShowTooltip("For fine tuning the depth cutoff\n"
                    "Shows UI and depth cutoff areas\n"
                    "Adjust depth cutoff so that only stuff like your gun and hands are marked");

        ImGui::Spacing();

        // clang-format off
        static std::vector<MenuOption<ReprojectionFill>> fillModes = {
            { ReprojectionFill::SoftEdge, "Soft edge" },
            { ReprojectionFill::StrechEdge, "Strech edge" },
            { ReprojectionFill::Dithering, "Dithering" },
            { ReprojectionFill::Noise, "Noise" },
            { ReprojectionFill::Debug, "Debug" }
        };
        // clang-format on

        // need to have a value before combo
        if (!config->ReprojectionFillMode.has_value())
            config->ReprojectionFillMode = config->ReprojectionFillMode.value_or_default();

        PopulateCombo("Edge fill mode", config->ReprojectionFillMode, fillModes);
        ShowTooltip("Soft edge and strech fill the screen edges with the edge pixels,\n"
                    "soft edge blurs them more the further out it goes\n"
                    "Dither and noise use the unprojected image as fill\n"
                    "and then some blending on the edges to fool the eye");

        float cutoff = config->ReprojectionDepthCutoff.value_or_default();
        if (ImGui::SliderFloat("Depth cutoff", &cutoff, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_Logarithmic))
            config->ReprojectionDepthCutoff = cutoff;
        ShowTooltip("Selects how many elements close to the camera\n"
                    "should be shown over the reprojected image.\n"
                    "This prevents your gun from being moved in weird ways.\n\n"
                    "Use \"Show static elements\" to help you adjust it\n"
                    "Unreal Engine games are usually around 0.10\n"
                    "Cyberpunk is around 0.02");

        uint32_t cutoffExpandPx = config->ReprojectionCutoffExpand.value_or_default();
        if (SliderUInt("Cutoff expand", &cutoffExpandPx, 0, 8))
            config->ReprojectionCutoffExpand = cutoffExpandPx;
        ShowTooltip("Expands the cutoff area by this many depth pixels\n"
                    "Use only when you see an outline left by the cutoff process");

        if (bool lateLatch = config->ReprojectionLateLatch.value_or_default();
            ImGui::Checkbox("Late latch mouse", &lateLatch))
        {
            config->ReprojectionLateLatch = lateLatch;
        }
        ShowTooltip("Reads the mouse right when the GPU starts the reprojection\n"
                    "instead of when the frame is presented on the CPU.\n"
                    "Lowers latency, especially when GPU bound");

        if (bool directionCache = config->ReprojectionDirectionCache.value_or_default();
            ImGui::Checkbox("Direction cache", &directionCache))
        {
            config->ReprojectionDirectionCache = directionCache;
        }
        ShowTooltip("Remembers what was around the camera in previous frames\n"
                    "and uses it to fill the screen edges and the area under your hands.\n"
                    "Edge fill mode is only used where the cache has nothing.\n"
                    "Shown with a blue tint in debug mode");

        const auto reproject = reprojectionOutput->GetReproject();
        const bool hasMotionStats = reproject && reproject->HasMotionStats();

        bool parallaxAuto = config->ReprojectionParallaxAuto.value_or_default();
        const float parallaxRowStart = ImGui::GetCursorPosX();

        if (ImGui::Checkbox("Auto##parallax", &parallaxAuto))
            config->ReprojectionParallaxAuto = parallaxAuto;
        ShowTooltip("Estimates the parallax scale from the game's motion vectors\n"
                    "Needs some walking around, until then the cache only follows rotation");

        ImGui::SameLine();

        // The checkbox takes part of the row, the slider gets what is left so the label still fits
        const float parallaxSliderWidth = ImGui::CalcItemWidth() - (ImGui::GetCursorPosX() - parallaxRowStart);

        if (parallaxAuto)
        {
            float estimate = reproject ? reproject->ParallaxScaleEstimate() : 0.0f;

            ImGui::BeginDisabled();
            ImGui::SetNextItemWidth(parallaxSliderWidth);
            ImGui::SliderFloat("Cache parallax scale", &estimate, 0.0f, 10000.0f,
                               estimate > 0.0f ? "%.1f"
                                               : (hasMotionStats ? "Estimating..." : "No usable motion vectors"),
                               ImGuiSliderFlags_Logarithmic);
            ImGui::EndDisabled();
        }
        else
        {
            float parallaxScale = config->ReprojectionParallaxScale.value_or_default();
            ImGui::SetNextItemWidth(parallaxSliderWidth);
            if (ImGui::SliderFloat("Cache parallax scale", &parallaxScale, 0.0f, 10000.0f, "%.1f",
                                   ImGuiSliderFlags_Logarithmic))
            {
                config->ReprojectionParallaxScale = parallaxScale;
            }
        }
        ShowTooltip("Converts depth distances into the units of the camera position\n"
                    "so the cache can follow the camera when you walk.\n"
                    "0 = only follow rotation\n"
                    "Wrong values make the cache fill wobble while walking\n"
                    "Also used by the 3rd person detection\n"
                    "Unreal Engine is usually around 1000");

        if (bool thirdPersonDetection = config->ReprojectionThirdPersonDetection.value_or_default();
            ImGui::Checkbox("Pause in 3rd person", &thirdPersonDetection))
        {
            config->ReprojectionThirdPersonDetection = thirdPersonDetection;
        }
        ShowTooltip("Reprojection would swing the character around with the camera,\n"
                    "so it gets paused while something in the middle of the screen follows the camera.\n"
                    "Uses the game's motion vectors and the cache parallax scale.\n"
                    "Vehicle cockpits can count as 3rd person too.\n"
                    "Disable to keep reprojection always active");

        ImGui::SameLine();

        if (!hasMotionStats)
        {
            ImGui::TextDisabled("(no usable motion vectors)");
        }
        else if (reproject->ParallaxScale() <= 0.0f)
        {
            ImGui::TextDisabled("(needs the parallax scale)");
        }
        else if (reproject->ThirdPersonDetected())
        {
            ImGui::TextColored(StatusWarn(), "3rd person detected (%.2f, orbit %.2f)", reproject->ThirdPersonScore(),
                               reproject->OrbitScore());
        }
        else
        {
            ImGui::TextDisabled("1st person (%.2f, orbit %.2f)", reproject->ThirdPersonScore(),
                                reproject->OrbitScore());
        }
    }

    // OptiFG
    if (ScopedCard::Shows("fg_optifg") && state.api != API::Vulkan && state.currentFGSwapchain != nullptr &&
        state.activeFgInput == FGInput::Upscaler)
    {
        ScopedCard card { "OptiFG Settings" };

        if (currentFeature != nullptr && !currentFeature->IsFrozen() &&
            ((state.activeFgOutput == FGOutput::FSRFG && FfxApiProxy::IsFsrFgReady()) ||
             (state.activeFgOutput == FGOutput::XeFG && XeFGProxy::Module() != nullptr) ||
             (state.activeFgOutput == FGOutput::DLSSG && StreamlineProxy::Module() != nullptr) ||
             state.activeFgOutput == FGOutput::Reprojection || state.activeFgOutput == FGOutput::FlipMeter))
        {
            const bool dx11HudfixTracking = state.swapchainInteropApi == SwapchainInteropApi::Dx11wDx12;
            const bool hudfixTrackingSupported =
                !Config::Instance()->FGDisableHUDFix.value_or_default() &&
                (state.swapchainInteropApi == SwapchainInteropApi::None || dx11HudfixTracking);

            if (hudfixTrackingSupported)
            {
                bool fgHudfix = config->FGHUDFix.value_or_default();

                if (ImGui::Checkbox("HUDFix", &fgHudfix))
                {
                    config->FGHUDFix = fgHudfix;
                    LOG_DEBUG("Enabled set FGHUDFix: {}", fgHudfix);
                    state.clearCapturedHudlesses = true;
                    state.fgChanged = true;
                }

                ShowTooltip("Enable HUD stability fix, might cause crashes!");

                ImGui::BeginDisabled(!config->FGHUDFix.value_or_default());

                ImGui::SameLine(0.0f, 16.0f);
                ImGui::PushItemWidth(95.0f * menuResScale);
                int hudFixLimit = config->FGHUDLimit.value_or_default();
                if (ImGui::InputInt("Limit", &hudFixLimit))
                {
                    if (hudFixLimit < 1)
                        hudFixLimit = 1;
                    else if (hudFixLimit > 999)
                        hudFixLimit = 999;

                    config->FGHUDLimit = hudFixLimit;
                    LOG_DEBUG("Enabled set FGHUDLimit: {}", hudFixLimit);
                }
                ShowTooltip("Delay HUDless capture, high values might cause crash!");

                ImGui::SameLine(0.0f, 16.0f);
                if (ImGui::Button("Res##2"))
                    _showHudlessWindow = !_showHudlessWindow;

                ImGui::EndDisabled();

                auto hudExtended = config->FGHUDFixExtended.value_or_default();
                if (ImGui::Checkbox("Extended", &hudExtended))
                {
                    LOG_DEBUG("Enabled set FGHUDFixExtended: {}", hudExtended);
                    config->FGHUDFixExtended = hudExtended;
                }
                ShowTooltip("Extended format checks for possible HUDless\nMight cause crashes and slowdowns!");
                ImGui::SameLine(0.0f, 16.0f);

                ImGui::BeginDisabled(!config->FGHUDFix.value_or_default());

                auto immediate = config->FGImmediateCapture.value_or_default();
                if (ImGui::Checkbox("Immediate Capture", &immediate))
                {
                    LOG_DEBUG("Enabled set FGImmediateCapture: {}", immediate);
                    config->FGImmediateCapture = immediate;
                }
                ShowTooltip("Enables capturing of resources before shader execution.\nIncrease HUDless "
                            "capture chances, but might cause capturing of unnecessary resources.");

                ImGui::PopItemWidth();

                ImGui::EndDisabled();
            }

            bool depthScale = config->FGEnableDepthScale.value_or_default();
            if (ImGui::Checkbox("Scale Depth to fix DLSS RR", &depthScale))
                config->FGEnableDepthScale = depthScale;
            ShowTooltip("Fix for DLSS-D wrong depth inputs");

            bool resourceFlip = config->FGResourceFlip.value_or_default();
            if (ImGui::Checkbox("Flip (Unity)", &resourceFlip))
                config->FGResourceFlip = resourceFlip;
            ShowTooltip("Flip Velocity & Depth resources of Unity games");

            ImGui::SameLine(0.0f, 16.0f);

            bool hudlessFlip = config->FGHudlessFlip.value_or_default();
            if (ImGui::Checkbox("Flip HUDless", &hudlessFlip))
                config->FGHudlessFlip = hudlessFlip;
            ShowTooltip("Flip the HUDless texture\nGames can also request it with the Opti.Hudless.Flip parameter");

            ImGui::SameLine(0.0f, 16.0f);

            bool resourceFlipOffset = config->FGResourceFlipOffset.value_or_default();
            if (ImGui::Checkbox("Flip Use Offset", &resourceFlipOffset))
                config->FGResourceFlipOffset = resourceFlipOffset;
            ShowTooltip("Use height difference as offset");

            if (auto ch = ScopedCollapsingHeader("Advanced OptiFG Settings"); ch.IsHeaderOpen())
            {
                ScopedIndent indent {};

                ImGui::Spacing();

                auto disablehudfix = config->FGDisableHUDFix.value_or_default();
                {
                    if (ImGui::Checkbox("Disable HUDFix Resource Tracking", &disablehudfix))
                    {
                        config->FGDisableHUDFix = disablehudfix;
                        LOG_DEBUG("Enabled FGDisableHUDFix: {}", disablehudfix);
                    }
                    ShowTooltip("Disables HUDFix resource tracking and\n"
                                "reduces CPU overhead.\n"
                                "Useful for MLFG which deals well with the HUD.\n\n"
                                "After changing, please Save Settings and restart.");
                }

                if (hudfixTrackingSupported)
                {
                    ImGui::Spacing();

                    auto rb = config->FGResourceBlocking.value_or_default();
                    if (ImGui::Checkbox("Resource Blocking", &rb))
                    {
                        config->FGResourceBlocking = rb;
                        LOG_DEBUG("Enabled set FGResourceBlocking: {}", rb);
                    }
                    ShowTooltip("Block rarely used resources from using as HUDless \n"
                                "to prevent flickers and other issues\n\n"
                                "HUDfix enable/disable will reset the block list!");

                    ImGui::SameLine(0.0f, 16.0f);

                    auto rrc = config->FGRelaxedResolutionCheck.value_or_default();
                    if (ImGui::Checkbox("Relaxed Resource Check", &rrc))
                    {
                        config->FGRelaxedResolutionCheck = rrc;
                        LOG_DEBUG("Enabled set FGRelaxedResolutionCheck: {}", rrc);
                    }
                    ShowTooltip("Relax resolution checks for HUDless by 32 pixels \n"
                                "Helps games which use black borders for some \n"
                                "resolutions and screen ratios (e.g. Witcher 3)");

                    ImGui::BeginDisabled(state.fgResetCapturedResources);
                    ImGui::PushItemWidth(95.0f * menuResScale);
                    if (ImGui::Checkbox("FG Create List", &state.fgCaptureResources))
                    {
                        if (!state.fgCaptureResources)
                            config->FGHUDLimit = 1;
                        else
                            state.fgOnlyUseCapturedResources = false;
                    }

                    ImGui::SameLine(0.0f, 16.0f);
                    if (ImGui::Checkbox("FG Use List", &state.fgOnlyUseCapturedResources))
                    {
                        if (state.fgCaptureResources)
                        {
                            state.fgCaptureResources = false;
                            config->FGHUDLimit = 1;
                        }
                    }

                    ImGui::SameLine(0.0f, 8.0f);
                    ImGui::Text("(%d)", state.fgCapturedResourceCount);

                    ImGui::PopItemWidth();

                    ImGui::SameLine(0.0f, 16.0f);

                    if (ImGui::Button("Reset List"))
                    {
                        LOG_DEBUG("Resetting captured resource list");

                        state.fgResetCapturedResources = true;
                        state.fgOnlyUseCapturedResources = false;
                    }

                    ImGui::EndDisabled();

                    ImGui::Spacing();
                    ImGui::Spacing();
                    if (ImGui::TreeNode("Tracking Settings"))
                    {
                        ImGui::BeginDisabled(dx11HudfixTracking);

                        auto ath = config->FGAlwaysTrackHeaps.value_or_default();
                        if (ImGui::Checkbox("Always Track Heaps", &ath))
                        {
                            config->FGAlwaysTrackHeaps = ath;
                            LOG_DEBUG("Enabled set FGAlwaysTrackHeaps: {}", ath);
                        }
                        ImGui::EndDisabled();

                        ShowTooltip(dx11HudfixTracking
                                        ? "D3D12 only; not applicable to DX11."
                                        : "Always track resources, might cause performance issues\n, but also might "
                                          "fix HUDFix related crashes!");

                        auto disableRTV = config->FGHudfixDisableRTV.value_or_default();
                        if (ImGui::Checkbox("Disable RTV Tracking", &disableRTV))
                            config->FGHudfixDisableRTV = disableRTV;
                        ShowTooltip("Disable tracking of CreateRenderTargetView\n"
                                    "This might help filtering of wrong HUDless resources");

                        ImGui::SameLine(0.0f, 16.0f);

                        auto disableSRV = config->FGHudfixDisableSRV.value_or_default();
                        if (ImGui::Checkbox("Disable SRV Tracking", &disableSRV))
                            config->FGHudfixDisableSRV = disableSRV;
                        ShowTooltip("Disable tracking of CreateShaderResourceView\n"
                                    "This might help filtering of wrong HUDless resources");

                        auto disableUAV = config->FGHudfixDisableUAV.value_or_default();
                        if (ImGui::Checkbox("Disable UAV Tracking", &disableUAV))
                            config->FGHudfixDisableUAV = disableUAV;
                        ShowTooltip("Disable tracking of CreateUnorderedAccessView\n"
                                    "This might help filtering of wrong HUDless resources");

                        ImGui::SameLine(0.0f, 16.0f);

                        auto disableOM = config->FGHudfixDisableOM.value_or_default();
                        if (ImGui::Checkbox("Disable OM Tracking", &disableOM))
                            config->FGHudfixDisableOM = disableOM;
                        ShowTooltip("Disable tracking of OMSetRenderTargets\n"
                                    "This might help filtering of wrong HUDless resources");

                        auto disableSCR = config->FGHudfixDisableSCR.value_or_default();
                        if (ImGui::Checkbox("Disable SCR Tracking", &disableSCR))
                            config->FGHudfixDisableSCR = disableSCR;
                        ShowTooltip("Disable tracking of SetComputeRootDescriptorTable\n"
                                    "This might help filtering of wrong HUDless resources");

                        ImGui::SameLine(0.0f, 16.0f);

                        auto disableSGR = config->FGHudfixDisableSGR.value_or_default();
                        if (ImGui::Checkbox("Disable SGR Tracking", &disableSGR))
                            config->FGHudfixDisableSGR = disableSGR;
                        ShowTooltip("Disable tracking of SetGraphicsRootDescriptorTable\n"
                                    "This might help filtering of wrong HUDless resources");

                        ImGui::Spacing();

                        auto disableDI = config->FGHudfixDisableDI.value_or_default();
                        if (ImGui::Checkbox("Disable DI Tracking", &disableDI))
                            config->FGHudfixDisableDI = disableDI;
                        ShowTooltip("Disable tracking of DrawInstanced\n"
                                    "This might help filtering of wrong HUDless resources");

                        ImGui::SameLine(0.0f, 16.0f);

                        auto disableDII = config->FGHudfixDisableDII.value_or_default();
                        if (ImGui::Checkbox("Disable DII Tracking", &disableDII))
                            config->FGHudfixDisableDII = disableDII;
                        ShowTooltip("Disable tracking of DrawIndexedInstanced\n"
                                    "This might help filtering of wrong HUDless resources");

                        auto disableDispatch = config->FGHudfixDisableDispatch.value_or_default();
                        if (ImGui::Checkbox("Disable Dispatch Tracking", &disableDispatch))
                            config->FGHudfixDisableDispatch = disableDispatch;
                        ShowTooltip("Disable tracking of Dispatch\n"
                                    "This might help filtering of wrong HUDless resources");

                        ImGui::TreePop();
                    }
                }

                ImGui::Spacing();
                if (ImGui::TreeNode("Resource Settings"))
                {
                    ImGui::PushItemWidth(115.0f * menuResScale);
                    float depthScaleMax = config->FGDepthScaleMax.value_or_default();
                    if (ImGui::InputFloat("FG Scale Depth Max", &depthScaleMax, 10.0f, 100.0f, "%.1f"))
                        config->FGDepthScaleMax = depthScaleMax;
                    ShowTooltip("Depth values will be divided to this value");
                    ImGui::PopItemWidth();

                    ImGui::TreePop();
                }

                ImGui::Spacing();
                if (ImGui::TreeNode("Syncing Settings"))
                {
                    bool useMutexForPresent = config->FGUseMutexForSwapchain.value_or_default();
                    if (ImGui::Checkbox("FG Use Mutex for Present", &useMutexForPresent))
                        config->FGUseMutexForSwapchain = useMutexForPresent;
                    ShowTooltip("Use mutex to prevent desync of FG and crashes\n"
                                "Disabling might improve the perf but decrease stability");

                    ImGui::TreePop();
                }

                ImGui::Spacing();
                ImGui::Spacing();
            }
        }
        else if (currentFeature == nullptr || currentFeature->IsFrozen())
        {
            ImGui::Text("Upscaler is not active"); // Probably never will be visible
        }
        else if (state.activeFgOutput == FGOutput::FSRFG && !FfxApiProxy::IsFsrFgReady())
        {
            ImGui::TextColored(toneMapColor({ 1.0f, 0.0f, 0.0f, 1.0f }),
                               "amd_fidelityfx_dx12.dll is missing!"); // Probably never will be visible
        }
        else if (state.activeFgOutput == FGOutput::XeFG && XeFGProxy::Module() == nullptr)
        {
            ImGui::TextColored(toneMapColor({ 1.0f, 0.0f, 0.0f, 1.0f }),
                               "libxess_fg.dll is missing!"); // Probably never will be visible
        }
    }

    if (ScopedCard::Shows("fg_optifg") && state.api == API::Vulkan && state.currentVkFG != nullptr &&
        state.activeFgInput == FGInput::Upscaler)
    {
        ScopedCard card { "OptiFG Settings" };

        if (!config->FGDisableHUDFix.value_or_default())
        {
            bool fgHudfix = config->FGHUDFix.value_or_default();
            if (ImGui::Checkbox("HUDFix", &fgHudfix))
                config->FGHUDFix = fgHudfix;
            ShowTooltip("Enable HUD stability fix, might cause crashes!");

            ImGui::BeginDisabled(!fgHudfix);

            ImGui::SameLine(0.0f, 16.0f);
            ImGui::PushItemWidth(95.0f * menuResScale);
            int hudFixLimit = config->FGHUDLimit.value_or_default();
            if (ImGui::InputInt("Limit", &hudFixLimit))
                config->FGHUDLimit = std::clamp(hudFixLimit, 1, 999);
            ShowTooltip("Delay HUDless capture, high values might cause crash!");
            ImGui::PopItemWidth();

            ImGui::SameLine(0.0f, 16.0f);
            auto hudExtended = config->FGHUDFixExtended.value_or_default();
            if (ImGui::Checkbox("Extended", &hudExtended))
                config->FGHUDFixExtended = hudExtended;
            ShowTooltip("Accept HUDless candidates of any format");

            auto uiTexture = config->FGHUDFixUITexture.value_or_default();
            if (ImGui::Checkbox("UI Texture", &uiTexture))
                config->FGHUDFixUITexture = uiTexture;
            ShowTooltip("Use the UI texture the game blends on the frame in its last compute pass");

            const bool dlssgOutput = state.activeFgOutput == FGOutput::DLSSG;
            ImGui::BeginDisabled(!uiTexture || dlssgOutput);
            ImGui::SameLine(0.0f, 16.0f);

            auto uiUnblend = !dlssgOutput && config->FGHUDFixUIUnblend.value_or(true);
            if (ImGui::Checkbox("Unblend UI", &uiUnblend))
                config->FGHUDFixUIUnblend = uiUnblend;
            ShowTooltip("Rebuild the HUDless by removing the UI texture from the frame\n"
                        "FSR-FG gets the UI only this way, DLSSG takes the UI texture directly");

            ImGui::EndDisabled();

            ImGui::EndDisabled();
        }

        bool resourceFlip = config->FGResourceFlip.value_or_default();
        if (ImGui::Checkbox("Flip (Unity)", &resourceFlip))
            config->FGResourceFlip = resourceFlip;
        ShowTooltip("Flip Velocity & Depth resources of Unity games");

        ImGui::SameLine(0.0f, 16.0f);

        bool resourceFlipOffset = config->FGResourceFlipOffset.value_or_default();
        if (ImGui::Checkbox("Flip Use Offset", &resourceFlipOffset))
            config->FGResourceFlipOffset = resourceFlipOffset;
        ShowTooltip("Use height difference as offset");
    }

    const FGNvngxReplacement activeNvngxFg = state.activeFgNvngx;

    bool nvngxLoaded = false;
    if (state.swapchainApi == Vulkan)
        nvngxLoaded = Nvngx_FG::isVulkanAvailable();
    if (state.swapchainApi == DX12)
        nvngxLoaded = Nvngx_FG::isDx12Available();

    // Status and the shared settings are in the Frame Generation card, skip a card with only a title
    const bool nvngxHasSettings =
        activeNvngxFg == FGNvngxReplacement::Arturs ||
        (activeNvngxFg == FGNvngxReplacement::Nukems && !state.nukemsFgFileAvailable) ||
        (nvngxLoaded && (Nvngx_FG::supportsDispatchFlags() || activeNvngxFg == FGNvngxReplacement::Nukems ||
                         activeNvngxFg == FGNvngxReplacement::FFX || activeNvngxFg == FGNvngxReplacement::Combo));

    if (ScopedCard::Shows("fg_nvngx") && activeNvngxFg != FGNvngxReplacement::None && nvngxHasSettings)
    {
        ScopedCard card;

        if (activeNvngxFg == FGNvngxReplacement::Nukems)
        {
            SeparatorWithHelpMarker("Frame Generation (FSR3-FG via Nukem's DLSSG)",
                                    "Requires Nukem's dlssg_to_fsr3 dll");

            if (!state.nukemsFgFileAvailable)
            {
                ImGui::TextColored(StatusError(), "Please put dlssg_to_fsr3_amd_is_better.dll into OptiScaler folder");
            }
        }
        else if (activeNvngxFg == FGNvngxReplacement::Arturs)
        {
            SeparatorWithHelpMarker("Frame Generation (FSR3-MFG via DLSS Enabler)",
                                    "DLSS Enabler as dlss-enabler-headless.dll");

            if (!state.artursFgFileAvailable)
            {
                ImGui::TextColored(StatusError(), "Please put dlss-enabler-headless.dll into OptiScaler folder");
            }

            ImGui::TextColored(StatusWarn(), "Using a subset of features from DLSS Enabler");
        }
        else if (activeNvngxFg == FGNvngxReplacement::FFX)
        {
            SeparatorWithHelpMarker("Frame Generation (FSRFG via FFX)", "FFX using the DLSSG swapchain");
        }
        else if (activeNvngxFg == FGNvngxReplacement::Custom)
        {
            SeparatorWithHelpMarker(StrFmt("Frame Generation (%s)", state.activeFgNvngxCustom.c_str()).c_str(),
                                    "Custom DLSSG from the custom folder");
        }
        else if (activeNvngxFg == FGNvngxReplacement::Combo)
        {
            SeparatorWithHelpMarker("Frame Generation (Enabler + FFX)",
                                    "FFX for middle fake frames, and Enabler for the rest\n\n2x - FFX\n"
                                    "3x - Enabler\n4x - FFX + Enabler\n5x - Enabler\n6x - FFX + Enabler");
        }

        if (nvngxLoaded)
        {
            // DLSS Enabler's own, or any custom provider reporting its antighosting version
            if (Nvngx_FG::supportsDispatchFlags())
            {
                auto antighostingVer = Nvngx_FG::extraVersion();

                if (activeNvngxFg == FGNvngxReplacement::Arturs || activeNvngxFg == FGNvngxReplacement::Combo)
                {
                    auto featureVer = Nvngx_FG::version();
                    ImGui::Text("DE Ver: %d.%d.%d.%d   GB Ver: %d.%d", featureVer.major, featureVer.minor,
                                featureVer.patch, featureVer.reserved, antighostingVer.major, antighostingVer.minor);
                }
                else
                {
                    ImGui::Text("GB Ver: %d.%d", antighostingVer.major, antighostingVer.minor);
                }

                static std::vector<FlagDefinition> common_flags = {
                    { "Antighosting (GB)", 0x00100000, "Enable anti-ghosting correction" },
                    { "Temporal HUD pin", 0x04000000, "Enable temporal HUD pinning (present-backbuffer stability)" }
                };

                static std::vector<FlagDefinition> uncommon_flags = {
                    //{ "Hudless UI mask", 0x02000000, "Use HUD-less as UI mask (DL2 inverted semantics)" },
                    { "HUD interpolation", 0x08000000, "HUD OF interpolation (0=legacy pin-present, 1=OF warp)" },
                    { "Ignore UI texture", 0x10000000, "Ignore dedicated DLSSG.UI texture (force legacy HUD path)" },
                    //{ "Dp4a active", 0x20000000, "OF pipeline using dp4a-accelerated SSD (SM 6.4+)" },
                    { "Pin backbuffer", 0x40000000, "Pin DLSSG.Backbuffer to subframe-1 snapshot across MFG frame" }
                };

                static std::vector<FlagDefinition> debug_flags = {
                    { "Antighosting red tint", 0x00200000, "Debug: red tint on corrected pixels" },
                    { "Antighosting split screen", 0x00400000, "Debug: split screen comparison" },
                    { "Frame index line", 0x00010000, "" },
                    { "HUD detection", 0x00020000, "" },
                    { "Disocclusion tint", 0x00040000, "" },
                    { "Artifacts detection", 0x00080000, "" },
                    { "Camera MV debug", 0x00800000, "Debug: blue tint where camera MV fallback is used" },
                    { "Generic visualization", 0x01000000, "Debug: trapezoid zone visualization" }
                };

                uint32_t temp_flags = config->NvngxFGDispatchFlags.value_or_default();
                bool changed = false;

                ImGui::Text("Raw DispatchFlags:");
                changed |= ImGui::InputScalar("##RawFlags", ImGuiDataType_U32, &temp_flags, NULL, NULL, "%08X",
                                              ImGuiInputTextFlags_CharsHexadecimal);

                ImGui::SameLine(0.0f, 20.0f * menuResScale);
                if (bool showDebug = config->NvngxFGShowDebug.value_or_default();
                    ImGui::Checkbox("Show Debug", &showDebug))
                {
                    config->NvngxFGShowDebug = showDebug;
                }
                ShowTooltip("Required for Debug flags to work correctly");

                ImGui::Spacing();

                if (auto ch = ScopedCollapsingHeader("Active DispatchFlags"); ch.IsHeaderOpen())
                {
                    ScopedIndent indent {};

                    auto render_flags = [&](const std::vector<FlagDefinition>& flags)
                    {
                        for (const auto& flag : flags)
                        {
                            changed |= ImGui::CheckboxFlags(flag.name.c_str(), &temp_flags, flag.mask);

                            if (ImGui::IsItemHovered() && !flag.description.empty())
                            {
                                ImGui::SetTooltip("%s", flag.description.c_str());
                            }
                        }
                    };

                    ImGui::TextDisabled("Common");
                    render_flags(common_flags);

                    ImGui::Spacing();
                    ImGui::TextDisabled("Uncommon");
                    render_flags(uncommon_flags);

                    if (config->NvngxFGShowDebug.value_or_default())
                    {
                        ImGui::Spacing();
                        ImGui::TextDisabled("Debug");
                        render_flags(debug_flags);
                    }
                }

                if (changed)
                {
                    config->NvngxFGDispatchFlags = temp_flags;
                }
            }

            if (activeNvngxFg == FGNvngxReplacement::Nukems)
            {
                if (ImGui::Checkbox("Enable Debug View", &state.dlssgDebugView))
                {
                    Nvngx_FG::setDebugView(state.dlssgDebugView);
                }
                if (ImGui::Checkbox("Interpolated frames only", &state.dlssgInterpolatedOnly))
                {
                    Nvngx_FG::setInterpolatedOnly(state.dlssgInterpolatedOnly);
                }
            }

            if (activeNvngxFg == FGNvngxReplacement::FFX || activeNvngxFg == FGNvngxReplacement::Combo)
            {
                if (_ffxFGIndex < 0 || _ffxFGIndex >= (int) state.ffxFGVersionNames.size())
                    _ffxFGIndex = config->FfxFGIndex.value_or_default();

                if (state.ffxFGVersionNames.size() > 0)
                {
                    ImGui::PushItemWidth(135.0f * menuResScale);

                    auto currentName = StrFmt("FSR %s", state.ffxFGVersionNames[_ffxFGIndex]);
                    if (ImGui::BeginCombo("FFX FG", currentName.c_str()))
                    {
                        for (int n = 0; n < state.ffxFGVersionIds.size(); n++)
                        {
                            auto name = StrFmt("FSR %s", state.ffxFGVersionNames[n]);
                            if (ImGui::Selectable(name.c_str(), config->FfxFGIndex.value_or_default() == n))
                                _ffxFGIndex = n;
                        }

                        ImGui::EndCombo();
                    }
                    ImGui::PopItemWidth();

                    ShowTooltip("List of FGs reported by FFX SDK");

                    ImGui::SameLine(0.0f, 6.0f);

                    if (ImGui::Button("Change FG") && _ffxFGIndex != config->FfxFGIndex.value_or_default())
                    {
                        config->FfxFGIndex = _ffxFGIndex;
                        state.fgChanged = true;
                    }
                }

                bool fgAsync = config->FGAsync.value_or_default();
                if (ImGui::Checkbox("Allow Async##2", &fgAsync))
                {
                    config->FGAsync = fgAsync;

                    if (config->IsFGEnabled())
                    {
                        state.fgChanged = true;
                        LOG_DEBUG("Async set FGChanged");
                    }
                }
                ShowTooltip("Enable Async for better FG performance\nMight cause crashes, especially with HUD Fix!");

                ImGui::SameLine(0.0f, 20.0f * menuResScale);
                bool fgDV = config->FGDebugView.value_or_default();
                if (ImGui::Checkbox("Debug View##3", &fgDV))
                {
                    config->FGDebugView = fgDV;

                    if (config->IsFGEnabled())
                    {
                        state.fgChanged = true;
                        LOG_DEBUG("DebugView set FGChanged");
                    }
                }
                ShowTooltip("Enable FSR3.1-FG Debug view\n\n"
                            "Top left: Game Motion Vectors\n"
                            "Top middle: GMV Depth\n"
                            "Top right: Optical Flow MV\n"
                            "Middle: Interpolated frame only\n"
                            "Bottom left: Disocclusion mask\n"
                            "Bottom middle: Interpolation source (w/o UI)\n"
                            "Bottom right: HUDless resource");

                if (Nvngx_FG::version().major > 3)
                {
                    ImGui::SameLine(0.0f, 20.0f * menuResScale);
                    if (bool fgwm = config->FSRFGEnableWatermark.value_or_default();
                        ImGui::Checkbox("Enable Watermark", &fgwm))
                    {
                        LOG_DEBUG("FSRFGEnableWatermark set FGWatermark: {}", fgwm);
                        config->FSRFGEnableWatermark = fgwm;
                        Util::SetFlagEnvVar(L"MLFI-WATERMARK", fgwm);

                        // The driver reads the variable on context creation
                        if (config->IsFGEnabled())
                            state.fgChanged = true;
                    }
                }
            }
        }
    }
}

void MenuCommon::RenderFsrCommonSettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& currentFeature = ctx.currentFeature;

    if (currentFeature != nullptr && !currentFeature->IsFrozen())
    {
        // FSR Common -----------------
        if (currentFeature != nullptr && !currentFeature->IsFrozen() &&
            (state.activeFgOutput == FGOutput::FSRFG || IsFsr(currentBackend)))
        {
            SeparatorWithHelpMarker("FSR Common Settings", "Affects both FSR-FG & Upscalers");

            bool useFsrVales = config->FsrUseFsrInputValues.value_or_default();
            if (ImGui::Checkbox("Use FSR Input Values", &useFsrVales))
                config->FsrUseFsrInputValues = useFsrVales;

            ImGui::Spacing();
            if (auto ch = ScopedCollapsingHeader("FoV & Camera Values"); ch.IsHeaderOpen())
            {
                ScopedIndent indent {};
                ImGui::Spacing();

                bool useVFov = config->FsrVerticalFov.has_value() || !config->FsrHorizontalFov.has_value();

                float vfov = config->FsrVerticalFov.value_or_default();
                float hfov = config->FsrHorizontalFov.value_or(90.0f);

                if (useVFov && !config->FsrVerticalFov.has_value())
                    config->FsrVerticalFov = vfov;
                else if (!useVFov && !config->FsrHorizontalFov.has_value())
                    config->FsrHorizontalFov = hfov;

                if (ImGui::RadioButton("Use Vert. Fov", useVFov))
                {
                    config->FsrHorizontalFov.reset();
                    config->FsrVerticalFov = vfov;
                    useVFov = true;
                }

                ImGui::SameLine(0.0f, 6.0f);

                if (ImGui::RadioButton("Use Horz. Fov", !useVFov))
                {
                    config->FsrVerticalFov.reset();
                    config->FsrHorizontalFov = hfov;
                    useVFov = false;
                }

                if (useVFov)
                {
                    if (ImGui::SliderFloat("Vert. FOV", &vfov, 0.0f, 180.0f, "%.1f"))
                        config->FsrVerticalFov = vfov;

                    ShowTooltip("Might help achieve better image quality");
                }
                else
                {
                    if (ImGui::SliderFloat("Horz. FOV", &hfov, 0.0f, 180.0f, "%.1f"))
                        config->FsrHorizontalFov = hfov;

                    ShowTooltip("Might help achieve better image quality");
                }

                float cameraNear;
                float cameraFar;

                cameraNear = config->FsrCameraNear.value_or_default();
                cameraFar = config->FsrCameraFar.value_or_default();

                if (ImGui::SliderFloat("Camera Near", &cameraNear, 0.1f, 500000.0f, "%.1f"))
                    config->FsrCameraNear = cameraNear;
                ShowTooltip("Might help achieve better image quality\n"
                            "And potentially less ghosting");

                if (ImGui::SliderFloat("Camera Far", &cameraFar, 0.1f, 500000.0f, "%.1f"))
                    config->FsrCameraFar = cameraFar;
                ShowTooltip("Might help achieve better image quality\n"
                            "And potentially less ghosting");

                if (ImGui::Button("Reset Camera Values"))
                {
                    config->FsrVerticalFov.reset();
                    config->FsrHorizontalFov.reset();
                    config->FsrCameraNear.reset();
                    config->FsrCameraFar.reset();
                }

                ImGui::SameLine(0.0f, 6.0f);
                ImGui::Text("Near: %.1f Far: %.1f",
                            state.lastFsrCameraNear < 500000.0f ? state.lastFsrCameraNear : 500000.0f,
                            state.lastFsrCameraFar < 500000.0f ? state.lastFsrCameraFar : 500000.0f);

                ImGui::Spacing();
                ImGui::Spacing();
            }
        }
    }
}

void MenuCommon::RenderFramerateSettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& menuResScale = ctx.menuResScale;

    // Framerate ---------------------
    if (state.reflexLimitsFps || config->OverlayMenu.value_or_default())
    {
        SeparatorWithHelpMarker(
            "Framerate", "Uses Reflex when possible\nOn AMD/Intel cards, you can use Fakenvapi to substitute Reflex");

        static std::string currentMethod {};
        const LowLatencyMode activeOutput = InputCommon::active_output();

        // The Reflex output limits through the driver's Reflex
        if (state.reflexLimitsFps)
        {
            currentMethod = "Reflex";
        }
        else if (InputCommon::can_limit_fps())
        {
            // The game's XeFG with its own XeLL
            if (InputXeLL::IsNative())
                currentMethod = "Game's XeLL";
            else if (activeOutput == LowLatencyMode::AntiLag2)
                currentMethod = "FSR Anti-Lag 2.0";
            else if (activeOutput == LowLatencyMode::LatencyFlex)
                currentMethod = "LatencyFlex";
            else if (activeOutput == LowLatencyMode::AntiLagVk)
                currentMethod = "Vulkan AntiLag";
            else if (activeOutput == LowLatencyMode::Reflex)
                currentMethod = "Reflex";
            else if (activeOutput == LowLatencyMode::FpsLimiter)
                currentMethod = "FPS Limiter";
            else if (activeOutput == LowLatencyMode::LatencyFlex2)
                currentMethod = "LatencyFleX 2";
            else
                currentMethod = "XeLL";
        }
        else
        {
            currentMethod = "Fallback";
        }

        if (state.rtssReflexInjection)
            currentMethod.append(" (RTSS)");

        ImGui::Text("Current method: %s", MenuLocale::Text(currentMethod.c_str()));

        if (activeOutput == LowLatencyMode::AntiLag2)
            ShowTooltip("FSR Anti-Lag 2.0 is the new name for AntiLag 2\nDon't ask me why");

        if (state.reflexShowWarning)
        {
            ImGui::TextColored(StatusError(), "Using Reflex's limit with FSR FG has performance overhead");

            ImGui::Spacing();
        }

        // set initial value
        if (std::isinf(_limitFps))
            _limitFps = config->FramerateLimit.value_or_default();

        float fpsSliderMax = (float) std::max(200, refreshRate);
        ImGui::SliderFloat("FPS Limit", &_limitFps, 0, fpsSliderMax, "%.0f");

        if (ImGui::Button("Apply Limit"))
        {
            config->FramerateLimit = _limitFps;
        }

        ImGui::SameLine(0.0f, 16.0f);

        if (ImGui::Button("Reset Limit"))
        {
            _limitFps = 0.0f;
            config->FramerateLimit = _limitFps;
        }

        ImGui::Spacing();
        if (auto ch = ScopedCollapsingHeader("VRR Frame Cap Calculator"); ch.IsHeaderOpen())
        {
            ScopedIndent indent {};
            ImGui::Spacing();

            ImGui::PushItemWidth(105.0f * menuResScale);
            ImGui::InputInt("Refresh Rate", &refreshRate, 1, 1, ImGuiInputTextFlags_None);
            ImGui::PopItemWidth();

            float refreshRateF = static_cast<float>(refreshRate);
            // it's fine to use with real reflex, we only care about antilag
            auto fpsLimitTech = InputCommon::active_output();
            constexpr float margin = 0.3f; // in ms
            float frameCap = std::round(10000.f / (1000.f / refreshRateF + margin)) / 10.f;

            if (fpsLimitTech == LowLatencyMode::AntiLag2 || fpsLimitTech == LowLatencyMode::AntiLagVk)
                frameCap = std::round(frameCap);

            ImGui::Text("Calculated Cap: %.1f", frameCap);

            ImGui::SameLine(0.0f, 16.0f);

            if (ImGui::Button("Set as FPS Limit"))
            {
                _limitFps = frameCap;
                config->FramerateLimit = _limitFps;
            }
        }
    }
}

template <typename T> std::string GetMenuOptionLabel(const std::vector<MenuOption<T>>& options, T targetValue)
{
    auto it = std::find_if(options.begin(), options.end(),
                           [targetValue](const MenuOption<T>& option) { return option.value == targetValue; });

    if (it != options.end())
    {
        return it->label;
    }

    return "Unknown";
}

void MenuCommon::RenderLowLatencySettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;

    // Low Latency ---------------------------
    SectionTitle("Low Latency");

    static std::vector<MenuOption<LowLatencyInput>> lowLatencyInput = {
        { LowLatencyInput::None, "None" },
        { LowLatencyInput::Auto, "Default" },
        { LowLatencyInput::AntiLag2, "FSR Anti-Lag 2.0" },
        { LowLatencyInput::Reflex, "Reflex" },
        { LowLatencyInput::XeLL, "XeLL" },
        { LowLatencyInput::UeLowLatency, "UeLowLatency" },
        { LowLatencyInput::OptiScaler, "OptiScaler" },
    };

    static std::vector<MenuOption<LowLatencyMode>> lowLatencyOutput = {
        { LowLatencyMode::None, "None" },
        { LowLatencyMode::Auto, "Auto" },
        { LowLatencyMode::LatencyFlex, "LatencyFlex" },
        { LowLatencyMode::AntiLag2, "FSR Anti-Lag 2.0" },
        { LowLatencyMode::XeLL, "XeLL" },
        { LowLatencyMode::AntiLagVk, "AntiLag Vk" },
        { LowLatencyMode::Reflex, "Reflex" },
        { LowLatencyMode::FpsLimiter, "FPS Limiter", "Only limits the FPS" },
        { LowLatencyMode::LatencyFlex2, "LatencyFleX 2" },
    };

    LowLatencyInput activeInput {};
    LowLatencyMode activeOutput {};

    if (ImGui::BeginTable("lowLatencyActive", 2, ImGuiTableFlags_SizingStretchSame))
    {
        InputCommon::get_currently_active(activeInput, activeOutput);

        ImGui::TableNextColumn();

        ImGui::Text("Active input: %s", MenuLocale::Text(GetMenuOptionLabel(lowLatencyInput, activeInput).c_str()));

        ImGui::TableNextColumn();

        ImGui::Text("Active output: %s", MenuLocale::Text(GetMenuOptionLabel(lowLatencyOutput, activeOutput).c_str()));

        ImGui::EndTable();
    }

    if (ImGui::BeginTable("lowLatencySelection", 2, ImGuiTableFlags_SizingStretchSame))
    {
        ImGui::TableNextColumn();

        auto avalibleInputs = InputCommon::get_avaliable_inputs();

        // Inputs become available as the game starts sending them
        for (auto type : { LowLatencyInput::AntiLag2, LowLatencyInput::Reflex, LowLatencyInput::XeLL,
                           LowLatencyInput::UeLowLatency })
        {
            auto& option = lowLatencyInput[(uint32_t) type];
            option.disabled = !avalibleInputs[type];
            option.tooltip = option.disabled ? "The game doesn't send it" : "";
        }

        auto defaultInput = InputCommon::default_input();
        lowLatencyInput[(uint32_t) LowLatencyInput::None].set_hidden(true);

        // Only the default when the game has nothing of its own
        lowLatencyInput[(uint32_t) LowLatencyInput::OptiScaler].set_hidden(true);
        lowLatencyInput[(uint32_t) LowLatencyInput::Auto].label = "Auto";
        lowLatencyInput[(uint32_t) LowLatencyInput::Auto].tooltip =
            "The best input the game sends: Reflex, XeLL when enabled in the game, AntiLag 2, UE, XeLL.\n"
            "AntiLag 2 first while the game's FSR-FG reports its frames through it.\n"
            "Without any, OptiScaler's own with the DLSSG output.";

        auto forcedInput = InputCommon::forced_input();
        auto input = forcedInput.value_or(config->LowLatencyInput.value_or_default());

        if (input == LowLatencyInput::None)
            input = LowLatencyInput::Auto;

        auto selectedInput = input;

        ImGui::BeginDisabled(forcedInput.has_value());
        PopulateCombo("Input", selectedInput, lowLatencyInput);
        ImGui::EndDisabled();

        if (forcedInput.has_value() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Set by XeFG: the game's own keeps its XeLL");
        else if (selectedInput != input)
            config->LowLatencyInput = selectedInput;

        ImGui::TableNextColumn();

        lowLatencyOutput[(uint32_t) LowLatencyMode::None].set_hidden(true);

        // Each API has its own, the other API's selection maps to it. The API can change, so no sticky setters.
        const auto api = InputCommon::uses_api();
        const bool vulkan = api == API::Vulkan;
        const bool outputForced = InputCommon::forced_output().has_value();

        // OptiScaler's XeFG paces with XeLL on D3D12 (also for D3D11 games through interop), the GPU's Reflex or
        // AntiLag 2 output can sleep instead while XeFG keeps an XeLL context of its own
        const bool optiXefg = state.activeFgOutput == FGOutput::XeFG;

        lowLatencyOutput[(uint32_t) LowLatencyMode::AntiLag2].hidden = vulkan;
        lowLatencyOutput[(uint32_t) LowLatencyMode::XeLL].hidden =
            !outputForced && !optiXefg && (vulkan || api == API::DX11);
        lowLatencyOutput[(uint32_t) LowLatencyMode::AntiLagVk].hidden = !vulkan;
        lowLatencyOutput[(uint32_t) LowLatencyMode::LatencyFlex2].hidden = vulkan;

        auto disable = [](MenuOption<LowLatencyMode>& option, bool condition, const char* reason)
        {
            option.disabled = condition;
            option.tooltip = condition ? reason : "";
        };

        for (auto mode : { LowLatencyMode::Reflex, LowLatencyMode::AntiLag2, LowLatencyMode::AntiLagVk,
                           LowLatencyMode::LatencyFlex2 })
        {
            auto reason = InputCommon::output_unavailable(mode, api);
            disable(lowLatencyOutput[(uint32_t) mode], reason != nullptr, reason);
        }

        disable(lowLatencyOutput[(uint32_t) LowLatencyMode::LatencyFlex], optiXefg, "Not with XeFG");

        lowLatencyOutput[(uint32_t) LowLatencyMode::Auto].label = "Auto";
        lowLatencyOutput[(uint32_t) LowLatencyMode::Auto].tooltip =
            vulkan             ? "The GPU's own: AntiLag on AMD, Reflex on Nvidia, LatencyFlex otherwise"
            : api == API::DX11 ? "LatencyFleX 2 on DXVK without Nvidia's Reflex, otherwise the GPU's own: "
                                 "AntiLag 2 on AMD, Reflex on Nvidia, LatencyFlex otherwise"
                               : "LatencyFleX 2 on vkd3d-proton without Nvidia's Reflex, otherwise the GPU's own: "
                                 "AntiLag 2 on AMD, Reflex on Nvidia, XeLL on Intel, LatencyFlex otherwise";

        if (optiXefg)
        {
            auto& autoTooltip = lowLatencyOutput[(uint32_t) LowLatencyMode::Auto].tooltip;
            autoTooltip = "XeLL, XeFG paces with it.";

            if (!lowLatencyOutput[(uint32_t) LowLatencyMode::Reflex].disabled)
                autoTooltip += "\nReflex can do the sleeping instead, XeFG keeps an XeLL context of its own.";
            else if (!lowLatencyOutput[(uint32_t) LowLatencyMode::AntiLag2].disabled)
                autoTooltip += "\nAntiLag 2 can do the sleeping instead, XeFG keeps an XeLL context of its own.";

            if (!lowLatencyOutput[(uint32_t) LowLatencyMode::LatencyFlex2].disabled)
                autoTooltip += "\nLatencyFleX 2 can do the sleeping instead, XeFG keeps an XeLL context of its own.";
        }

        // Frame generation decides the output it works with
        auto forcedOutput = InputCommon::forced_output();
        auto output = forcedOutput.value_or(config->LowLatencyOutput.value_or_default());

        // An output the GPU can't run works as Auto
        if (output == LowLatencyMode::None || InputCommon::output_unavailable(output, api))
            output = LowLatencyMode::Auto;

        // The other API's AntiLag
        if (vulkan && output == LowLatencyMode::AntiLag2)
            output = LowLatencyMode::AntiLagVk;
        else if (!vulkan && output == LowLatencyMode::AntiLagVk)
            output = LowLatencyMode::AntiLag2;

        // No XeLL on D3D11 unless OptiScaler's XeFG runs it on D3D12, Auto picks the GPU's own
        if (!forcedOutput.has_value() && !optiXefg && api == API::DX11 && output == LowLatencyMode::XeLL)
            output = LowLatencyMode::Auto;

        auto selectedOutput = output;

        ImGui::BeginDisabled(forcedOutput.has_value());
        PopulateCombo("Output", selectedOutput, lowLatencyOutput);
        ImGui::EndDisabled();

        if (forcedOutput.has_value() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Set by XeFG: the game's own keeps its XeLL (only the FPS limit is OptiScaler's)");
        else if (selectedOutput != output)
            config->LowLatencyOutput = selectedOutput;

        ImGui::EndTable();
    }

    if (InputCommon::xefg_output_change_pending())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, StatusWarn());
        ImGui::TextWrapped("Save Settings and restart the game: XeFG keeps the low latency output it started with");
        ImGui::PopStyleColor();
    }

    if (auto reason = InputCommon::incompatibility(activeInput, activeOutput))
    {
        ImGui::PushStyleColor(ImGuiCol_Text, StatusWarn());
        ImGui::TextWrapped("Incompatible: %s", MenuLocale::Text(reason));
        ImGui::PopStyleColor();
    }

    if (activeOutput == LowLatencyMode::LatencyFlex)
    {
        static const std::vector<MenuOption<LFXMode>> lfx_modes = {
            { LFXMode::Conservative, "Conservative", "The safest, but might not reduce latency well" },
            { LFXMode::Aggressive, "Aggressive",
              "Improves latency, but in some cases will lower FPS more than expected" },
            { LFXMode::ReflexIDs, "Reflex ID",
              "Best when can be used, some games are not compatible (e.g. Cyberpunk)\n"
              "and will fallback to Aggressive" }
        };

        PopulateCombo("LatencyFlex mode", config->FN_LatencyFlexMode, lfx_modes);
    }

    static std::vector<MenuOption<ForceReflex>> lowlatency_states = { { ForceReflex::InGame, "Follow in-game" },
                                                                      { ForceReflex::ForceDisable, "Force Disable" },
                                                                      { ForceReflex::ForceEnable, "Force Enable" } };

    ImGui::SetNextItemWidth(150.0f * ctx.menuResScale);
    PopulateCombo("Force State", config->FN_ForceReflex, lowlatency_states);
}

void MenuCommon::RenderActiveImageSettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& currentFeature = ctx.currentFeature;
    auto& menuResScale = ctx.menuResScale;

    bool rcasEnabled = false;

    // SHARPNESS -----------------------------
    SectionTitle("Sharpness");

    if (bool overrideSharpness = config->OverrideSharpness.value_or_default();
        ImGui::Checkbox("Override", &overrideSharpness))
    {
        config->OverrideSharpness = overrideSharpness;

        if ((currentBackend == Upscaler::DLSS || currentBackend == Upscaler::DLSS_on12) &&
            currentFeature->Version().major < 3)
        {
            state.newBackend = SameBackend(currentBackend);
            MARK_ALL_BACKENDS_CHANGED();
        }
    }
    ShowTooltip("Ignores the value sent by the game\n"
                "and uses the value set below");

    ImGui::SameLine(0.0f, 16.0f * menuResScale);

    float featuresCurrentSharpness = currentFeature->Sharpness();
    if (featuresCurrentSharpness > 0.0f)
        ImGui::TextDisabled("(Current: %.3f)", featuresCurrentSharpness);
    else
        ImGui::TextDisabled("(Current: disabled)");

    ImGui::BeginDisabled(!config->OverrideSharpness.value_or_default());

    float sharpness = config->Sharpness.value_or_default();

    if (ImGui::SliderFloat("Strength", &sharpness, 0.0f, 1.0f))
        config->Sharpness = sharpness;

    ImGui::EndDisabled();

    // RCAS
    {
        // xess or dlss version >= 2.5.1
        constexpr feature_version requiredDlssVersion = { 2, 5, 1 };
        const bool isDlss = currentBackend == Upscaler::DLSS || currentBackend == Upscaler::DLSS_on12;
        rcasEnabled = currentBackend == Upscaler::XeSS || (isDlss && currentFeature->Version() >= requiredDlssVersion);

        // Determine current mode for the dropdown
        bool currentRcasEnabled = config->RcasEnabled.value_or(rcasEnabled);
        auto currentShader = Config::Instance()->SharpnessShader.value_or_default();

        int selectedMode = 0; // 0 = Upscaler's Default
        if (currentRcasEnabled)
        {
            if (currentShader == SharpenShader::RCAS)
                selectedMode = 1;
            else if (currentShader == SharpenShader::DepthAware)
                selectedMode = 2;
            else if (currentShader == SharpenShader::DepthAwareDAS)
                selectedMode = 3;
            else if (currentShader == SharpenShader::BabaNeural)
                selectedMode = 4;
            else if (currentShader == SharpenShader::OptiSharpen)
                selectedMode = 5;
        }

        const char* sharpenModes[] = { "Upscaler's default", "RCAS",          "Depth Aware (RCAS)",
                                       "Depth Aware (DAS)",  "Neural (BaBa)", "OptiSharpen" };

        if (ImGui::Combo("Method", &selectedMode, sharpenModes, IM_ARRAYSIZE(sharpenModes)))
        {
            if (selectedMode == 0)
            {
                config->RcasEnabled = false;
            }
            else
            {
                config->RcasEnabled = true;
                if (selectedMode == 1)
                    Config::Instance()->SharpnessShader = SharpenShader::RCAS;
                else if (selectedMode == 2)
                    Config::Instance()->SharpnessShader = SharpenShader::DepthAware;
                else if (selectedMode == 3)
                    Config::Instance()->SharpnessShader = SharpenShader::DepthAwareDAS;
                else if (selectedMode == 4)
                    Config::Instance()->SharpnessShader = SharpenShader::BabaNeural;
                else if (selectedMode == 5)
                    Config::Instance()->SharpnessShader = SharpenShader::OptiSharpen;
            }
        }

        ShowTooltip("Select the sharpening filter to apply.\n\n"
                    "Upscaler's default: Uses the sharpening provided by the upscaler.\n"
                    "RCAS: AMD's RCAS, modified for Contrast and MAS.\n"
                    "Depth Aware: Smarter sharpening with fewer artifacts (heavier).\n"
                    "Neural (BaBa): Small neural network from the BaBa ReShade shaders. Only changes the luma and\n"
                    "skips aliased edges and fireflies. 0.5 strength is the default intensity of the ReShade shader.\n"
                    "OptiSharpen: Small neural network trained for OptiScaler. Only changes the luma, works the same\n"
                    "for SDR and HDR. 0.5 strength is the trained strength.\n"
                    "Neural shaders use RCAS when their shader isn't available for the current API.\n\n"
                    "By default uses a sharpening value provided by the game.\n"
                    "Select 'Override' under 'Sharpness' and adjust the slider to change it.");

        // Only show MAS and Advanced parameters if a custom sharpness mode is active
        if (selectedMode != 0)
        {
            ImGui::Spacing();

            if (bool overrideMotionSharpness = config->MotionSharpnessEnabled.value_or_default();
                ImGui::Checkbox("Enable Motion Adaptive Sharpness", &overrideMotionSharpness))
                config->MotionSharpnessEnabled = overrideMotionSharpness;
            ShowTooltip("Enables sharpness adjustments according to the motion");

            // Shared by the DA and Neural shaders
            auto ClampOutputCheckbox = [config]()
            {
                if (bool clamp = config->DAClampOutput.value_or(false); ImGui::Checkbox("Clamp Output", &clamp))
                {
                    if (clamp)
                        config->DAClampOutput = true;
                    else
                        config->DAClampOutput.reset();
                }

                ShowTooltip("Clamps the final image to the [0, 1] range.\n\n"
                            "Prevents overshoot artifacts such as bright halos or negative colors.\n"
                            "Recommended for LDR pipelines; optional for HDR depending on tone-mapping.\n\n"
                            "Off when not set, games that report SDR can still send HDR color");
            };

            if (Config::Instance()->SharpnessShader.value_or_default() == SharpenShader::BabaNeural)
            {
                if (bool overrideMSDebug = config->MotionSharpnessDebug.value_or_default();
                    ImGui::Checkbox("MAS Debug", &overrideMSDebug))
                    config->MotionSharpnessDebug = overrideMSDebug;

                ShowTooltip("Areas that are more red will have more sharpness applied\n"
                            "Green areas will get reduced sharpness");

                if (auto ch = ScopedCollapsingHeader("Neural Sharpening Parameters"); ch.IsHeaderOpen())
                {
                    ScopedIndent indent {};
                    ImGui::Spacing();

                    const char* babaModels[] = { "Model A (standard)", "Model B (edge-enhanced)" };
                    int babaModel = std::clamp(config->BabaNeuralModel.value_or_default(), 0, 1);

                    if (ImGui::Combo("Neural Model", &babaModel, babaModels, IM_ARRAYSIZE(babaModels)))
                        config->BabaNeuralModel = babaModel;

                    ShowTooltip("Model A: Standard sharpening.\n"
                                "Model B: Edge-enhanced.");

                    float edgeResponse = config->BabaNeuralEdgeResponse.value_or_default();
                    if (ImGui::SliderFloat("Edge Response", &edgeResponse, -1.0f, 1.0f, "%.2f",
                                           ImGuiSliderFlags_AlwaysClamp))
                        config->BabaNeuralEdgeResponse = edgeResponse;

                    ShowTooltip("Controls how the sharpening adapts to the detected edges.\n\n"
                                "Negative values smooth the edges.\n"
                                "Positive values enhance the edges.\n"
                                "0 is uniform.");

                    const char* babaViews[] = { "Normal", "Sharpening map", "Residual map" };
                    int babaView = std::clamp(config->BabaNeuralDebugView.value_or_default(), 0, 2);

                    if (ImGui::Combo("Debug View", &babaView, babaViews, IM_ARRAYSIZE(babaViews)))
                        config->BabaNeuralDebugView = babaView;

                    ShowTooltip("Normal: The final image.\n"
                                "Sharpening map: The sharpening that gets applied, plain gray means no change.\n"
                                "Residual map: Where the network wants to change the image.");

                    ClampOutputCheckbox();

                    if (ImGui::Button("Reset Neural Values"))
                    {
                        config->BabaNeuralModel.reset();
                        config->BabaNeuralEdgeResponse.reset();
                        config->BabaNeuralDebugView.reset();
                    }
                }
            }
            else if (Config::Instance()->SharpnessShader.value_or_default() == SharpenShader::OptiSharpen)
            {
                if (bool overrideMSDebug = config->MotionSharpnessDebug.value_or_default();
                    ImGui::Checkbox("MAS Debug", &overrideMSDebug))
                    config->MotionSharpnessDebug = overrideMSDebug;

                ShowTooltip("Areas that are more red will have more sharpness applied\n"
                            "Green areas will get reduced sharpness");

                if (auto ch = ScopedCollapsingHeader("OptiSharpen Parameters"); ch.IsHeaderOpen())
                {
                    ScopedIndent indent {};
                    ImGui::Spacing();

                    const char* optiModels[] = { "Natural D10", "Crisp D10 p50", "Natural D10 (fp16 packed)",
                                                 "Crisp D10 p50 (fp16 packed)" };
                    int optiModel = std::clamp(config->OptiSharpenModel.value_or_default(), 0, 3);

                    if (ImGui::Combo("Model", &optiModel, optiModels, IM_ARRAYSIZE(optiModels)))
                        config->OptiSharpenModel = optiModel;

                    ShowTooltip("Natural D10: Natural sharpening.\n"
                                "Crisp D10 p50 (default, fp16 packed): Stronger.\n"
                                "(fp16 packed): The same networks in half precision, written for packed math.\n"
                                "Faster on Dx12 / Vulkan, Dx11 runs them in fp32.\n"
                                "All use a 25 tap (5x5) window and overshoot the local range by up to 15%.\n"
                                "Each model scales the strength, the top of the slider is its best point.");

                    const char* optiViews[] = { "Normal", "Sharpening map", "Change magnitude" };
                    int optiView = std::clamp(config->OptiSharpenDebugView.value_or_default(), 0, 2);

                    if (ImGui::Combo("Debug View", &optiView, optiViews, IM_ARRAYSIZE(optiViews)))
                        config->OptiSharpenDebugView = optiView;

                    ShowTooltip("Normal: The final image.\n"
                                "Sharpening map: The relative luma change, plain gray means no change.\n"
                                "Change magnitude: How much each pixel changes, black means no change.");

                    ClampOutputCheckbox();

                    if (ImGui::Button("Reset OptiSharpen Values"))
                    {
                        config->OptiSharpenModel.reset();
                        config->OptiSharpenDebugView.reset();
                    }
                }
            }
            else if (Config::Instance()->SharpnessShader.value_or_default() != SharpenShader::RCAS)
            {
                if (bool overrideMSDebug = config->MotionSharpnessDebug.value_or_default();
                    ImGui::Checkbox("DA + MAS Debug", &overrideMSDebug))
                    config->MotionSharpnessDebug = overrideMSDebug;

                ShowTooltip("Enable DA + MAS debug views\n"
                            "Blue tint for DA detected edges\n\n"
                            "More red areas will have more sharpness applied\n"
                            "Green areas will get reduced sharpness");

                if (auto ch = ScopedCollapsingHeader("Advanced DA Parameters"); ch.IsHeaderOpen())
                {
                    ScopedIndent indent {};
                    ImGui::Spacing();

                    ClampOutputCheckbox();

                    if (currentFeature->DepthLinear())
                    {
                        float depthBias = config->DADepthBias.value_or(0.0015f);
                        if (ImGui::SliderFloat("Depth Bias", &depthBias, 0.005f, 0.03f, "%.4f"))
                            config->DADepthBias = depthBias;

                        ShowTooltip("Ignores small depth differences before edge detection.\n\n"
                                    "Higher values reduce flickering and noise from minor depth changes, but may "
                                    "soften real geometry edges.\n"
                                    "Lower values preserve fine detail but can cause unstable or noisy edge "
                                    "detection.");

                        float depthScale = config->DADepthScale.value_or(250.0f);
                        if (ImGui::SliderFloat("Depth Scale", &depthScale, 100.0f, 600.0f, "%.1f"))
                            config->DADepthScale = depthScale;

                        ShowTooltip("Controls how strongly sharpening is reduced across depth edges.\n\n"
                                    "Higher values more aggressively prevent sharpening across object boundaries "
                                    "(reduces halos).\n"
                                    "Lower values allow more sharpening to pass across edges (sharper but "
                                    "riskier).");
                    }
                    else
                    {
                        float depthBias = config->DADepthBias.value_or(0.001f);
                        if (ImGui::SliderFloat("Depth Bias", &depthBias, 0.0001f, 0.003f, "%.4f"))
                            config->DADepthBias = depthBias;

                        ShowTooltip("Ignores small depth differences before edge detection.\n\n"
                                    "Higher values reduce flickering and noise from minor depth changes, but may "
                                    "soften real geometry edges.\n"
                                    "Lower values preserve fine detail but can cause unstable or noisy edge "
                                    "detection.");

                        float depthScale = config->DADepthScale.value_or(35.0f);
                        if (ImGui::SliderFloat("Depth Scale", &depthScale, 25.0f, 400.0f, "%.1f"))
                            config->DADepthScale = depthScale;

                        ShowTooltip("Controls how strongly sharpening is reduced across depth edges.\n\n"
                                    "Higher values more aggressively prevent sharpening across object boundaries "
                                    "(reduces halos).\n"
                                    "Lower values allow more sharpening to pass across edges (sharper but "
                                    "riskier).");
                    }

                    if (ImGui::Button("Reset Depth Values"))
                    {
                        config->DADepthBias.reset();
                        config->DADepthScale.reset();
                    }
                }
            }
            else
            {
                if (bool contrastEnabled = config->ContrastEnabled.value_or_default();
                    ImGui::Checkbox("Contrast Enabled", &contrastEnabled))
                    config->ContrastEnabled = contrastEnabled;

                ShowTooltip("Controls sharpness at high contrast areas.");

                ImGui::BeginDisabled(!config->ContrastEnabled.value_or_default());

                float contrast = config->Contrast.value_or_default();
                if (ImGui::SliderFloat("Contrast", &contrast, 0.0f, 2.0f, "%.2f"))
                    config->Contrast = contrast;

                ShowTooltip("Lowers sharpness at high contrast areas.");

                ImGui::EndDisabled();
            }

            ImGui::Spacing();

            if (auto ch = ScopedCollapsingHeader("Motion Adaptive Sharpness##2"); ch.IsHeaderOpen())
            {
                ScopedIndent indent {};
                ImGui::Spacing();

                ImGui::BeginDisabled(!config->MotionSharpnessEnabled.value_or_default());

                if (Config::Instance()->SharpnessShader.value_or_default() == SharpenShader::RCAS)
                {
                    if (bool overrideMSDebug = config->MotionSharpnessDebug.value_or_default();
                        ImGui::Checkbox("MAS Debug", &overrideMSDebug))
                        config->MotionSharpnessDebug = overrideMSDebug;
                    ShowTooltip("Areas that are more red will have more sharpness applied\n"
                                "Green areas will get reduced sharpness");
                }

                float motionSharpness = config->MotionSharpness.value_or_default();
                if (ImGui::SliderFloat("MotionSharpness", &motionSharpness, -1.0f, 1.0f, "%.3f"))
                    config->MotionSharpness = motionSharpness;

                ShowTooltip("Maximum amount of sharpness that motion can add or remove.\n\n"
                            "Negative values reduce sharpening in motion (recommended).\n"
                            "Positive values increase sharpening in motion.\n\n"
                            "The final adjustment scales with motion and is capped at this value.");

                float motionThreshod = config->MotionThreshold.value_or_default();
                if (ImGui::SliderFloat("MotionThreshod", &motionThreshod, 0.0f, 100.0f, "%.2f"))
                    config->MotionThreshold = motionThreshod;

                ShowTooltip("Minimum motion required before motion-based sharpening adjustment begins.\n\n"
                            "Higher values ignore small movements (more stable).\n"
                            "Lower values react to subtle motion (more sensitive).");

                float motionScale = config->MotionScaleLimit.value_or_default();
                if (ImGui::SliderFloat("MotionRange", &motionScale, 0.01f, 100.0f, "%.2f"))
                    config->MotionScaleLimit = motionScale;

                ShowTooltip("Defines the motion range over which the effect ramps from zero to full strength.\n\n"
                            "Values above the threshold are mapped into this range.\n"
                            "Larger values make the response smoother and more gradual.\n"
                            "Smaller values make the effect react more quickly and aggressively.");

                ImGui::EndDisabled();

                ImGui::Spacing();
                ImGui::Spacing();
            }
        }
    }
}

void MenuCommon::RenderUpscaleRatioSettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& currentFeature = ctx.currentFeature;
    auto& menuResScale = ctx.menuResScale;

    // UPSCALE RATIO OVERRIDE -----------------

    auto minSliderLimit = config->ExtendedLimits.value_or_default() ? 0.1f : 1.0f;
    auto maxSliderLimit = config->ExtendedLimits.value_or_default() ? 6.0f : 3.0f;

    SectionTitle("Upscale Ratio Override");

    if (ImGui::BeginTable("ratioOverride", 2, ImGuiTableFlags_SizingFixedFit))
    {
        ImGui::TableNextColumn();

        if (bool upOverride = config->UpscaleRatioOverrideEnabled.value_or_default();
            ImGui::Checkbox("Override all", &upOverride))
        {
            config->UpscaleRatioOverrideEnabled = upOverride;

            if (upOverride)
                config->QualityRatioOverrideEnabled = false;
        }
        ShowTooltip("Overrides every upscaler preset with the set value\n\n"
                    "1.5x on a 1080p screen means an internal res of 720p\n"
                    "1080 / 1.5 = 720");

        ImGui::TableNextColumn();

        if (bool qOverride = config->QualityRatioOverrideEnabled.value_or_default();
            ImGui::Checkbox("Override per quality preset", &qOverride))
        {
            config->QualityRatioOverrideEnabled = qOverride;

            if (qOverride)
                config->UpscaleRatioOverrideEnabled = false;
        }

        ShowTooltip("Lets you override each preset's ratio individually\n"
                    "Note that not every game supports every quality preset\n\n"
                    "1.5x on a 1080p screen means internal resolution of 720p\n"
                    "1080 / 1.5 = 720");

        ImGui::EndTable();
    }

    if (config->UpscaleRatioOverrideEnabled.value_or_default())
    {
        float urOverride = config->UpscaleRatioOverrideValue.value_or_default();
        ImGui::SliderFloat("All Ratios", &urOverride, minSliderLimit, maxSliderLimit, "%.3f");
        config->UpscaleRatioOverrideValue = urOverride;
    }

    if (config->QualityRatioOverrideEnabled.value_or_default())
    {
        float qDlaa = config->QualityRatio_DLAA.value_or_default();
        if (ImGui::SliderFloat("DLAA", &qDlaa, minSliderLimit, maxSliderLimit, "%.3f"))
            config->QualityRatio_DLAA = qDlaa;

        float qUq = config->QualityRatio_UltraQuality.value_or_default();
        if (ImGui::SliderFloat("Ultra Quality", &qUq, minSliderLimit, maxSliderLimit, "%.3f"))
            config->QualityRatio_UltraQuality = qUq;

        float qQ = config->QualityRatio_Quality.value_or_default();
        if (ImGui::SliderFloat("Quality", &qQ, minSliderLimit, maxSliderLimit, "%.3f"))
            config->QualityRatio_Quality = qQ;

        float qB = config->QualityRatio_Balanced.value_or_default();
        if (ImGui::SliderFloat("Balanced", &qB, minSliderLimit, maxSliderLimit, "%.3f"))
            config->QualityRatio_Balanced = qB;

        float qP = config->QualityRatio_Performance.value_or_default();
        if (ImGui::SliderFloat("Performance", &qP, minSliderLimit, maxSliderLimit, "%.3f"))
            config->QualityRatio_Performance = qP;

        float qUp = config->QualityRatio_UltraPerformance.value_or_default();
        if (ImGui::SliderFloat("Ultra Performance", &qUp, minSliderLimit, maxSliderLimit, "%.3f"))
            config->QualityRatio_UltraPerformance = qUp;
    }
}

void MenuCommon::RenderOutputScalingSettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& currentFeature = ctx.currentFeature;
    auto& menuResScale = ctx.menuResScale;

    // OUTPUT SCALING -----------------------------
    // if (state.api == DX12 || state.api == DX11)
    {
        // if motion vectors are not display size
        ImGui::BeginDisabled(!currentFeature->LowResMV() &&
                             currentFeature->RenderWidth() != currentFeature->DisplayWidth());

        SectionTitle("Output Scaling");

        float defaultRatio = 1.5f;

        if (_ssRatio == 0.0f)
        {
            _ssRatio = config->OutputScalingMultiplier.value_or(defaultRatio);
            _ssEnabled = config->OutputScalingEnabled.value_or_default();
            _ssDownsampler = config->OutputScalingDownscaler.value_or_default();
        }

        ImGui::BeginDisabled((currentBackend == Upscaler::XeSS || currentBackend == Upscaler::DLSS ||
                              currentBackend == Upscaler::DLSS_on12) &&
                             currentFeature->RenderWidth() > currentFeature->DisplayWidth());
        ImGui::Checkbox("Enable", &_ssEnabled);
        ImGui::EndDisabled();

        ShowTooltip("Upscales the image internally to a higher output resolution\n"
                    "then downscales it back to your display resolution\n\n"
                    "Values <1.0 make the upscaler cheaper\n"
                    "Values >1.0 make image sharper at the cost of performance\n\n"
                    "If greyed out, please check Git Wiki - Unreal Engine tweaks\n\n"
                    "Target res and total ratio at the bottom (max. total 3.0!)");

        ImGui::SameLine(0.0f, 6.0f);

        ImGui::BeginDisabled(!_ssEnabled);
        {
            ImGui::PushItemWidth(105.0f * menuResScale);

            // clang-format off
                    std::vector<MenuOption<Scaler>> ds_options = {
                        { Scaler::FSR1, "FSR1",
                            "Default option.\nGood enough image quality and very fast." },
                        { Scaler::Bicubic, "Bicubic",
                            "Fastest traditional option.\nProduces a very soft/blurry image, but might be okay for downscaling." },
                        { Scaler::CatmullRom, "Catmull-Rom",
                            "Designed primarily for downscaling.\nRetains good contrast with minimal artefacts, but softer than Lanczos." },
                        { Scaler::Lanczos2, "Lanczos2",
                            "Lighter and faster than Lanczos3.\nLess prone to ringing artefacts, but slightly blurrier." },
                        { Scaler::Lanczos3, "Lanczos3",
                            "Heavier version of Lanczos2.\nOffers the sharpest image, but is the most prone to ringing.\nConsidered the best along with Kaiser3." },
                        { Scaler::Kaiser2, "Kaiser2",
                            "Similar to Lanczos2.\nSmoother and less prone to artefacts than Lanczos, but slightly blurrier." },
                        { Scaler::Kaiser3, "Kaiser3",
                            "Similar to Lanczos3.\nFar less prone to artefacting than Lanczos3, but much heavier on the GPU.\nConsidered the best along with Lanczos3." },
                        { Scaler::Magic, "MAGIC",
                            "Specialised to prevent artifacts.\nEliminates harsh halos for a natural look, but can appear slightly soft." }
                    };
            // clang-format on

            const bool isUpsampleRatio = _ssRatio < 1.0f;
            const std::string disabledReason = "Only FSR1 and Bicubic are supported when Ratio is below 1.0.";

            for (auto& opt : ds_options)
            {
                if (isUpsampleRatio && opt.value > Scaler::Bicubic)
                    opt.set_disabled(true, std::string(MenuLocale::Text(opt.tooltip.c_str())) + "\n\n" +
                                               MenuLocale::Text(disabledReason.c_str()));
            }

            if (isUpsampleRatio && _ssDownsampler > Scaler::Bicubic)
                _ssDownsampler = Scaler::FSR1;

            PopulateCombo("Downscaler", _ssDownsampler, ds_options);

            ImGui::PopItemWidth();
        }
        ImGui::EndDisabled();

        bool applyEnabled = _ssEnabled != config->OutputScalingEnabled.value_or_default() ||
                            _ssRatio != config->OutputScalingMultiplier.value_or(defaultRatio) ||
                            _ssDownsampler != config->OutputScalingDownscaler.value_or_default();

        ImGui::BeginDisabled(!applyEnabled);
        if (ImGui::Button("Apply Change"))
        {
            config->OutputScalingEnabled = _ssEnabled;
            config->OutputScalingMultiplier = _ssRatio;

            if (_ssRatio < 1.0f && _ssDownsampler > Scaler::Bicubic)
                _ssDownsampler = Scaler::FSR1;

            config->OutputScalingDownscaler = _ssDownsampler;

            // Ray reconstruction keeps its DLSSD, the upscalers their configured one
            if (state.rrHandles.contains(currentFeature->Handle()->Id))
                state.newBackend = Upscaler::Reset;
            else if (currentFeature->GetUpscalerType() == Upscaler::DLSSD)
                state.newBackend = Upscaler::DLSSD;
            else
                state.newBackend = SameBackend(currentBackend);

            MARK_ALL_BACKENDS_CHANGED();
        }
        ImGui::EndDisabled();

        ImGui::BeginDisabled(!_ssEnabled || currentFeature->RenderWidth() > currentFeature->DisplayWidth());
        ImGui::SliderFloat("Ratio", &_ssRatio, 0.5f, 3.0f, "%.2f");
        ImGui::EndDisabled();

        if (currentFeature != nullptr && !currentFeature->IsFrozen())
        {
            uint32_t targetWidth = (uint32_t) (currentFeature->DisplayWidth() * _ssRatio);
            uint32_t targetHeight = (uint32_t) (currentFeature->DisplayHeight() * _ssRatio);

            if (currentFeature->GetUpscalerType() == Upscaler::OpenNrRr)
                OpenNrRr::ScaledOutput(currentFeature->LowResMV(), _ssRatio, currentFeature->RenderWidth(),
                                       currentFeature->RenderHeight(), currentFeature->DisplayWidth(),
                                       currentFeature->DisplayHeight(), targetWidth, targetHeight);
            else if (currentFeature->GetUpscalerType() == Upscaler::OpenSr)
                OpenSr::ScaledOutput(currentFeature->LowResMV() ? _ssRatio : 1.0f, currentFeature->RenderWidth(),
                                     currentFeature->RenderHeight(), currentFeature->DisplayWidth(),
                                     currentFeature->DisplayHeight(), targetWidth, targetHeight);

            ImGui::Text("Output Scaling is %s, Target Res: %dx%d (%.2f)\nJitter Count: %d",
                        config->OutputScalingEnabled.value_or_default() ? "ENABLED" : "DISABLED", targetWidth, targetHeight,
                        (float) targetWidth / (float) currentFeature->RenderWidth(),
                        currentFeature->JitterCount());
        }

        ImGui::EndDisabled();
    }
}

void MenuCommon::RenderInitFlagsSettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& currentFeature = ctx.currentFeature;

    if (currentFeature == nullptr || currentFeature->IsFrozen())
        return;

    // INIT -----------------------------
    SectionTitle("Init Flags");

    if (ImGui::BeginTable("init", 2, ImGuiTableFlags_SizingStretchSame))
    {
        ImGui::TableNextColumn();

        // AutoExposure is always enabled for XeSS with native Dx11
        bool autoExposureDisabled = state.api == API::DX11 && currentBackend == Upscaler::XeSS;
        ImGui::BeginDisabled(autoExposureDisabled);

        if (bool autoExposure = currentFeature->AutoExposure(); ImGui::Checkbox("Auto Exposure", &autoExposure))
        {
            config->AutoExposure = autoExposure;
            ReInitUpscaler();
        }
        ShowTooltip("Some Unreal Engine games need this\n\n"
                    "Try using if colours flickering or\n"
                    "objects have ghosting trails");
        ShowResetButton(&config->AutoExposure, "R");

        ImGui::EndDisabled();

        ImGui::TableNextColumn();
        if (bool depth = currentFeature->DepthInverted(); ImGui::Checkbox("Depth Inverted", &depth))
        {
            config->DepthInverted = depth;
            ReInitUpscaler();
        }
        ShowTooltip("You shouldn't need to change it");
        ShowResetButton(&config->DepthInverted, "R##2");

        ImGui::TableNextColumn();
        if (bool hdr = currentFeature->IsHdr(); ImGui::Checkbox("HDR", &hdr))
        {
            config->HDR = hdr;
            ReInitUpscaler();
        }
        ShowTooltip("Might help with purple hue in some games");
        ShowResetButton(&config->HDR, "R##1");

        ImGui::TableNextColumn();
        if (bool jitter = currentFeature->JitteredMV(); ImGui::Checkbox("Jitter Cancellation", &jitter))
        {
            config->JitterCancellation = jitter;
            ReInitUpscaler();
        }
        ShowTooltip("Fix for games that send motion data with preapplied jitter");
        ShowResetButton(&config->JitterCancellation, "R##3");

        ImGui::TableNextColumn();
        if (bool mv = !currentFeature->LowResMV(); ImGui::Checkbox("Display Res. MV", &mv))
        {
            config->DisplayResolution = mv;

            // Disable output scaling when
            // Display res MV is active
            if (mv)
            {
                config->OutputScalingEnabled = false;
                _ssEnabled = false;
            }

            ReInitUpscaler();
        }
        ShowTooltip("Mostly a fix for Unreal Engine games\n"
                    "Top left part of the screen will be blurry");
        ShowResetButton(&config->DisplayResolution, "R##4");

        ImGui::TableNextColumn();
        ImGui::BeginDisabled(currentBackend != Upscaler::FFX && currentBackend != Upscaler::FFX_on12);

        if (bool drs = currentFeature->DynamicResolution(); ImGui::Checkbox("Dynamic Res. (DRS)", &drs))
        {
            config->DynamicResolution = drs;
            ReInitUpscaler();
        }
        ShowTooltip("Enable if the game uses dynamic resolution\n"
                    "Prevents FSR 4 from switching models when the render size changes");
        ShowResetButton(&config->DynamicResolution, "R##5");

        ImGui::EndDisabled();

        ImGui::TableNextColumn();
        auto accessToReactiveMask = currentFeature->AccessToReactiveMask();
        ImGui::BeginDisabled(!accessToReactiveMask);

        bool canUseReactiveMask =
            accessToReactiveMask && currentBackend != Upscaler::DLSS && currentBackend != Upscaler::DLSS_on12 &&
            (currentBackend != Upscaler::XeSS || currentFeature->Version() >= feature_version { 2, 0, 1 });

        bool disableReactiveMask = config->DisableReactiveMask.value_or(!canUseReactiveMask);

        if (ImGui::Checkbox("Disable Reactive Mask", &disableReactiveMask))
        {
            config->DisableReactiveMask = disableReactiveMask;

            if (currentBackend == Upscaler::XeSS)
            {
                state.newBackend = SameBackend(currentBackend);
                MARK_ALL_BACKENDS_CHANGED();
            }
        }

        ImGui::EndDisabled();

        if (accessToReactiveMask)
            ShowTooltip("Allows the use of a Reactive mask\n"
                        "Keep in mind that a Reactive mask sent to DLSS\n"
                        "will not produce a good image in combination with FSR/XeSS");
        else
            ShowTooltip("Option disabled because the game doesn't provide a Reactive mask");

        ImGui::EndTable();
    }

    if (currentFeature->AccessToReactiveMask())
    {
        ImGui::BeginDisabled(config->DisableReactiveMask.value_or(false));

        auto useAsTransparency = config->FsrUseMaskForTransparency.value_or_default();
        if (ImGui::Checkbox("Use Reactive Mask as Transparency Mask", &useAsTransparency))
            config->FsrUseMaskForTransparency = useAsTransparency;

        ImGui::EndDisabled();
    }

    if (currentFeature->AccessToReactiveMask() && currentBackend != Upscaler::DLSS &&
        currentBackend != Upscaler::DLSS_on12)
    {
        ImGui::BeginDisabled(config->DisableReactiveMask.value_or(currentBackend == Upscaler::XeSS));

        bool binaryMask = state.api == Vulkan || currentBackend == Upscaler::XeSS;
        auto defaultBias = binaryMask ? 0.0f : 0.45f;
        auto maskBias = config->DlssReactiveMaskBias.value_or(defaultBias);

        if (!binaryMask)
        {
            if (ImGui::SliderFloat("React. Mask Bias", &maskBias, 0.0f, 0.9f, "%.2f"))
                config->DlssReactiveMaskBias = maskBias;

            ShowTooltip("Values above 0 activate usage of Reactive mask");
        }
        else
        {
            bool useRM = maskBias > 0.0f;
            if (ImGui::Checkbox("Use Binary Reactive Mask", &useRM))
            {
                if (useRM)
                    config->DlssReactiveMaskBias = 0.45f;
                else
                    config->DlssReactiveMaskBias.reset();
            }
        }

        ImGui::EndDisabled();
    }
}

void MenuCommon::RenderMagnifierSettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;

    // Magnifier -----------------------------
    ImGui::Spacing();
    if (auto ch = ScopedCollapsingHeader("Magnifier"); ch.IsHeaderOpen())
    {
        ScopedIndent indent {};
        ImGui::Spacing();

        bool magnifierEnabled = config->MagnifierEnabled.value_or_default();
        if (ImGui::Checkbox("Enable Magnifier", &magnifierEnabled))
            config->MagnifierEnabled = magnifierEnabled;

        ImGui::BeginDisabled(!magnifierEnabled);

        float magnifierSize = config->MagnifierSize.value_or_default();
        if (ImGui::SliderFloat("Size", &magnifierSize, 5.0f, 50.0f, "%.1f%% of screen"))
            config->MagnifierSize = magnifierSize;

        int zoomFactor = config->MagnifierZoomFactor.value_or_default();
        if (ImGui::SliderInt("Zoom Factor", &zoomFactor, 2, 20, "%dx"))
            config->MagnifierZoomFactor = zoomFactor;

        float borderSize = config->MagnifierBorderSize.value_or_default();
        if (ImGui::SliderFloat("Border Size", &borderSize, 0.0f, 2.0f, "%.2f%% of screen"))
            config->MagnifierBorderSize = borderSize;

        ImGui::Separator();
        ImGui::Text("Positioning");

        bool staticMode = config->MagnifierStaticPosX.has_value() && config->MagnifierStaticPosY.has_value();
        if (staticMode)
        {
            float staticX = config->MagnifierStaticPosX.value();
            if (ImGui::SliderFloat("Static Pos X", &staticX, 0.0f, 100.0f, "%.1f%%"))
                config->MagnifierStaticPosX = staticX;

            float staticY = config->MagnifierStaticPosY.value();
            if (ImGui::SliderFloat("Static Pos Y", &staticY, 0.0f, 100.0f, "%.1f%%"))
                config->MagnifierStaticPosY = staticY;

            if (ImGui::Button("Reset Static Position (Follow Cursor)"))
            {
                config->MagnifierStaticPosX.reset();
                config->MagnifierStaticPosY.reset();
            }
        }
        else
        {
            // Button to initialize static position mode
            if (ImGui::Button("Set Static Position"))
            {
                config->MagnifierStaticPosX = 50.0f;
                config->MagnifierStaticPosY = 50.0f;
            }
            ImGui::SameLine();
            ImGui::TextDisabled("(Currently following cursor)");

            float offsetX = config->MagnifierCursorOffsetX.value_or_default();
            if (ImGui::SliderFloat("Cursor Offset X", &offsetX, -300.0f, 300.0f, "%.0f px"))
                config->MagnifierCursorOffsetX = offsetX;

            float offsetY = config->MagnifierCursorOffsetY.value_or_default();
            if (ImGui::SliderFloat("Cursor Offset Y", &offsetY, -300.0f, 300.0f, "%.0f px"))
                config->MagnifierCursorOffsetY = offsetY;
        }

        ImGui::EndDisabled();
        ImGui::Spacing();
    }
}

// List loaded ASI plugins, with their version when the file has one
static std::vector<std::string> ListedAsiPlugins(State& state)
{
    std::vector<std::string> names;
    std::lock_guard<std::mutex> lock(state.loadedAsiPluginsMutex);
    for (const auto& plugin : state.loadedAsiPlugins)
    {
        if (plugin.version.empty())
            names.push_back(plugin.name);
        else
            names.push_back(std::format("{} ({})", plugin.name, plugin.version));
    }
    return names;
}

// Modular Quirks / ASI tab
static bool QuirksTabVisible(State& state) { return !state.detectedQuirks.empty() || !ListedAsiPlugins(state).empty(); }
static const char* QuirksTabLabel(State& state)
{
    const bool quirks = !state.detectedQuirks.empty();
    const bool asi = !ListedAsiPlugins(state).empty();
    if (quirks && asi)
        return "Quirks and ASI";
    return asi ? "ASI" : "Quirks";
}

void MenuCommon::RenderQuirksSettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;

    const auto asiPlugins = ListedAsiPlugins(state);

    // QUIRKS -----------------------------
    if (ScopedCard::Shows("active_quirks") && state.detectedQuirks.size() > 0)
    {
        ScopedCard card { "Active Quirks" };

        for (const auto& quirk : state.detectedQuirks)
        {
            ImGui::TextWrapped("%s", quirk.c_str());
        }
    }

    // ASI PLUGINS -----------------------------
    if (ScopedCard::Shows("loaded_asi_plugins") && asiPlugins.size() > 0)
    {
        ScopedCard card { "Loaded ASI Plugins" };
        for (const auto& name : asiPlugins)
        {
            ImGui::TextWrapped("%s", name.c_str());
        }
    }
}

void MenuCommon::RenderAdvancedSettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& currentFeature = ctx.currentFeature;

    const bool upscalerActive = currentFeature != nullptr && !currentFeature->IsFrozen();
    const bool nonDlssActive =
        upscalerActive && currentBackend != Upscaler::DLSS && currentBackend != Upscaler::DLSS_on12;

    // SPOOFING/HOOKING -----------------------------
    if (ScopedCard::Shows("spoofing") && nonDlssActive)
    {
        ScopedCard card { "Spoofing" };

        if (ImGui::BeginTable("hooking", 2, ImGuiTableFlags_SizingStretchSame))
        {
            ImGui::TableNextColumn();
            ConfigCheckbox("DXGI Spoofing", config->DxgiSpoofing,
                           "Enable Nvidia GPU spoofing for DXGI adapter\n"
                           "Detailed modifications available in the INI",
                           true);

            ImGui::TableNextColumn();
            ConfigCheckbox("Ntdll Hooks", config->UseNtdllHooks,
                           "Only hook ntdll.dll methods\n"
                           "Disable for switching back to kernel hooks",
                           true);

            if (state.api == Vulkan)
            {
                ImGui::TableNextColumn();
                ConfigCheckbox("VLK Spoofing", config->VulkanSpoofing,
                               "Enable Nvidia GPU spoofing for Vulkan\n"
                               "Detailed modifications available in the INI",
                               true);

                ImGui::TableNextColumn();
                ConfigCheckbox("VLK Extension Spoofing", config->VulkanExtensionSpoofing,
                               "Enable Nvidia Extension spoofing for Vulkan\n"
                               "Detailed modifications available in the INI",
                               true);
            }

            ImGui::TableNextColumn();
            ConfigCheckbox("Disable Overlays", config->DisableOverlays,
                           "Disable supported overlays (autoenabled with OptiFG)\n"
                           "Including Steam Input (controller issues)",
                           true);

            ImGui::EndTable();
        }
    }

    // PLUGINS/MISC -----------------------------
    if (ScopedCard::Shows("plugins"))
    {
        ScopedCard card { "Startup" };

        if (ImGui::BeginTable("plugins", 2, ImGuiTableFlags_SizingStretchSame))
        {
            ImGui::TableNextColumn();
            ConfigCheckbox("Load ASI plugins", config->LoadAsiPlugins,
                           "Let OptiScaler load *.asi files from plugins folder", true);

            ImGui::TableNextColumn();
            ConfigCheckbox("Disable Splash message", config->DisableSplash,
                           "Disables Startup Splash message (bottom left corner)", true);

            ImGui::TableNextColumn();
            ConfigCheckbox("Check for Update", config->CheckForUpdate,
                           "Enable checking Github for latest version\n"
                           "Only works on stable/final releases",
                           true);

            ImGui::EndTable();
        }
    }

    // SHADERS, LIMITS AND DRS -----------------------------
    if (ScopedCard::Shows("shaders_limits"))
    {
        ScopedCard card { "Shaders" };

        if (ImGui::BeginTable("limits", 2, ImGuiTableFlags_SizingStretchSame))
        {
            ImGui::TableNextColumn();
            if (ConfigCheckbox("Use Precompiled Shaders", config->UsePrecompiledShaders))
            {
                state.newBackend = SameBackend(currentBackend);
                MARK_ALL_BACKENDS_CHANGED();
            }

            // DRS
            ImGui::TableNextColumn();
            ConfigCheckbox("DRS Override Minimum", config->DrsMinOverrideEnabled,
                           "Dynamic Resolution Scaling\nFix for games ignoring official DRS limits");

            ImGui::TableNextColumn();
            if (upscalerActive)
                ConfigCheckbox("Enable Extended Limits", config->ExtendedLimits,
                               "Extended sliders limit for quality presets\n\n"
                               "Using this option changes resolution detection logic\n"
                               "and might cause issues and crashes!");

            ImGui::TableNextColumn();
            ConfigCheckbox("DRS Override Maximum", config->DrsMaxOverrideEnabled,
                           "Dynamic Resolution Scaling\nFix for games ignoring official DRS limits");

            ImGui::EndTable();
        }
    }

    if (!nonDlssActive)
        return;

    // BARRIERS -----------------------------
    if (ScopedCard::Shows("barriers"))
    {
        ScopedCard card { "Resource Barriers" };

        if (ImGui::BeginTable("barriers", 2, ImGuiTableFlags_SizingStretchSame))
        {
            ImGui::TableNextColumn();
            AddResourceBarrier("Color", &config->ColorResourceBarrier);

            ImGui::TableNextColumn();
            AddResourceBarrier("Depth", &config->DepthResourceBarrier);

            ImGui::TableNextColumn();
            AddResourceBarrier("Motion", &config->MVResourceBarrier);

            ImGui::TableNextColumn();
            AddResourceBarrier("Exposure", &config->ExposureResourceBarrier);

            ImGui::TableNextColumn();
            AddResourceBarrier("Mask", &config->MaskResourceBarrier);

            ImGui::TableNextColumn();
            AddResourceBarrier("Output", &config->OutputResourceBarrier);

            ImGui::EndTable();
        }
    }

    // HOTFIXES -----------------------------
    if (ScopedCard::Shows("root_signatures") && state.api == DX12)
    {
        ScopedCard card { "Root Signatures" };

        if (ImGui::BeginTable("rootSignatures", 2, ImGuiTableFlags_SizingStretchSame))
        {
            ImGui::TableNextColumn();
            ConfigCheckbox("Restore Compute Root Signature", config->RestoreComputeSignature);

            ImGui::TableNextColumn();
            ConfigCheckbox("Restore Graphic Root Signature", config->RestoreGraphicSignature);

            ImGui::EndTable();
        }
    }
}

void MenuCommon::RenderLoggingSettings(RenderMenuContext& ctx)
{
    auto config = ctx.config;

    // LOGGING -----------------------------
    SectionTitle("Logging");

    if (config->LogToConsole.value_or_default() || config->LogToFile.value_or_default() ||
        config->LogToNGX.value_or_default())
        spdlog::default_logger()->set_level((spdlog::level::level_enum) config->LogLevel.value_or_default());
    else
        spdlog::default_logger()->set_level(spdlog::level::off);

    if (bool toFile = config->LogToFile.value_or_default(); ImGui::Checkbox("To File", &toFile))
    {
        config->LogToFile = toFile;
        PrepareLogger();
    }

    ImGui::SameLine(0.0f, 6.0f);
    if (bool toConsole = config->LogToConsole.value_or_default(); ImGui::Checkbox("To Console", &toConsole))
    {
        config->LogToConsole = toConsole;
        PrepareLogger();
    }

    ImGui::SameLine(0.0f, 6.0f);
    if (auto SingleFile = config->LogSingleFile.value_or_default(); ImGui::Checkbox("Single File", &SingleFile))
    {
        config->LogSingleFile = SingleFile;
        PrepareLogger();
    }

    const char* logLevels[] = { "Trace", "Debug", "Information", "Warning", "Error" };
    const char* selectedLevel = logLevels[std::clamp(config->LogLevel.value_or_default(), 0, 4)];

    if (ImGui::BeginCombo("Log Level", selectedLevel))
    {
        for (int n = 0; n < 5; n++)
        {
            if (ImGui::Selectable(logLevels[n], (config->LogLevel.value_or_default() == n)))
            {
                config->LogLevel = n;
                spdlog::default_logger()->set_level((spdlog::level::level_enum) config->LogLevel.value_or_default());
            }
        }

        ImGui::EndCombo();
    }
}


void MenuCommon::RenderThemeSettings(RenderMenuContext& ctx)
{
    auto config = ctx.config;

    // THEME -----------------------------
    ImGui::Spacing();
    if (auto ch = ScopedCollapsingHeader("Menu Theme and Color"); ch.IsHeaderOpen())
    {
        ScopedIndent indent {};
        ImGui::Spacing();

        bool lightTheme = config->LightTheme.value_or_default();

        static constexpr std::pair<const char*, ImVec4> presets[] = {
            { "Blue", { 0.00f, 0.40f, 0.77f, 1.0f } },   { "Teal", { 0.00f, 1.00f, 0.91f, 1.0f } },
            { "Gray", { 0.54f, 0.54f, 0.54f, 1.0f } },   { "Yellow", { 1.00f, 0.89f, 0.00f, 1.0f } },
            { "Green", { 0.25f, 1.00f, 0.00f, 1.0f } },  { "Red", { 1.00f, 0.00f, 0.00f, 1.0f } },
            { "Orange", { 1.00f, 0.52f, 0.00f, 1.0f } }, { "Purple", { 0.576f, 0.00f, 1.00f, 1.0f } },
        };

        // Row of clickable swatches, same presets for the accent and the background
        auto presetSwatches = [&](const char* id, auto& r, auto& g, auto& b)
        {
            const float size = ImGui::GetFrameHeight();

            ImGui::PushID(id);
            for (const auto& [name, color] : presets)
            {
                if (name != presets[0].first)
                    ImGui::SameLine(0.0f, 4.0f);

                if (ImGui::ColorButton(name, toneMapColor(color), ImGuiColorEditFlags_NoTooltip, ImVec2(size, size)))
                {
                    r = color.x;
                    g = color.y;
                    b = color.z;
                    ApplyThemeStyle();
                }

                ShowTooltip(name);
            }
            ImGui::PopID();
        };

        if (ImGui::Checkbox("Light Theme", &lightTheme))
        {
            config->LightTheme = lightTheme;
            ApplyThemeStyle();
        }

        // MenuAnchor values in the combo's order: floating, left, right, top, bottom.
        static constexpr int dockSides[] = { 0, 1, 2, 5, 6 };
        const char* docks[] = { "Floating", "Docked left", "Docked right", "Docked top", "Docked bottom" };
        const int side = MenuDockSide(config->MenuAnchor.value_or_default());
        int dock = int(std::find(std::begin(dockSides), std::end(dockSides), side) - std::begin(dockSides));
        ImGui::PushItemWidth(160.0f * ctx.menuResScale);
        if (ImGui::Combo("Menu docking", &dock, docks, IM_ARRAYSIZE(docks)))
        {
            config->MenuAnchor = dockSides[dock];
            if (dock == 0)
                lastPosition = { -1000.0f, -1000.0f }; // back to the centre
        }
        ImGui::PopItemWidth();
        ShowTooltip("Docks the menu to a side of the screen, as ReShade docks its overlay.\n"
                    "Drag its title bar out to float it; drag it onto an edge of the screen\n"
                    "to dock it there again. Saved with Save Settings.");

        SectionTitle("Accent Colour");

        presetSwatches("accent", config->MenuAccentColorR, config->MenuAccentColorG, config->MenuAccentColorB);

        float accentColor[3] = { config->MenuAccentColorR.value_or_default(),
                                 config->MenuAccentColorG.value_or_default(),
                                 config->MenuAccentColorB.value_or_default() };

        if (ImGui::ColorEdit3("Custom Accent Color", accentColor))
        {
            config->MenuAccentColorR = accentColor[0];
            config->MenuAccentColorG = accentColor[1];
            config->MenuAccentColorB = accentColor[2];
            ApplyThemeStyle();
        }

        ImGui::Spacing();

        if (ImGui::Button("Reset Accent Color"))
        {
            config->MenuAccentColorR.reset();
            config->MenuAccentColorG.reset();
            config->MenuAccentColorB.reset();
            ApplyThemeStyle();
        }

        ImGui::Spacing();

        SectionTitle("Background Colour");

        presetSwatches("bg", config->MenuBGColorR, config->MenuBGColorG, config->MenuBGColorB);

        float bgColor[3] = { config->MenuBGColorR.value_or_default(), config->MenuBGColorG.value_or_default(),
                             config->MenuBGColorB.value_or_default() };

        if (ImGui::ColorEdit3("Custom BG Colour", bgColor))
        {
            config->MenuBGColorR = bgColor[0];
            config->MenuBGColorG = bgColor[1];
            config->MenuBGColorB = bgColor[2];
            ApplyThemeStyle();
        }

        ImGui::Spacing();

        auto alpha = config->MenuBGColorA.value_or_default();
        if (ImGui::SliderFloat("Background Alpha", &alpha, 0.0f, 1.0f))
        {
            config->MenuBGColorA = alpha;
            ApplyThemeStyle();
        }

        auto rounding = config->MenuRounding.value_or_default();
        if (ImGui::SliderFloat("Corner Rounding", &rounding, 0.0f, 16.0f, rounding < 0.5f ? "Square" : "%.0f px"))
        {
            config->MenuRounding = rounding;
            lastMenuScale = 0.0f; // Rescales the style with this rounding
        }

        if (_bgBlurTexture != ImTextureID_Invalid)
        {
            ConfigCheckbox("Background Blur", config->MenuBlur,
                           "Blur the game behind the menu\nOnly visible when Background Alpha is below 1");

            ImGui::BeginDisabled(!config->MenuBlur.value_or_default());

            auto blurStrength = config->MenuBlurStrength.value_or_default();
            if (ImGui::SliderFloat("Blur Strength", &blurStrength, 0.0f, 4.0f, "%.2f"))
                config->MenuBlurStrength = blurStrength;

            ImGui::EndDisabled();
        }

        ImGui::Spacing();

        if (ImGui::Button("Reset BG Colour"))
        {
            config->MenuBGColorR.reset();
            config->MenuBGColorG.reset();
            config->MenuBGColorB.reset();
            config->MenuBGColorA.reset();
            ApplyThemeStyle();
        }

        ImGui::Spacing();
    }
}

void MenuCommon::RenderFpsOverlaySettings(RenderMenuContext& ctx)
{
    auto config = ctx.config;

    // FPS OVERLAY -----------------------------
    SectionTitle("FPS Overlay");
    {
        ScopedID sectionId { "FPS Overlay" };

        bool fpsEnabled = config->ShowFps.value_or_default();
        if (ImGui::Checkbox("FPS Overlay Enabled", &fpsEnabled))
            config->ShowFps = fpsEnabled;

        ImGui::SameLine(0.0f, 6.0f);

        bool fpsHorizontal = config->FpsOverlayHorizontal.value_or_default();
        if (ImGui::Checkbox("Horizontal", &fpsHorizontal))
            config->FpsOverlayHorizontal = fpsHorizontal;

        ImGui::TextUnformatted("Hardware");
        ImGui::SameLine(0.0f, 6.0f);
        ConfigCheckbox("GPU", config->FpsOverlayGpu,
                       Util::IsWine()
                           ? "GPU load, clocks, temperatures (edge, hotspot, memory), power, fan and VRAM\n"
                             "Read from the Linux kernel's amdgpu driver, not shown on other GPUs"
                           : "GPU load, clocks, temperatures (edge, hotspot, memory), power, fan and VRAM\n"
                             "Read from the AMD driver, not shown on other GPUs");
        ImGui::SameLine(0.0f, 6.0f);
        ConfigCheckbox("CPU", config->FpsOverlayCpu, "Total CPU load and clock");
        ImGui::SameLine(0.0f, 6.0f);
        ConfigCheckbox("RAM", config->FpsOverlayRam, "System memory in use and the game's own");

        const char* fpsPosition[] = { "Top Left",   "Top Right",     "Bottom Left", "Bottom Right",
                                      "Top Center", "Bottom Center", "Custom" };
        const char* selectedPosition = fpsPosition[config->FpsOverlayPosition.value_or_default()];

        if (ImGui::BeginCombo("Overlay Position", selectedPosition))
        {
            for (int n = 0; n < std::size(fpsPosition); n++)
            {
                if (ImGui::Selectable(fpsPosition[n], (config->FpsOverlayPosition.value_or_default() == n)))
                    config->FpsOverlayPosition = (FpsOverlayPos) n;
            }

            ImGui::EndCombo();
        }

        if (config->FpsOverlayPosition.value_or_default() == FpsOverlayPos_Custom)
        {
            float posX = config->FpsOverlayPosX.value_or_default();
            if (ImGui::SliderFloat("Horizontal Position", &posX, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp))
                config->FpsOverlayPosX = posX;

            float posY = config->FpsOverlayPosY.value_or_default();
            if (ImGui::SliderFloat("Vertical Position", &posY, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp))
                config->FpsOverlayPosY = posY;
        }

        const char* fpsType[] = {
            "Just FPS", "Simple", "Detailed", "Detailed + Graph", "Full", "Full + Graph", "Low latency timings",
            "Custom"
        };
        static_assert(std::size(fpsType) == FpsOverlay_COUNT);
        const auto currentType = config->FpsOverlayType.value_or_default();

        if (ImGui::BeginCombo("Overlay Type", fpsType[currentType]))
        {
            for (int n = 0; n < std::size(fpsType); n++)
            {
                if (ImGui::Selectable(fpsType[n], currentType == n))
                {
                    // Custom starts from the preset's rows the first time
                    if (n == FpsOverlay_Custom && currentType != FpsOverlay_Custom &&
                        !config->FpsOverlayRows.has_value())
                    {
                        SetOverlayRows(OverlayRows(currentType));
                        config->FpsOverlayFpsRowType = OverlayFpsRow(currentType);
                    }

                    config->FpsOverlayType = (FpsOverlay) n;
                }
            }

            ImGui::EndCombo();
        }
        ShowTooltip("Presets of the rows, Custom shows the ones chosen in Rows.\n"
                    "The Overlay Cycle key switches between them.");

        // 0 is the menu's scale, then 0.5 to 3.0 in 0.1 steps
        int currentIndex = config->FpsScale.has_value()
                               ? std::clamp((int) std::lround(config->FpsScale.value() * 10.0f) - 4, 1, 26)
                               : 0;
        auto scaleText = currentIndex == 0 ? StrFmt("Same as menu (%.1f)", ctx.menuResScale)
                                           : StrFmt("%.1f", 0.4f + currentIndex / 10.0f);

        if (ImGui::SliderInt("Scale", &currentIndex, 0, 26, scaleText.c_str(), ImGuiSliderFlags_ClampOnInput))
        {
            if (currentIndex == 0)
                config->FpsScale.reset();
            else
                config->FpsScale = 0.4f + currentIndex / 10.0f;
        }
        ShowTooltip("Size of the FPS overlay, independent from the menu scale unless set to Same as menu");

        auto optionCheckbox = [&](const char* label, CustomOptional<bool>& setting, const char* tip)
        {
            bool value = setting.value_or_default();
            if (ImGui::Checkbox(label, &value))
                setting = value;

            ShowTooltip(tip);
        };

        auto statusText = [](const std::string& text)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("%s", text.c_str());
            ImGui::PopStyleColor();
        };

        // Which rows are shown and their order, from top to bottom (left to right when horizontal)
        if (ImGui::TreeNode("Rows"))
        {
            const bool custom = currentType == FpsOverlay_Custom;
            auto rows = OverlayRows(currentType);
            bool rowsChanged = false;

            if (!custom)
            {
                statusText(StrFmt("The rows of %s, set Overlay Type to Custom to change them.",
                                  MenuLocale::Text(fpsType[currentType])));
            }

            ImGui::BeginDisabled(!custom);

            if (ImGui::BeginTable("overlayRows", 2, ImGuiTableFlags_SizingFixedFit))
            {
                ImGui::TableSetupColumn("Order");
                ImGui::TableSetupColumn("Row", ImGuiTableColumnFlags_WidthStretch);

                // Drawn as they were at the frame's start, a click changes one row
                const auto shownRows = rows;

                for (size_t i = 0; i < shownRows.size(); i++)
                {
                    const int row = shownRows[i].row;
                    ScopedID rowId { EnumToCode((OverlayRow) row).c_str() };

                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();

                    ImGui::BeginDisabled(i == 0);
                    if (ImGui::ArrowButton("##Up", ImGuiDir_Up))
                    {
                        std::swap(rows[i], rows[i - 1]);
                        rowsChanged = true;
                    }
                    ImGui::EndDisabled();

                    ImGui::SameLine(0.0f, 2.0f);

                    ImGui::BeginDisabled(i + 1 == shownRows.size());
                    if (ImGui::ArrowButton("##Down", ImGuiDir_Down))
                    {
                        std::swap(rows[i], rows[i + 1]);
                        rowsChanged = true;
                    }
                    ImGui::EndDisabled();

                    ImGui::TableNextColumn();

                    // A click here means no row moved this frame
                    bool rowOn = shownRows[i].shown;
                    if (ImGui::Checkbox(overlayRowNames[row], &rowOn))
                    {
                        rows[i].shown = rowOn;
                        rowsChanged = true;
                    }

                    ShowTooltip(overlayRowTips[row]);
                }

                ImGui::EndTable();
            }

            if (rowsChanged)
                SetOverlayRows(rows);

            const char* fpsRowTypes[] = { "Just FPS", "With Frame Time", "With Average FPS" };
            static_assert(std::size(fpsRowTypes) == FpsOverlayFpsRow_COUNT);

            int fpsRowType = OverlayFpsRow(currentType);
            if (ImGui::Combo("FPS Row", &fpsRowType, fpsRowTypes, IM_ARRAYSIZE(fpsRowTypes)))
                config->FpsOverlayFpsRowType = (FpsOverlayFpsRow) fpsRowType;

            ShowTooltip("Just the number, or with the API, frame time or average FPS, frame generation and upscaler");

            ImGui::EndDisabled();

            optionCheckbox("Hide API", config->FpsOverlayHideApi, "Hide API in front of the FPS row");
            ImGui::SameLine(0.0f, 6.0f);
            optionCheckbox("Hide Upscaler", config->FpsOverlayHideUpscaler,
                           "Hide upscaler info at the end of the FPS row");

            ImGui::BeginDisabled(custom);
            optionCheckbox("Upscale Ratio in Presets", config->FpsOverlayShowRatio,
                           "The Upscale Ratio row in the presets from Simple on, Custom has it in its rows");
            ImGui::EndDisabled();

            ImGui::SameLine(0.0f, 6.0f);

            optionCheckbox("Hide Averages", config->FpsOverlayHideAverages,
                           "Only the current values, without the averages of FPS, frame time and upscaler time");

            ImGui::Spacing();

            // -1 is the default spacing
            float rowSpacing = config->FpsOverlayRowSpacing.value_or(-1.0f);
            if (ImGui::SliderFloat("Row Spacing", &rowSpacing, -1.0f, 32.0f,
                                   config->FpsOverlayRowSpacing.has_value() ? "%.0f px" : "Default",
                                   ImGuiSliderFlags_AlwaysClamp))
            {
                if (rowSpacing < -0.5f)
                    config->FpsOverlayRowSpacing.reset();
                else
                    config->FpsOverlayRowSpacing = std::round(std::max(rowSpacing, 0.0f));
            }

            if (ImGui::Button(custom ? "Reset Rows & Spacing" : "Reset Spacing"))
            {
                if (custom)
                {
                    config->FpsOverlayRows.reset();
                    config->FpsOverlayFpsRowType.reset();
                    config->FpsOverlayHideApi.reset();
                    config->FpsOverlayHideUpscaler.reset();
                }

                config->FpsOverlayRowSpacing.reset();
            }

            if (custom)
                ShowTooltip("Custom's rows back to the ones of Full + Graph");

            ImGui::TreePop();
        }

        if (ImGui::TreeNode("Appearance"))
        {
            auto scaleSlider = [&](const char* label, CustomOptional<float>& setting)
            {
                float value = setting.value_or_default();
                if (ImGui::SliderFloat(label, &value, 0.5f, 2.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp))
                    setting = value;
            };

            // Ready made looks, as the text of a settings code: what a preset doesn't list goes back to the default
            SectionTitle("Presets");

            struct OverlayPreset
            {
                const char* name;
                const char* tip;
                const char* settings;
            };

            static const OverlayPreset presets[] = {
                { "Default", "OptiScaler's overlay: every row with the graphs, grey labels with a shadow", "" },
                { "Classic", "OptiScaler's earlier overlay: just the FPS in white, no shadow",
                  "LabelColor=0xFFFFFF;Shadow=0;Rounding=2" },
                { "Afterburner", "As MSI Afterburner: Unispace Bold, orange labels, outlined, no background",
                  "OverlaysUseTheme=false;Type=3;CompactLabels=true;Font=unispace bd.ttf;Alpha=0;Rounding=0;"
                  "LabelColor=0xFF9C00;ValueColor=0xFFFFFF;GraphColor=0xFF9C00;Shadow=2;ShadowStrength=0.5;"
                  "ShadowColor=0x000000;UpdateInterval=500" },
                { "Strip", "A strip at the top center: Bahnschrift, FPS and upscaler time in orange on a dark panel",
                  "Pos=4;Type=7;Horizontal=true;Rows=fps,-upscale,-frametime,-frametimegraph,upscaler,"
                  "-upscalergraph,-lowlatency;FpsRow=2;UpdateInterval=250;Alpha=0.35;Font=bahnschrift.ttf;"
                  "LetterSpacing=0.5;LabelScale=0.85;ValueScale=1.1;LabelColor=0xFFFFFF;ValueColor=0xFF9A00;"
                  "GraphColor=0x00E5FF;BGColor=0x0A0F14;Rounding=10;HideAverages=true" },
                { "Lemon zest",
                  "A winning submission from user Voodoo: a top center strip in Unispace Bold, lime values",
                  "Pos=4;Type=7;Horizontal=true;Rows=upscale,-frametime,-frametimegraph,fps,upscaler,"
                  "-upscalergraph,-lowlatency;FpsRow=1;Alpha=0.12;Font=unispace bd.ttf;ValueColor=0xC9DF21;"
                  "ShadowStrength=0.59;ShadowColor=0x866767;Rounding=7;HideAverages=true" },
            };

            const float presetCount = static_cast<float>(std::size(presets));
            const float buttonWidth =
                (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x * (presetCount - 1.0f)) /
                presetCount;

            for (size_t i = 0; i < std::size(presets); i++)
            {
                if (i > 0)
                    ImGui::SameLine();

                if (ImGui::Button(presets[i].name, ImVec2(buttonWidth, 0.0f)))
                    config->ApplyOverlaySettings(presets[i].settings);

                ShowTooltip(presets[i].tip);
            }

            SectionTitle("Layout");

            optionCheckbox("Compact Labels", config->FpsOverlayCompactLabels,
                           "Shorter labels for a narrower overlay: UPS, FT, UT");

            float fpsAlpha = config->FpsOverlayAlpha.value_or_default();
            if (ImGui::SliderFloat("Background Alpha", &fpsAlpha, 0.0f, 1.0f, "%.2f"))
                config->FpsOverlayAlpha = fpsAlpha;

            float graphHeight = config->FpsOverlayGraphHeight.value_or_default();
            if (ImGui::SliderFloat("Graph Height", &graphHeight, 0.5f, 3.0f, "%.1fx", ImGuiSliderFlags_AlwaysClamp))
                config->FpsOverlayGraphHeight = graphHeight;

            float rounding = config->FpsOverlayRounding.value_or_default();
            if (ImGui::SliderFloat("Corner Rounding", &rounding, 0.0f, 16.0f, rounding < 0.5f ? "Square" : "%.0f px",
                                   ImGuiSliderFlags_AlwaysClamp))
            {
                config->FpsOverlayRounding = std::round(rounding);
            }

            SectionTitle("Text");

            // Checked once, not every frame: fonts this Windows doesn't have aren't offered
            static const std::vector<bool> overlayFontExists = []()
            {
                std::vector<bool> exists;
                exists.reserve(IM_ARRAYSIZE(overlayFonts));
                for (const auto& [name, file] : overlayFonts)
                    exists.push_back(std::filesystem::exists(OverlayFontPath(file)));
                return exists;
            }();

            auto fontName = config->FpsOverlayFont.value_or("");
            std::string selectedFont = fontName.empty() ? "Menu font" : fontName;

            for (const auto& [name, file] : overlayFonts)
            {
                if (_stricmp(file, fontName.c_str()) == 0)
                    selectedFont = name;
            }

            if (ImGui::BeginCombo("Font", selectedFont.c_str()))
            {
                if (ImGui::Selectable("Menu font", fontName.empty()))
                    config->FpsOverlayFont.reset();

                for (size_t i = 0; i < IM_ARRAYSIZE(overlayFonts); ++i)
                {
                    if (!overlayFontExists[i])
                        continue;

                    const auto& [name, file] = overlayFonts[i];
                    if (ImGui::Selectable(name, _stricmp(file, fontName.c_str()) == 0))
                        config->FpsOverlayFont = std::string(file);
                }

                ImGui::EndCombo();
            }
            ShowTooltip(Util::IsWine() ? "Choose one of Proton's fonts or enter any custom .ttf/.otf file below"
                                       : "Choose a Windows system font or enter any custom .ttf/.otf file below");

            char customFontBuf[260] {};
            std::snprintf(customFontBuf, sizeof(customFontBuf), "%s", fontName.c_str());
            if (ImGui::InputText("Custom Font File", customFontBuf, sizeof(customFontBuf),
                                 ImGuiInputTextFlags_EnterReturnsTrue))
            {
                std::string entered(customFontBuf);
                if (entered.empty())
                    config->FpsOverlayFont.reset();
                else
                    config->FpsOverlayFont = entered;
            }
            ShowTooltip(Util::IsWine() ? "A file in the prefix's C:\\Windows\\Fonts or a full path, Enter applies it\n"
                                         "Linux folders are on drive Z:, as in Z:\\usr\\share\\fonts"
                                       : "A file in C:\\Windows\\Fonts or a full path, Enter applies it");

            // 7, below the range, is the menu's font size
            float fontSizeValue = config->FpsOverlayFontSize.value_or(7.0f);
            if (ImGui::SliderFloat("Font Size", &fontSizeValue, 7.0f, 48.0f,
                                   config->FpsOverlayFontSize.has_value() ? "%.0f px" : "Menu font size",
                                   ImGuiSliderFlags_AlwaysClamp))
            {
                if (fontSizeValue < 8.0f)
                    config->FpsOverlayFontSize.reset();
                else
                    config->FpsOverlayFontSize = std::round(fontSizeValue);
            }
            ShowTooltip("Before the overlay's scale, the far left is the menu's font size");

            float letterSpacing = config->FpsOverlayLetterSpacing.value_or_default();
            if (ImGui::SliderFloat("Letter Spacing", &letterSpacing, -2.0f, 8.0f, "%.1f px",
                                   ImGuiSliderFlags_AlwaysClamp))
            {
                config->FpsOverlayLetterSpacing = letterSpacing;
            }
            ShowTooltip("Extra horizontal tracking in pixels between characters");

            scaleSlider("Label Size", config->FpsOverlayLabelScale);
            ShowTooltip("Names like FPS: and Avg:");

            scaleSlider("Value Size", config->FpsOverlayValueScale);
            ShowTooltip("The numbers");

            float updateInterval = config->FpsOverlayUpdateInterval.value_or_default();
            if (ImGui::SliderFloat("Update Interval", &updateInterval, 0.0f, 1000.0f,
                                   updateInterval < 1.0f ? "Every frame" : "%.0f ms", ImGuiSliderFlags_AlwaysClamp))
            {
                config->FpsOverlayUpdateInterval = std::round(updateInterval / 10.0f) * 10.0f;
            }
            ShowTooltip("How often FPS and times change, averaged in between. Higher is easier to read.");

            const char* shadowTypes[] = { "Off", "Shadow", "Outline" };
            int shadowType = config->FpsOverlayShadowType.value_or_default();
            if (ImGui::Combo("Text Shadow", &shadowType, shadowTypes, IM_ARRAYSIZE(shadowTypes)))
                config->FpsOverlayShadowType = (FpsOverlayShadow) shadowType;

            ImGui::BeginDisabled(shadowType == FpsOverlayShadow_Off);
            float shadowStrength = config->FpsOverlayShadowStrength.value_or_default();
            if (ImGui::SliderFloat("Shadow Strength", &shadowStrength, 0.0f, 1.0f, "%.2f",
                                   ImGuiSliderFlags_AlwaysClamp))
            {
                config->FpsOverlayShadowStrength = shadowStrength;
            }
            ShowTooltip("Thickness and darkness of the shadow, thickness of the outline");
            ImGui::EndDisabled();

            SectionTitle("Colors");

            // Side by side, an item that doesn't fit goes to the next line
            const float rowRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
            bool firstColorItem = true;

            auto colorRowItem = [&](const char* label)
            {
                const auto& style = ImGui::GetStyle();
                const float gap = style.ItemSpacing.x * 2.0f;
                const float width = ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + ImGui::CalcTextSize(label).x;

                if (!firstColorItem && ImGui::GetItemRectMax().x + gap + width <= rowRight)
                    ImGui::SameLine(0.0f, gap);

                firstColorItem = false;
            };

            auto colorEdit = [&](const char* label, CustomOptional<uint32_t>& setting)
            {
                colorRowItem(label);

                auto color = RgbToColor(setting.value_or_default());
                float rgb[3] = { color.x, color.y, color.z };

                if (ImGui::ColorEdit3(label, rgb, ImGuiColorEditFlags_NoInputs))
                    setting = ColorToRgb(rgb);
            };

            bool useTheme = config->OverlaysUseTheme.value_or_default();
            if (ImGui::Checkbox("Use Theme", &useTheme))
                config->OverlaysUseTheme = useTheme;

            ShowTooltip("The menu theme's colors for the labels, values, graph and background");

            ImGui::BeginDisabled(useTheme);
            colorEdit("Labels", config->FpsOverlayLabelColor);
            colorEdit("Values", config->FpsOverlayValueColor);
            colorEdit("Graph", config->FpsOverlayGraphColor);
            colorEdit("Background", config->FpsOverlayBGColor);
            ImGui::EndDisabled();

            ImGui::BeginDisabled(shadowType == FpsOverlayShadow_Off);
            colorEdit("Shadow", config->FpsOverlayShadowColor);
            ImGui::EndDisabled();

            ImGui::Spacing();

            if (ImGui::Button("Reset Appearance"))
            {
                config->FpsOverlayCompactLabels.reset();
                config->FpsOverlayFont.reset();
                config->FpsOverlayFontSize.reset();
                config->FpsOverlayLetterSpacing.reset();
                config->FpsOverlayUpdateInterval.reset();
                config->FpsOverlayLabelColor.reset();
                config->FpsOverlayValueColor.reset();
                config->FpsOverlayLabelScale.reset();
                config->FpsOverlayValueScale.reset();
                config->FpsOverlayGraphColor.reset();
                config->FpsOverlayBGColor.reset();
                config->FpsOverlayShadowType.reset();
                config->FpsOverlayShadowStrength.reset();
                config->FpsOverlayShadowColor.reset();
                config->FpsOverlayGraphHeight.reset();
                config->FpsOverlayRounding.reset();
                config->FpsOverlayAlpha.reset();
            }

            ImGui::TreePop();
        }

        // The overlay's settings as a code, kept outside the ini across updates and shared with others
        if (ImGui::TreeNode("Share Settings"))
        {
            static std::string settingsCodeStatus;

            if (ImGui::Button("Copy Code"))
            {
                ImGui::SetClipboardText(config->ExportOverlaySettings().c_str());
                settingsCodeStatus = "Copied to the clipboard";
            }

            ShowTooltip("Copies your overlay settings as a code to keep or share");

            ImGui::SameLine();

            if (ImGui::Button("Paste Code"))
            {
                const char* clipboard = ImGui::GetClipboardText();

                if (clipboard != nullptr && config->ImportOverlaySettings(clipboard))
                    settingsCodeStatus = "Applied, Save Settings to keep it";
                else
                    settingsCodeStatus = "No FPS overlay code in the clipboard";
            }

            ShowTooltip("Applies a copied code. Settings it doesn't list go back to their defaults.");

            if (!settingsCodeStatus.empty())
                statusText(settingsCodeStatus);

            ImGui::TreePop();
        }
    }
}

void MenuCommon::RenderUpscalerInputsSettings(RenderMenuContext& ctx)
{
    auto config = ctx.config;

    // UPSCALER INPUTS -----------------------------
    SectionTitle("Upscaler Inputs");
    {
        ScopedID sectionId { "Upscaler Inputs" };

        // Values when the menu was first drawn, enabling and pattern matching apply on next launch
        static const bool startFsr2 = config->EnableFsr2Inputs.value_or_default();
        static const bool startFsr3 = config->EnableFsr3Inputs.value_or_default();
        static const bool startFfx = config->EnableFfxInputs.value_or_default();
        static const bool startFsr2Pattern = config->Fsr2Pattern.value_or_default();
        static const bool startFsr3Pattern = config->Fsr3Pattern.value_or_default();

        if (ImGui::BeginTable("upscalerInputs", 4, ImGuiTableFlags_SizingStretchSame))
        {
            ImGui::TableSetupColumn("Input", ImGuiTableColumnFlags_WidthStretch, 0.7f);
            ImGui::TableSetupColumn("Enable", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("Use", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("Pattern", ImGuiTableColumnFlags_WidthStretch, 1.0f);

            ImGui::TableNextRow();
            for (int i = 0; i < 4; i++)
            {
                ImGui::TableSetColumnIndex(i);
                ImGui::TextDisabled("%s", ImGui::TableGetColumnName(i));

                if (i == 1)
                    ShowTooltip("Hook the inputs of this API, needed before they can be used");
                else if (i == 2)
                    ShowTooltip("Take the upscaler inputs from this API");
                else if (i == 3)
                    ShowTooltip("Find the inputs by pattern matching");
            }

            auto row = [&](const char* name, auto& enable, auto& use, auto pattern)
            {
                ScopedID rowId { name };

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(name);

                ImGui::TableNextColumn();
                ConfigCheckbox("##enable", enable, "Hook the inputs of this API", true);

                ImGui::BeginDisabled(!enable.value_or_default());

                ImGui::TableNextColumn();
                ConfigCheckbox("##use", use, "Take the upscaler inputs from this API");

                ImGui::TableNextColumn();
                if constexpr (!std::is_null_pointer_v<decltype(pattern)>)
                    ConfigCheckbox("##pattern", *pattern, "Find the inputs by pattern matching", true);

                ImGui::EndDisabled();
            };

            row("FSR2", config->EnableFsr2Inputs, config->UseFsr2Inputs, &config->Fsr2Pattern);
            row("FSR3", config->EnableFsr3Inputs, config->UseFsr3Inputs, &config->Fsr3Pattern);
            row("FFX", config->EnableFfxInputs, config->UseFfxInputs, nullptr);

            ImGui::EndTable();
        }

        const bool restartNeeded = startFsr2 != config->EnableFsr2Inputs.value_or_default() ||
                                   startFsr3 != config->EnableFsr3Inputs.value_or_default() ||
                                   startFfx != config->EnableFfxInputs.value_or_default() ||
                                   startFsr2Pattern != config->Fsr2Pattern.value_or_default() ||
                                   startFsr3Pattern != config->Fsr3Pattern.value_or_default();

        if (restartNeeded)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, StatusWarn());
            ImGui::TextWrapped("Save Settings and restart the game for Enable and Pattern changes to apply");
            ImGui::PopStyleColor();
        }
    }
}

void MenuCommon::RenderVsyncSettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& currentFeature = ctx.currentFeature;
    auto& menuResScale = ctx.menuResScale;

    // DX11 & DX12 -----------------------------
    if (state.swapchainApi != Vulkan && state.swapchainApi != DX9)
    {
        // V-SYNC -----------------------------
        SectionTitle("V-Sync Settings");
        {
            ScopedID sectionId { "V-Sync Settings" };

            auto OverrideVsync = config->OverrideVsync.value_or_default();
            {
                if (ImGui::Checkbox("Override Vsync", &OverrideVsync))
                {
                    config->OverrideVsync = OverrideVsync;
                    LOG_DEBUG("Enabled OverrideVsync: {}", OverrideVsync);
                }
                ShowTooltip("Force override the game's V-Sync settings.\n\n"
                            "Useful for example when XeFG is locked to V-sync\n"
                            "frame cap despite toggling Vsync off (e.g. Nioh 3)\n\n"
                            "After changing, please Save Settings and restart.");
            }

            auto forceVsyncOn = config->ForceVsync.has_value() && config->ForceVsync.value();
            auto forceVsyncOff = config->ForceVsync.has_value() && !config->ForceVsync.value();
            bool vsyncChanged = false;

            if (ImGui::Checkbox("V-Sync On", &forceVsyncOn))
            {
                if (forceVsyncOn)
                {
                    config->ForceVsync = true;
                    vsyncChanged = true;
                }
                else
                {
                    config->ForceVsync.reset();
                    vsyncChanged = true;
                }
            }
            ImGui::SameLine(0.0f, 16.0f);

            if (ImGui::Checkbox("V-Sync Off", &forceVsyncOff))
            {
                if (forceVsyncOff)
                {
                    config->ForceVsync = false;
                    vsyncChanged = true;
                }
                else
                {
                    config->ForceVsync.reset();
                    vsyncChanged = true;
                }
            }
            ImGui::SameLine(0.0f, 16.0f);

            ImGui::BeginDisabled(!forceVsyncOn);

            ImGui::PushItemWidth(50.0f * menuResScale);

            auto vsyncBuf = StrFmt("%d", config->VsyncInterval.value_or_default());
            if (ImGui::BeginCombo("Sync Int.", vsyncBuf.c_str()))
            {
                if (ImGui::Selectable("0", config->VsyncInterval.value_or_default() == 0))
                {
                    config->VsyncInterval = 0;
                    vsyncChanged = true;
                }

                if (ImGui::Selectable("1", config->VsyncInterval.value_or_default() == 1))
                {
                    config->VsyncInterval = 1;
                    vsyncChanged = true;
                }

                if (ImGui::Selectable("2", config->VsyncInterval.value_or_default() == 2))
                {
                    config->VsyncInterval = 2;
                    vsyncChanged = true;
                }

                if (ImGui::Selectable("3", config->VsyncInterval.value_or_default() == 3))
                {
                    config->VsyncInterval = 3;
                    vsyncChanged = true;
                }

                ImGui::EndCombo();
            }
            ImGui::PopItemWidth();

            ShowTooltip("Controls the DXGI Present sync interval (the swap interval on\n"
                        "OpenGL), which determines how the swap chain waits for vertical\n"
                        "refresh.\n\n"
                        "0  = Present immediately, no VSync wait.\n"
                        "1  = Sync to every refresh, normal VSync.\n"
                        "2+ = Present every N refreshes, reducing effective frame rate.\n\n"
                        "Higher values can reduce tearing but may increase latency and cap FPS.\n"
                        "For most games, use 0 for lowest latency or 1 for normal VSync.");

            ImGui::EndDisabled();
            ImGui::SameLine(0.0f, 16.0f);

            if (ImGui::Button("Reset##10"))
            {
                config->ForceVsync.reset();
                vsyncChanged = true;
            }

            ShowTooltip("Force V-Sync On/Off & Sync Interval options");

            if (vsyncChanged && state.activeFgOutput == FGOutput::XeFG && state.currentFG != nullptr)
            {
                // To prevent XeLL issues
                LOG_DEBUG("V-Sync change detected, forcing XeFG reset");
                state.WAR_xefgRequestFGToggle = true;
            }
        }
    }
    else
    {
        SectionTitle("V-Sync Settings");
        {
            ScopedID sectionId { "V-Sync Settings" };

            const auto& forced = config->VulkanPresentMode;
            const char* preview = forced.has_value() ? VulkanHooks::PresentModeName(forced.value()) : "Game's";
            bool changed = false;

            if (ImGui::BeginCombo("Present Mode", preview))
            {
                if (ImGui::Selectable("Game's", !forced.has_value()))
                {
                    config->VulkanPresentMode.reset();
                    changed = true;
                }

                for (uint32_t i = 0; i < std::size(VulkanHooks::PresentModes); i++)
                {
                    const auto& entry = VulkanHooks::PresentModes[i];

                    if ((state.vkPresentModeMask & (1u << i)) == 0)
                        continue;

                    if (ImGui::Selectable(entry.name, forced.has_value() && forced.value() == entry.mode))
                    {
                        config->VulkanPresentMode = (int) entry.mode;
                        changed = true;
                    }
                }

                ImGui::EndCombo();
            }

            ShowTooltip("Overrides the game's Vulkan present mode, the game recreates its swapchain to apply it.\n\n"
                        "Immediate: no V-Sync, tears.\n"
                        "Mailbox: no tearing, newest frame replaces the queued one.\n"
                        "FIFO: V-Sync.\n"
                        "FIFO Relaxed: V-Sync, tears when below the refresh rate.\n"
                        "FIFO Latest Ready: V-Sync, shows the newest ready frame at each refresh.\n\n"
                        "Mailbox and FIFO Latest Ready can drop generated frames above the refresh rate.\n"
                        "Only modes the display supports are listed.");

            if (state.vkGamePresentMode >= 0)
                ImGui::Text("Game's present mode: %s", VulkanHooks::PresentModeName(state.vkGamePresentMode));

            if (changed)
                state.vkPresentModeChanged = true;
        }
    }
}

void MenuCommon::RenderApiAndTextureSettings(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& currentFeature = ctx.currentFeature;
    auto& menuResScale = ctx.menuResScale;

    // DX11 & DX12 -----------------------------
    if (state.swapchainApi != Vulkan && state.swapchainApi != DX9)
    {
        // MIPMAP BIAS & Anisotropy -----------------------------
        if (ScopedCard::Shows("mipmap"))
        {
            ScopedCard card { "Mipmap Bias" };
            ScopedID sectionId { "Mipmap Bias" };
            if (config->MipmapBiasOverride.has_value() && _mipBias == 0.0f)
                _mipBias = config->MipmapBiasOverride.value();

            ImGui::SliderFloat("Mipmap Bias##2", &_mipBias, -15.0f, 15.0f, "%.6f");
            ShowTooltip("Can help with blurry textures in broken games\n"
                        "Negative values will make textures sharper\n"
                        "Positive values will make textures more blurry\n\n"
                        "Has a small performance impact");

            ImGui::BeginDisabled(!config->MipmapBiasOverride.has_value());
            {
                ImGui::BeginDisabled(config->MipmapBiasScaleOverride.has_value() &&
                                     config->MipmapBiasScaleOverride.value());
                {
                    bool mbFixed = config->MipmapBiasFixedOverride.value_or_default();
                    if (ImGui::Checkbox("MB Fixed Override", &mbFixed))
                    {
                        config->MipmapBiasScaleOverride.reset();
                        config->MipmapBiasFixedOverride = mbFixed;
                    }

                    ShowTooltip("Apply same override value to all textures");
                }
                ImGui::EndDisabled();

                ImGui::SameLine(0.0f, 6.0f);

                ImGui::BeginDisabled(config->MipmapBiasFixedOverride.has_value() &&
                                     config->MipmapBiasFixedOverride.value());
                {
                    bool mbScale = config->MipmapBiasScaleOverride.value_or_default();
                    if (ImGui::Checkbox("MB Scale Override", &mbScale))
                    {
                        config->MipmapBiasFixedOverride.reset();
                        config->MipmapBiasScaleOverride = mbScale;
                    }

                    ShowTooltip("Apply override value as scale multiplier\n"
                                "When using scale mode, please use positive\n"
                                "override values to increase sharpness!");
                }
                ImGui::EndDisabled();

                bool mbAll = config->MipmapBiasOverrideAll.value_or_default();
                if (ImGui::Checkbox("MB Override All Textures", &mbAll))
                    config->MipmapBiasOverrideAll = mbAll;

                ShowTooltip("Override all textures mipmap values\n"
                            "Normally OptiScaler only overrides\n"
                            "below zero mipmap values!");
            }
            ImGui::EndDisabled();

            ImGui::BeginDisabled(config->MipmapBiasOverride.has_value() &&
                                 config->MipmapBiasOverride.value() == _mipBias);
            {
                if (ImGui::Button("Set"))
                {
                    config->MipmapBiasOverride = _mipBias;
                    state.lastMipBias = 100.0f;
                    state.lastMipBiasMax = -100.0f;
                }
            }
            ImGui::EndDisabled();

            ImGui::SameLine(0.0f, 6.0f);

            ImGui::BeginDisabled(!config->MipmapBiasOverride.has_value());
            {
                if (ImGui::Button("Reset"))
                {
                    config->MipmapBiasOverride.reset();
                    _mipBias = 0.0f;
                    state.lastMipBias = 100.0f;
                    state.lastMipBiasMax = -100.0f;
                }
            }
            ImGui::EndDisabled();

            if (currentFeature != nullptr && !currentFeature->IsFrozen())
            {
                ImGui::SameLine(0.0f, 6.0f);

                if (ImGui::Button("Calculate Mipmap Bias"))
                    _showMipmapCalcWindow = true;
            }

            if (config->MipmapBiasOverride.has_value())
            {
                if (config->MipmapBiasFixedOverride.value_or_default())
                {
                    ImGui::Text("Current : %.3f / %.3f, Target: %.3f", state.lastMipBias, state.lastMipBiasMax,
                                config->MipmapBiasOverride.value());
                }
                else if (config->MipmapBiasScaleOverride.value_or_default())
                {
                    ImGui::Text("Current : %.3f / %.3f, Target: Base * %.3f", state.lastMipBias, state.lastMipBiasMax,
                                config->MipmapBiasOverride.value());
                }
                else
                {
                    ImGui::Text("Current : %.3f / %.3f, Target: Base + %.3f", state.lastMipBias, state.lastMipBiasMax,
                                config->MipmapBiasOverride.value());
                }
            }
            else
            {
                ImGui::Text("Current : %.3f / %.3f", state.lastMipBias, state.lastMipBiasMax);
            }

            ImGui::Text("Will be applied after RESOLUTION/PRESET change !!!");
        }

        if (ScopedCard::Shows("anisotropy"))
        {
            ScopedCard card { "Anisotropic Filtering" };
            ScopedID sectionId { "Anisotropic Filtering" };
            ImGui::PushItemWidth(65.0f * menuResScale);

            auto selectedAF =
                config->AnisotropyOverride.has_value() ? std::to_string(config->AnisotropyOverride.value()) : "Auto";
            if (ImGui::BeginCombo("Force Anisotropic Filtering", selectedAF.c_str()))
            {
                if (ImGui::Selectable("Auto", !config->AnisotropyOverride.has_value()))
                    config->AnisotropyOverride.reset();

                if (ImGui::Selectable("1", config->AnisotropyOverride.value_or(0) == 1))
                    config->AnisotropyOverride = 1;

                if (ImGui::Selectable("2", config->AnisotropyOverride.value_or(0) == 2))
                    config->AnisotropyOverride = 2;

                if (ImGui::Selectable("4", config->AnisotropyOverride.value_or(0) == 4))
                    config->AnisotropyOverride = 4;

                if (ImGui::Selectable("8", config->AnisotropyOverride.value_or(0) == 8))
                    config->AnisotropyOverride = 8;

                if (ImGui::Selectable("16", config->AnisotropyOverride.value_or(0) == 16))
                    config->AnisotropyOverride = 16;

                ImGui::EndCombo();
            }

            ImGui::PopItemWidth();

            bool afComp = config->AnisotropyModifyComp.value_or_default();
            if (ImGui::Checkbox("Modify Compare", &afComp))
                config->AnisotropyModifyComp = afComp;

            ShowTooltip("Update comparison filters");

            ImGui::SameLine(0.0f, 6.0f);

            bool afMinMax = config->AnisotropyModifyMinMax.value_or_default();
            if (ImGui::Checkbox("Modify Min/Max", &afMinMax))
                config->AnisotropyModifyMinMax = afMinMax;

            ShowTooltip("Update min/max filters");

            bool afSkipPoint = config->AnisotropySkipPointFilter.value_or_default();
            if (ImGui::Checkbox("Skip Point Filters", &afSkipPoint))
                config->AnisotropySkipPointFilter = afSkipPoint;

            ShowTooltip("Skip updating of point filters");

            ImGui::Text("Will might be applied after RESOLUTION/PRESET change !!!");
        }
    }
}

void MenuCommon::RenderKeybindSettings(RenderMenuContext& ctx)
{
    auto config = ctx.config;

    SectionTitle("Keybinds");
    {
        ScopedID sectionId { "Keybinds" };

        ImGui::Text("Hold Ctrl, Shift, Alt or Tab with a key for a combination");
        ImGui::Text("Escape to cancel, Backspace to unbind");
        ImGui::Spacing();

        static auto menu = Keybind("Menu", 10);
        static auto fpsOverlay = Keybind("FPS Overlay", 11);
        static auto fpsOverlayCycle = Keybind("FPS Overlay Cycle", 12);
        static auto fgEnable = Keybind("Frame Generation", 13);
        static auto dlssNrToggle = Keybind("Neural Rendering", 14);
        static auto screenshot = Keybind("Screenshot", 15);

        menu.Render(config->ShortcutKey);
        fpsOverlay.Render(config->FpsShortcutKey);
        fpsOverlayCycle.Render(config->FpsCycleShortcutKey);
        fgEnable.Render(config->FGShortcutKey);
        dlssNrToggle.Render(config->DlssNrToggleKey);
        screenshot.Render(config->ScreenshotKey);

        bool nrNotice = config->NrToggleNotice.value_or_default();
        if (ImGui::Checkbox("Show a notice when the Neural Rendering key turns NR on or off", &nrNotice))
            config->NrToggleNotice = nrNotice;

        bool withMenu = config->ScreenshotWithMenu.value_or_default();
        if (ImGui::Checkbox("Also save a copy with the menu or the FPS overlay when shown", &withMenu))
            config->ScreenshotWithMenu = withMenu;
        ShowHelpMarker("The same frame twice: without OptiScaler's overlays, and as shown with them on it,\n"
                       "named \"... (menu).png\", or \"... (overlay).png\" when only the FPS overlay is on.");

        // Where the screenshot key saves, without OptiScaler's overlays.
        const auto folder = Screenshot::Folder();
        ImGui::TextDisabled("Screenshots: %s", wstring_to_string(folder.wstring()).c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Open"))
        {
            std::error_code error;
            std::filesystem::create_directories(folder, error);
            if (Util::IsWine()) // the desktop's file manager (xdg-open) instead of Wine's own explorer
                ShellExecuteW(nullptr, L"open", L"winebrowser.exe", (L"\"" + folder.wstring() + L"\"").c_str(), nullptr,
                              SW_SHOWNORMAL);
            else
                ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(Screenshot::Picking());
        if (ImGui::SmallButton("Change folder..."))
            Screenshot::PickFolder();
        ImGui::EndDisabled();
        if (config->ScreenshotPath.has_value() && !config->ScreenshotPath.value().empty())
        {
            ImGui::SameLine();
            if (ImGui::SmallButton("Default"))
                config->ScreenshotPath.reset();
            ImGui::SetItemTooltip("Back to %s", wstring_to_string(Screenshot::DefaultFolder().wstring()).c_str());
        }
    }
}

static float LanguageComboWidth() { return ImGui::GetFontSize() * 9.0f; }

static void RenderLanguageCombo(Config* config, bool showLabel)
{
    // A name stays in English until the font for its script is in, the atlas would draw "?" otherwise.
    const auto drawable = [](const MenuLocale::LanguageInfo& language)
    {
        ImFont* font = ImGui::GetFont();
        for (const char* at = language.native; *at != 0;)
        {
            unsigned int c = 0;
            at += ImTextCharFromUtf8(&c, at, nullptr);
            if (!font->IsGlyphInFont((ImWchar) c))
                return language.english;
        }
        return language.native;
    };

    const std::string setting = config->MenuLanguage.value_or("auto");
    const auto choose = [&](const char* value)
    {
        config->MenuLanguage = std::string(value);
        MenuLocale::Request(value);
    };

    ImGui::SetNextItemWidth(LanguageComboWidth());

    std::string preview = "Auto";
    for (int i = 0; i < MenuLocale::LanguageCount(); i++)
    {
        if (setting == MenuLocale::Language(i).code)
            preview = drawable(MenuLocale::Language(i));
    }

    if (ImGui::BeginCombo(showLabel ? "Language###language" : "###language", preview.c_str()))
    {
        if (ImGui::Selectable("Auto##language", setting == "auto"))
            choose("auto");

        for (int i = 0; i < MenuLocale::LanguageCount(); i++)
        {
            const MenuLocale::LanguageInfo& language = MenuLocale::Language(i);
            const std::string id = std::string(drawable(language)) + "##" + language.code;
            if (ImGui::Selectable(id.c_str(), setting == language.code))
                choose(language.code);
        }

        ImGui::EndCombo();
    }
}

static const char* ApiName(API api)
{
    if (api == DX11)
        return "D3D11";

    if (api == DX12)
        return "D3D12";

    if (api == Vulkan)
        return "Vulkan";

    return "Unknown";
}

// Set by the DLSS inputs, before an upscaler is created the swapchain shows it
static API GameApi(const State& state)
{
    if (state.api != NotSelected)
        return state.api;

    if (state.swapchainInteropApi == SwapchainInteropApi::Dx11wDx12)
        return DX11;

    return state.swapchainApi;
}

// Filled dot for on / found, hollow dot for off / missing. Goes into the next table cell
static void StatusFlag(const char* label, bool on, bool warnWhenOn = false)
{
    ImGui::TableNextColumn();

    const float lineHeight = ImGui::GetTextLineHeight();
    const float radius = lineHeight * 0.28f;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImVec2 center(pos.x + lineHeight * 0.5f, pos.y + lineHeight * 0.5f);
    auto drawList = ImGui::GetWindowDrawList();

    if (on)
        drawList->AddCircleFilled(center, radius, ImGui::GetColorU32(warnWhenOn ? StatusWarn() : StatusOk()));
    else
        drawList->AddCircle(center, radius, ImGui::GetColorU32(ImGuiCol_TextDisabled), 0, 1.5f);

    ImGui::Dummy(ImVec2(lineHeight, lineHeight));
    ImGui::SameLine(0.0f, 0.0f);

    if (on)
        ImGui::TextUnformatted(label);
    else
        ImGui::TextDisabled("%s", label);
}

// Which libraries and GPU features were found. Used by the Status tab and when no upscaler is available
void MenuCommon::RenderDetectedInfo(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto& primaryGpu = *ctx.primaryGpu;

    if (!ScopedCard::Shows("status_detected"))
        return;

    ScopedCard card { "Detected" };

    if (ImGui::BeginTable("statusDetected", 4, ImGuiTableFlags_SizingStretchProp))
    {
        StatusFlag("nvngx.dll", state.nvngxExists);
        StatusFlag("nvngx_dlss", state.NVNGX_DLSS_Path.has_value());
        StatusFlag("nvngx_dlssd", state.NVNGX_DLSSD_Path.has_value());
        StatusFlag("nvngx replacement", state.nvngxReplacement.has_value());
        StatusFlag("libxess", state.libxessExists || XeSSProxy::Module() != nullptr);
        StatusFlag("FSR hooks", state.fsrHooks);
        StatusFlag("FFX 3.1", FfxApiProxy::Dx12Module() != nullptr);
        StatusFlag("FFX SR", FfxApiProxy::Dx12Module_SR() != nullptr);
        StatusFlag("FFX FG", FfxApiProxy::Dx12Module_FG() != nullptr);
        StatusFlag("FFX Vk", FfxApiProxy::VkModule() != nullptr);
        StatusFlag("FFX Vk SR", FfxApiProxy::VkModule_SR() != nullptr);
        StatusFlag("FFX Vk FG", FfxApiProxy::VkModule_FG() != nullptr);
        StatusFlag("OptiPatcher", state.isOptiPatcherSucceed);
        StatusFlag("Linux", state.isRunningOnLinux);
        StatusFlag("DLSS capable GPU", primaryGpu.dlssCapable);
        StatusFlag("FSR4 capable GPU", primaryGpu.fsr4Support != FSR4Support::None, IsFsr4Int8(primaryGpu.fsr4Support));

        ImGui::EndTable();
    }
}

// Same dense look as the Status tab
void MenuCommon::RenderDetectedCard(RenderMenuContext& ctx)
{
    const auto& style = ImGui::GetStyle();

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(style.ItemSpacing.x, style.ItemSpacing.y * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(style.CellPadding.x, 1.0f * ctx.menuResScale));

    RenderDetectedInfo(ctx);

    ImGui::PopStyleVar(2);
}

static const char* NvngxFgName(const State& state)
{
    switch (state.activeFgNvngx)
    {
    case FGNvngxReplacement::None:
        return "Off";
    case FGNvngxReplacement::Nukems:
        return "Nukems";
    case FGNvngxReplacement::Arturs:
        return "Enabler";
    case FGNvngxReplacement::FFX:
        return "FFX";
    case FGNvngxReplacement::OpenFG:
        return "OpenFG";
    case FGNvngxReplacement::Custom:
        return state.activeFgNvngxCustom.c_str();
    default:
        return "Combo";
    }
}

void MenuCommon::RenderStatusInfo(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& currentFeature = ctx.currentFeature;
    auto& menuResScale = ctx.menuResScale;
    auto& primaryGpu = *ctx.primaryGpu;

    const bool active = currentFeature != nullptr && !currentFeature->IsFrozen();

    // Dense on purpose, the whole page is meant to fit in a single screenshot
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                        ImVec2(ImGui::GetStyle().ItemSpacing.x, ImGui::GetStyle().ItemSpacing.y * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(ImGui::GetStyle().CellPadding.x, 1.0f * menuResScale));

    // Label and value, two pairs per row
    auto pair = [&](const char* label, const std::string& value, bool dim = false)
    {
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", label);

        ImGui::TableNextColumn();
        if (dim)
            ImGui::TextDisabled("%s", value.c_str());
        else
            ImGui::TextUnformatted(value.c_str());
    };

    auto flag = [](const char* label, bool on, bool warnWhenOn = false) { StatusFlag(label, on, warnWhenOn); };

    auto setupPairs = []()
    {
        ImGui::TableSetupColumn("##l1", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("##v1", ImGuiTableColumnFlags_WidthStretch, 1.1f);
        ImGui::TableSetupColumn("##l2", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("##v2", ImGuiTableColumnFlags_WidthStretch, 1.1f);
    };

    // SYSTEM -----------------------------
    if (ScopedCard::Shows("status_system"))
    {
        ScopedCard card { "System" };

        // Long values get the whole row
        if (ImGui::BeginTable("statusSystem", 2, ImGuiTableFlags_SizingFixedFit))
        {
            ImGui::TableSetupColumn("##label");
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

            auto row = [&](const char* label, const std::string& value)
            {
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", label);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(value.c_str());
            };

            row("GPU", primaryGpu.name);
            row("Game", state.gameExe + (state.gameName.empty() ? "" : " (" + state.gameName + ")"));

            if (state.detectedQuirks.size() > 0)
            {
                std::string quirks;
                for (const auto& quirk : state.detectedQuirks)
                    quirks += quirks.empty() ? quirk : ", " + quirk;

                ImGui::TableNextColumn();
                ImGui::TextDisabled("Quirks");
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", quirks.c_str());
            }

            const auto asiPlugins = ListedAsiPlugins(state);
            if (asiPlugins.size() > 0)
            {
                std::string asi;
                for (const auto& name : asiPlugins)
                    asi += asi.empty() ? name : ", " + name;
                ImGui::TableNextColumn();
                ImGui::TextDisabled("ASI");
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", asi.c_str());
            }

            ImGui::EndTable();
        }

        std::string ratioOverride = "Off";
        if (config->UpscaleRatioOverrideEnabled.value_or_default())
            ratioOverride = StrFmt("All %.2f", config->UpscaleRatioOverrideValue.value_or_default());
        else if (config->QualityRatioOverrideEnabled.value_or_default())
            ratioOverride = "Per preset";

        if (ImGui::BeginTable("statusRuntime", 4, ImGuiTableFlags_SizingStretchProp))
        {
            setupPairs();

            pair("API", StrFmt("%s%s", ApiName(GameApi(state)),
                               IdentifyGpu::gameUsesDxvk()          ? " (DXVK)"
                               : IdentifyGpu::gameUsesVkd3dProton() ? " (VKD3D)"
                                                                    : ""));
            pair("Swapchain", ApiName(state.swapchainApi));
            pair("Input", ApiUpscalerInputName(state.currentInputApiName));

            if (active)
            {
                pair("Upscaler", NameWithVersion(currentFeature) +
                                     ((currentFeature->IsWithDx12() && state.api != DX12) ? " w/Dx12" : ""));
                pair("Render", StrFmt("%dx%d", currentFeature->RenderWidth(), currentFeature->RenderHeight()));
                pair("Output", StrFmt("%dx%d (%.2fx)", currentFeature->TargetWidth(), currentFeature->TargetHeight(),
                                      (float) currentFeature->TargetWidth() / (float) currentFeature->RenderWidth()));
                pair("Display", StrFmt("%dx%d (%.2fx)", currentFeature->DisplayWidth(), currentFeature->DisplayHeight(),
                                       (float) currentFeature->DisplayWidth() / (float) currentFeature->RenderWidth()));
                pair("Frames", std::to_string(currentFeature->FrameCount()));
            }
            else
            {
                pair("Upscaler", "None", true);
                pair("Render", "-", true);
                pair("Output", "-", true);
                pair("Display", "-", true);
                pair("Frames", "-", true);
            }

            auto fgInput = state.activeFgInput;
            if (fgInput != FGInput::NoFG)
                pair("FG Input", EnumToCode(fgInput));
            else
                pair("FG Input", "Off", true);

            auto fgOutput = state.activeFgOutput;
            if (fgOutput != FGOutput::NoFG)
                pair("FG Output", EnumToCode(fgOutput));
            else
                pair("FG Output", "Off", true);

            pair("FG Nvngx", NvngxFgName(state), state.activeFgNvngx == FGNvngxReplacement::None);
            pair("Ratio override", ratioOverride, ratioOverride == "Off");
            pair("Mipmap bias",
                 config->MipmapBiasOverride.has_value() ? StrFmt("%.3f", config->MipmapBiasOverride.value()) : "Off",
                 !config->MipmapBiasOverride.has_value());
            pair("Anisotropy",
                 config->AnisotropyOverride.has_value() ? std::to_string(config->AnisotropyOverride.value()) : "Auto",
                 !config->AnisotropyOverride.has_value());

            ImGui::EndTable();
        }
    }

    // DETECTED -----------------------------
    RenderDetectedInfo(ctx);

    // HOOKS AND CONFIG -----------------------------
    if (ScopedCard::Shows("status_hooks"))
    {
        ScopedCard card { "Hooks" };

        if (ImGui::BeginTable("statusConfig", 4, ImGuiTableFlags_SizingStretchSame))
        {
            flag("DXGI spoofing", config->DxgiSpoofing.value_or_default());
            flag("VLK spoofing", config->VulkanSpoofing.value_or_default());
            flag("VLK ext. spoofing", config->VulkanExtensionSpoofing.value_or_default());
            flag("Ntdll hooks", config->UseNtdllHooks.value_or_default());
            flag("Disable overlays", config->DisableOverlays.value_or_default(), true);
            flag("ASI plugins", config->LoadAsiPlugins.value_or_default());
            flag("Precomp. shaders", config->UsePrecompiledShaders.value_or_default());
            flag("Extended limits", config->ExtendedLimits.value_or_default(), true);
            flag("DRS min override", config->DrsMinOverrideEnabled.value_or_default());
            flag("DRS max override", config->DrsMaxOverrideEnabled.value_or_default());
            flag("Compute root sig.", config->RestoreComputeSignature.value_or_default());
            flag("Graphic root sig.", config->RestoreGraphicSignature.value_or_default());

            ImGui::EndTable();
        }

        // Only shown when something was overridden
        std::string barriers;
        auto addBarrier = [&](const char* name, bool set)
        {
            if (!set)
                return;

            barriers += (barriers.empty() ? "" : ", ") + std::string(MenuLocale::Text(name));
        };
        addBarrier("Color", config->ColorResourceBarrier.has_value());
        addBarrier("Depth", config->DepthResourceBarrier.has_value());
        addBarrier("Motion", config->MVResourceBarrier.has_value());
        addBarrier("Exposure", config->ExposureResourceBarrier.has_value());
        addBarrier("Mask", config->MaskResourceBarrier.has_value());
        addBarrier("Output", config->OutputResourceBarrier.has_value());

        if (!barriers.empty())
        {
            ImGui::TextDisabled("Barriers overridden");
            ImGui::SameLine();
            ImGui::TextUnformatted(barriers.c_str());
        }
    }

    // INIT FLAGS -----------------------------
    if (ScopedCard::Shows("status_init") && active)
    {
        ScopedCard card { "Init Flags" };

        if (ImGui::BeginTable("statusInit", 4, ImGuiTableFlags_SizingStretchSame))
        {
            flag("Auto exposure", currentFeature->AutoExposure());
            flag("Depth inverted", currentFeature->DepthInverted());
            flag("HDR", currentFeature->IsHdr());
            flag("Display res. MV", !currentFeature->LowResMV());
            flag("Jitter cancel.", currentFeature->JitteredMV());
            flag("Dynamic res.", currentFeature->DynamicResolution());
            flag("Output scaling", config->OutputScalingEnabled.value_or_default());
            flag("Sharp. override", config->OverrideSharpness.value_or_default());
            flag("V-Sync override", config->OverrideVsync.value_or_default());

            ImGui::EndTable();
        }
    }

    ImGui::PopStyleVar(2);
}

static bool IsUpscalerActive(IFeature* feature) { return feature != nullptr && !feature->IsFrozen(); }

static float FooterPlotHeight() { return ImGui::GetFrameHeight() * 1.0f; }

// Everything RenderMainMenuFooter draws, every item is followed by the item spacing
static float FooterHeight()
{
    const auto& style = ImGui::GetStyle();

    return 1.0f + style.ItemSpacing.y * 5.0f + ImGui::GetTextLineHeight() + FooterPlotHeight() +
           ImGui::GetFrameHeight();
}

void MenuCommon::RenderKeybind(const char* name, int id, CustomOptional<int>& key)
{
    static std::unordered_map<int, Keybind> binds;
    binds.try_emplace(id, name, id).first->second.Render(key);
}

// One pill per component the game can reach OptiScaler through: a green dot when it is there, a grey
// one when it is not. The same facts the no-upscaler message spells out, kept in view all the time.
void MenuCommon::RenderMainMenuStatusPills(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    const bool xessThere = state.libxessExists || XeSSProxy::Module() != nullptr;

    struct Pill
    {
        const char* label;
        bool on;
    };

    const Pill dlssPills[] { { "nvngx_dlss", state.NVNGX_DLSS_Path.has_value() },
                             { "nvngx_dlssd", state.NVNGX_DLSSD_Path.has_value() },
                             { "nvngx_dlssg", state.NVNGX_DLSSG_Path.has_value() } };
    const Pill nvngxPills[] { { "nvngx.dll", state.nvngxExists },
                              { "nvngx replacement", state.nvngxReplacement.has_value() } };
    const Pill otherPills[] { { "libxess", xessThere },
                              { "FSR hooks", state.fsrHooks },
                              { "FSR 3.1", FfxApiProxy::Dx12Module() != nullptr },
                              { "FSR 3.1 SR", FfxApiProxy::Dx12Module_SR() != nullptr },
                              { "FSR 3.1 FG", FfxApiProxy::Dx12Module_FG() != nullptr } };

    const float height = ImGui::GetFrameHeight();
    const float pad = ImGui::GetStyle().FramePadding.x;
    const float dot = height * 0.2f;
    const ImU32 onDot = ImGui::GetColorU32(toneMapColor(ImVec4(0.30f, 0.85f, 0.45f, 1.0f)));
    const ImU32 offDot = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    bool first = true;

    auto draw = [&](const Pill& pill)
    {
        if (!first)
            ImGui::SameLine(0.0f, pad);
        first = false;

        const ImVec2 text = ImGui::CalcTextSize(pill.label);
        const float width = pad + dot * 2.0f + pad * 0.75f + text.x + pad;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const ImVec2 end { at.x + width, at.y + height };
        auto* list = ImGui::GetWindowDrawList();

        list->AddRectFilled(at, end, ImGui::GetColorU32(ImGuiCol_FrameBg), height * 0.5f);
        list->AddRect(at, end, ImGui::GetColorU32(ImGuiCol_Border), height * 0.5f);
        list->AddCircleFilled({ at.x + pad + dot, at.y + height * 0.5f }, dot, pill.on ? onDot : offDot);
        list->AddText({ at.x + pad + dot * 2.0f + pad * 0.75f, at.y + (height - text.y) * 0.5f },
                      ImGui::GetColorU32(pill.on ? ImGuiCol_Text : ImGuiCol_TextDisabled), MenuLocale::Text(pill.label));
        ImGui::Dummy({ width, height });
    };

    // A DLSS-capable GPU loads NVIDIA's own DLSS and RR files; anything else goes through nvngx.dll.
    if (ctx.primaryGpu != nullptr && ctx.primaryGpu->dlssCapable)
        for (const auto& pill : dlssPills)
            draw(pill);
    else
        for (const auto& pill : nvngxPills)
            draw(pill);

    for (const auto& pill : otherPills)
        draw(pill);

    ImGui::Spacing();
}

// The settings, one tab per area. Each section keeps its own function and header, so a tab is only
// a list of calls; the window auto-fits to the widest of the pill row and the open tab.
// The sections, short on the side bar and named in full on hover and as the page's heading.
static constexpr const char* kTabShort[] = { "NR", "UP", "FG", "IMG", "UI", "ADV" };
static constexpr const char* kTabName[] = { "Neural", "Upscaling", "Frame Gen", "Image", "Interface", "Advanced" };
static int selectedTab = 0;
// The side bar's order, positions to sections, as MenuSectionOrder last gave it (tabOrderFrom).
static std::array<int, std::size(kTabShort)> tabOrder {};
static std::optional<std::string> tabOrderFrom;

// MenuSectionOrder into tabOrder: the short names it gives, in its order, then the sections it leaves out.
static void ReadTabOrder(const std::string& saved)
{
    std::vector<int> order;
    size_t start = 0;
    while (start <= saved.size())
    {
        const size_t comma = std::min(saved.find(',', start), saved.size());
        const std::string name = saved.substr(start, comma - start);
        for (int i = 0; i < static_cast<int>(std::size(kTabShort)); ++i)
            if (_stricmp(name.c_str(), kTabShort[i]) == 0 && std::find(order.begin(), order.end(), i) == order.end())
                order.push_back(i);
        start = comma + 1;
    }
    for (int i = 0; i < static_cast<int>(std::size(kTabShort)); ++i)
        if (std::find(order.begin(), order.end(), i) == order.end())
            order.push_back(i);
    std::copy(order.begin(), order.end(), tabOrder.begin());
}

static std::string TabOrderString()
{
    std::string text;
    for (const int i : tabOrder)
        text += (text.empty() ? "" : ",") + std::string(kTabShort[i]);
    return text;
}

// Width of the side bar: its widest label in a button, at the menu's scale.
static float MainMenuSideBarWidth()
{
    const auto& style = ImGui::GetStyle();
    float widest = 0.0f;
    for (const char* label : kTabShort)
        widest = std::max(widest, ImGui::CalcTextSize(label).x);
    return widest + style.FramePadding.x * 4.0f + style.WindowPadding.x * 2.0f;
}

// The side bar's animation: each section's drawn offset from the top, eased toward its slot, and the section being
// dragged with where on it the mouse took it. A drag swallows the click its release makes.
static std::array<float, std::size(kTabShort)> tabY {};
static bool tabYReady = false;
static int draggedTab = -1;
static float dragGrab = 0.0f;
static bool dragSwallowClick = false;

void MenuCommon::RenderMainMenuSideBar(RenderMenuContext& ctx)
{
    auto config = ctx.config;
    const auto& style = ImGui::GetStyle();
    const float height = ImGui::GetFrameHeight() * 1.6f;
    const float step = height + style.ItemSpacing.y;
    const int count = static_cast<int>(std::size(kTabShort));
    if (const auto saved = config->MenuSectionOrder.value_or_default(); saved != tabOrderFrom)
    {
        ReadTabOrder(saved);
        tabOrderFrom = saved;
        tabYReady = false;
    }
    if (!tabYReady)
    {
        for (int pos = 0; pos < count; ++pos)
            tabY[tabOrder[pos]] = pos * step;
        tabYReady = true;
    }

    // In the bar's own coordinates, as SetCursorPosY takes them.
    const float top = ImGui::GetCursorPosY();
    const float mouseY = ImGui::GetIO().MousePos.y - ImGui::GetWindowPos().y + ImGui::GetScrollY();
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) && !ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        dragSwallowClick = false;
    if (draggedTab >= 0 && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
        draggedTab = -1;
    if (draggedTab >= 0)
    {
        // The dragged button sits under the mouse; once its middle passes another slot, it takes that slot and the
        // buttons between move over. Save Settings keeps the order.
        const float y = std::clamp(mouseY - dragGrab - top, 0.0f, (count - 1) * step);
        tabY[draggedTab] = y;
        const int slot = std::clamp(static_cast<int>(y / step + 0.5f), 0, count - 1);
        const int from = static_cast<int>(std::find(tabOrder.begin(), tabOrder.end(), draggedTab) - tabOrder.begin());
        if (slot != from)
        {
            if (slot < from)
                std::rotate(tabOrder.begin() + slot, tabOrder.begin() + from, tabOrder.begin() + from + 1);
            else
                std::rotate(tabOrder.begin() + from, tabOrder.begin() + from + 1, tabOrder.begin() + slot + 1);
            config->MenuSectionOrder = TabOrderString();
            tabOrderFrom = config->MenuSectionOrder.value_or_default();
        }
    }
    const float ease = 1.0f - std::exp(-ImGui::GetIO().DeltaTime * 18.0f);
    for (int pos = 0; pos < count; ++pos)
        if (const int i = tabOrder[pos]; i != draggedTab)
            tabY[i] += (pos * step - tabY[i]) * ease;

    auto button = [&](int i)
    {
        ImGui::SetCursorPosY(top + tabY[i]);
        const bool selected = i == selectedTab;
        ImGui::PushStyleColor(ImGuiCol_Button, style.Colors[selected ? ImGuiCol_TabSelected : ImGuiCol_Tab]);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, style.Colors[ImGuiCol_TabHovered]);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, style.Colors[ImGuiCol_TabSelected]);
        const bool pressed = ImGui::Button(kTabShort[i], ImVec2(-FLT_MIN, height));
        ImGui::PopStyleColor(3);
        if (pressed && !std::exchange(dragSwallowClick, false))
            selectedTab = i;
        if (draggedTab < 0 && ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 4.0f))
        {
            draggedTab = i;
            dragGrab = mouseY - ImGui::GetMouseDragDelta(ImGuiMouseButton_Left).y - (top + tabY[i]);
            dragSwallowClick = true;
        }
        else if (draggedTab < 0 && ImGui::IsItemHovered())
            ImGui::SetTooltip("%s\nDrag up or down to move it", MenuLocale::Text(kTabName[i]));
    };
    // The dragged button last, over the others.
    for (int pos = 0; pos < count; ++pos)
        if (tabOrder[pos] != draggedTab)
            button(tabOrder[pos]);
    if (draggedTab >= 0)
        button(draggedTab);
    ImGui::SetCursorPosY(top + count * step - style.ItemSpacing.y);
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
}

// Basic | Advanced, two buttons side by side at the top of the page.
void MenuCommon::RenderMainMenuModeSwitch(RenderMenuContext& ctx)
{
    auto config = ctx.config;
    const bool basic = config->MenuBasic.value_or_default();
    const auto& style = ImGui::GetStyle();
    auto button = [&](const char* label, bool selected)
    {
        ImGui::PushStyleColor(ImGuiCol_Button, style.Colors[selected ? ImGuiCol_TabSelected : ImGuiCol_Tab]);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, style.Colors[ImGuiCol_TabHovered]);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, style.Colors[ImGuiCol_TabSelected]);
        const bool pressed = ImGui::Button(label);
        ImGui::PopStyleColor(3);
        return pressed && !selected;
    };
    if (button("Basic", basic))
        config->MenuBasic = true;
    ImGui::SameLine(0.0f, 2.0f);
    if (button("Advanced", !basic))
        config->MenuBasic = false;
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Every setting of this section");
    ImGui::Spacing();
}

// The Upscaling section in Basic: the upscaler and, with OpenRR, its mode. The rest is under Advanced.
void MenuCommon::RenderBasicUpscaling(RenderMenuContext& ctx)
{
    if (!IsUpscalerActive(ctx.currentFeature))
    {
        RenderUpscalerStateMessage(ctx);
        return;
    }
    RenderUpscalerPicker(ctx);
    if (ctx.currentFeature->GetUpscalerType() == Upscaler::OpenNrRr)
    {
        ImGui::Spacing();
        ImGui::PushItemWidth(150.0f * ctx.menuResScale);
        RenderOpenRrModeCombo(ctx);
        ImGui::PopItemWidth();
    }
    else if (ctx.currentFeature->GetUpscalerType() == Upscaler::OpenSr)
    {
        ImGui::Spacing();
        RenderOpenSrPresetCombo(ctx);
    }
    ImGui::Spacing();
    if (!ctx.state.upscaleTimes.empty())
        ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "Upscaler Time: %7.2f ms, Avg: %7.2f ms",
                           ctx.state.upscaleTimes.back(), ctx.averageUpscalerFT);
    ImGui::TextDisabled("Everything else is under Advanced.");
}

void MenuCommon::RenderMainMenuTabs(RenderMenuContext& ctx)
{
    ImGui::SeparatorText(kTabName[selectedTab]);
    // Basic or Advanced: how much of the Neural and Upscaling sections shows
    const bool basic = selectedTab <= 1 && ctx.config->MenuBasic.value_or_default();
    if (selectedTab <= 1)
        RenderMainMenuModeSwitch(ctx);

    // Upstream's boxes draw only while an upscaler runs (GetMenuBoxes), the side bar keeps that rule
    const bool upscalerActive = IsUpscalerActive(ctx.currentFeature);

    switch (selectedTab)
    {
    case 0:
        if (basic)
            DlssNr::RenderBasicMenu(ctx.config);
        else
            DlssNr::RenderMenu(ctx.config, ctx.menuResScale);
        break;

    case 1:
        if (basic)
        {
            RenderBasicUpscaling(ctx);
            break;
        }
        if (upscalerActive)
        {
            RenderActiveUpscalerSettings(ctx);
            RenderUpscaleRatioSettings(ctx);
            RenderOutputScalingSettings(ctx);
            RenderShaderTimes(ctx);
        }
        else
        {
            RenderUpscalerStateMessage(ctx);
        }

        RenderFsrCommonSettings(ctx);
        RenderUpscalerInputsSettings(ctx);

        // Tabs plugins registered, each as its own section
        {
            const auto pluginTabs = PluginApi::GetTabs();
            for (size_t i = 0; i < pluginTabs.size(); i++)
            {
                ImGui::SeparatorText(pluginTabs[i].name.c_str());
                if (!pluginTabs[i].description.empty() && ImGui::IsItemHovered())
                {
                    ImGui::BeginTooltip();
                    ImGui::TextUnformatted(pluginTabs[i].description.c_str());
                    ImGui::EndTooltip();
                }
                PluginApi::DrawTab(i, ctx.menuResScale, toneMapColor);
            }
        }
        break;

    case 2:
        RenderFrameGenerationSelection(ctx);
        RenderFrameGenerationRuntimeSettings(ctx);
        RenderFramerateSettings(ctx);
        RenderLowLatencySettings(ctx);
        RenderVsyncSettings(ctx);
        break;

    case 3:
        if (upscalerActive)
        {
            RenderActiveImageSettings(ctx);
            RenderMagnifierSettings(ctx);
        }

        RenderInitFlagsSettings(ctx);
        RenderApiAndTextureSettings(ctx);
        break;

    case 4:
        RenderThemeSettings(ctx);
        RenderFpsOverlaySettings(ctx);
        RenderKeybindSettings(ctx);
        break;

    default:
        RenderQuirksSettings(ctx);
        RenderAdvancedSettings(ctx);
        RenderStatusInfo(ctx);
        RenderLoggingSettings(ctx);
        break;
    }
}

void MenuCommon::PlotLinesWithRange(const char* label, float (*values_getter)(void* data, int idx), void* data,
                                    int values_count, int values_offset, const char* overlay_text, ImVec2 graph_size,
                                    float padding)
{
    float v_min = FLT_MAX;
    float v_max = -FLT_MAX;
    for (int i = 0; i < plotWidth; i++)
    {
        const float v = values_getter(data, i);
        if (v != v) // Ignore NaN values
            continue;
        v_min = ImMin(v_min, v);
        v_max = ImMax(v_max, v);
    }

    ImGui::PlotEx(ImGuiPlotType_Lines, label, values_getter, data, values_count, values_offset, overlay_text, v_min,
                  v_max, graph_size);

    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Range: %.2f ms - %.2f ms", v_min, v_max);
}

void MenuCommon::RenderFrameTimeGraph(RenderMenuContext& ctx)
{
    auto& frameTime = ctx.frameTime;
    auto& frameRate = ctx.frameRate;
    auto& menuResScale = ctx.menuResScale;
    auto& averageFrameTime = ctx.averageFrameTime;

    ImGui::Text("Frametime: %.2fms / %.1ffps (avg: %.1ffps)", frameTime, frameRate, 1000.f / averageFrameTime);

    PlotLinesWithRange(
        "##FrameTime",
        [](void* rb, int idx) -> float { return static_cast<RingBuffer<float, plotWidth>*>(rb)->At(idx); },
        &gFrameTimes, plotWidth, 0, nullptr, ImVec2(0.0f, FooterPlotHeight()), 4.0f * menuResScale);
}

void MenuCommon::RenderUpscalerTimeGraph(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto& currentFeature = ctx.currentFeature;
    auto& menuResScale = ctx.menuResScale;
    auto& averageUpscalerFT = ctx.averageUpscalerFT;

    if (!IsUpscalerActive(currentFeature))
        return;

    ImGui::Text("Upscaler GPU time: %.2fms (avg: %.2fms)", state.upscaleTimes.back(), averageUpscalerFT);

    PlotLinesWithRange(
        "##UpscalerTime",
        [](void* rb, int idx) -> float { return static_cast<RingBuffer<float, plotWidth>*>(rb)->At(idx); },
        &gUpscalerTimes, plotWidth, 0, nullptr, ImVec2(0.0f, FooterPlotHeight()), 4.0f * menuResScale);
}

void MenuCommon::RenderMainMenuFooter(RenderMenuContext& ctx)
{
    ImGui::Separator();
    ImGui::Spacing();

    // Placed by hand instead of using a table or SameLine. Both of them carry the text baseline of the
    // first graph over to the second one, which made it sit a few pixels lower
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float graphWidth = (ImGui::GetContentRegionAvail().x - spacing) * 0.5f;
    const ImVec2 startPos = ImGui::GetCursorPos();

    ImGui::PushItemWidth(graphWidth);

    RenderFrameTimeGraph(ctx);
    const float endY = ImGui::GetCursorPosY();

    // The indent is needed because the cursor goes back to the left edge after every item
    ImGui::SetCursorPosY(startPos.y);
    ImGui::Indent(graphWidth + spacing);
    RenderUpscalerTimeGraph(ctx);
    ImGui::Unindent(graphWidth + spacing);

    ImGui::PopItemWidth();

    ImGui::SetCursorPosY(endY);

    RenderMainMenuBottomBar(ctx);
}

void MenuCommon::RenderShaderTimes(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto& currentFeature = ctx.currentFeature;

    if (!IsUpscalerActive(currentFeature) || state.detailedGpuTimes.empty())
        return;

    SectionTitle("Per shader GPU times");

    if (ImGui::BeginTable("ShaderTimes", 2, ImGuiTableFlags_SizingFixedSame))
    {
        bool hasExtra = false;

        for (auto& [name, time, includedInUpscalerTime] : state.detailedGpuTimes)
        {
            if (!includedInUpscalerTime)
            {
                hasExtra = true;
                continue;
            }

            auto formattedTime = StrFmt("%7.2f ms", time);

            ImGui::TableNextColumn();
            ImGui::Text("%s", name.c_str());

            ImGui::TableNextColumn();
            ImGui::Text("%s", formattedTime.c_str());
        }

        if (hasExtra)
        {
            ImGui::TableNextRow();
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("Extra shaders:");
            ImGui::TableNextColumn();
            ImGui::TextDisabled("");
            for (auto& [name, time, includedInUpscalerTime] : state.detailedGpuTimes)
            {
                if (includedInUpscalerTime)
                    continue;

                auto formattedTime = StrFmt("%7.2f ms", time);

                ImGui::TableNextColumn();
                ImGui::Text("%s", name.c_str());

                ImGui::TableNextColumn();
                ImGui::Text("%s", formattedTime.c_str());
            }
        }

        ImGui::EndTable();
    }
}

// Height of the footer's row of graphs (RenderMainMenuGraphs).
static float PerfRowHeight() { return ImGui::GetTextLineHeight() + ImGui::GetStyle().ItemSpacing.y; }

// A footer graph's samples: the frames' mean every 100 ms, so a graph a few characters wide shows the trend and not
// every frame's jitter (the overlay's wide graphs take every frame).
struct CalmTimes
{
    RingBuffer<float, 40> points;
    double sum = 0.0;
    int frames = 0;

    void Add(float ms, bool push)
    {
        sum += ms;
        ++frames;
        if (push)
        {
            points.Push(static_cast<float>(sum / frames));
            sum = 0.0;
            frames = 0;
        }
    }
    // The last second's mean.
    float Value() const
    {
        double total = 0.0;
        for (size_t i = 30; i < 40; ++i)
            total += points.At(i);
        return static_cast<float>(total / 10.0);
    }
};
static CalmTimes calmFrame, calmUpscaler, calmNeural;

// The footer's first row: the frame time, the upscaler's GPU time and NR's, each as its name, a small graph in the
// accent colour without a background and its value, side by side for as many as fit. Hovering the upscaler's lists
// its shaders.
void MenuCommon::RenderMainMenuGraphs(RenderMenuContext& ctx)
{
    static double nextPoint = 0.0;
    const double now = ImGui::GetTime();
    const bool push = now >= nextPoint;
    if (push)
        nextPoint = now + 0.1;
    calmFrame.Add(gFrameTimes.At(plotWidth - 1), push);
    calmUpscaler.Add(gUpscalerTimes.At(plotWidth - 1), push);
    calmNeural.Add(gNeuralTimes.At(plotWidth - 1), push);

    auto& state = ctx.state;
    auto& currentFeature = ctx.currentFeature;
    const auto& style = ImGui::GetStyle();

    const float plotW = ImGui::GetFontSize() * 4.0f, plotH = ImGui::GetTextLineHeight();
    const float gap = ImGui::GetFontSize() * 1.5f;
    const float buttonW = ImGui::CalcTextSize("Benchmark").x + style.FramePadding.x * 2.0f;
    const float buttonX = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - buttonW;
    const float right = ImGui::GetContentRegionAvail().x - buttonW - gap;
    float used = 0.0f;
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(1.0f, 1.0f));
    auto item = [&](const char* name, const char* id, CalmTimes& times)
    {
        const std::string text = StrFmt("%.1f ms", times.Value());
        const float w = ImGui::CalcTextSize(name).x + plotW + ImGui::CalcTextSize(text.c_str()).x +
                        style.ItemSpacing.x * 2.0f;
        if (used > 0.0f && used + gap + w > right)
            return false;
        if (used > 0.0f)
            ImGui::SameLine(0.0f, gap);
        used += (used > 0.0f ? gap : 0.0f) + w;
        ImGui::BeginGroup();
        ImGui::TextUnformatted(name);
        ImGui::SameLine();
        ImGui::PlotLines(
            id, [](void* buffer, int idx) -> float
            { return static_cast<RingBuffer<float, 40>*>(buffer)->At(idx); }, &times.points, 40, 0, nullptr,
            FLT_MAX, FLT_MAX, ImVec2(plotW, plotH));
        ImGui::SameLine();
        ImGui::TextUnformatted(text.c_str());
        ImGui::EndGroup();
        return true;
    };

    item("FrameTime", "##frametime", calmFrame);
    if (currentFeature != nullptr && !currentFeature->IsFrozen() && item("Upscaler", "##upscaler", calmUpscaler) &&
        ImGui::IsItemHovered() && !state.detailedGpuTimes.empty())
    {
        ImGui::BeginTooltip();

        ImGui::TextDisabled("Per shader breakdown:");
        if (ImGui::BeginTable("ShaderTimes", 2, ImGuiTableFlags_SizingStretchProp))
        {
            bool hasExtra = false;

            for (auto& [name, time, includedInUpscalerTime] : state.detailedGpuTimes)
            {
                if (!includedInUpscalerTime)
                {
                    hasExtra = true;
                    continue;
                }

                auto formattedTime = StrFmt("%7.2f ms", time);

                ImGui::TableNextColumn();
                ImGui::Text(name.c_str());

                ImGui::TableNextColumn();
                ImGui::Text(formattedTime.c_str());
            }

            std::optional<double> nrTime {};
            nrTime = DlssNr::LastGpuTime();
            if (hasExtra || nrTime.has_value())
            {
                ImGui::TableNextRow();
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("Extra shaders:");
                ImGui::TableNextColumn();
                ImGui::TextDisabled("");
                for (auto& [name, time, includedInUpscalerTime] : state.detailedGpuTimes)
                {
                    if (includedInUpscalerTime)
                        continue;

                    auto formattedTime = StrFmt("%7.2f ms", time);

                    ImGui::TableNextColumn();
                    ImGui::Text(name.c_str());

                    ImGui::TableNextColumn();
                    ImGui::Text(formattedTime.c_str());
                }

                if (nrTime.has_value())
                {
                    ImGui::TableNextColumn();
                    ImGui::Text("Neural Rendering");
                    ImGui::TableNextColumn();
                    ImGui::Text(StrFmt("%.2f ms", nrTime.value()).c_str());
                }
            }

            ImGui::EndTable();
        }

        ImGui::EndTooltip();
    }
    if (gNeuralTimes.Average() > 0.0f)
        item("NR", "##neural", calmNeural);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();

    ImGui::SameLine(buttonX);
    ImGui::BeginDisabled(bench.phase == Benchmark::Phase::Running);
    if (ImGui::SmallButton("Benchmark"))
        StartBenchmark(ctx);
    ImGui::EndDisabled();
    ShowTooltip("Closes the menu and measures the scene for 10 seconds: frame rate and the GPU time of the\n"
                "upscaler, NR and frame generation, as they are set. It changes no setting. The result comes up on\n"
                "the screen; open the menu again to copy it for Discord or save it.");
}

// The benchmark (Benchmark.h): it measures what runs and changes no setting, so there is nothing to put back however a
// run ends.

// "26.11.2 (32.0.32029.2010)" of the display driver behind the adapter, empty when Windows has none under that name
static std::string GpuDriverVersion(const std::string& gpu)
{
    const std::string displays = "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\";
    for (int i = 0; i < 16; i++)
    {
        const std::string key = displays + std::format("{:04}", i);
        auto read = [&](const char* name)
        {
            char text[128] {};
            DWORD size = sizeof(text);
            RegGetValueA(HKEY_LOCAL_MACHINE, key.c_str(), name, RRF_RT_REG_SZ, nullptr, text, &size);
            return std::string(text);
        };
        if (read("DriverDesc") != gpu)
            continue;
        const auto version = read("DriverVersion"), radeon = read("RadeonSoftwareVersion");
        return radeon.empty() ? version : radeon + " (" + version + ")";
    }
    return {};
}

// The game's executable: the window's, as a 32-bit game's frames come through our host (tools/dx9-x86)
static std::string BenchmarkGame(HWND window)
{
    std::string game = State::Instance().gameExe;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == 0 || pid == GetCurrentProcessId())
        return game;
    if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid))
    {
        wchar_t path[MAX_PATH] {};
        DWORD size = MAX_PATH;
        if (QueryFullProcessImageNameW(process, 0, path, &size))
            game = wstring_to_string(std::filesystem::path(path).filename().wstring());
        CloseHandle(process);
    }
    return game;
}

static std::string BenchmarkUpscaler(IFeature* feature, Config* config)
{
    std::string name = NameWithVersion(feature);
    if (feature->GetUpscalerType() == Upscaler::OpenSr)
    {
        const uint32_t preset = OpenSr::PresetFromConfig();
        name += " preset ";
        name += preset == OSR_PRESET_M ? "M" : preset == OSR_PRESET_L ? "L" : "K";
    }
    else if (feature->GetUpscalerType() == Upscaler::OpenNrRr)
    {
        name += " " + config->OpenNrRrMode.value_or_default();
        if (OnrRrInfo info {}; !Util::IsWine() && OpenNrRr::Info(info))
            name += info.compiler != 0 ? " ACO" : " LLPC";
    }
    return name;
}

static std::string BenchmarkNeural(Config* config)
{
    std::string name = DlssNr::AmdBridge::NeuralRuntime();
    uint32_t passes = config->DlssNrPasses.value_or_default();
    if (name.empty())
        name = "DLSS NR";
    MochizukiNrInfo info {};
    const bool known = DlssNr::Backend::LmxxfBackend::MochizukiInfo(info);
    if (known && info.building)
        return name + ", still building its network";
    if (known && info.model_w != 0)
    {
        name += info.optimized ? " CC_SILVER_AARDWOLD_OPTIMIZED" : info.experimental ? " CC_SMALL_FP8_OPTIMIZED"
                : config->MochizukiOriginalModel.value_or_default() ? " CC_SILVER_AARDWOLD" : " CC_SMALL_FP8";
        name += std::format(" {}x{}", info.model_w, info.model_h);
        passes = info.max_passes;
    }
    return name + (passes == 1 ? ", 1 pass" : std::format(", {} passes", passes));
}

// Generated frames per game frame, 0 while no frame generation runs
static uint32_t BenchmarkGenerated(State& state)
{
    if (AmdPresentExperimental::childFgShown)
        return AmdPresentExperimental::childFgInterpolated.load();
    if (state.GameDlssgBlocksOwnFG())
        return state.GameDlssgGenerating() ? state.dlssgLastSetFrames : 0;
    // OpenFG's pacer under the FFX swapchain: the multiplier it presents
    const uint32_t generated = std::max(FGGeneratedFrames(state).value_or(0), 0);
    return generated > 0 && OpenFG::PacerFed() && OpenFG::PacerOwnFrames() > 0 ? OpenFG::PacerOwnFrames() : generated;
}

static std::string BenchmarkFrameGen(State& state)
{
    if (AmdPresentExperimental::childFgShown)
        return "XeFG";
    if (state.GameDlssgBlocksOwnFG())
        return "Game DLSS-FG";
    if (state.activeFgOutput != FGOutput::FlipMeter && state.activeFgNvngx != FGNvngxReplacement::None)
        return NvngxFgName(state);
    auto fg = state.CurrentFG();
    return fg != nullptr ? fg->Name() : "";
}

void MenuCommon::StartBenchmark(RenderMenuContext& ctx)
{
    auto& state = ctx.state;

    bench = {};
    bench.phase = Benchmark::Phase::Running;
    bench.start = bench.last = ctx.now;
    bench.version = BuildInfo::ProductVersion();
    bench.game = BenchmarkGame(_handle);
    bench.api = std::string(ApiName(GameApi(state))) + (IdentifyGpu::gameUsesDxvk()          ? ", DXVK"
                                                        : IdentifyGpu::gameUsesVkd3dProton() ? ", VKD3D"
                                                                                             : "");
    bench.gpu = ctx.primaryGpu->name;
    bench.driver = GpuDriverVersion(bench.gpu);
    bench.upscaler.label = "Upscaler";
    bench.neural.label = "NR";
    bench.frameGen.label = "Frame Gen";

    // As its key: the menu closes, the game gets its input back
    inputMenu = _isVisible;
}

// Every frame of a run, after UpdateFrameTimeAverages gave it the intervals of the presented ones
void MenuCommon::UpdateBenchmark(RenderMenuContext& ctx)
{
    using namespace Benchmark;

    if (bench.phase != Phase::Running)
        return;

    auto& state = ctx.state;
    auto config = ctx.config;
    const double now = ctx.now;

    if (now - bench.last > StalledMs)
    {
        bench.phase = Phase::Stalled;
        bench.start = now;
        return;
    }
    bench.last = now;

    const bool slow = now >= bench.nextSlow;
    if (slow)
    {
        bench.nextSlow = now + 250.0;
        bench.sensors = HwMonitor::Lines(true, false, false);
    }

    auto* feature = IsUpscalerActive(ctx.currentFeature) ? ctx.currentFeature : nullptr;
    const uint32_t generated = BenchmarkGenerated(state);

    // What makes the first and the last frame of a run two different things
    const std::array<int, 9> setup { feature ? (int) feature->GetUpscalerType() : -1,
                                     feature ? (int) feature->TargetWidth() : 0,
                                     (int) ctx.io.DisplaySize.x,
                                     (int) ctx.io.DisplaySize.y,
                                     (int) OpenSr::PresetFromConfig(),
                                     config->DlssNrEnabled.value_or_default(),
                                     (int) DlssNr::Backend::ActiveKindFromConfig(),
                                     (int) config->DlssNrPasses.value_or_default(),
                                     _isVisible };
    static std::array<int, 9> startSetup;

    if (bench.Settling(now))
    {
        startSetup = setup;
        bench.shown = {};
        state.gameFrameRate.TakeIntervals([](double) {});
        return;
    }

    bench.changed |= setup != startSetup;
    bench.frames++;
    state.gameFrameRate.TakeIntervals([](double ms) { bench.real.Add(ms); });

    if (feature != nullptr)
    {
        const uint32_t size[2] { feature->RenderWidth(), feature->RenderHeight() };
        for (int i = 0; i < 2; i++)
        {
            bench.renderMin[i] = bench.renderMax[i] == 0 ? size[i] : std::min(bench.renderMin[i], size[i]);
            bench.renderMax[i] = std::max(bench.renderMax[i], size[i]);
        }
        if (!state.upscaleTimes.empty())
            bench.upscaler.time.Add((float) state.upscaleTimes.back());
    }

    if (config->DlssNrEnabled.value_or_default())
    {
        float ms = DlssNr::AmdBridge::NeuralMsLast();
        if (ms <= 0.0f)
            ms = (float) (state.api == Vulkan ? DlssNr::LastGpuTimeVk() : DlssNr::LastGpuTime()).value_or(0.0);
        bench.neural.time.Add(ms);
    }

    if (generated > 0)
    {
        bench.generatingFrames++;
        bench.fgGenerated = generated;
        if (AmdPresentExperimental::childFgShown)
            bench.childFps = AmdPresentExperimental::childFgOutputFps;
    }

    if (slow)
    {
        bench.upscaler.on = feature != nullptr;
        if (feature != nullptr)
            bench.upscaler.name = BenchmarkUpscaler(feature, config);
        bench.neural.on = config->DlssNrEnabled.value_or_default();
        bench.neural.name = BenchmarkNeural(config);
        if (generated > 0)
        {
            const std::string name = BenchmarkFrameGen(state);
            bench.frameGen.name = std::format("{} {}X", name, generated + 1);
            if (name == "OpenFG")
            {
                float realMs = 0.0f, generatedMs = 0.0f;
                uint32_t count = 0;
                OpenFG::Timings(realMs, generatedMs, count);
                bench.frameGen.time.Add(realMs);
                bench.fgPerGenerated.Add(generatedMs);
            }
        }
    }

    if (bench.SecondsLeft(now) > 0.0)
        return;

    bench.frameGen.on = bench.generatingFrames * 2 > bench.frames;
    bench.changed |= bench.generatingFrames > 0 && bench.generatingFrames < bench.frames * 0.95;
    if (bench.childFps > 0.0f)
        bench.real = bench.shown; // measured at the game's present, the other window has the generated ones

    bench.output[0] = feature ? feature->TargetWidth() : (uint32_t) ctx.io.DisplaySize.x;
    bench.output[1] = feature ? feature->TargetHeight() : (uint32_t) ctx.io.DisplaySize.y;

    bench.phase = Phase::Done;
    bench.start = now;
    LOG_INFO("Benchmark\n{}", Text(bench));
}

// Appended to OpenNR-benchmark.txt beside the log
static bool SaveBenchmark()
{
    auto folder = std::filesystem::path(Config::Instance()->LogFileName.value_or_default()).parent_path();
    std::error_code ec;
    if (folder.empty() || !std::filesystem::is_directory(folder, ec))
        folder = Util::ExePath().parent_path();

    SYSTEMTIME t {};
    GetLocalTime(&t);
    std::ofstream file(folder / L"OpenNR-benchmark.txt", std::ios::app | std::ios::binary);
    file << std::format("{:04}-{:02}-{:02} {:02}:{:02}\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute)
         << Benchmark::Text(bench) << "\n";
    return file.flush().good();
}

void MenuCommon::RenderBenchmark(RenderMenuContext& ctx)
{
    using namespace Benchmark;

    static bool wasVisible = false;
    const bool opened = _isVisible && !wasVisible;
    wasVisible = _isVisible;

    if (!ctx.newFrame || !BenchmarkShown(ctx.now, _isVisible))
        return;

    // The menu closed: a sign on the game's picture, which keeps its input
    ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking |
                             ImGuiWindowFlags_NoFocusOnAppearing;
    if (!_isVisible)
        flags |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoTitleBar;
    if (opened)
        ImGui::SetNextWindowFocus();

    ImGui::SetNextWindowPos(ImVec2(ctx.io.DisplaySize.x * 0.5f, ctx.io.DisplaySize.y * 0.03f),
                            _isVisible && !opened ? ImGuiCond_Appearing : ImGuiCond_Always, ImVec2(0.5f, 0.0f));

    if (ctx.config->UseHQFont.value_or_default())
        ImGui::PushFontSize(std::round(ctx.menuResScale * fontSize));

    bool open = true;
    if (ImGui::Begin("Benchmark###benchmark", &open, flags))
    {
        if (bench.phase == Phase::Running)
        {
            if (bench.Settling(ctx.now))
                ImGui::Text("Benchmark starts in %.0f s", std::ceil(bench.SecondsLeft(ctx.now) - RunMs / 1000.0));
            else
                ImGui::Text("Benchmark: %.0f s left", std::ceil(bench.SecondsLeft(ctx.now)));
            ImGui::TextDisabled("Play, or stand still, in the scene to measure");
        }
        else if (bench.phase == Phase::Stalled)
            ImGui::TextUnformatted("Benchmark stopped: the game was loading or paused. Run it again in play");
        else
        {
            auto cell = [](const std::string& text)
            {
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(text.c_str());
            };
            const auto& real = bench.Real();
            const bool both = bench.frameGen.on;

            const float gap = ImGui::GetStyle().ItemSpacing.x;
            ImGui::TextDisabled("%s", bench.Resolution().c_str());
            ImGui::PushStyleVarX(ImGuiStyleVar_CellPadding, gap);
            if (ImGui::BeginTable("benchmarkFps", both ? 3 : 2, ImGuiTableFlags_SizingFixedFit))
            {
                auto row = [&](const char* label, const std::string& shown, const std::string& own)
                {
                    cell(label);
                    if (both)
                        cell(shown);
                    cell(own);
                };
                if (both)
                    row("", "Displayed", "Game");
                auto game = [&](const char* format, double value)
                { return real.ms.empty() ? std::string("not measured") : StrFmt(format, value); };
                row("FPS", StrFmt("%.1f", bench.ShownFps()), game("%.1f", real.Fps()));
                row("1% low", bench.childFps > 0.0f ? "-" : StrFmt("%.1f", bench.shown.Low1()),
                    game("%.1f", real.Low1()));
                row("Frame Time", StrFmt("%.2f ms", 1000.0 / bench.ShownFps()), game("%.2f ms", real.Mean()));
                ImGui::EndTable();
            }

            ImGui::SeparatorText("GPU time per game frame");
            if (ImGui::BeginTable("benchmarkGpu", 3, ImGuiTableFlags_SizingFixedFit))
            {
                for (const Module* module : { &bench.upscaler, &bench.neural, &bench.frameGen })
                {
                    cell(module->label);
                    cell(!module->on                 ? "Off"
                         : !module->time.Measured() ? "not measured"
                                                     : StrFmt("%.2f ms", ModuleMs(bench, *module)));
                    cell(module->on ? module->name : "");
                }
                ImGui::EndTable();
            }

            ImGui::PopStyleVar();

            ImGui::Separator();
            for (const auto& sensor : bench.sensors)
                ImGui::TextUnformatted(sensor.c_str());
            ImGui::TextDisabled("%s", (bench.gpu + (bench.driver.empty() ? "" : ", " + bench.driver)).c_str());
            if (bench.changed)
                ImGui::TextColored(StatusWarn(), "Something changed during the run (settings, resolution or menu)");

            static std::string note;
            static double noteOf = 0.0;
            if (noteOf != bench.start)
            {
                noteOf = bench.start;
                note.clear();
            }

            if (_isVisible)
            {
                if (ImGui::Button("Copy for Discord"))
                {
                    ImGui::SetClipboardText(Text(bench).c_str());
                    note = "Copied to the clipboard";
                }
                ImGui::SameLine();
                if (ImGui::Button("Save to File"))
                    note = SaveBenchmark() ? "Saved to OpenNR-benchmark.txt, beside the log" : "Could not write the file";
                ImGui::SameLine();
                if (ImGui::Button("Run Again"))
                    StartBenchmark(ctx);
                if (!note.empty())
                    ImGui::TextUnformatted(note.c_str());
            }
            else
                ImGui::Text("Open the menu (%s) to copy or save it",
                            ShortcutName(ctx.config->ShortcutKey.value_or_default()).c_str());
        }
    }
    ImGui::End();

    if (!open)
        bench.phase = Phase::Idle;

    if (ctx.config->UseHQFont.value_or_default())
        ImGui::PopFontSize();
}

void MenuCommon::RenderMainMenuBottomBar(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& io = ctx.io;
    auto& currentFeature = ctx.currentFeature;
    auto& menuResScale = ctx.menuResScale;
    auto& style = ImGui::GetStyle();

    // The footer: the graphs, then one tight row flush with the window bottom / resize grip.
    ImGui::Separator();
    RenderMainMenuGraphs(ctx);

    // What fits on the row, most needed last to go: Save Settings and Close, the scale, the language, their labels,
    // the resolution.
    const std::string resolution =
        currentFeature != nullptr && !currentFeature->IsFrozen()
            ? StrFmt("%dx%d -> %dx%d (%.1f) [%dx%d (%.1f)] %d", currentFeature->RenderWidth(),
                     currentFeature->RenderHeight(), currentFeature->TargetWidth(), currentFeature->TargetHeight(),
                     (float) currentFeature->TargetWidth() / (float) currentFeature->RenderWidth(),
                     currentFeature->DisplayWidth(), currentFeature->DisplayHeight(),
                     (float) currentFeature->DisplayWidth() / (float) currentFeature->RenderWidth(),
                     currentFeature->FrameCount())
            : std::string();
    const float avail = ImGui::GetContentRegionAvail().x;
    const float lineRight = ImGui::GetCursorPosX() + avail;
    const float buttonsW = ImGui::CalcTextSize("Save Settings").x + ImGui::CalcTextSize("Close").x +
                           style.FramePadding.x * 4.0f + 6.0f;
    const float scaleW = 100.0f * menuResScale + 15.0f;
    const float labelW = style.ItemInnerSpacing.x + ImGui::CalcTextSize("Menu Scale").x;
    const float languageW = LanguageComboWidth() + 15.0f;
    const float languageLabelW = style.ItemInnerSpacing.x + ImGui::CalcTextSize("Language").x;
    const float resolutionW = resolution.empty() ? 0.0f : ImGui::CalcTextSize(resolution.c_str()).x + 10.0f;
    const bool showScale = scaleW + buttonsW <= avail;
    const bool showLanguage = showScale && scaleW + languageW + buttonsW <= avail;
    const float combosW = scaleW + (showLanguage ? languageW : 0.0f);
    const float labelsW = labelW + (showLanguage ? languageLabelW : 0.0f);
    const bool showLabel = combosW + labelsW + buttonsW <= avail;
    const bool showResolution = !resolution.empty() && resolutionW + combosW + labelsW + buttonsW <= avail;

    if (showResolution)
    {
        ImGui::TextUnformatted(resolution.c_str());
        ImGui::SameLine(0.0f, 10.0f);
    }
    // The scale and the buttons held to the right.
    const float rightW = (showScale ? combosW + (showLabel ? labelsW : 0.0f) : 0.0f) + buttonsW;
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), lineRight - rightW));

    if (showScale)
    {
    ImGui::PushItemWidth(100.0f * menuResScale);

    auto autoText = config->MenuScale.has_value() ? "Auto" : StrFmt("Auto (%3.1f)", menuResScale);
    // clang-format off
    const char* uiScales[] = { autoText.c_str(), "0.5", "0.6", "0.7", "0.8", "0.9", "1.0", "1.1",
                               "1.2", "1.3", "1.4", "1.5", "1.6", "1.7", "1.8", "1.9", "2.0" };
    // clang-format on

    const char* selectedScaleName = uiScales[_selectedScale];

    if (ImGui::BeginCombo(showLabel ? "Menu Scale###menuscale" : "###menuscale", selectedScaleName))
    {
        for (int n = 0; n < std::size(uiScales); n++)
        {
            if (ImGui::Selectable(uiScales[n], (_selectedScale == n)))
            {
                _selectedScale = n;

                if (n == 0)
                    config->MenuScale.reset();
                else
                    config->MenuScale = 0.4f + (float) n / 10.0f;
            }
        }

        ImGui::EndCombo();
    }

    ImGui::PopItemWidth();

    ImGui::SameLine(0.0f, 15.0f);

    if (showLanguage)
    {
        RenderLanguageCombo(config, showLabel);
        ShowTooltip(MenuLocale::FontMissing()
                        ? "No font for this language on this system, showing English"
                    : Util::IsWine() ? "Auto follows the language of the system. Translations are machine-made"
                                     : "Auto follows the language of Windows. Translations are machine-made");
        ImGui::SameLine(0.0f, 15.0f);
    }
    }

    if (ImGui::Button("Save Settings"))
    {
        const bool saved = config->SaveIni();

        if (!config->saveProblem.empty())
            ImGui::InsertNotification({ saved ? ImGuiToastType::Warning : ImGuiToastType::Error, 20000, "%s",
                                        MenuLocale::Status(config->saveProblem).c_str() });
    }

    ImGui::SameLine(0.0f, 6.0f);

    if (ImGui::Button("Close"))
    {
        _isVisible = false;
        hasGamepad = (io.BackendFlags | ImGuiBackendFlags_HasGamepad) > 0;
        io.BackendFlags &= 30;
        io.ConfigFlags = ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoMouseCursorChange | ImGuiConfigFlags_NoKeyboard |
                          ImGuiConfigFlags_DockingEnable;

        _showMipmapCalcWindow = false;
        _showHudlessWindow = false;
        io.MouseDrawCursor = false;
        io.WantCaptureKeyboard = false;
        io.WantCaptureMouse = false;
    }

    auto winSize = ImGui::GetWindowSize();
    auto winPos = ImGui::GetWindowPos();

    if (state.nvngxIniDetected)
    {
        ImGui::TextColored(toneMapColor(ImVec4(1.f, 0.f, 0.f, 1.f)),
                           "nvngx.ini detected, please move over to using OptiScaler.ini and delete the old config");
    }

    if (MenuDockSide(config->MenuAnchor.value_or_default()) == 0 &&
        (lastPosition.x < -900.0f || (lastPosition.x >= winPos.x - 1.0f && lastPosition.y >= winPos.y - 1.0f &&
                                      lastPosition.x <= winPos.x + 1.0f && lastPosition.y <= winPos.y + 1.0f)))
    {
        float posX;
        float posY;

        posX = ((float) io.DisplaySize.x - winSize.x) / 2.0f;
        posY = ((float) io.DisplaySize.y - winSize.y) / 2.0f;

        // don't position menu outside of screen
        if (posX < 0.0 || posY < 0.0)
        {
            posX = 50;
            posY = 50;
        }

        ImGui::SetWindowPos(ImVec2 { posX, posY });
        lastPosition.x = posX;
        lastPosition.y = posY;
    }
}

void MenuCommon::RenderMipmapBiasWindow(RenderMenuContext& ctx, ImGuiWindowFlags flags)
{
    auto config = ctx.config;
    auto& io = ctx.io;
    auto& currentFeature = ctx.currentFeature;

    // Metrics window (for debug)
    // ImGui::ShowMetricsWindow();

    // Mipmap calculation window
    if (_showMipmapCalcWindow && currentFeature != nullptr && !currentFeature->IsFrozen() && currentFeature->IsInited())
    {
        auto posX = (io.DisplaySize.x - 450.0f) / 2.0f;
        auto posY = (io.DisplaySize.y - 200.0f) / 2.0f;

        ImGui::SetNextWindowPos(ImVec2 { posX, posY }, ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2 { 450.0f, 200.0f }, ImGuiCond_FirstUseEver);

        if (_displayWidth == 0)
        {
            if (config->OutputScalingEnabled.value_or_default())
            {
                _displayWidth = static_cast<uint32_t>(currentFeature->DisplayWidth() *
                                                      config->OutputScalingMultiplier.value_or_default());
            }
            else
            {
                _displayWidth = currentFeature->DisplayWidth();
            }

            _renderWidth = static_cast<uint32_t>(_displayWidth / 3.0f);
            _mipmapUpscalerQuality = 0;
            _mipmapUpscalerRatio = 3.0f;
            _mipBiasCalculated = log2((float) _renderWidth / (float) _displayWidth);
        }

        if (ImGui::Begin("Mipmap Bias", nullptr, flags))
        {
            if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow))
                ImGui::SetWindowFocus();

            if (ImGui::InputScalar("Display Width", ImGuiDataType_U32, &_displayWidth, NULL, NULL, "%u"))
            {
                if (_displayWidth <= 0)
                {
                    if (config->OutputScalingEnabled.value_or_default())
                    {
                        _displayWidth = static_cast<uint32_t>(currentFeature->DisplayWidth() *
                                                              config->OutputScalingMultiplier.value_or_default());
                    }
                    else
                    {
                        _displayWidth = currentFeature->DisplayWidth();
                    }
                }

                _renderWidth = static_cast<uint32_t>(_displayWidth / _mipmapUpscalerRatio);
                _mipBiasCalculated = log2((float) _renderWidth / (float) _displayWidth);
            }

            const char* q[] = { "Ultra Performance", "Performance", "Balanced", "Quality", "Ultra Quality", "DLAA" };
            float fr[] = { 3.0f, 2.0f, 1.7f, 1.5f, 1.3f, 1.0f };
            auto configQ = _mipmapUpscalerQuality;

            const char* selectedQ = q[configQ];

            ImGui::BeginDisabled(config->UpscaleRatioOverrideEnabled.value_or_default());

            if (ImGui::BeginCombo("Upscaler Quality", selectedQ))
            {
                for (int n = 0; n < 6; n++)
                {
                    if (ImGui::Selectable(q[n], (_mipmapUpscalerQuality == n)))
                    {
                        _mipmapUpscalerQuality = n;

                        float ov = -1.0f;

                        if (config->QualityRatioOverrideEnabled.value_or_default())
                        {
                            switch (n)
                            {
                            case 0:
                                ov = config->QualityRatio_UltraPerformance.value_or(-1.0f);
                                break;

                            case 1:
                                ov = config->QualityRatio_Performance.value_or(-1.0f);
                                break;

                            case 2:
                                ov = config->QualityRatio_Balanced.value_or(-1.0f);
                                break;

                            case 3:
                                ov = config->QualityRatio_Quality.value_or(-1.0f);
                                break;

                            case 4:
                                ov = config->QualityRatio_UltraQuality.value_or(-1.0f);
                                break;
                            }
                        }

                        if (ov > 0.0f)
                            _mipmapUpscalerRatio = ov;
                        else
                            _mipmapUpscalerRatio = fr[n];

                        _renderWidth = static_cast<uint32_t>(_displayWidth / _mipmapUpscalerRatio);
                        _mipBiasCalculated = log2((float) _renderWidth / (float) _displayWidth);
                    }
                }

                ImGui::EndCombo();
            }

            ImGui::EndDisabled();

            auto minLimit = config->ExtendedLimits.value_or_default() ? 0.1f : 1.0f;
            auto maxLimit = config->ExtendedLimits.value_or_default() ? 6.0f : 3.0f;
            if (ImGui::SliderFloat("Upscaler Ratio", &_mipmapUpscalerRatio, minLimit, maxLimit, "%.2f"))
            {
                _renderWidth = static_cast<uint32_t>(_displayWidth / _mipmapUpscalerRatio);
                _mipBiasCalculated = log2((float) _renderWidth / (float) _displayWidth);
            }

            if (ImGui::InputScalar("Render Width", ImGuiDataType_U32, &_renderWidth, NULL, NULL, "%u"))
                _mipBiasCalculated = log2((float) _renderWidth / (float) _displayWidth);

            ImGui::SliderFloat("Mipmap Bias", &_mipBiasCalculated, -15.0f, 0.0f, "%.6f");

            // BOTTOM LINE
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::SameLine();
            ImGui::Spacing();

            constexpr float spacing = 6.0f;
            auto textSize = ImGui::CalcTextSize("Use Value");
            textSize += ImGui::CalcTextSize("Close");
            textSize.x += ImGui::GetStyle().FramePadding.x * 5.0f + spacing; // 2 sides * 2 buttons + 1

            float avail = ImGui::GetContentRegionAvail().x;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - textSize.x);

            if (ImGui::Button("Use Value"))
            {
                _mipBias = _mipBiasCalculated;
                _showMipmapCalcWindow = false;
            }

            ImGui::SameLine(0.0f, spacing);

            if (ImGui::Button("Close"))
                _showMipmapCalcWindow = false;

            ImGui::Spacing();
            ImGui::Separator();

            ImGui::End();
        }
    }
}

void MenuCommon::RenderRRResourceInspectorWindow(RenderMenuContext& ctx, ImGuiWindowFlags flags)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& io = ctx.io;

    if (!_showRRResourceInspectorWindow)
        return;

    const auto posX = (io.DisplaySize.x - 780.0f) / 2.0f;
    const auto posY = (io.DisplaySize.y - 520.0f) / 2.0f;

    ImGui::SetNextWindowPos(ImVec2 { posX, posY }, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2 { 780.0f, 520.0f }, ImGuiCond_FirstUseEver);

    if (ImGui::Begin("RR Resource Inspector", &_showRRResourceInspectorWindow, flags))
    {
        if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow))
            ImGui::SetWindowFocus();

        // The candidates the inline block lists as a combo, with room to see all of them at
        // once. Every field here is a fact the tracking recorded, not an inference: the write
        // age is what tells a live g-buffer from a stale one, and the producer is what tells
        // two same-sized textures apart.
        const bool enabled = ResTrack_Dx12::IsRRResourceInspectorEnabled();

        if (!enabled)
        {
            ImGui::TextDisabled("The resource inspector is off. Enable it in the FSR-RR page.");
        }
        else
        {
            std::vector<RRResourceCandidate> candidates = ResTrack_Dx12::GetRRResourceCandidates();

            const auto isRecentlyWritten = [](const RRResourceCandidate& candidate, int maxAge)
            {
                return candidate.writeObserved &&
                       candidate.writeAgeFrames <= static_cast<uint64_t>(std::max(maxAge, 0));
            };

            size_t shown = 0;
            if (ImGui::BeginTable("RRResourceTable", 7,
                                  ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit |
                                      ImGuiTableFlags_ScrollY,
                                  ImVec2(0.0f, -40.0f)))
            {
                ImGui::TableSetupColumn("Resource", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Format");
                ImGui::TableSetupColumn("Size");
                ImGui::TableSetupColumn("Views");
                ImGui::TableSetupColumn("Write age");
                ImGui::TableSetupColumn("Last pass");
                ImGui::TableSetupColumn("Producer PSO");
                ImGui::TableHeadersRow();

                for (const RRResourceCandidate& candidate : candidates)
                {
                    if (_rrInspectorActiveOnly && !isRecentlyWritten(candidate, _rrInspectorMaxWriteAge))
                        continue;
                    if (_rrInspectorEmissivePassOnly && !candidate.emissivePassMatch)
                        continue;
                    if (_rrInspectorPsoFilter != 0 && candidate.producerPsoId != _rrInspectorPsoFilter)
                        continue;

                    ++shown;

                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(candidate.debugName.empty() ? "(unnamed)" : candidate.debugName.c_str());
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("0x%p  state 0x%X  flags 0x%X", candidate.resourceAddress,
                                          static_cast<uint32_t>(candidate.state),
                                          static_cast<uint32_t>(candidate.flags));

                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextUnformatted(magic_enum::enum_name(candidate.format).data());

                    ImGui::TableSetColumnIndex(2);
                    ImGui::Text("%llux%u", static_cast<unsigned long long>(candidate.width), candidate.height);

                    ImGui::TableSetColumnIndex(3);
                    ImGui::Text("%u/%u/%u", candidate.srvViews, candidate.uavViews, candidate.rtvViews);

                    ImGui::TableSetColumnIndex(4);
                    if (candidate.writeObserved)
                        ImGui::Text("%llu", static_cast<unsigned long long>(candidate.writeAgeFrames));
                    else
                        ImGui::TextDisabled("never");

                    ImGui::TableSetColumnIndex(5);
                    ImGui::TextUnformatted(candidate.lastWritePass.empty() ? "-" : candidate.lastWritePass.c_str());

                    ImGui::TableSetColumnIndex(6);
                    if (candidate.producerPsoId != 0)
                        ImGui::Text("0x%llX%s", static_cast<unsigned long long>(candidate.producerPsoId),
                                    candidate.producerAmbiguous ? " (ambiguous)" : "");
                    else
                        ImGui::TextDisabled("-");
                }

                ImGui::EndTable();
            }

            ImGui::Text("Showing %zu of %zu candidates", shown, candidates.size());
        }

        ImGui::SameLine();

        if (ImGui::Button("Close"))
            _showRRResourceInspectorWindow = false;
    }

    ImGui::End();
}

void MenuCommon::RenderHudlessResourcesWindow(RenderMenuContext& ctx, ImGuiWindowFlags flags)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& io = ctx.io;

    auto fg = state.currentFG;
    if (_showHudlessWindow && config->FGHUDFix.value_or_default() && fg != nullptr && fg->IsActive())
    {
        auto posX = (io.DisplaySize.x - 400.0f) / 2.0f;
        auto posY = (io.DisplaySize.y - 300.0f) / 2.0f;

        ImGui::SetNextWindowPos(ImVec2 { posX, posY }, ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2 { 400.0f, 300.0f });

        if (ImGui::Begin("HUDless Resources", nullptr, flags))
        {
            if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow))
                ImGui::SetWindowFocus();

            int btnCount = 100;

            if (ImGui::BeginTable("HUDlessTable", 2, ImGuiTableFlags_SizingFixedFit))
            {
                ImGui::TableSetupColumn("##1", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("##2", ImGuiTableColumnFlags_WidthFixed);

                ankerl::unordered_dense::map<void*, CapturedHudlessInfo>::iterator it;

                // Render threads add and remove entries
                std::scoped_lock hudlessLock(state.capturedHudlessesMutex);

                for (it = state.capturedHudlesses.begin(); it != state.capturedHudlesses.end(); it++)
                {
                    ImGui::TableNextRow();

                    ImGui::TableSetColumnIndex(0);

                    ImGui::Text("%08x, %s->%s, Count: %llu, %s", (size_t) it->first,
                                GetSourceString(it->second.captureInfo & 0xFF).c_str(),
                                GetDispatchString(it->second.captureInfo & 0xFF00).c_str(), it->second.usageCount,
                                MenuLocale::Text(it->second.enabled ? "Active" : "Passive"));

                    ImGui::TableSetColumnIndex(1);

                    btnCount++;
                    std::string text;

                    if (it->second.enabled)
                        text = StrFmt("Disable##%d", btnCount);
                    else
                        text = StrFmt("Enable##%d", btnCount);

                    if (ImGui::Button(text.c_str()))
                    {
                        LOG_DEBUG("HUDless {:X}: {}", (size_t) it->first,
                                  it->second.enabled ? "Disabling" : "Enabling");
                        it->second.enabled = !it->second.enabled;
                    }
                }

                ImGui::EndTable();
            }

            if (ImGui::Button("Clear##4"))
            {
                LOG_DEBUG("Clearing captured HUDless resources");
                state.clearCapturedHudlesses = true;
            }

            ImGui::SameLine(0.0f, 8.0f);

            if (ImGui::Button("Close##4"))
                _showHudlessWindow = false;

            ImGui::End();
        }
    }
}

// The OpenNR Discord and the installer's GitHub, at the top left of every page.
static void MainMenuLinks()
{
    auto link = [](const char* label, const char* url, const char* tip)
    {
        if (ImGui::Button(label))
            ImGui::GetPlatformIO().Platform_OpenInShellFn(ImGui::GetCurrentContext(), url);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", tip);
    };
    link("QQ群", "https://qm.qq.com/q/97MGmOnoJ2", "加入柠檬 QQ 群");
    ImGui::SameLine();
    link("下载地址", "https://pan.quark.cn/s/8ddf4723f483?pwd=8Fdq", "打开柠檬夸克网盘下载地址");
    ImGui::SameLine();
    link("GitHub", "https://github.com/a756598009-cmyk/AMD-DLSS5-NR-30X-OptiScaler-installer", "OpenNR 安装器项目");
}

// The menu's own title bar, a fifth taller than ImGui's and across the whole menu, docked or floating (the dock node
// shows no tab bar): dragging it moves the floating menu, or takes the docked one out of its node and moves it.
static constexpr const char* kMenuTitleName = "AMD-DLSS5-NR-30X-OptiScalerv24.2-ninmeng-完全免费";

static void MainMenuTitleBar(const std::string& title)
{
    ImGuiWindow* const window = ImGui::GetCurrentWindow();
    const ImGuiStyle& style = ImGui::GetStyle();
    const float height = (ImGui::GetFontSize() + style.FramePadding.y * 2.0f) * 1.2f;
    const ImVec2 min = window->Pos;
    const ImVec2 max(window->Pos.x + window->Size.x, window->Pos.y + height);

    ImGui::PushClipRect(min, max, false);
    const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    window->DrawList->AddRectFilled(min, max, ImGui::GetColorU32(focused ? ImGuiCol_TitleBgActive : ImGuiCol_TitleBg),
                                    window->DockIsActive ? 0.0f : window->WindowRounding, ImDrawFlags_RoundCornersTop);
    // "OpenNR v<version> OptiScaler" in bold, the game after it as it is. No bold face is loaded: the name is drawn
    // twice, a pixel apart.
    static const std::string name = kMenuTitleName;
    const size_t bold = title.rfind(name, 0) == 0 ? name.size() : 0;
    const ImU32 text = ImGui::GetColorU32(ImGuiCol_Text);
    const ImVec2 at(min.x + style.FramePadding.x, min.y + (height - ImGui::GetFontSize()) * 0.5f);
    const float thick = std::max(1.0f, std::round(ImGui::GetFontSize() / 16.0f));
    window->DrawList->AddText(at, text, title.c_str(), title.c_str() + bold);
    window->DrawList->AddText(ImVec2(at.x + thick, at.y), text, title.c_str(), title.c_str() + bold);
    const float after = bold ? ImGui::CalcTextSize(title.c_str(), title.c_str() + bold).x + thick : 0.0f;
    window->DrawList->AddText(ImVec2(at.x + after, at.y), text, title.c_str() + bold);
    ImGui::SetCursorScreenPos(min);
    ImGui::InvisibleButton("##menu_title", ImVec2(window->Size.x, height));
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
    {
        // Docked, the window itself is taken out, as a tab dragged off its node is; its node moved instead would
        // float with the menu still docked in it, square and ImGui's.
        if (window->DockIsActive)
            ImGui::DockContextQueueUndockWindow(GImGui, window);
        ImGui::StartMouseMovingWindow(window);
    }
    ImGui::PopClipRect();
    ImGui::SetCursorScreenPos(ImVec2(min.x + style.WindowPadding.x, max.y + style.WindowPadding.y));
}

void MenuCommon::RenderMainMenuWindow(RenderMenuContext& ctx)
{
    auto& state = ctx.state;
    auto config = ctx.config;
    auto& io = ctx.io;
    auto& frameTime = ctx.frameTime;
    auto& frameRate = ctx.frameRate;
    auto& frameTimesCalculated = ctx.frameTimesCalculated;
    auto& menuResScale = ctx.menuResScale;

    if (!_isVisible)
        return;

    // Check for GPU support once and reuse the result in all menu sections.
    // DXVK might call Vulkan device creation, which would destroy our objects.
    State::Instance().vulkanSkipHooks = true;
    ctx.primaryGpu =
        std::make_unique<std::decay_t<decltype(IdentifyGpu::getPrimaryGpu())>>(IdentifyGpu::getPrimaryGpu());
    State::Instance().vulkanSkipHooks = false;

    // Overlay font
    if (config->UseHQFont.value_or_default())
        ImGui::PushFontSize(std::round(menuResScale * fontSize));

    // If overlay is not visible frame needs to be inited
    if (!frameTimesCalculated)
    {
        float frameCnt = 0;
        frameTime = 0;
        for (size_t i = 299; i > 199; i--)
        {
            if (state.frameTimes[i] > 0.0)
            {
                frameTime += state.frameTimes[i];
                frameCnt++;
            }
        }

        frameTime /= frameCnt;
        frameRate = 1000.0 / frameTime;
    }

    ImGuiWindowFlags flags = 0;
    flags |= ImGuiWindowFlags_NoSavedSettings;
    flags |= ImGuiWindowFlags_NoCollapse;
    // Resizable: click-and-drag the bottom-right grip.
    // Size is written to OptiScaler.ini (Menu Width/Height) when "Save Settings" is pressed.

    // Default: ~50% of the display on both axes. Prefer saved values when present.
    const float minMenuWidth = 280.0f * menuResScale;
    const float minMenuHeight = 200.0f * menuResScale;
    const float defaultMenuWidth =
        config->MenuWidth.has_value() ? config->MenuWidth.value() : (io.DisplaySize.x * 0.50f);
    const float defaultMenuHeight =
        config->MenuHeight.has_value() ? config->MenuHeight.value() : (io.DisplaySize.y * 0.50f);

    // Main menu window
    if (windowTitle.empty())
    {
        windowTitle = StrFmt("%s - %s %s %s %s", kMenuTitleName, state.gameExe.c_str(),
                             state.gameName.empty() ? "" : StrFmt("- %s", state.gameName.c_str()).c_str(),
                             (state.detectedQuirks.size() > 0) ? "(Q)" : "", state.isOptiPatcherSucceed ? "(OP)" : "");
    }

    // Docked as ReShade docks its overlay: an invisible host the size of the screen holds a dock space whose empty
    // centre leaves the game its input, and the menu, of a class of its own so nothing else docks there, sits in a
    // node on one side. Its title bar drags it out to float and onto an edge of the screen to dock it again; ImGui
    // keeps that, and MenuAnchor follows it after Begin. The layout is built from MenuAnchor when the menu first
    // shows and when the setting changes. The host goes before the menu's SetNextWindow* calls, which are the menu's.
    const ImGuiViewport* const viewport = ImGui::GetMainViewport();
    const ImGuiID dockId = ImGui::GetID("##OptiMenuDockSpace");
    ImGuiWindowClass menuClass;
    menuClass.ClassId = ImHashStr("OptiScalerMenu");
    menuClass.DockingAllowUnclassed = false;
    // No tab bar on its node: the menu's own title bar (MainMenuTitleBar) takes a docked menu out.
    menuClass.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags(ImGuiDockNodeFlags_NoTabBar);
    if (const int side = MenuDockSide(config->MenuAnchor.value_or_default());
        menuDockBuilt != side || !ImGui::DockBuilderGetNode(dockId))
    {
        ImGui::DockBuilderRemoveNode(dockId);
        ImGui::DockBuilderAddNode(dockId, ImGuiDockNodeFlags_DockSpace);
        ImGui::DockBuilderSetNodeSize(dockId, viewport->Size);
        if (side != 0)
        {
            const bool across = side == 5 || side == 6;
            const float ratio = std::clamp(across ? defaultMenuHeight / viewport->Size.y
                                                  : defaultMenuWidth / viewport->Size.x,
                                           0.2f, 0.8f);
            const ImGuiDir dir = side == 1 ? ImGuiDir_Left : side == 2 ? ImGuiDir_Right
                                 : side == 5 ? ImGuiDir_Up : ImGuiDir_Down;
            ImGuiID node = 0, rest = 0;
            ImGui::DockBuilderSplitNode(dockId, dir, ratio, &node, &rest);
            ImGui::DockBuilderDockWindow(windowTitle.c_str(), node);
        }
        ImGui::DockBuilderFinish(dockId);
        menuDockBuilt = side;
    }
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::Begin("##OptiMenuDockHost", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoBackground |
                     ImGuiWindowFlags_NoSavedSettings);
    ImGui::DockSpace(dockId, ImVec2(0.0f, 0.0f), ImGuiDockNodeFlags_PassthruCentralNode, &menuClass);
    ImGui::End();

    // First appearance / after load — keeps any size the user dragged to during the session
    // Never larger than the screen: a size saved on a bigger display would put the resize grip off it.
    const ImVec2 maxMenuSize(std::max(io.DisplaySize.x, minMenuWidth), std::max(io.DisplaySize.y, minMenuHeight));
    ImGui::SetNextWindowSize(
        ImVec2(std::min(defaultMenuWidth, maxMenuSize.x), std::min(defaultMenuHeight, maxMenuSize.y)),
        ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(minMenuWidth, minMenuHeight), maxMenuSize);

    ImGui::SetNextWindowClass(&menuClass);
    // Docked, square corners: the node's edges are the screen's, and rounded ones left gaps there.
    const bool docked = menuDockBuilt > 0;
    if (docked)
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    const bool menuOpen = ImGui::Begin(windowTitle.c_str(), NULL, flags | ImGuiWindowFlags_NoTitleBar);
    if (docked)
        ImGui::PopStyleVar();
    if (menuOpen)
    {
        MainMenuTitleBar(windowTitle);

        // Where ImGui has the menu now: in a node of the dock space (the side it fills), or floating. Dragged out
        // of its node it stays where it was put down rather than going back to the centre.
        ImGuiWindow* const menuWindow = ImGui::GetCurrentWindow();
        {
            int side = menuDockBuilt;
            if (menuWindow->DockId == 0)
                side = 0;
            else if (const ImGuiDockNode* node = ImGui::DockBuilderGetNode(menuWindow->DockId);
                     node != nullptr && node->Size.x > 0.0f && node->Size.y > 0.0f)
            {
                const ImVec2 centre(node->Pos.x + node->Size.x * 0.5f, node->Pos.y + node->Size.y * 0.5f);
                const ImVec2 middle(viewport->Pos.x + viewport->Size.x * 0.5f,
                                    viewport->Pos.y + viewport->Size.y * 0.5f);
                if (node->Size.x >= viewport->Size.x * 0.99f)
                    side = centre.y < middle.y ? 5 : 6;
                else
                    side = centre.x < middle.x ? 1 : 2;
            }
            if (side != menuDockBuilt)
            {
                if (side == 0)
                    lastPosition = { -800.0f, -800.0f };
                config->MenuAnchor = side;
                menuDockBuilt = side;
            }
        }

        // Keep live size in config so "Save Settings" can persist it; docked, the size is the node's, not the
        // menu's own.
        if (menuWindow->DockId == 0)
        {
            const ImVec2 sz = ImGui::GetWindowSize();
            config->MenuWidth = sz.x;
            config->MenuHeight = sz.y;
        }

        // Pinned footer: body scrolls; bottom bar sits on the last row with the resize grip.
        // One separator, the row of graphs and one control row (+ optional nvngx warning line).
        const float footerHeight =
            ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y + 4.0f + PerfRowHeight();

        // The sections down the left, held still; the page beside them scrolls.
        if (ImGui::BeginChild("##menu_tabs", ImVec2(MainMenuSideBarWidth(), -footerHeight), ImGuiChildFlags_Borders,
                              ImGuiWindowFlags_NoScrollbar))
            RenderMainMenuSideBar(ctx);
        ImGui::EndChild();
        ImGui::SameLine();

        if (ImGui::BeginChild("##menu_body", ImVec2(0.0f, -footerHeight), false))
        {
            // The community's links on every page, then which of the game's upscaler routes are present, then any
            // status message, then the page.
            MainMenuLinks();
            RenderMainMenuStatusPills(ctx);
            RenderMainMenuHeaderMessages(ctx);
            RenderMainMenuTabs(ctx);
        }
        ImGui::EndChild();

        // Footer is outside the child — always visible, no scroll needed.
        RenderMainMenuBottomBar(ctx);

        // Blurred game image behind the window, the semi transparent window background tints it
        if (_bgBlurTexture != ImTextureID_Invalid && config->MenuBlur.value_or_default() &&
            ImGui::GetStyleColorVec4(ImGuiCol_WindowBg).w < 1.0f)
        {
            const ImVec2 blurMin = ImGui::GetWindowPos();
            const ImVec2 blurMax = ImVec2(blurMin.x + ImGui::GetWindowWidth(), blurMin.y + ImGui::GetWindowHeight());
            const ImVec2 uvMul = ImVec2(_bgBlurUVScale.x / io.DisplaySize.x, _bgBlurUVScale.y / io.DisplaySize.y);

            ImGui::GetBackgroundDrawList()->AddImageRounded(
                _bgBlurTexture, blurMin, blurMax, ImVec2(blurMin.x * uvMul.x, blurMin.y * uvMul.y),
                ImVec2(blurMax.x * uvMul.x, blurMax.y * uvMul.y), IM_COL32_WHITE, ImGui::GetStyle().WindowRounding);

            _bgBlurUsed = true;
        }

        ImGui::End();
    }

    // Detached utility windows owned by the main menu.
    RenderMipmapBiasWindow(ctx, flags);
    RenderHudlessResourcesWindow(ctx, flags);
    RenderRRResourceInspectorWindow(ctx, flags);

    if (config->UseHQFont.value_or_default())
        ImGui::PopFontSize();
}

void KeyUp(UINT vKey)
{
    inputMenu = vKey == Config::Instance()->ShortcutKey.value_or_default();
    inputFps = vKey == Config::Instance()->FpsShortcutKey.value_or_default();
    inputFG = vKey == Config::Instance()->FGShortcutKey.value_or_default();
    inputFpsCycle = vKey == Config::Instance()->FpsCycleShortcutKey.value_or_default();
}

// The lamp, and only the lamp.
//
// Red for dark, green for full light, with its reading beside it. No status sentence: the whole
// point of a light meter is that it is read at a glance while playing, and a paragraph in the corner
// of somebody's game is not that. Everything wordy lives in the menu, which is where someone has
// already decided to stop and read.
//
// Drawn only when its own setting is on. An overlay that appears because a scan happens to be
// running is an overlay nobody asked for.
void RenderExposureScanIndicator(float alpha)
{
    using DlssNr::ExposureScan::Verdict;

    if (!Config::Instance()->DlssNrScanMeter.value_or_default())
        return;

    if (DlssNr::ExposureScan::Where() == Verdict::Off)
        return;

    int which = 0;
    float low = 0.0f, high = 0.0f;
    const float now = DlssNr::ExposureScan::BestValue(&which, &low, &high);

    // Nothing found yet, or no range to place it in: a dim lamp, which says "watching, no reading"
    // without saying it in words.
    const bool reading = now > 0.0f && high > low;

    float lit = 0.0f;

    if (reading)
    {
        // An exposure falls as the scene brightens, so the value reads backwards unless the buffer
        // holds the reciprocal -- the same question the anchor asks, answered from the same setting,
        // because a lamp contradicting the picture would be worse than no lamp.
        lit = (high - now) / (high - low);

        if (Config::Instance()->DlssNrScanInverted.value_or_default())
            lit = 1.0f - lit;

        lit = lit < 0.0f ? 0.0f : (lit > 1.0f ? 1.0f : lit);
    }

    // Red to amber to green. A straight red-to-green fade passes through a muddy brown at the
    // midpoint, and the midpoint is where most of a session is spent.
    const ImVec4 dark(0.90f, 0.22f, 0.20f, 1.0f);
    const ImVec4 mid(0.95f, 0.75f, 0.20f, 1.0f);
    const ImVec4 bright(0.35f, 0.88f, 0.38f, 1.0f);
    const ImVec4 idle(0.45f, 0.45f, 0.45f, 1.0f);

    ImVec4 lamp = idle;

    if (reading)
    {
        const float t = lit < 0.5f ? lit * 2.0f : (lit - 0.5f) * 2.0f;
        const ImVec4& a = lit < 0.5f ? dark : mid;
        const ImVec4& b = lit < 0.5f ? mid : bright;
        lamp = ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, 1.0f);
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - 12.0f, vp->WorkPos.y + 12.0f), ImGuiCond_Always,
                            ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowBgAlpha(alpha);

    if (ImGui::Begin("DlssNrExposureScan", nullptr,
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDecoration |
                         ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing |
                         ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove))
    {
        const float r = ImGui::GetFontSize() * 0.38f;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const ImVec2 centre(at.x + r, at.y + ImGui::GetTextLineHeight() * 0.5f);

        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddCircleFilled(centre, r, ImGui::GetColorU32(lamp), 20);
        draw->AddCircle(centre, r, ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, 0.6f)), 20, 1.5f);

        ImGui::Dummy(ImVec2(r * 2.0f + 6.0f, ImGui::GetTextLineHeight()));
        ImGui::SameLine();

        if (reading)
            ImGui::TextColored(lamp, "%3.0f%%  %.5f", lit * 100.0f, now);
        else
            ImGui::TextColored(idle, "--");
    }

    ImGui::End();
}

bool MenuCommon::RenderMenu()
{
    if (!_isInited)
        return false;

    RenderMenuContext ctx { State::Instance(), Config::Instance(), ImGui::GetIO() };
    ctx.now = Util::MillisecondsNow();
    ctx.currentFeature = ctx.state.currentFeature;

    // Applied here, the feature isn't safe to read from the plugin's thread, kept until there is one
    if (ctx.currentFeature != nullptr && PluginApi::TakeReInitRequest())
        ReInitUpscaler();

    // 1) Collect timing and input state before any ImGui drawing.
    UpdateRenderTiming(ctx);
    UpdateMenuInputMode(ctx);
    HandleMenuShortcuts(ctx);

    // 2) Prepare one-shot notifications and start a new ImGui frame only when needed.
    UpdateVersionAndStartupNotifications(ctx);
    BeginMenuFrameIfNeeded(ctx);
    OptiInput::EndFrame(_isVisible);

    // 3) Draw lightweight overlay windows first, preserving the original order.
    ctx.menuResScale = MenuResolutionScale(ctx.io);

    // The overlays share the style with the menu, so it's scaled before them even when the menu is closed
    if (ctx.newFrame && lastMenuScale != ctx.menuResScale)
    {
        lastMenuScale = ctx.menuResScale;

        // if UI scale is changed rescale the style
        ImGuiStyle& style = ImGui::GetStyle();
        ImGuiStyle styleold = style; // Backup colors
        style = ImGuiStyle();        // IMPORTANT: ScaleAllSizes will change the original size,
                                     // so we should reset all style config

        ApplyThemeStyle();

        style.ScaleAllSizes(ctx.menuResScale);
        style.MouseCursorScale = 1.0f;
        CopyMemory(style.Colors, styleold.Colors, sizeof(style.Colors)); // Restore colors
    }

    RenderSplashWindow(ctx);
    RenderNotifications(ctx);
    UpdateFrameTimeAverages(ctx);
    RenderPerformanceOverlay(ctx);
    UpdateBenchmark(ctx);
    RenderExposureScanIndicator(ctx.config->FpsOverlayAlpha.value_or_default());

    // 4) Draw the full settings menu last so popups and child windows keep their existing behavior.
    RenderMainMenuWindow(ctx);
    RenderBenchmark(ctx);

    if (ctx.newFrame)
        ImGui::EndFrame();

    return ctx.newFrame;
}

void MenuCommon::Init(HWND InHwnd, bool isUWP)
{
    // Reset shutdown flag in case of re-init
    State::Instance().isShuttingDown = false;

    HWND oldHandle = nullptr;

    if (_handle != nullptr)
    {
        oldHandle = _handle;
        LOG_DEBUG("Old Handle: {:X}, ImGui Handle: {:X}", (size_t) oldHandle,
                  (size_t) ImGui::GetMainViewport()->PlatformHandleRaw);
    }

    _handle = InHwnd;
    _isVisible = false;
    _isUWP = isUWP;
    lastPosition = { -1000.0f, -1000.0f };
    menuDockBuilt = -1;

    LOG_DEBUG("Handle: {0:X}", (size_t) _handle);

    // In case d3d12 wasn't yet used up to this point, try to update GPU info late here
    IdentifyGpu::updateD3d12Capabilities();

    // Setup Dear ImGui context
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();

    ImGuiIO& io = ImGui::GetIO();
    (void) io;

    hasGamepad = (io.BackendFlags | ImGuiBackendFlags_HasGamepad) > 0;
    io.BackendFlags &= 30;
    io.ConfigFlags = ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoMouseCursorChange | ImGuiConfigFlags_NoKeyboard |
                          ImGuiConfigFlags_DockingEnable;

    io.MouseDrawCursor = _isVisible;
    io.WantCaptureKeyboard = _isVisible;
    io.WantCaptureMouse = _isVisible;
    io.WantSetMousePos = _isVisible;

    io.IniFilename = io.LogFilename = nullptr;

    bool initResult = false;

    if (io.BackendPlatformUserData == nullptr)
    {
        if (!isUWP)
        {
            initResult = ImGui_ImplWin32_Init(InHwnd);
            LOG_DEBUG("ImGui_ImplWin32_Init result: {0}", initResult);
        }
        else
        {
            initResult = ImGui_ImplUwp_Init(InHwnd);
            ImGui_BindUwpKeyUp(KeyUp);
            LOG_DEBUG("ImGui_ImplUwp_Init result: {0}", initResult);
        }
    }

    if (io.Fonts->Fonts.empty() && Config::Instance()->UseHQFont.value_or_default())
    {
        ImFontAtlas* atlas = io.Fonts;
        atlas->Clear();

        // This automatically becomes the next default font
        ImFontConfig fontConfig;

        if (Config::Instance()->FontSize.has_value())
            fontSize = Config::Instance()->FontSize.value();

        if (Config::Instance()->TTFFontPath.has_value())
        {
            io.FontDefault =
                atlas->AddFontFromFileTTF(wstring_to_string(Config::Instance()->TTFFontPath.value()).c_str(), fontSize,
                                          &fontConfig, io.Fonts->GetGlyphRangesDefault());
        }
        else
        {
            io.FontDefault = atlas->AddFontFromMemoryCompressedBase85TTF(hack_compressed_compressed_data_base85,
                                                                         fontSize, &fontConfig);
        }
    }

    MenuLocale::Request(Config::Instance()->MenuLanguage.value_or("auto").c_str());

    if (!Config::Instance()->OverlayMenu.value_or_default())
    {
        _hdrTonemapApplied = false;
    }

    DWORD hwndPid = 0;
    DWORD hwndTid = GetWindowThreadProcessId(_handle, &hwndPid);

    LOG_DEBUG("HWND: {:X}, IsWindow: {}, HWND PID: {}, Current PID: {}, HWND TID: {}, Current TID: {}",
              (ULONG64) _handle, IsWindow(_handle), hwndPid, GetCurrentProcessId(), hwndTid, GetCurrentThreadId());

    OptiInput::Initialize(_handle, isUWP);

    ApplyThemeStyle();
    _isInited = true;
}

void MenuCommon::Shutdown()
{
    if (!MenuCommon::_isInited)
        return;

    // if (_oWndProc != nullptr)
    //{
    //     auto handle = (HWND) ImGui::GetMainViewport()->PlatformHandleRaw;
    //     SetLastError(0);
    //     auto restoreResult = SetWindowLongPtr(handle, GWLP_WNDPROC, (LONG_PTR) _oWndProc);
    //     auto error = GetLastError();

    //    if (restoreResult == 0 && error != 0)
    //    {
    //        LOG_ERROR("Failed to restore old WndProc. Error: {:X}", error);
    //    }

    //    _oWndProc = nullptr;
    //}

    if (!_isUWP)
        ImGui_ImplWin32_Shutdown();
    else
        ImGui_ImplUwp_Shutdown();

    ImGui::DestroyContext();

    // The font was in the destroyed context's atlas
    gOverlayFont = nullptr;
    gOverlayFontName.clear();
    gOverlayLetterSpacing = 0.0f;

    _handle = nullptr;
    _isInited = false;
    _isVisible = false;
}

void MenuCommon::HideMenu()
{
    if (!_isVisible)
        return;

    _isVisible = false;

    ImGuiIO& io = ImGui::GetIO();
    (void) io;

    _showMipmapCalcWindow = false;
    _showHudlessWindow = false;

    io.MouseDrawCursor = _isVisible;
    io.WantCaptureKeyboard = _isVisible;
    io.WantCaptureMouse = _isVisible;
}
