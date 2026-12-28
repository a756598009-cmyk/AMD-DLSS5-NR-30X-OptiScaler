#include "pch.h"
#include "Upscaler_Inputs_Dx12.h"
#include "Upscaler_Inputs.h"
#include <hudfix/Hudfix_Dx12.h>
#include <resource_tracking/ResTrack_dx12.h>
#include "shaders/depth_scale/DS_Dx12.h"
#include "MathUtils.h"
#include <hooks/Streamline_Hooks.h>
#include <Util.h>
#include <detours/detours.h>
#include <dlssnr/submission/InteropList.h>

using namespace OptiMath;
static DS_Dx12* DepthScale = nullptr;

// Games with a frame in flight can record the next frame's upscaler before they present this one. That list isn't
// submitted yet, so the last submitted one tells which frame the present shows.
using PFN_QueueExecute = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
static PFN_QueueExecute o_QueueExecute = nullptr;
static std::atomic<IUnknown*> _frameList[BUFFER_COUNT] {};
static std::atomic<ID3D12CommandList*> _frameNative[BUFFER_COUNT] {}; // Under OptiScaler's own list proxy
static std::atomic<UINT64> _listFrame[BUFFER_COUNT] {};
static std::atomic<UINT64> _submittedFrame = 0;

// The next frame's upscaler can also be submitted before this frame's present. The list that leaves the backbuffer
// ready to present belongs to the frame shown: its frame is the last one submitted up to that list. Only watched once
// frames were seen ahead of the present. The frame generation's lists use that buffer too, from inside the present or
// on a queue of their own.
using PFN_ResourceBarrier = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
using PFN_Barrier = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList7*, UINT32, const D3D12_BARRIER_GROUP*);
static PFN_ResourceBarrier o_ResourceBarrier = nullptr;
static PFN_Barrier o_Barrier = nullptr;
static std::atomic<bool> _watchPresents = false;
static std::atomic<ID3D12Resource*> _backbuffers[DXGI_MAX_SWAP_CHAIN_BUFFERS] {};
static std::atomic<ID3D12CommandList*> _presentLists[8] {};
static std::atomic<UINT> _presentListCount = 0;
static std::atomic<UINT64> _shownFrame = 0;
static std::atomic<IUnknown*> _presentQueue = nullptr;
static thread_local int _presenting = 0;

static ID3D12CommandList* NativeList(ID3D12CommandList* list)
{
    DlssNr::Submission::ILogicalCommandList* logical = nullptr;

    if (FAILED(list->QueryInterface(__uuidof(DlssNr::Submission::ILogicalCommandList), (void**) &logical)) ||
        logical == nullptr)
        return list;

    ID3D12CommandList* native = logical->CurrentNativeList();
    logical->Release();
    return native;
}

static void NoteBarrier(ID3D12CommandList* list, ID3D12Resource* resource)
{
    if (_presenting > 0 || resource == nullptr ||
        std::ranges::none_of(_backbuffers, [&](auto& b) { return b.load() == resource; }) ||
        std::ranges::any_of(_presentLists, [&](auto& l) { return l.load() == list; }))
        return;

    _presentLists[_presentListCount++ % std::size(_presentLists)].store(list);
}

static void STDMETHODCALLTYPE hkResourceBarrier(ID3D12GraphicsCommandList* This, UINT count,
                                                const D3D12_RESOURCE_BARRIER* barriers)
{
    for (UINT i = 0; i < count; i++)
    {
        if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
            barriers[i].Transition.StateAfter == D3D12_RESOURCE_STATE_PRESENT)
            NoteBarrier(This, barriers[i].Transition.pResource);
    }

    o_ResourceBarrier(This, count, barriers);
}

static void STDMETHODCALLTYPE hkBarrier(ID3D12GraphicsCommandList7* This, UINT32 count,
                                        const D3D12_BARRIER_GROUP* groups)
{
    for (UINT32 i = 0; i < count; i++)
    {
        for (UINT32 j = 0; groups[i].Type == D3D12_BARRIER_TYPE_TEXTURE && j < groups[i].NumBarriers; j++)
        {
            if (groups[i].pTextureBarriers[j].LayoutAfter == D3D12_BARRIER_LAYOUT_PRESENT)
                NoteBarrier(This, groups[i].pTextureBarriers[j].pResource);
        }
    }

    o_Barrier(This, count, groups);
}

static bool TakePresentList(ID3D12CommandList* list)
{
    ID3D12CommandList* native = nullptr;

    for (auto& present : _presentLists)
    {
        ID3D12CommandList* expected = present.load();

        if (expected == nullptr)
            continue;

        if (native == nullptr)
            native = NativeList(list);

        if (expected == native || expected == list)
            return present.compare_exchange_strong(expected, nullptr);
    }

    return false;
}

