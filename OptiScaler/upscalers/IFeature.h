#pragma once
#include "SysUtils.h"

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>

#include <array>
#include <unordered_set>
#include <Util.h>

#define DLSS_MOD_ID_OFFSET 1000000

inline static unsigned int handleCounter = DLSS_MOD_ID_OFFSET;

struct InitFlags
{
    bool IsHdr;
    bool SharpenEnabled;
    bool LowResMV;
    bool AutoExposure;
    bool DepthInverted;
    bool JitteredMV;
    bool DynamicResolution;
};

static auto sumOpts(const auto&... opts) -> std::optional<double>
{
    if ((opts.has_value() || ... || false))
    {
        return (opts.value_or(0.0) + ... + 0.0);
    }

    return std::nullopt;
}

// DLSS subrects, where each input and the output of this feature's view are in the game's textures
enum class SubrectSlot : uint8_t
{
    Color,
    Depth,
    MV,
    Mask, // Bias current color mask
    Output,
    Count
};

struct Subrect
{
    uint32_t X = 0;
    uint32_t Y = 0;
    uint32_t Width = 0;
    uint32_t Height = 0;

    // A view at (0, 0) is used as is
    bool HasOffset() const { return X != 0 || Y != 0; }

    // The rest of the texture can hold other views
    bool IsPartOf(uint64_t InWidth, uint32_t InHeight) const
    {
        return HasOffset() || Width < InWidth || Height < InHeight;
    }
};

// Base X/Y parameter names, in SubrectSlot order
inline constexpr std::array<std::pair<const char*, const char*>, (size_t) SubrectSlot::Count> SubrectBaseKeys = { {
    { NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y },
    { NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y },
    { NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y },
    { NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X,
      NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y },
    { NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y },
} };

struct DetailedGpuTime
{
    std::string name;
    double time = 0.0;
    bool includedInUpscalerTime = false;
};

class IFeature
{
  private:
    bool _isInited = false;
    int _featureFlags = 0;
    InitFlags _initFlags = {};

    NVSDK_NGX_PerfQuality_Value _perfQualityValue;

    struct JitterInfo
    {
        float x;
        float y;
    };

    struct hashFunction
    {
        size_t operator()(const std::pair<float, float>& p) const
        {
            size_t h1 = std::hash<float>()(p.first);
            size_t h2 = std::hash<float>()(p.second);
            return h1 ^ (h2 << 1);
        }
    };

    std::unordered_set<std::pair<float, float>, hashFunction> _jitterInfo;

  protected:
    // Name of the custom provider it runs, empty for the regular ones
    std::string _customName;

    // D3D11with12
    inline static ID3D12Device* _dx11on12Device = nullptr;
    inline static ID3D12Device* _localDx11on12Device = nullptr;

    bool _initParameters = false;
    NVSDK_NGX_Handle* _handle = nullptr;

    float _sharpness = 0; // Used by the feature itself, might get spoofed to 0 when RCAS is used
    std::optional<float> _actualSharpness = std::nullopt;
    bool _hasColor = false;
    bool _hasDepth = false;
    bool _hasMV = false;
    bool _hasTM = false;
    bool _accessToReactiveMask = false;
    bool _hasExposure = false;
    bool _hasOutput = false;
    bool _depthLinear = false;
    bool _fgLinearDepth = false;

    std::array<Subrect, (size_t) SubrectSlot::Count> _subrects {};
    bool _outputSubrects = false;

    // PadToMaxUpscaleSize quirk, the upscaler stays at the max upscale size and the render size created with it
    bool _padToMaxUpscaleSize = false;
    unsigned int _maxRenderWidth = 0;
    unsigned int _maxRenderHeight = 0;
    uint32_t _subrectLogged = 0; // Bit per slot, log once per feature
    uint32_t _subrectWarned = 0;
    bool _integerMaskWarned = false;

    unsigned int _renderWidth = 0;
    unsigned int _renderHeight = 0;
    unsigned int _targetWidth = 0;
    unsigned int _targetHeight = 0;
    unsigned int _displayWidth = 0;
    unsigned int _displayHeight = 0;

    long _frameCount = 0;
    bool _featureFrozen = false;
    bool _moduleLoaded = false;

    std::optional<double> lastUpscalerTime {};
    std::optional<double> lastRcasTime {};
    std::optional<double> lastOutputScalingTime {};

    void SetHandle(unsigned int InHandleId);
    bool SetInitParameters(NVSDK_NGX_Parameter* InParameters);
    void GetRenderResolution(const NVSDK_NGX_Parameter* InParameters, unsigned int* OutWidth, unsigned int* OutHeight);
    void ReadSubrects(const NVSDK_NGX_Parameter* InParameters);
    // The game renders past the size this feature was created with, which DLSS takes up to the output's: dynamic
    // resolution, or a create while it was low (a switch in the menu, the first dispatch of an FSR or XeSS game).
    // Only with a render size of the game's own that its colour texture holds.
    static bool PastCreateSize(const NVSDK_NGX_Parameter* InParameters, uint32_t InMaxWidth, uint32_t InMaxHeight,
                               uint32_t InOutWidth, uint32_t InOutHeight, uint64_t InTextureWidth, uint32_t InTextureHeight);
    const Subrect& GetSubrect(SubrectSlot InSlot) const { return _subrects[(size_t) InSlot]; }
    // Warns once when the subrect is outside the texture, otherwise logs it once
    bool SubrectFits(SubrectSlot InSlot, const Subrect& InRect, uint64_t InWidth, uint32_t InHeight);
    // Upscalers and passes work on the view at (0, 0) of our buffers, a last pass writes it to the output base.
    // Native subrect upscalers without passes write there by themselves.
    bool PlacesOutput(const Subrect& InRect, bool InHasPasses) const;
    static void SetSubrectBase(NVSDK_NGX_Parameter* InParameters, SubrectSlot InSlot, uint32_t InX, uint32_t InY);
    // Warns once that a mask with this integer format is ignored
    void WarnIntegerMask(uint32_t InFormat);
    void GetDynamicOutputResolution(NVSDK_NGX_Parameter* InParameters, unsigned int* width, unsigned int* height);
    float GetSharpness(const NVSDK_NGX_Parameter* InParameters);

