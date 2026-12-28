#pragma once
#include <upscalers/IFeature_Dx12.h>
#include "opennr_rr_api.h"

#include <string>
#include <vector>

// OpenNrRrRuntime.dll, loaded once from OptiScaler's folder.
namespace OpenNrRr
{
// Loads the runtime and asks it once whether this adapter and nvngx_dlssd.dll can run the network.
bool Usable(LUID adapter);
// Whether Usable has run, and why OpenRR is not offered (empty while it is).
bool Checked();
std::string Reason();
// A failure this session: OpenRR stays off until the game restarts, so the fallback never returns to it. No memory
// (ONR_RR_OUT_OF_MEMORY) only keeps it off for 10 s: the next feature or the menu tries again.
void Block(const std::string& why);
// The runtime's Create failed. What it does not support (an old driver) is kept in its own words.
void CreateFailed(int32_t rc, const std::string& error);
// The feature did not start: OpenRR is off for the session and a notification says so.
void InitFailed();
// The running context's state, for the menu. False without one.
bool Info(OnrRrInfo& info);
// Whether the game's lists are OptiScaler's split proxies, set up at launch when an NR runtime that splits them or
// OpenRR was enabled.
bool SplitReady();
// The split is armed and turns on with the swapchain: enough to offer Ray Reconstruction before that.
bool SplitComing();
// NrOnDenoised: what mochizuki on the denoised image is doing, or why it is not running. Empty while it is off.
std::string DenoisedNrStatus();
// The runtime's ABI 5 (the Vulkan host backend), loading the runtime; null when it does not offer it.
const OnrRrApi5* Api5();
// The nvngx_dlssd.dll Usable settled on, and the runtime's last error on this thread.
std::wstring DlssdPath();
std::string LastError();
// Whether an nvngx_dlssd.dll to build the weights from is there (the opennr-rr folder, OptiScaler's lookup, the game's).
bool DlssdFound();
// The context the menu's Info reads.
void SetInfoContext(void* context);
void ClearInfoContext(void* context);
// [OpenNR-RR] Mode and Fp8 sent to the runtime, every frame (a runtime without them just does not have them).
void ApplyFastMode(void* context);
// The running context's fast mode: -1 not offered by this runtime, 0 off, 1 on, 2 building, 3 not available,
// 4 on at the experimental level.
int FastModeState();
// The running context's FP8: -1 not offered by this runtime, 0 off, 1 on, 2 building, 3 not available,
// 4 asked but the mode does not use it (Legacy).
int Fp8State();
// Why the ACO kernel set cannot be picked (its kernels or records are not in the opennr-rr folder); empty when it can.
const std::string& AcoMissing();
// [OpenNR-RR] Compiler in the menu: aco (the default) when its files are there.
bool CompilerIsAco();
// [OpenNR-RR] Compiler as OnrRrCreateInfo.compiler: llpc asks for it, aco leaves the runtime's default (the ACO set on
// D3D12 when its files are there, LLPC on Vulkan).
uint32_t CompilerChoice();
// The menu's Compiler choice: kept in the config and the feature recreated with it (as OpenSR's preset).
void SetCompiler(uint32_t compiler, unsigned int handleId);
// The menu's Mode choice (new, fast or legacy): the runtime takes it on the next frame, histories kept.
void SetMode(const char* mode);
// The DLSS-D texture and scalar keys the inputs inventory in the log reads.
std::vector<const char*> NgxTextureKeys();
std::vector<const char*> NgxScalarKeys();
// The loaded runtime's release, from its file version. Zero before it loads or without a version resource.
feature_version RuntimeVersion();
// Output Scaling's target with OpenRR: never under the render size, and within the sizes the runtime runs the network at.
// The display's size with display-size motion vectors (lowResMV false), unless the render is at that size too.
void ScaledOutput(bool lowResMV, float ratio, uint32_t renderWidth, uint32_t renderHeight, uint32_t displayWidth, uint32_t displayHeight,
                  uint32_t& width, uint32_t& height);
// After a failure with Output Scaling's target over the display's size: Output Scaling off and the feature made again,
// this frame skipped. The image is smaller than the target when Output Scaling was switched off after the feature was
// made or its buffer failed, and the target may not fit in memory. False when it was not over it.
bool DropOutputScaling(IFeature* feature, const std::string& why);
} // namespace OpenNrRr

class OpenNrRrFeatureDx12 : public IFeature_Dx12
{
  public:
    OpenNrRrFeatureDx12(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters);
    ~OpenNrRrFeatureDx12();

    // OpenRR's release, as the overlay and the menu show it (not the runtime's ABI)
    feature_version Version() override;
    Upscaler GetUpscalerType() const override { return Upscaler::OpenNrRr; }
    bool IsWithDx12() final { return false; }
    // without the NR on the denoised image, which gets a line of its own
    std::optional<double> ReadUpscalerTime(void* commandQueue) override;
    void ReadDetailedGpuTimes(void* commandQueue, std::vector<DetailedGpuTime>& detailedGpuTimes) override;

  protected:
    bool InitInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) override;
    bool EvaluateInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) override;

  private:
    void* _context = nullptr;
    // The job armed on a list's between slot, until that list runs.
    void* _job = nullptr;
    bool _jobIsToken = false; // NrImage=output: no job of the runtime, only the between slot's mark
    ID3D12CommandList* _jobList = nullptr;
    uint32_t _maxRenderWidth = 0;
    uint32_t _maxRenderHeight = 0;
    bool _ngxHWDepth = false;
    bool _hasNGXDepthType = false;
    int _roughnessPacked = -1; // -1 until the create params or the first frame settle it
    int _loggedHWDepth = -1;
    int _loggedSwitches = -1;   // the diagnostic switches last logged
    float _loggedMaskScale = 0.0f;
    bool _fellBack = false;

    void DropStaleJob();
    bool FillFrame(const NVSDK_NGX_Parameter& params, OnrRrFrame& frame);
    void FallBack(const std::string& why);
    // NrOnDenoised: mochizuki's lists for this job, run by the between slot from EnqueueNetwork to EnqueuePost (D3D12:
    // between the halves of the game's list); image: the one Record gave (D3D12), null to ask PrepareDenoised. The
    // DXGI format the lists write back into the image, 0 when none were armed.
    uint32_t RecordDenoisedNr(const NVSDK_NGX_Parameter& params, const OnrRrFrame& frame, void* job, const OnrRrDenoisedImage* image,
                              bool onOutput = false);
    // the hop's GPU timeline of a timed frame of this slot into the log (render thread)
    void LogHopTiming(int slotIndex);
    // the NR span of a slot whose lists are done (render thread); the last one, when recent
    void ReadNrTime(int slotIndex);
    std::optional<float> NrTime() const;
    static int32_t Between(void* feature, void* job, void* queue);
    // D3D12 backend: the frame recorded into the game's list (Record / RecordPost)
    bool EvaluateD3d12(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters);
    static int32_t BetweenD3d12(void* feature, void* job, void* queue);
};
