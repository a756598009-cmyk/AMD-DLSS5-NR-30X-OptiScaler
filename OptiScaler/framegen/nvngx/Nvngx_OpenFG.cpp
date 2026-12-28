#include "pch.h"
#include "Nvngx_OpenFG.h"

#include <NVNGX_Parameter.h>
#include <framegen/openfg/OpenFG_Bridge.h>
#include <misc/DeferredRelease.h>
#include <hooks/Streamline_Hooks.h>
#include <hooks/Reflex_Hooks.h>
#include <framegen/openfg/OpenFG_Pacer.h>
#include <framegen/xefg/XeFG_DynamicCount.h>
#include <Util.h>
#include <chrono>

// As Streamline's DLSS-FG hands them over (the other replacements read them the same way)
constexpr auto BackbufferState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto InputState = D3D12_RESOURCE_STATE_COPY_DEST;
constexpr auto OutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

static void Copy(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, D3D12_RESOURCE_STATES dstState,
                 ID3D12Resource* src, D3D12_RESOURCE_STATES srcState)
{
    D3D12_RESOURCE_BARRIER barriers[2] {};
    UINT n = 0;

    auto add = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        if (from == to)
            return;

        barriers[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[n].Transition.pResource = r;
        barriers[n].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barriers[n].Transition.StateBefore = from;
        barriers[n].Transition.StateAfter = to;
        ++n;
    };

    add(dst, dstState, D3D12_RESOURCE_STATE_COPY_DEST);
    add(src, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE);

    if (n > 0)
        list->ResourceBarrier(n, barriers);

    list->CopyResource(dst, src);

    for (UINT i = 0; i < n; ++i)
        std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);

    if (n > 0)
        list->ResourceBarrier(n, barriers);
}

bool Nvngx_OpenFG::isDx12Available()
{
    return OpenFG::Installed();
}

static int MaxGeneratedSetting()
{
    return std::clamp(Config::Instance()->OpenFGMaxGenerated.value_or_default(), 1, (int) OpenFG::MaxGenerated);
}

int Nvngx_OpenFG::getMaxFakeFramesCount() { return MaxGeneratedSetting(); }