    virtual void SetInit(bool InValue) { _isInited = InValue; }

    // Set on a feature that is itself the enlargement half of another. Such a feature never splits in
    // turn: it is the half that does the enlarging, and it writes at display resolution.
    bool _isEnlargementStage = false;

  public:
    NVSDK_NGX_Handle* Handle() const { return _handle; };
    static unsigned int GetNextHandleId() { return handleCounter++; }
    int GetFeatureFlags() const { return _featureFlags; }

    void MarkEnlargementStage() { _isEnlargementStage = true; }
    bool IsEnlargementStage() const { return _isEnlargementStage; }

    virtual bool IsWithDx12() = 0;
    virtual feature_version Version() = 0;
    virtual Upscaler GetUpscalerType() const = 0;
    virtual API Api() const = 0;
    std::string Name() const { return UpscalerDisplayName(GetUpscalerType()); };
    // Without the version, a custom provider's name instead of the upscaler it runs as
    std::string ShortName() const { return _customName.empty() ? UpscalerShortName(GetUpscalerType()) : _customName; };
    const std::string& CustomName() const { return _customName; }
    void SetCustomName(const std::string& name) { _customName = name; }
    virtual std::optional<double> ReadUpscalerTime(void* commandQueue) { return std::nullopt; }
    virtual void ReadDetailedGpuTimes(void* commandQueue, std::vector<DetailedGpuTime>& detailedGpuTimes) {};

    // Features that record GPU work into their own command lists and submit
    // them at present time (after the title's own submissions, before the
    // swapchain present) override this. Called once per present; no-op by
    // default.
    virtual void SubmitDeferredCommandLists() {};

    virtual size_t JitterCount() { return _jitterInfo.size(); }

    virtual void TickFrozenCheck(uint32_t presentPerEval = 1);
    virtual bool IsFrozen() { return _featureFrozen; };
    virtual bool UpdateOutputResolution(const NVSDK_NGX_Parameter* InParameters);
    // Smaller FFX upscale sizes are padded to the max one, without recreating the upscaler
    bool PadsToMaxUpscaleSize() const { return _padToMaxUpscaleSize; }
    virtual unsigned int DisplayWidth() { return _displayWidth; };
    virtual unsigned int DisplayHeight() { return _displayHeight; };
    // Where the split lives, rather than in _targetWidth.
    //
    // Every upscaler's ProcessInitParams assigns _targetWidth from the display size after
    // SetInitParameters has run, so a value written there does not survive to the build. Answering
    // here instead puts the split ahead of all of them, including the OutWidth each one publishes to
    // its own NGX feature.
    bool DualFeatureSplit() const;

    virtual unsigned int TargetWidth() { return DualFeatureSplit() ? _renderWidth : _targetWidth; };
    virtual unsigned int TargetHeight() { return DualFeatureSplit() ? _renderHeight : _targetHeight; };
    virtual unsigned int RenderWidth() { return _renderWidth; };
    virtual unsigned int RenderHeight() { return _renderHeight; };
    virtual NVSDK_NGX_PerfQuality_Value PerfQualityValue() { return _perfQualityValue; }
    virtual bool IsInitParameters() { return _initParameters; };
    virtual bool IsInited() { return _isInited; }
    virtual float Sharpness()
    {
        if (_actualSharpness.has_value())
            return _actualSharpness.value();
        return _sharpness;
    }
    virtual bool HasColor() { return _hasColor; }
    virtual bool HasDepth() { return _hasDepth; }
    virtual bool HasMV() { return _hasMV; }
    virtual bool HasTM() { return _hasTM; }
    virtual bool AccessToReactiveMask() { return _accessToReactiveMask; }
    virtual bool HasExposure() { return _hasExposure; }
    virtual bool HasOutput() { return _hasOutput; }
    virtual bool ModuleLoaded() { return _moduleLoaded; }
    virtual long FrameCount() { return _frameCount; }
    virtual bool DepthLinear() { return _depthLinear; }
    // Linear view depth that OptiFG turns into reversed-Z device depth (OpenRR, FSR-RR)
    bool FGLinearDepth() const { return _fgLinearDepth; }

    virtual bool AutoExposure() { return _initFlags.AutoExposure; }
    virtual bool DepthInverted() { return _initFlags.DepthInverted; }
    virtual bool IsHdr() { return _initFlags.IsHdr; }
    virtual bool JitteredMV() { return _initFlags.JitteredMV; }
    virtual bool LowResMV() { return _initFlags.LowResMV; }
    virtual bool DynamicResolution() { return _initFlags.DynamicResolution; }
    virtual bool SharpenEnabled() { return _initFlags.SharpenEnabled; }

    virtual bool CallsUpscalerEndByItself() { return false; }

    IFeature(unsigned int InHandleId, NVSDK_NGX_Parameter* InParameters) { SetHandle(InHandleId); }

    virtual ~IFeature() {}
};
