#pragma once
#include "IFGNvngx.h"
#include <d3d12.h>
#include <chrono>

// OpenFgRuntime.dll as the DLSS-FG provider: Streamline's DLSS-FG presents and paces, calling Evaluate once per
// generated frame (DLSSG.MultiFrameIndex k of DLSSG.MultiFrameCount N). Each call makes its own frame, the first one
// also the real-frame half (inputs recorded just before), as the DLSS-FG DLL does.
struct Nvngx_OpenFG_Handle
{
    unsigned int Id = 0;
    ID3D12Device* device = nullptr;
    uint32_t realFrames = 0;
    uint32_t slot = 0;     // inputs slot of the current real frame
    ID3D12Resource* lastBackbuffer = nullptr; // index without DLSSG.MultiFrameIndex
    uint32_t lastIndex = 0;
    uint32_t evals = 0;
    uint32_t loggedShape = 0;
    uint32_t outOfOrder = 0;
    double maxCpuMs = 0.0;
    std::chrono::steady_clock::time_point lastEval {};
    uint32_t lastCount = 0;
    uint32_t verbose = 0; // calls still logged one by one
    uint32_t ownMisses = 0; // 4X+ frames the pacer could not take
    uint32_t copiesInRow = 0; // frames that got the real frame again
    std::chrono::steady_clock::time_point lastReal {};
    double realFps = 0.0;
    float clipToPrevClip[16] {}; // the game's Streamline constants of this real frame
    float prevClipToClip[16] {};
};

class Nvngx_OpenFG : public IFGNvngx
{
  private:
    std::atomic_uint32_t lastIdCreated = 0;

  public:
    bool isDx12Available() override final;
    bool isVulkanAvailable() override final { return false; };

    NVSDK_NGX_Result D3D12_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                ID3D12Device* InDevice, const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                NVSDK_NGX_Version InSDKVersion) override
    {
        return NVSDK_NGX_Result_Success;
    }

    NVSDK_NGX_Result D3D12_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                    ID3D12Device* InDevice, NVSDK_NGX_Version InSDKVersion,
                                    const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo) override
    {
        return NVSDK_NGX_Result_Success;
    }

    NVSDK_NGX_Result D3D12_Shutdown() override { return NVSDK_NGX_Result_Success; }
    NVSDK_NGX_Result D3D12_Shutdown1(ID3D12Device* InDevice) override { return NVSDK_NGX_Result_Success; }

    NVSDK_NGX_Result D3D12_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId, const NVSDK_NGX_Parameter* InParameters,
                                                size_t* OutSizeInBytes) override;

    NVSDK_NGX_Result D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                         NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle) override;

    NVSDK_NGX_Result D3D12_ReleaseFeature(NVSDK_NGX_Handle* InHandle) override;

    NVSDK_NGX_Result D3D12_GetFeatureRequirements(IDXGIAdapter* Adapter,
                                                  const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                  NVSDK_NGX_FeatureRequirement* OutSupported) override;

    NVSDK_NGX_Result D3D12_EvaluateFeature(ID3D12GraphicsCommandList* InCmdList,
                                           const NVSDK_NGX_Handle* InFeatureHandle, NVSDK_NGX_Parameter* InParameters,
                                           PFN_NVSDK_NGX_ProgressCallback InCallback) override;

    NVSDK_NGX_Result D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters) override;

    int getMaxFakeFramesCount() override;
    FGNvngxReplacement getType() override { return FGNvngxReplacement::OpenFG; }
    // Real frames per second while it serves the game's DLSS-FG, 0 when unknown
    static float RealFps();
    static void* LastList(); // the list of the last Evaluate (a failed Close of it is logged)
    // The last frame Streamline asked for was generated (false: it got the real frame again)
    static bool Generating();
};
