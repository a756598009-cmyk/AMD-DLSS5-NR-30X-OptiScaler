#pragma once
#include <upscalers/IFeature_Dx12.h>
#include "opensr_api.h"

#include <string>

// OpenSrRuntime.dll, loaded once from OptiScaler's folder: DLSS Super Resolution (presets K, L, M) on AMD.
namespace OpenSr
{
// Loads the runtime and asks it once whether this adapter and an nvngx_dlss.dll it knows can run the network.
bool Usable(LUID adapter);
// Whether Usable has run, and why OpenSR is not offered (empty while it is).
bool Checked();
std::string Reason();
// A failure this session: OpenSR stays off until the game restarts.
void Block(const std::string& why);
// Why a feature with these DLSS create flags and sizes cannot run it; empty when it can.
std::string Refusal(int createFlags, unsigned renderWidth, unsigned renderHeight, unsigned outWidth, unsigned outHeight);
// The running context's state, for the menu. False without one.
bool Info(OsrInfo& info);
// The nvngx_dlss.dll the weights come from.
std::wstring DlssPath();
// The same with its version and where it was found, for the menu.
std::string DlssShown();
// The preset asked for in the INI ([OpenSR] Preset) or picked in the menu.
uint32_t PresetFromConfig();
} // namespace OpenSr

class OpenSrFeatureDx12 : public IFeature_Dx12
{
  public:
    OpenSrFeatureDx12(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters);
    ~OpenSrFeatureDx12();

    feature_version Version() override { return { 0, 1, 2 }; } // OSR_RUNTIME_VERSION
    Upscaler GetUpscalerType() const override { return Upscaler::OpenSr; }
    bool IsWithDx12() final { return false; }

  protected:
    bool InitInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) override;
    bool EvaluateInternal(ID3D12GraphicsCommandList* InCommandList, NVSDK_NGX_Parameter* InParameters) override;

  private:
    void* _context = nullptr;
    uint32_t _maxRenderWidth = 0;
    uint32_t _maxRenderHeight = 0;
    bool _fellBack = false;
    bool _warnFloatLdr = false;
    uint32_t _preset = OSR_PRESET_K;

    bool OsrAutoExposure() const;

    void FallBack(const std::string& why);
};
