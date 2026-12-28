#include "pch.h"
#include "ll_antilag2.h"
#include <nvapi/fakenvapi/log.h>
#include <Util.h>
#include <hooks/Amdxc64_Hooks.h>
#include <hooks/Reflex_Hooks.h>
#include <chrono>
#include <framegen/openfg/OpenFG_Pacer.h>

inline HRESULT AntiLag2::al2_sleep()
{
    int max_fps = 0;

    // TODO: test more, config for this?

    // if (effective_fg_state && minimum_interval_us != 0) {
    //     static uint64_t previous_frame_time = 0;
    //     uint64_t current_time = Util::GetTimestamp();
    //     uint64_t frame_time = current_time - previous_frame_time;
    //     if (frame_time < 1000 * minimum_interval_us) {
    //         if (auto res = eepy(minimum_interval_us * 1000 - frame_time); res)
    //             LOG_ERROR("Sleep command failed: {}", res);
    //     }
    //     previous_frame_time = Util::GetTimestamp();
    // } else {
    //     max_fps = minimum_interval_us > 0 ? (int) std::round(1000000.0f / minimum_interval_us) : 0;
    // }
    max_fps = minimum_interval_us > 0 ? (int) std::round(1000000.0f / minimum_interval_us) : 0;

    HRESULT result = {};

    // OpenFG 4X and up: no latency sleep at the start of the game's frame unless asked for (the driver's sleep held the
    // game ~190 ms every few seconds there, test 15); an fps limit set through it stays
    bool enabled = is_enabled();
    // (under the game's DLSS-FG "4X" means the pacer is in charge: from 3 generated frames, or from 1 with ReShade
    // loaded by OptiScaler; PacerOwnFrames is 0 below that)
    const bool at4X = OpenFG::PacerOwnFrames() >= (OpenFG::PacerFed() ? 3u : 1u) || OpenFG::PacerOwnRecently() ||
                      OpenFG::PacerDynamic() ||
                      (State::Instance().openFgActive && ReflexHooks::dlssgFrameCountToGenerate() >= 3);

    // OpenFGAntiLagAt4X on: the first two holds over 2.5 real frames (and 40 ms) within 10 s turn the driver's sleep off
    // at 4X+ for the rest of the session (what test 15/16 saw: ~190 ms every few seconds), said in the log
    static bool al2At4XGaveUp = false;
    static std::chrono::steady_clock::time_point lastLongHold {};
    static std::chrono::steady_clock::time_point holds[5] {};
    static uint32_t holdNext = 0;
    const bool wanted4X = Config::Instance()->OpenFGAntiLagAt4X.value_or_default();

    if (enabled && at4X && (!wanted4X || al2At4XGaveUp))
        enabled = false;

    // for the pacer's frame brake line (one line with the brake, every 5 s)
    if (is_enabled() && at4X)
        OpenFG::PacerAntiLagAt4X(al2At4XGaveUp ? 2 : wanted4X ? 1 : 0);

    const auto start = std::chrono::steady_clock::now();

    // with the driver's sleep off at 4X+ OptiScaler's frame brake sleeps here instead (OpenFGFrameBrake, off by default);
    // with it on the pacer only learns the game sleeps here (no brake at the FFX swapchain's present then)
    if (is_enabled() && at4X)
        OpenFG::PacerFrameStart(!enabled);

    if (dx12_ctx.m_pAntiLagAPI)
        result = AMD::AntiLag2DX12::Update(&dx12_ctx, enabled, max_fps);
    else if (dx11_ctx.m_pAntiLagAPI)
        result = AMD::AntiLag2DX11::Update(&dx11_ctx, enabled, max_fps);

    // a long sleep there holds the game's frame: say so
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

    const double interval = OpenFG::PacerRealInterval();

    if (enabled && at4X && ms > std::max(40.0, 2.5 * interval))
    {
        if (lastLongHold.time_since_epoch().count() != 0 && start - lastLongHold < std::chrono::seconds(10))
        {
            al2At4XGaveUp = true;
            const auto why = std::format("second hold over 2.5 real frames within 10 s ({:.1f} ms, real frame {:.1f} ms)",
                                         ms, interval);
            OpenFG::PacerAntiLagAt4X(2, why.c_str());
            LOG_WARN("Anti-Lag 2: {} at OpenFG 4X+, its sleep stays off at 4X+ for this session", why);
        }

        lastLongHold = start;
    }
    // Shorter holds that still take more than a real frame and a half, again and again (5 within 10 s): the driver's
    // sleep is not just taking the queue off (at most about one frame), it holds the game. Off the same way.
    else if (enabled && at4X && interval > 0.0 && ms > 1.5 * interval)
    {
        const auto oldest = holds[holdNext % 5];
        holds[holdNext++ % 5] = start;

        if (oldest.time_since_epoch().count() != 0 && start - oldest < std::chrono::seconds(10))
        {
            al2At4XGaveUp = true;
            const auto why = std::format("5 holds over 1.5 real frames within 10 s (last {:.1f} ms, real frame {:.1f} ms)",
                                         ms, interval);
            OpenFG::PacerAntiLagAt4X(2, why.c_str());
            LOG_WARN("Anti-Lag 2: {} at OpenFG 4X+, its sleep stays off at 4X+ for this session", why);
        }
    }
    static int logged = 0;
    if (ms > 40.0 && logged < 30)
    {
        ++logged;
        LOG_WARN("Anti-Lag 2 Update held the game thread {:.1f} ms (enabled {}, max fps {}, generated per real {})", ms,
                 enabled, max_fps, ReflexHooks::dlssgFrameCountToGenerate());
    }

    // How long the game's frame start waits in Anti-Lag 2, every 5 s while OpenFG runs: the part of the input
    // latency it takes off (the pacer's "game present -> real shown" starts after it, so it can't show it). For the
    // OpenFGAntiLagAt4X A/B in game.
    if (State::Instance().openFgActive)
    {
        static auto windowStart = start;
        static double sum = 0.0, worst = 0.0;
        static uint32_t calls = 0, sleeping = 0;
        sum += ms;
        worst = std::max(worst, ms);
        ++calls;
        sleeping += enabled ? 1u : 0u;
        const double window = std::chrono::duration<double>(std::chrono::steady_clock::now() - windowStart).count();

        if (window >= 5.0)
        {
            LOG_INFO("Anti-Lag 2: last {:.1f} s, {} frames, frame start held avg {:.2f} ms max {:.1f}, sleep on in {} "
                     "(OpenFG {} generated per real, OpenFGAntiLagAt4X {})",
                     window, calls, sum / calls, worst, sleeping, OpenFG::PacerOwnFrames(),
                     Config::Instance()->OpenFGAntiLagAt4X.value_or_default());
            windowStart = std::chrono::steady_clock::now();
            sum = worst = 0.0;
            calls = sleeping = 0;
        }
    }

    // log_event("al2_sleep", "{}", Util::GetTimestamp() - pre_sleep);

    LOG_TRACE_LOWLATENCY("FSR Anti-Lag 2.0 Call Spot: {}",
                         current_call_spot == CallSpot::SimulationStart ? "SimulationStart" : "SleepCall");

    return result;
}

