#include "pch.h"
#include "Selector.h"
#include "../submission/LiveLists.h"
#include <Config.h>
#include <State.h>
#include <Util.h>
#include <misc/IdentifyGpu.h>
#include <atomic>
#include <filesystem>

namespace DlssNr::Backend
{
namespace
{
// NrBackend as the game started with it. Each backend installs its own D3D12 hooks as the device is
// created, so a value changed in the menu applies from the next launch, never to this session.
const std::optional<std::string>& LaunchValue()
{
    static const std::optional<std::string> value =
        Config::Instance()->NrBackend.has_value() ? std::optional(Config::Instance()->NrBackend.value()) : std::nullopt;
    return value;
}
} // namespace

Kind RequestedKind()
{
    const auto& raw = LaunchValue();
    return raw ? ParseKind(*raw) : Kind::Daniel;
}

const wchar_t* LmxxfRuntimeFile()
{
    const auto& raw = LaunchValue();
    const bool rdna2 = raw && (_stricmp(raw->c_str(), "rdna2") == 0 || _stricmp(raw->c_str(), "hexneural") == 0);
    return rdna2 ? L"Rdna2NrRuntime.dll" : L"LmxxfNrRuntime.dll";
}

static Kind KindFromConfig()
{
    const auto requested = RequestedKind();
    const auto& raw = LaunchValue();
    const bool isAuto = !raw || raw->empty() || (_stricmp(raw->c_str(), "auto") == 0);
    if (isAuto)
    {
        std::error_code ec;
        const auto dir = Util::DllPath().parent_path();
        const bool hasDaniel = std::filesystem::exists(dir / L"dlssnr_amd_pass1.dll", ec);
        const bool hasLmxxf = std::filesystem::exists(dir / L"LmxxfNrRuntime.dll", ec);
        if (hasLmxxf && !hasDaniel && LmxxfWired())
            return Kind::Lmxxf;
    }
    return ActiveKind(requested);
}

// danielblnc and lmxxf (and rdna2, on lmxxf's interface) run on HIP, which Wine and Proton don't have
static bool NeedsHip(Kind kind) { return kind == Kind::Daniel || kind == Kind::Lmxxf; }

Kind ActiveKindFromConfig()
{
    const auto kind = KindFromConfig();
    if (!Util::IsWine() || !NeedsHip(kind))
        return kind;
    static std::atomic<bool> logged { false };
    if (!logged.exchange(true))
        LOG_WARN("NR runtime {}: not available on Linux (Wine/Proton has no HIP), NR stays off. mochizuki is the "
                 "runtime that can run here",
                 kind == Kind::Daniel ? "danielblnc" : "lmxxf");
    return Kind::Off;
}

const char* LinuxUnavailableNote()
{
    if (!Util::IsWine() || !NeedsHip(KindFromConfig()))
        return nullptr;
    return KindFromConfig() == Kind::Daniel
               ? "danielblnc is not available on Linux (it needs HIP, which Proton doesn't have). Pick mochizuki."
               : "lmxxf is not available on Linux (it needs HIP, which Proton doesn't have). Pick mochizuki.";
}

bool OpenNrRrSplits()
{
    // Under Proton the device can reach HookToDevice before hkD3D12CreateDevice ran the vkd3d-proton check (seen in
    // Cyberpunk with dxgi=n,b): run it here, or the flag still reads false and the game's lists get our proxy
    static const bool split = []
    {
        if (Util::IsWine())
            IdentifyGpu::updateD3d12Capabilities();
        return !IdentifyGpu::getPrimaryGpu().d3d12IsVkd3dProton;
    }();
    return split;
}

// The runtimes that run between the two halves of the game's command list need the split: lmxxf, mochizuki and
// OpenRR. Like NrBackend, OpenRR's and NR's Enabled count as the game started with them: NR off at launch leaves
// the game's lists alone until it is switched on (LiveLists.h, armed by AmdBridge). OpenRR is on by default, so it only
// counts with its runtime installed.
// Under Proton OpenRR does not arm them (vkd3d-proton), so mochizuki counts with NR off too: NR switched on in the
// menu then finds the split, as it does on Windows through OpenRR.
bool SubmissionHooksWanted()
{
    static const bool openNrRr = []
    {
        std::error_code ec;
        return Config::Instance()->OpenNrRrEnabled.value_or_default() &&
               std::filesystem::exists(Util::DllPath().parent_path() / L"OpenNrRrRuntime.dll", ec);
    }();
    static const bool nr = Config::Instance()->DlssNrEnabled.value_or_default();
    const auto kind = ActiveKindFromConfig();
    if (kind == Kind::Mochizuki && !nr && Util::IsWine())
    {
        static std::atomic<bool> logged { false };
        if (!logged.exchange(true))
            LOG_INFO("Proton: NrBackend=mochizuki with NR off at start: the submission hooks are armed anyway, so NR "
                     "can be switched on in the menu");
        return true;
    }
    return (nr && ((LmxxfWired() && kind == Kind::Lmxxf) || kind == Kind::Mochizuki)) ||
           (openNrRr && OpenNrRrSplits()) || Submission::Live::g_armed.load(std::memory_order_acquire);
}

bool PresentRuntimeSupported()
{
    const auto kind = ActiveKindFromConfig();
    return kind == Kind::Daniel || kind == Kind::Mochizuki;
}

MochizukiPlace MochizukiPlacementNow()
{
    static const MochizukiPlace asked = []
    {
        const auto key = Config::Instance()->MochizukiPlacement.value_or_default();
        return _stricmp(key.c_str(), "after") == 0     ? MochizukiPlace::AfterSr
               : _stricmp(key.c_str(), "present") == 0 ? MochizukiPlace::Present
                                                       : MochizukiPlace::BeforeSr;
    }();
    if (asked == MochizukiPlace::BeforeSr || ActiveKindFromConfig() != Kind::Mochizuki)
        return MochizukiPlace::BeforeSr;
    const auto& state = State::Instance();
    // Not selected: no present yet, or one that came through frame generation's hook, which only D3D12 games have.
    const bool d3d12 = state.swapchainApi == API::DX12 || state.swapchainApi == API::NotSelected;
    return d3d12 && state.swapchainInteropApi == SwapchainInteropApi::None ? asked : MochizukiPlace::BeforeSr;
}
} // namespace DlssNr::Backend
