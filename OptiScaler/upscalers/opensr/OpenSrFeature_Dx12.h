#pragma once
#include <upscalers/IFeature_Dx12.h>
#include "opensr_api.h"

#include <string>

// OpenSrRuntime.dll, loaded once from OptiScaler's folder: DLSS Super Resolution (presets K, L, M) on AMD.
namespace OpenSr
{
// Loads the runtime and asks it once whether this adapter and an nvngx_dlss.dll it knows can run the network.
bool Usable(LUID adapter);
// The same for the GPU alone (no nvngx_dlss.dll yet: a Vulkan game's device is made before the game looks for DLSS).
bool GpuUsable(LUID adapter, std::string* why);
// Whether Usable has run, and why OpenSR is not offered (empty while it is).
bool Checked();
std::string Reason();
// A failure this session: OpenSR stays off until the game restarts.
void Block(const std::string& why);
// Why a feature with these DLSS create flags and sizes cannot run it; empty when it can.
std::string Refusal(int createFlags, unsigned renderWidth, unsigned renderHeight, unsigned outWidth, unsigned outHeight);
// Output Scaling's target with OpenSR: never under the render size, nor over the 8192 the runtime takes.
void ScaledOutput(float ratio, unsigned renderWidth, unsigned renderHeight, unsigned displayWidth, unsigned displayHeight,
                  unsigned& width, unsigned& height);
// The running context's state, for the menu. False without one.
bool Info(OsrInfo& info);
// The nvngx_dlss.dll the weights come from.
std::wstring DlssPath();
// The same with its version and where it was found, for the menu.
std::string DlssShown();
// The preset asked for in the INI ([OpenSR] Preset) or picked in the menu.
uint32_t PresetFromConfig();
// A Create of L or M refused because the nvngx_dlss.dll has none of its weights (before 310.5.3): true, and the preset is
// K from here on, the INI's kept. OnlyK is that file's version, for the menu; empty while no preset was refused.
bool FallToK(uint32_t preset);
std::string OnlyK();
// The runtime's Vulkan host table (ABI 2): null when OpenSrRuntime.dll has none or did not load.
const OsrApi2* Api2();
// The runtime's last error message.
std::string LastError();
// The context the menu shows; Clear forgets it when it is this one.
void SetInfoContext(void* context);
void ClearInfoContext(void* context);
} // namespace OpenSr

class OpenSrFeatureDx12 : public IFeature_Dx12
{
  public:
    OpenSrFeatureDx12(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters);
    ~OpenSrFeatureDx12();

    feature_version Version() override { return { 0, 1, 6 }; } // OSR_RUNTIME_VERSION
    Upscaler GetUpscalerType() const override { return Upscaler::OpenSr; }
    bool IsWithDx12() final { return false; }
    bool UpdateOutputResolution(const NVSDK_NGX_Parameter* InParameters) override;

  protected:
    bool InitInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) override;
    bool EvaluateInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) override;

  private:
    void* _context = nullptr;
    OsrCreateInfo _createInfo {};
    std::wstring _dlssPath;
    bool _cannotGrow = false;
    uint32_t _maxRenderWidth = 0;
    uint32_t _maxRenderHeight = 0;
    bool _fellBack = false;
    bool _warnFloatLdr = false;
    uint32_t _preset = OSR_PRESET_K;

    bool OsrAutoExposure() const;

    void Grow();
    void FallBack(const std::string& why);
};