// HACK: To make AL2 somewhat work with MFG
void AntiLag2::set_fg_type(bool interpolated, uint64_t frame_id)
{
    const bool afterGenerated = std::exchange(previous_interpolated, interpolated);

    if (afterGenerated || interpolated)
        AMD::AntiLag2DX12::SetFrameGenFrameType(&dx12_ctx, true);

    if (afterGenerated || !interpolated)
        AMD::AntiLag2DX12::SetFrameGenFrameType(&dx12_ctx, false);
}

bool AntiLag2::init(IUnknown* pDevice)
{
    if (!dx12_ctx.m_pAntiLagAPI && !dx11_ctx.m_pAntiLagAPI && pDevice)
    {
        // Specifically for Linux where the amdxc64.dll may not be loaded yet
        {
            std::scoped_lock lock(amdxc64_load_mutex);
            LoadLibraryA("amdxc64.dll");
            amdxc64_load_times++;
        }

        HRESULT hr = pDevice->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(&dx12_device));
        if (hr == S_OK)
        {
            Amdxc64Hooks::giveGameAl2Proxy = false;
            ScopedSkipVulkanHooks skipVulkanHooks {};
            HRESULT init_return = AMD::AntiLag2DX12::Initialize(&dx12_ctx, dx12_device);
            Amdxc64Hooks::giveGameAl2Proxy = true;
            if (init_return == S_OK)
            {
                LOG_INFO("FSR Anti-Lag 2.0 DX12 initialized");
                return true;
            }
            else
            {
                LOG_INFO("FSR Anti-Lag 2.0 DX12 initialization failed");

                if (Util::IsWine())
                    LOG_WARN("Anti-Lag 2 under Wine/Proton: Proton's amdxc64 gave no Anti-Lag interface (needs a "
                             "vkd3d-proton with VK_AMD_anti_lag; PROTON_FSR4_UPGRADE turns it off), LatencyFlex instead");
                dx12_device->Release();
                dx12_device = nullptr;
            }
        }
        else
        {
            // dxvk + windows, antilag2 dx11 calls vkCreateDevice late and kills the overlay
            ScopedSkipVulkanHooks skipVulkanHooks {};
            HRESULT init_return = AMD::AntiLag2DX11::Initialize(&dx11_ctx);
            if (init_return == S_OK)
            {
                LOG_INFO("FSR Anti-Lag 2.0 DX11 initialized");
                return true;
            }
            else
            {
                LOG_INFO("FSR Anti-Lag 2.0 DX11 initialization failed");
            }
        }
    }
    else
    {
        LOG_WARN("Initialization of FSR Anti-Lag 2.0 was attempted while the context is not null");
    }

    return false;
}