static void STDMETHODCALLTYPE hkQueueExecute(ID3D12CommandQueue* This, UINT count, ID3D12CommandList* const* lists)
{
    for (UINT j = 0; j < count; j++)
    {
        // Two upscaler calls on one list are two FG frames, the last one is presented
        UINT64 submitted = 0;

        for (int i = 0; i < BUFFER_COUNT; i++)
        {
            IUnknown* list = _frameList[i].load(std::memory_order_acquire);

            if (list == nullptr || (lists[j] != list && lists[j] != _frameNative[i].load(std::memory_order_relaxed)))
                continue;

            const UINT64 frame = _listFrame[i].load(std::memory_order_relaxed);

            if (_frameList[i].compare_exchange_strong(list, nullptr))
                submitted = std::max(submitted, frame);
        }

        if (submitted != 0)
            _submittedFrame.store(submitted, std::memory_order_release);

        if (o_ResourceBarrier != nullptr && TakePresentList(lists[j]) && This == _presentQueue)
            _shownFrame.store(_submittedFrame.load());
    }

    o_QueueExecute(This, count, lists);
}

static void TrackSubmission(ID3D12GraphicsCommandList* list, IFGFeature_Dx12* fg)
{
    ID3D12CommandQueue* queue = fg->GetCommandQueue();
    if (queue == nullptr)
        return;

    IUnknown* realQueue = nullptr;
    if (!Util::CheckForRealObject(__FUNCTION__, queue, &realQueue))
        realQueue = queue;

    _presentQueue = realQueue;

    if (o_QueueExecute == nullptr)
    {
        o_QueueExecute = (PFN_QueueExecute) (*(void***) realQueue)[10];

        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(&(PVOID&) o_QueueExecute, hkQueueExecute);
        LOG_INFO("Hooked ExecuteCommandLists for the FG frame of each present: {}", DetourTransactionCommit());
    }

    IUnknown* real = nullptr;
    if (!Util::CheckForRealObject(__FUNCTION__, list, &real))
        real = list;

    ID3D12CommandList* native = NativeList((ID3D12CommandList*) real);

    if (o_ResourceBarrier == nullptr && _watchPresents && native != nullptr)
    {
        ID3D12GraphicsCommandList7* native7 = nullptr;
        o_ResourceBarrier = (PFN_ResourceBarrier) (*(void***) native)[26];

        if (SUCCEEDED(native->QueryInterface(IID_PPV_ARGS(&native7))))
        {
            o_Barrier = (PFN_Barrier) (*(void***) native7)[80];
            native7->Release();
        }

        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(&(PVOID&) o_ResourceBarrier, hkResourceBarrier);
        if (o_Barrier != nullptr)
            DetourAttach(&(PVOID&) o_Barrier, hkBarrier);
        LOG_INFO("Frames ahead of the present, hooked the barriers for the frame it shows: {}",
                 DetourTransactionCommit());
    }

    const int index = fg->GetIndex();
    _frameList[index].store(nullptr);
    _frameNative[index].store(native, std::memory_order_relaxed);
    _listFrame[index].store(fg->FrameCount(), std::memory_order_relaxed);
    _frameList[index].store(real, std::memory_order_release);
}

UINT64 UpscalerInputsDx12::SubmittedFrame() { return _submittedFrame.load(std::memory_order_acquire); }

UpscalerInputsDx12::PresentScope::PresentScope() { _presenting++; }
UpscalerInputsDx12::PresentScope::~PresentScope() { _presenting--; }

void UpscalerInputsDx12::WatchPresents() { _watchPresents = true; }

UINT64 UpscalerInputsDx12::ShownFrame(IDXGISwapChain* swapchain)
{
    if (!_watchPresents)
        return 0;

    DXGI_SWAP_CHAIN_DESC desc {};
    swapchain->GetDesc(&desc);

    for (UINT i = 0; i < std::size(_backbuffers); i++)
    {
        ID3D12Resource* buffer = nullptr;

        if (i < desc.BufferCount && SUCCEEDED(swapchain->GetBuffer(i, IID_PPV_ARGS(&buffer))))
            buffer->Release();

        _backbuffers[i] = buffer;
    }

    return _shownFrame.exchange(0);
}

