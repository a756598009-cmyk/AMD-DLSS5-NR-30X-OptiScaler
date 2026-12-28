#pragma once
#include "SysUtils.h"
#include <NVNGX_Parameter.h>
#include <upscalers/IFeature_Dx12.h>

class UpscalerInputsDx12
{
  private:
    inline static ID3D12Device* _device = nullptr;

  public:
    static void Init(ID3D12Device* device);
    static void Reset();
    static void UpscaleStart(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Parameter* InParameters,
                             IFeature_Dx12* feature);
    static void UpscaleEnd(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Parameter* InParameters,
                           IFeature_Dx12* feature);

    // FG frame of the last upscaler call whose command list reached a queue, 0 = unknown
    static UINT64 SubmittedFrame();
    // FG frame whose lists left the swapchain's buffer ready to present, 0 = unknown. Read once per present.
    static UINT64 ShownFrame(IDXGISwapChain* swapchain);
    static void WatchPresents();
    // This thread's lists are OptiScaler's or the frame generation's, not the game's
    struct PresentScope
    {
        PresentScope();
        ~PresentScope();
    };
};