void AntiLag2::deinit()
{
    if (dx12_ctx.m_pAntiLagAPI)
    {
        // WAR for AL2 not deiniting properly when it's enabled
        AMD::AntiLag2DX12::Update(&dx12_ctx, false, 0);

        if (!AMD::AntiLag2DX12::DeInitialize(&dx12_ctx))
            LOG_INFO("FSR Anti-Lag 2.0 DX12 deinitialized");
    }

    // Held while the context lives
    if (dx12_device != nullptr)
    {
        dx12_device->Release();
        dx12_device = nullptr;
    }

    if (dx11_ctx.m_pAntiLagAPI && !AMD::AntiLag2DX11::DeInitialize(&dx11_ctx))
        LOG_INFO("FSR Anti-Lag 2.0 DX11 deinitialized");

    // AntiLag 2 calls run in amdxc64, unloaded only after them
    {
        std::scoped_lock lock(amdxc64_load_mutex);

        const auto module = GetModuleHandleA("amdxc64.dll");
        for (uint64_t i = 0; i < amdxc64_load_times; i++)
            FreeLibrary(module);

        amdxc64_load_times = 0;
    }
}

void* AntiLag2::get_tech_context()
{
    if (dx12_ctx.m_pAntiLagAPI)
        return &dx12_ctx;
    else if (dx11_ctx.m_pAntiLagAPI)
        return &dx11_ctx;

    return nullptr;
}

void AntiLag2::get_sleep_status(SleepParams* sleep_params)
{
    sleep_params->low_latency_enabled = is_enabled();
    sleep_params->fullscreen_vrr = true;
    sleep_params->control_panel_vsync_override = false;
}

void AntiLag2::set_sleep_mode(SleepMode* sleep_mode)
{
    // UNUSED:
    // low_latency_boost
    // use_markers_to_optimize

    low_latency_enabled = sleep_mode->low_latency_enabled;
    minimum_interval_us =
        sleep_mode->minimum_interval_us; // don't convert to fps due to fg fps limit fallback using intervals
}