// The game's camera when it also feeds Streamline; the upscaler call carries none
static bool GetStreamlineCamera(sl::Constants& out)
{
    if (!StreamlineHooks::isSetConstantsHooked())
        return false;

    const auto snapshot = StreamlineHooks::getSLConstantsSnapshot();
    out = snapshot.constants;

    return snapshot.frameIndex != UINT32_MAX && out.cameraNear != sl::INVALID_FLOAT &&
           out.cameraFar != sl::INVALID_FLOAT && out.cameraFOV != sl::INVALID_FLOAT && out.cameraNear > 0.0f &&
           out.cameraFar >= 0.0f && out.cameraFOV > 0.0f && std::isfinite(out.cameraNear + out.cameraFar + out.cameraFOV);
}

// Hudless the game passes with the upscaler inputs, finished before present like a Streamline hudless tag
static bool SetGameHudless(NVSDK_NGX_Parameter* parameters, IFGFeature_Dx12* fg)
{
    ID3D12Resource* hudless = nullptr;
    if (parameters->Get("Opti.Hudless", &hudless) != NVSDK_NGX_Result_Success)
        parameters->Get("Opti.Hudless", (void**) &hudless);

    if (hudless == nullptr)
        return false;

    unsigned int state = 0;
    if (parameters->Get("Opti.Hudless.State", &state) != NVSDK_NGX_Result_Success)
    {
        static bool warned = false;
        if (!warned)
        {
            warned = true;
            LOG_WARN("Opti.Hudless is ignored without Opti.Hudless.State");
        }

        return false;
    }

    auto desc = hudless->GetDesc();

    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1)
    {
        static bool warnedDesc = false;
        if (!warnedDesc)
        {
            warnedDesc = true;
            LOG_WARN("Opti.Hudless is ignored, it isn't a single sampled 2D texture");
        }

        return false;
    }

    // No command list, FG reads it at present
    Dx12Resource setResource {};
    setResource.type = FG_ResourceType::HudlessColor;
    setResource.resource = hudless;
    setResource.width = desc.Width;
    setResource.height = desc.Height;
    setResource.state = (D3D12_RESOURCE_STATES) state;
    setResource.validity = FG_ResourceValidity::UntilPresent;

    unsigned int flip = 0;
    parameters->Get("Opti.Hudless.Flip", &flip);
    setResource.flip = flip != 0;

    fg->SetResource(&setResource);
    return true;
}

void UpscalerInputsDx12::Init(ID3D12Device* device)
{
    if (State::Instance().activeFgInput != FGInput::Upscaler)
        return;

    _device = device;
}

void UpscalerInputsDx12::Reset()
{
    if (State::Instance().currentFG == nullptr || State::Instance().activeFgInput != FGInput::Upscaler ||
        _device == nullptr)
        return;

    if (Config::Instance()->FGHUDFix.value_or_default())
        Hudfix_Dx12::ResetCounters();
}

