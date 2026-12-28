#include "pch.h"
#include "input_antilag2.h"
#include "input_common.h"
#include <proxies/FfxApi_Proxy.h>

HRESULT STDMETHODCALLTYPE AmdExtAntiLagApi::UpdateAntiLagState(VOID* pData)
{
    if (!active)
        return S_OK;

    // AntiLag 2 never passes its device, without one the output can't start
    if (device == nullptr)
        device = State::Instance().currentD3D12Device;

    // That's the mark to insert a delay...
    if (!pData)
    {
        auto result = InputCommon::sleep(inputContext, device);

        if (result == InputResult::UsingDifferentInput)
            return S_OK;

        if (result != InputResult::Ok)
        {
            LOG_ERROR("sleep result: {}", magic_enum::enum_name(result));
            return E_FAIL;
        }

        MarkerParams markerParams {};
        markerParams.frame_id = 0;
        markerParams.marker_type = MarkerType::SIMULATION_START;

        result = InputCommon::set_marker(inputContext, device, markerParams);

        if (result != InputResult::Ok && result != InputResult::UsingDifferentInput)
        {
            LOG_ERROR("set_marker result: {}", magic_enum::enum_name(result));
            return E_FAIL;
        }

        return S_OK;
    }

    auto ver1Struct = (AMD::AntiLag2DX12::APIData_v1*) pData;
    AMD::AntiLag2DX12::APIData_v2* ver2Struct = nullptr;

    const uint32_t structVersion = ver1Struct->uiVersion;

    if (structVersion < 1 || structVersion > 2)
    {
        LOG_ERROR("Unsupported struct version");
        return E_INVALIDARG;
    }

    if (structVersion == 1)
    {
        if (ver1Struct->uiSize != sizeof(AMD::AntiLag2DX12::APIData_v1))
        {
            LOG_ERROR("Wrong v1 struct size");
            return E_INVALIDARG;
        }

        // No validation
        AntiLag2eMode eMode = (AntiLag2eMode) ver1Struct->eMode;

        // sControlStr = ver1Struct->sControlStr;
        // uiControlStrLength = ver1Struct->uiControlStrLength;

        // TODO: not fully filled out
        SleepMode sleepMode {};
        sleepMode.low_latency_enabled = eMode == AntiLag2eMode::AntiLag2Mode_On;

        if (ver1Struct->maxFPS == 0)
            sleepMode.minimum_interval_us = 0;
        else
            sleepMode.minimum_interval_us = static_cast<uint32_t>(std::round(1'000'000 / ver1Struct->maxFPS));

        auto result = InputCommon::set_sleep_mode(inputContext, device, &sleepMode);

        if (result == InputResult::Ok || result == InputResult::UsingDifferentInput)
            return S_OK;
        else
            LOG_ERROR("set_sleep_mode result: {}", magic_enum::enum_name(result));

        return E_FAIL;
    }
    else if (structVersion == 2)
    {
        ver1Struct = nullptr;
        ver2Struct = (AMD::AntiLag2DX12::APIData_v2*) pData;

        if (ver2Struct->uiSize != sizeof(AMD::AntiLag2DX12::APIData_v2))
        {
            LOG_ERROR("Wrong v2 struct size");
            return E_INVALIDARG;
        }

        // TODO: This doesn't get unset if the game stops sending FG markers
        inputContext.markerMode = InputMarkerMode::SimStartAndPresentStart;
        const uint64_t frameId = ver2Struct->iiFrameIdx; // Usually not used

        if (ver2Struct->flags.signalEndOfFrameIdx == 1)
        {
            // MarkEndOfFrameRendering
            // TODO: fakenvapi calls it on PRESENT_START

            MarkerParams markerParams {};
            markerParams.frame_id = pseudoFrameId + 1; // This is wrong, could also just send 0
            markerParams.marker_type = MarkerType::PRESENT_START;

            auto result = InputCommon::set_marker(inputContext, device, markerParams);

            if (result == InputResult::Ok || result == InputResult::UsingDifferentInput)
                return S_OK;
            else
                LOG_ERROR("set_marker result: {}", magic_enum::enum_name(result));

            return E_FAIL;
        }
        else if (ver2Struct->flags.signalFgFrameType == 1)
        {
            // SetFrameGenFrameType
            // TODO: fakenvapi calls it on OUT_OF_BAND_PRESENT_START

            MarkerParams markerParams {};
            markerParams.marker_type = MarkerType::OUT_OF_BAND_PRESENT_START;
            markerParams.frame_id = pseudoFrameId;

            // The frame type is known, the pseudo frame ids are only for the other outputs
            const bool fakeFrame = ver2Struct->flags.isInterpolatedFrame == 1;
            markerParams.interpolated = fakeFrame;

            if (!fakeFrame)
                pseudoFrameId++;

            ID3D12CommandQueue* d3d12AppQueue = nullptr; // AntiLag 2 doesn't provide that

            auto result = InputCommon::set_async_marker(inputContext, d3d12AppQueue, markerParams);

            if (result == InputResult::Ok || result == InputResult::UsingDifferentInput)
                return S_OK;
            else
                LOG_ERROR("set_async_marker result: {}", magic_enum::enum_name(result));

            return E_FAIL;
        }

        return S_OK;
    }

    return E_INVALIDARG;
}

// Starting with FSR 3.1.1 FSR FG calls SetFrameGenFrameType for us, through the AntiLag 2 context in the private data
// of its swapchain. It reads that before each present, while DXGI frees the previous block on every write without a
// lock: so it's written once, before the first present. No fallbacks for older versions.
void InputAntiLag2::attachToFsrFg(IDXGISwapChain* swapChain)
{
    if (FfxApiProxy::VersionDx12() < feature_version { 3, 1, 1 })
        return;

    if (!antiLag2DataForFG.context)
    {
        fsrFgApi.inputContext.localContext = true;
        antiLag2DataForFG.context = new AMD::AntiLag2DX12::Context();
        antiLag2DataForFG.context->m_pAntiLagAPI = &fsrFgApi;
        antiLag2DataForFG.enabled = true; // Should be fine?
    }

    auto result = swapChain->SetPrivateData(IID_IFfxAntiLag2Data, sizeof(antiLag2DataForFG), &antiLag2DataForFG);
    LOG_DEBUG("Result: {:X}", (UINT) result);
}

// Without FG its calls are ignored, or other FG mods won't work with AL2
void InputAntiLag2::setFsrFgActive(bool active) { fsrFgApi.active = active; }

// The game's own write (AMD's sample does one per present) must not replace ours
bool InputAntiLag2::dropsPrivateData(REFGUID name, UINT size, const void* data)
{
    if (name != IID_IFfxAntiLag2Data || State::Instance().activeFgOutput != FGOutput::FSRFG)
        return false;

    return size != sizeof(AntiLag2Data) || data == nullptr ||
           static_cast<const AntiLag2Data*>(data)->context != antiLag2DataForFG.context;
}