void AntiLag2::sleep(std::optional<uint32_t> frame_id)
{
    last_sleep_framecount = simulation_framecount;

    // Inputs that only sleep (OptiScaler's present markers) never send a simulation start to switch with
    if (simulation_framecount == 0)
        current_call_spot = CallSpot::SleepCall;

    if (current_call_spot == CallSpot::SleepCall)
        al2_sleep();
}

void AntiLag2::set_marker(IUnknown* pDevice, const MarkerParams& marker_params)
{
    switch (marker_params.marker_type)
    {
    case MarkerType::SIMULATION_START:
        simulation_framecount++;

        if (last_sleep_framecount + call_spot_switch_threshold < simulation_framecount)
            current_call_spot = CallSpot::SimulationStart;
        else
            current_call_spot = CallSpot::SleepCall;

        if (current_call_spot == CallSpot::SimulationStart)
            al2_sleep();
        break;

    case MarkerType::PRESENT_START:
        AMD::AntiLag2DX12::MarkEndOfFrameRendering(&dx12_ctx);
        last_present_marker_framecount = State::Instance().frameCount;
        break;
    }
}

void AntiLag2::set_async_marker(IUnknown* pCommandQueue, const MarkerParams& marker_params)
{
    if (marker_params.marker_type == MarkerType::OUT_OF_BAND_PRESENT_START)
    {
        // A repeated frame id means an interpolated frame only while the game's markers advance it. When frame generation
        // stops, the game's markers can stop with it (DLSSG output's Reflex) and the id freezes: every present was then
        // marked interpolated and the driver held each one about 100 ms (The Sims 4, RX 9070 XT).
        const bool presentMarkersStalled =
            last_present_marker_framecount != 0 &&
            State::Instance().frameCount > last_present_marker_framecount + present_marker_stall_threshold;

        // Anti-Lag 2's frame generation type knows one interpolated frame between real ones (FSR FG). Under a game's
        // multi frame DLSS-FG (Streamline repeats the frame id for every generated present) the driver held the presents
        // about 100 ms each and the game fell to a few frames per second, staying there (Cyberpunk, OpenFG 3X/4X, RX 9070
        // XT); with more than one generated frame per real one every present goes as a real frame.
        // While the OpenFG pacer presents (4X+) and for 3 s after (leaving 4X+ for 2X), every present stays real too:
        // marked interpolated here, after the pacer's own declaration, its presents went into the driver's wait while
        // Streamline's thread was held on them, ~200 ms on going back to 2X (test 24)
        // The same for 3 s after any multiplier change (2X -> 3X: the first 3X presents of Streamline's waited the
        // driver's 200 ms with its pacing thread inside them, test 24 21:35:12 / 21:36:28 / 21:39:54)
        const bool pacer =
            OpenFG::PacerOwnFrames() >= (OpenFG::PacerFed() ? 3u : 1u) || OpenFG::PacerOwnRecently() ||
            OpenFG::MultiplierChangedRecently() || OpenFG::PacerDynamic();
        const bool multiFrame = ReflexHooks::dlssgFrameCountToGenerate() > 1 || pacer;

        // A present with the previous one's frame id is a generated frame
        const bool repeated = previous_oob_frame_id == marker_params.frame_id && !presentMarkersStalled;

        // 4X and up: the driver's Anti-Lag waits inside every Present, up to 200 ms, for the GPU to reach the first work
        // of one of the last 6 presents (amdxc64, OpenFG FASE10-PACING), unless frame generation was declared within
        // the last 4 presents and this one is real. 4+ presents per real frame fit 6 presents in under 2 real frames
        // and it stalled. So each present declares frame generation (an interpolated type, which only arms that
        // countdown) and then goes as real. 2X / 3X stay as they were.
        if (ReflexHooks::dlssgFrameCountToGenerate() >= 3 || pacer)
            set_fg_type(true, marker_params.frame_id);

        set_fg_type(!multiFrame && marker_params.interpolated.value_or(repeated), marker_params.frame_id);
        previous_oob_frame_id = marker_params.frame_id;
    }
}