void UpscalerInputsDx12::UpscaleStart(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Parameter* InParameters,
                                      IFeature_Dx12* feature)
{
    Hudfix_Dx12::SetSkipStatus(true);

    float mvScaleX = 0.0f;
    float mvScaleY = 0.0f;
    float jitterX = 0.0f;
    float jitterY = 0.0f;

    // FSR Camera values
    auto camera = UpscalerInputs::GetCameraValues(*InParameters, feature);

    auto fg = State::Instance().currentFG;

    if (fg == nullptr || State::Instance().activeFgInput != FGInput::Upscaler || _device == nullptr)
        return;

    auto fgConstants = UpscalerInputs::GetFGConstants(feature);

    // FG takes device depth. Linear view depth (OpenRR, FSR-RR) goes to it as the reversed-Z depth of the game's
    // camera, with the camera and flags the Streamline input would give; without a Streamline camera, of the
    // default planes. Device depth is untouched.
    const bool scaleDepth = Config::Instance()->FGEnableDepthScale.value_or_default();
    bool linearDepth = !scaleDepth && feature->FGLinearDepth();
    sl::Constants slCamera {};
    const bool hasSlCamera = linearDepth && GetStreamlineCamera(slCamera);
    bool infiniteDepth = false;

    if (hasSlCamera)
    {
        camera.cameraNear = std::min(slCamera.cameraNear, slCamera.cameraFar);
        camera.cameraFar = std::max(slCamera.cameraNear, slCamera.cameraFar);
        camera.cameraVFov =
            slCamera.cameraFOV < 4.0f ? slCamera.cameraFOV : GetRadiansFromDeg(slCamera.cameraFOV);

        // Zero far is infinite; FSR-FG needs far above near even then, as on the Streamline input
        infiniteDepth = camera.cameraNear == 0.0f;
        if (infiniteDepth)
        {
            camera.cameraNear = camera.cameraFar;
            camera.cameraFar = camera.cameraNear + 1.0f;
        }
    }
    else if (linearDepth && camera.cameraNear < camera.cameraFar)
    {
        // GetCameraValues' order for reversed Z
        std::swap(camera.cameraNear, camera.cameraFar);
    }

    const float zNear = std::min(camera.cameraNear, camera.cameraFar);
    const float zFar = std::max(camera.cameraNear, camera.cameraFar);
    linearDepth = linearDepth && zNear > 0.0f && std::isfinite(zFar) && zFar > zNear;

    if (linearDepth)
    {
        fgConstants.flags |= FG_Flags::InvertedDepth;

        if (infiniteDepth)
            fgConstants.flags |= FG_Flags::InfiniteDepth;
    }

    // XeFG reads it when its swapchain is made, so a change shows the restart note in the menu. Set by
    // IFeature::SetInitParameters, this only differs when the per-frame depth type disagrees with the one at creation.
    if (const bool inverted = feature->DepthInverted() || linearDepth;
        Config::Instance()->FGXeFGDepthInverted.value_or_default() != inverted)
    {
        Config::Instance()->FGXeFGDepthInverted = inverted;
        Config::Instance()->SaveXeFG();
    }

    if (static bool loggedLinear = false; linearDepth != loggedLinear)
    {
        loggedLinear = linearDepth;
        if (linearDepth)
            LOG_INFO("FG: the upscaler's depth is linear, FG gets reversed-Z device depth (near {}, far {}, "
                     "vertical FOV {}, camera from {})",
                     zNear, infiniteDepth ? "infinite" : std::to_string(zFar), camera.cameraVFov,
                     hasSlCamera ? "Streamline" : "the defaults");
        else
            LOG_INFO("FG: the upscaler's depth is device depth again");
    }

    fg->EvaluateState(_device, fgConstants);

    // Not needed while FG or the option is off, its destructor defers the buffer release
    if (DepthScale != nullptr && (!Config::Instance()->IsFGEnabled() || (!scaleDepth && !linearDepth)))
    {
        delete DepthScale;
        DepthScale = nullptr;
    }

    int reset = 0;
    InParameters->Get(NVSDK_NGX_Parameter_Reset, &reset);

    InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_X, &mvScaleX);
    InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &mvScaleY);
    InParameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &jitterX);
    InParameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &jitterY);

    fg->StartNewFrame();

    auto aspectRatio = (float) feature->DisplayWidth() / (float) feature->DisplayHeight();
    fg->SetCameraValues(camera.cameraNear, camera.cameraFar, camera.cameraVFov, aspectRatio, camera.meterFactor);

    if (hasSlCamera)
        fg->SetCameraData(reinterpret_cast<float*>(&slCamera.cameraPos), reinterpret_cast<float*>(&slCamera.cameraUp),
                          reinterpret_cast<float*>(&slCamera.cameraRight),
                          reinterpret_cast<float*>(&slCamera.cameraFwd));
    fg->SetFrameTimeDelta(State::Instance().lastFGFrameTime);
    fg->SetMVScale(mvScaleX, mvScaleY);
    fg->SetJitter(jitterX, jitterY);
    fg->SetReset(reset);
    fg->SetInterpolationRect(feature->DisplayWidth(), feature->DisplayHeight());

    Hudfix_Dx12::UpscaleStart();

    // FG Prepare
    UINT frameIndex;
    if (!State::Instance().isShuttingDown && fg->IsActive() && Config::Instance()->IsFGEnabled() &&
        State::Instance().currentSwapchain != nullptr)
    {
        // Wait for present
        if (fg->Mutex.getOwner() == 2)
        {
            LOG_TRACE("Waiting for present!");
            fg->Mutex.lock(4);
            fg->Mutex.unlockThis(4);
        }

        bool allocatorReset = false;
        frameIndex = fg->GetIndex();

        ID3D12GraphicsCommandList* commandList = nullptr;
        commandList = InCmdList;

        TrackSubmission(InCmdList, fg);

        LOG_DEBUG("(FG) copy buffers for fgUpscaledImage[{}], frame: {}", frameIndex, fg->FrameCount());

        ID3D12Resource* paramVelocity = nullptr;
        if (InParameters->Get(NVSDK_NGX_Parameter_MotionVectors, &paramVelocity) != NVSDK_NGX_Result_Success)
            InParameters->Get(NVSDK_NGX_Parameter_MotionVectors, (void**) &paramVelocity);

        if (paramVelocity != nullptr)
        {
            Dx12Resource setResource {};
            setResource.type = FG_ResourceType::Velocity;
            setResource.cmdList = commandList;
            setResource.resource = paramVelocity;
            setResource.state = (D3D12_RESOURCE_STATES) Config::Instance()->MVResourceBarrier.value_or(
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            setResource.validity = FG_ResourceValidity::ValidNow;

            if (feature->LowResMV())
            {
                setResource.width = feature->RenderWidth();
                setResource.height = feature->RenderHeight();
            }
            else
            {
                setResource.width = feature->TargetWidth();
                setResource.height = feature->TargetHeight();
            }

            fg->SetResource(&setResource);
        }

        ID3D12Resource* paramDepth = nullptr;
        if (InParameters->Get(NVSDK_NGX_Parameter_Depth, &paramDepth) != NVSDK_NGX_Result_Success)
            InParameters->Get(NVSDK_NGX_Parameter_Depth, (void**) &paramDepth);

        if (paramDepth != nullptr)
        {
            auto done = false;

            if (scaleDepth || linearDepth)
            {
                if (DepthScale == nullptr)
                    DepthScale = new DS_Dx12("Depth Scale", _device);

                if (DepthScale->CreateBufferResource(_device, paramDepth, 0, 0,
                                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
                    DepthScale->Buffer() != nullptr)
                {
                    DepthScale->SetBufferState(InCmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                    const uint32_t mode = linearDepth ? (fg->IsInvertedDepth() ? 2 : 1) : 0;

                    if (DepthScale->Dispatch(InCmdList, paramDepth, DepthScale->Buffer(), mode, zNear,
                                             infiniteDepth ? 0.0f : zFar))
                    {
                        Dx12Resource setResource {};
                        setResource.type = FG_ResourceType::Depth;
                        setResource.cmdList = commandList;
                        setResource.resource = DepthScale->Buffer();
                        setResource.width = feature->RenderWidth();
                        setResource.height = feature->RenderHeight();
                        setResource.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                        setResource.validity = FG_ResourceValidity::UntilPresent;

                        fg->SetResource(&setResource);

                        done = true;
                    }
                }
            }

            if (!done)
            {
                Dx12Resource setResource {};
                setResource.type = FG_ResourceType::Depth;
                setResource.cmdList = commandList;
                setResource.resource = paramDepth;
                setResource.width = feature->RenderWidth();
                setResource.height = feature->RenderHeight();
                unsigned int depthState = 0;

                if (InParameters->Get(OptiKeys::DepthState, &depthState) == NVSDK_NGX_Result_Success && depthState != 0)
                {
                    setResource.state = (D3D12_RESOURCE_STATES) depthState;
                }
                else
                {
                    setResource.state = (D3D12_RESOURCE_STATES) Config::Instance()->DepthResourceBarrier.value_or(
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                }
                setResource.validity = FG_ResourceValidity::ValidNow;

                fg->SetResource(&setResource);
            }
        }

        LOG_DEBUG("(FG) copy buffers done, frame: {0}", fg->FrameCount());
    }
}

void UpscalerInputsDx12::UpscaleEnd(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Parameter* InParameters,
                                    IFeature_Dx12* feature)
{
    Hudfix_Dx12::SetSkipStatus(false);

    auto fg = State::Instance().currentFG;

    if (fg == nullptr || State::Instance().activeFgInput != FGInput::Upscaler || _device == nullptr)
        return;

    // FG Dispatch
    if (fg->IsActive() && Config::Instance()->IsFGEnabled() && State::Instance().currentSwapchain != nullptr)
    {
        // Used instead of the HUD fix for this frame
        if (SetGameHudless(InParameters, fg))
            return;

        if (Config::Instance()->FGHUDFix.value_or_default())
        {
            // For signal after mv & depth copies
            Hudfix_Dx12::UpscaleEnd(feature->FrameCount(), State::Instance().lastFGFrameTime);

            ID3D12Resource* output = nullptr;
            if (InParameters->Get(NVSDK_NGX_Parameter_Output, &output) != NVSDK_NGX_Result_Success)
                InParameters->Get(NVSDK_NGX_Parameter_Output, (void**) &output);

            if (output == nullptr)
                return;

            ResourceInfo info {};
            auto desc = output->GetDesc();
            info.buffer = output;
            info.width = desc.Width;
            info.height = desc.Height;
            info.format = desc.Format;
            info.flags = desc.Flags;
            info.type = UAV;
            info.captureInfo = CaptureInfo::UpscalerCapture;

            Hudfix_Dx12::CheckForHudless(InCmdList, &info,
                                         (D3D12_RESOURCE_STATES) Config::Instance()->OutputResourceBarrier.value_or(
                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                         true);
        }
        else
        {
            LOG_DEBUG("(FG) running, frame: {0}", feature->FrameCount());
        }
    }
}