NVSDK_NGX_Result Nvngx_OpenFG::D3D12_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                          const NVSDK_NGX_Parameter* InParameters,
                                                          size_t* OutSizeInBytes)
{
    if (!OutSizeInBytes)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    *OutSizeInBytes = 0;
    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_OpenFG::D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                                   NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    if (!OutHandle || !InCmdList)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    if (InFeatureID != NVSDK_NGX_Feature_FrameGeneration)
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;

    ID3D12Device* device = nullptr;

    if (InCmdList->GetDevice(IID_PPV_ARGS(&device)) != S_OK)
        return NVSDK_NGX_Result_FAIL_PlatformError;

    auto* handle = new Nvngx_OpenFG_Handle();
    handle->Id = lastIdCreated++;
    handle->device = device;
    *OutHandle = (NVSDK_NGX_Handle*) handle;

    LOG_INFO("OpenFG: DLSS-FG feature created, Streamline presents");
    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_OpenFG::D3D12_ReleaseFeature(NVSDK_NGX_Handle* InHandle)
{
    auto* handle = (Nvngx_OpenFG_Handle*) InHandle;

    if (!handle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    handle->device->Release();
    delete handle;

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_OpenFG::D3D12_GetFeatureRequirements(IDXGIAdapter* Adapter,
                                                            const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                            NVSDK_NGX_FeatureRequirement* OutSupported)
{
    if (!OutSupported)
        return NVSDK_NGX_Result_Fail;

    OutSupported->FeatureSupported = NVSDK_NGX_FeatureSupportResult_Supported;
    OutSupported->MinHWArchitecture = 0x0;
    strcpy_s(OutSupported->MinOSVersion, "10.0.0");

    return NVSDK_NGX_Result_Success;
}

// What Evaluate got, logged for the first calls and whenever the multi frame shape changes: the parameter names and
// the matrix / MV conventions of this path are not confirmed in a game yet
// Real frames per second, from the index 1 calls (the FPS overlay's real part: the presented count can drop frames)
static std::atomic<float> s_realFps { 0.0f };
float Nvngx_OpenFG::RealFps() { return s_realFps.load(); }
static std::atomic<bool> s_generating { true };
bool Nvngx_OpenFG::Generating() { return s_generating.load(); }
static std::atomic<void*> s_lastList { nullptr };
void* Nvngx_OpenFG::LastList() { return s_lastList.load(); }

static void LogEvaluate(const Nvngx_OpenFG_Handle* h, NVSDK_NGX_Parameter* p, bool hasIndex, bool hasCount,
                        uint32_t index, uint32_t count, const OpenFG::FrameInputs& in, const float* ngxM,
                        const SLConstantsSnapshot& sl, ID3D12Resource* backbuffer, ID3D12Resource* output)
{
    auto desc = [](ID3D12Resource* r)
    {
        if (!r)
            return std::string("none");
        auto d = r->GetDesc();
        return std::format("{}x{} fmt {}", d.Width, d.Height, (int) d.Format);
    };
    float ngxScale[2] {};
    p->Get("DLSSG.MvecScaleX", &ngxScale[0]);
    p->Get("DLSSG.MvecScaleY", &ngxScale[1]);
    int countMax = -1;
    p->Get("DLSSG.MultiFrameCountMax", &countMax);
    const auto& c = sl.constants;
    LOG_INFO("OpenFG eval #{}: index {}{} count {}{} (max param {}, game set {}), backbuffer {}, output {}, depth {}, "
             "mv {}, hudless {}, ui {}, render {}x{}, mvScale ngx ({}, {}) sl ({}, {}) used ({}, {}), inverted {}, "
             "reset {}",
             h->evals, index, hasIndex ? "" : "?", count, hasCount ? "" : "?", countMax,
             State::Instance().dlssgLastSetFrames, desc(backbuffer), desc(output), desc(in.depth),
             desc(in.motionVectors), desc(in.hudless), desc(in.ui), in.renderWidth, in.renderHeight, ngxScale[0],
             ngxScale[1], c.mvecScale.x, c.mvecScale.y, in.mvScale[0], in.mvScale[1], in.invertedDepth, in.reset);
    auto row = [](const float* m)
    {
        if (!m)
            return std::string("none");
        return std::format("[{:.4g} {:.4g} {:.4g} {:.4g} | {:.4g} {:.4g} {:.4g} {:.4g} | {:.4g} {:.4g} {:.4g} {:.4g} | "
                           "{:.4g} {:.4g} {:.4g} {:.4g}]",
                           m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13],
                           m[14], m[15]);
    };
    LOG_INFO("OpenFG eval #{}: ClipToPrevClip ngx {} | sl (frame {}) {}", h->evals, row(ngxM), sl.frameIndex,
             sl.frameIndex != UINT32_MAX ? row(reinterpret_cast<const float*>(&c.clipToPrevClip))
                                         : std::string("none"));
}

NVSDK_NGX_Result Nvngx_OpenFG::D3D12_EvaluateFeature(ID3D12GraphicsCommandList* InCmdList,
                                                     const NVSDK_NGX_Handle* InFeatureHandle,
                                                     NVSDK_NGX_Parameter* InParameters,
                                                     PFN_NVSDK_NGX_ProgressCallback InCallback)
{
    auto* h = (Nvngx_OpenFG_Handle*) InFeatureHandle;

    if (!h || !InParameters || !InCmdList)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    const auto t0 = std::chrono::steady_clock::now();
    double inputsMs = 0.0;
    s_lastList = InCmdList;

    ID3D12Resource* backbuffer = nullptr;
    ID3D12Resource* output = nullptr;
    InParameters->Get("DLSSG.Backbuffer", &backbuffer);
    InParameters->Get("DLSSG.OutputInterpolated", &output);

    if (!backbuffer || !output)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    ClearDisableInterpolation(InCmdList, InParameters);

    // Evaluate k of N, one generated frame per call (as the DLSS-FG DLL: t = k / (N + 1), the real-frame work at the
    // first call). Without the parameters: calls on the same backbuffer are the next frames of the same real one, N the
    // multiplier the game set.
    uint32_t index = 1;
    uint32_t count = 1;
    const bool hasIndex = InParameters->Get("DLSSG.MultiFrameIndex", &index) == NVSDK_NGX_Result_Success;
    const bool hasCount = InParameters->Get("DLSSG.MultiFrameCount", &count) == NVSDK_NGX_Result_Success;

    if (!hasIndex)
        index = backbuffer == h->lastBackbuffer ? h->lastIndex + 1 : 1;

    if (!hasCount)
        count = (uint32_t) std::clamp(State::Instance().dlssgLastSetFrames, 1, (int) OpenFG::MaxGenerated);

    count = std::clamp<uint32_t>(std::max(count, index), 1, OpenFG::MaxGenerated);
    index = std::clamp<uint32_t>(index, 1, count);

    // the order Streamline calls in: 1..N per real frame; anything else is counted (a late or lost call recovers by
    // itself, the next index 1 starts a new real frame)
    const bool inOrder = index == 1 || (index == h->lastIndex + 1 && backbuffer == h->lastBackbuffer);
    if (!inOrder)
        ++h->outOfOrder;

    h->lastBackbuffer = backbuffer;
    h->lastIndex = index;
    ++h->evals;

    if (index == 1)
    {
        if (h->lastReal.time_since_epoch().count() != 0)
        {
            const double dt = std::chrono::duration<double>(t0 - h->lastReal).count();
            if (dt > 0.0 && dt < 1.0)
                h->realFps = h->realFps > 0.0 ? h->realFps * 0.95 + (1.0 / dt) * 0.05 : 1.0 / dt;
            else
                h->realFps = 0.0;
            s_realFps.store((float) h->realFps);
        }
        h->lastReal = t0;

        OpenFG::FrameInputs in {};
        InParameters->Get("DLSSG.Depth", &in.depth);
        InParameters->Get("DLSSG.MVecs", &in.motionVectors);
        InParameters->Get("DLSSG.HUDLess", &in.hudless);
        InParameters->Get("DLSSG.UI", &in.ui);
        in.depthState = in.motionVectorsState = in.hudlessState = in.uiState = InputState;
        InParameters->Get("DLSSG.DepthSubrectWidth", &in.renderWidth);
        InParameters->Get("DLSSG.DepthSubrectHeight", &in.renderHeight);

        uint32_t depthInverted = 0;
        uint32_t reset = 0;
        InParameters->Get("DLSSG.DepthInverted", &depthInverted);
        InParameters->Get("DLSSG.Reset", &reset);
        in.invertedDepth = depthInverted != 0;
        in.reset = reset != 0 && !Config::Instance()->FGSkipReset.value_or_default();
        in.keep = true;

        // MV scale from the game's Streamline constants: DLSSG.MvecScale is that scale times the render size (Cyberpunk:
        // (1280, 720) for (1, 1)), the image broke with it. The matrices are the same on both (test 3); the Streamline
        // ones are taken with the scale, the NGX ones only when the game sets no constants.
        void* ngxClipToPrevClip = nullptr;
        void* ngxPrevClipToClip = nullptr;
        InParameters->Get("DLSSG.ClipToPrevClip", &ngxClipToPrevClip);
        InParameters->Get("DLSSG.PrevClipToClip", &ngxPrevClipToClip);
        const auto sl = StreamlineHooks::getSLConstantsSnapshot();

        if (sl.frameIndex != UINT32_MAX)
        {
            memcpy(h->clipToPrevClip, &sl.constants.clipToPrevClip, sizeof(h->clipToPrevClip));
            memcpy(h->prevClipToClip, &sl.constants.prevClipToClip, sizeof(h->prevClipToClip));
            in.clipToPrevClip = h->clipToPrevClip;
            in.prevClipToClip = h->prevClipToClip;
            in.mvScale[0] = sl.constants.mvecScale.x;
            in.mvScale[1] = sl.constants.mvecScale.y;
            in.invertedDepth = sl.constants.depthInverted == sl::Boolean::eTrue;
        }
        else
        {
            in.clipToPrevClip = (const float*) ngxClipToPrevClip;
            in.prevClipToClip = (const float*) ngxPrevClipToClip;
            float scale[2] {};
            InParameters->Get("DLSSG.MvecScaleX", &scale[0]);
            InParameters->Get("DLSSG.MvecScaleY", &scale[1]);
            const auto mv = in.motionVectors ? in.motionVectors->GetDesc() : D3D12_RESOURCE_DESC {};
            const float w = in.renderWidth ? (float) in.renderWidth : (float) mv.Width;
            const float hgt = in.renderHeight ? (float) in.renderHeight : (float) mv.Height;
            in.mvScale[0] = w > 0 ? scale[0] / w : scale[0];
            in.mvScale[1] = hgt > 0 ? scale[1] / hgt : scale[1];
        }

        const uint32_t shape = count | (hasIndex ? 16u : 0u) | (hasCount ? 32u : 0u);
        if (h->evals <= 3 || shape != h->loggedShape || h->evals % 3000 == 0)
        {
            h->loggedShape = shape;
            LogEvaluate(h, InParameters, hasIndex, hasCount, index, count, in, (const float*) ngxClipToPrevClip, sl,
                        backbuffer, output);
        }

        const auto bbDesc = backbuffer->GetDesc();
        h->slot = h->realFrames++; // the bridge wraps it to its slots

        const auto ti = std::chrono::steady_clock::now();

        if (in.depth && in.motionVectors)
            OpenFG::RecordInputs(h->device, InCmdList, h->slot, (uint32_t) bbDesc.Width, bbDesc.Height, bbDesc.Format,
                                 in);

        inputsMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ti).count();
    }

    // The game's Dynamic MFG (Streamline told 2X): the count of this real frame, picked as XeFG's Dynamic MFG does, to
    // keep the presented rate near the game's target (else just under the refresh rate), up to the game's count
    if (OpenFG::PacerDynamic() && index == 1 && count == 1)
    {
        static XeFG_DynamicCount picker;
        static double refreshAtMs = -1e9;
        static int refresh = 0;
        const double nowMs = Util::MillisecondsNow();

        if (nowMs - refreshAtMs > 2000.0)
        {
            refreshAtMs = nowMs;
            refresh = Util::GetActiveRefreshRate(State::Instance().currentSwapchainDesc.OutputWindow);
        }

        double target = OpenFG::PacerDynamicTarget();
        if (target <= 0.0 && refresh > 0)
            target = std::floor(refresh - refresh * refresh / 3600.0); // 158 at 165 Hz, as XeFG's

        XeFG_DynamicCount::Sample s;
        s.nowMs = nowMs;
        s.frameMs = OpenFG::PacerRealInterval();
        s.targetFps = target;
        s.refreshFps = refresh;
        s.maxCount = (int) OpenFG::PacerDynamicMax();
        s.currentCount = (int) std::max(OpenFG::PacerOwnFrames(), 1u);
        s.minCount = 1;
        const int picked = picker.Update(s);

        if (picked != s.currentCount)
            LOG_DEBUG("OpenFG Dynamic MFG: {}X (real frame {:.2f} ms, target {:.0f} fps)", picked + 1, s.frameMs, target);

        OpenFG::PacerSetFrames((uint32_t) std::max(picked, 1));
    }

    // 4X and up (every count in Dynamic MFG): Streamline was told 2X (one call per real frame) and the pacer presents;
    // all the frames are made here into its textures. Streamline's own generated present is dropped by the pacer, its
    // output gets frame 1 anyway.
    bool ownMade = false;
    const uint32_t own = OpenFG::PacerOwnFrames();

    if (own > 0 && index == 1 && count == 1)
    {
        OpenFG::PacerFrame frame;

        if (OpenFG::PacerBeginFrame(h->device, backbuffer->GetDesc(), own, frame))
        {
            ownMade = OpenFG::GenerateForPacer(InCmdList, h->slot, backbuffer, BackbufferState, frame, own);

            if (ownMade)
            {
                OpenFG::PacerCaptureReal(InCmdList, frame, backbuffer, BackbufferState);
                OpenFG::PacerMarkGenerated(InCmdList, frame);
                Copy(InCmdList, output, OutputState, frame.outputs[0], D3D12_RESOURCE_STATE_COMMON);
            }

            OpenFG::PacerEndFrame(frame, ownMade ? own : 0);
        }

        if (ownMade)
        {
            count = own;
            ReflexHooks::setDlssgFrameCount((uint8_t) own); // Anti-Lag 2: every present as a real frame (MFG)
        }
        else if (++h->ownMisses % 300 == 1)
        {
            LOG_WARN("OpenFG: 4X+ frame not handed to the pacer ({} so far), Streamline presents it as 2X", h->ownMisses);
        }
    }

    const bool generated =
        ownMade ||
        OpenFG::GenerateIndexed(InCmdList, h->slot, index, count, backbuffer, BackbufferState, output, OutputState);

    // Not running: Streamline presents its generated slot all the same, so it gets the real frame again. Telling
    // Streamline mid-session that FG is gone, or failing the call, are paths no game was tried with; a repeated frame
    // changes nothing for Streamline, and the menu and the FPS overlay say it is not generated.
    if (!generated)
        Copy(InCmdList, output, OutputState, backbuffer, BackbufferState);

    // a missed frame now and then is not a state: 60 in a row are
    h->copiesInRow = generated ? 0 : h->copiesInRow + 1;

    if (generated && !s_generating.exchange(true))
        LOG_INFO("OpenFG: generating");
    else if (h->copiesInRow == 60 && s_generating.exchange(false))
        LOG_WARN("OpenFG {}: Streamline shows each real frame twice (no generated frames)", OpenFG::Status());

    ID3D12Resource* outputReal = nullptr;
    InParameters->Get("DLSSG.OutputReal", &outputReal);

    if (outputReal)
        Copy(InCmdList, outputReal, OutputState, backbuffer, BackbufferState);

    // the FPS overlay's real / shown split
    State::Instance().SetDlssgDetectedInterpolationCount((int) count);

    // A slow Evaluate holds Streamline's present lock: report it, and calls out of order, once in a while
    const auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double gapMs = h->lastEval.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(t0 - h->lastEval).count() : 0.0;
    h->lastEval = t1;
    h->maxCpuMs = std::max(h->maxCpuMs, ms);

    // Every call for a while after the multiplier changes or calls stop for a moment (focus lost, a print): the gap
    // between calls says whether the stall is before Evaluate (presents held) or in it
    if (count != h->lastCount || gapMs > 250.0)
        h->verbose = 90;

    h->lastCount = count;

    // a slow call (the first real frame makes the runtime's buffers) says where the time went and on which thread
    if (h->verbose > 0 || ms > 10.0)
    {
        if (h->verbose > 0)
            --h->verbose;
        LOG_INFO("OpenFG call {}: index {} of {}, {:.2f} ms here (inputs {:.2f}), {:.1f} ms since the last call, thread {}",
                 h->evals, index, count, ms, inputsMs, gapMs, GetCurrentThreadId());
    }

    if (h->evals % 1000 == 0)
    {
        if (h->maxCpuMs > 2.0 || h->outOfOrder > 0)
            LOG_INFO("OpenFG: last 1000 Evaluate calls: slowest {:.2f} ms on the CPU, {} out of order (count {})",
                     h->maxCpuMs, h->outOfOrder, count);

        h->maxCpuMs = 0.0;
        h->outOfOrder = 0;
    }

    return NVSDK_NGX_Result_Success;
}

static NVSDK_NGX_Result GetCurrentSettingsCallback(Nvngx_OpenFG_Handle* InHandle, NVSDK_NGX_Parameter* InParameters)
{
    if (!InHandle || !InParameters)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    InParameters->Set("DLSSG.MustCallEval", 1);
    InParameters->Set("DLSSG.BurstCaptureRunning", 0);
    InParameters->Set("DLSSG.MultiFrameCountMax", MaxGeneratedSetting());

    return NVSDK_NGX_Result_Success;
}

static NVSDK_NGX_Result EstimateVRAMCallback(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                             uint32_t, uint32_t, size_t* EstimatedSize)
{
    if (EstimatedSize)
        *EstimatedSize = 300 * 1024 * 1024;

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_OpenFG::D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters)
{
    if (!InParameters)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    InParameters->Set("DLSSG.GetCurrentSettingsCallback", &GetCurrentSettingsCallback);
    InParameters->Set("DLSSG.EstimateVRAMCallback", &EstimateVRAMCallback);
    InParameters->Set("DLSSG.MultiFrameCountMax", MaxGeneratedSetting());

    return NVSDK_NGX_Result_Success;
}
