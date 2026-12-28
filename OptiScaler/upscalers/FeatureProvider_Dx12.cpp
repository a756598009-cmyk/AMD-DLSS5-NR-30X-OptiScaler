#include "pch.h"
#include "FeatureProvider_Dx12.h"

#include "Util.h"
#include "Config.h"
#include "dlssnr/amd/AmdBridge.h"

#include "NVNGX_Parameter.h"

#include "upscalers/dlss/DLSSFeature_Dx12.h"
#include "upscalers/dlssd/DLSSDFeature_Dx12.h"
#include "upscalers/fsr2/FSR2Feature_Dx12.h"
#include "upscalers/fsr2_212/FSR2Feature_Dx12_212.h"
#include "upscalers/ffx/FFXFeature_Dx12.h"
#include "upscalers/fsr31/FSRDFeature_Dx12.h"
#include "upscalers/opennr_rr/OpenNrRrFeature_Dx12.h"
#include "upscalers/opensr/OpenSrFeature_Dx12.h"
#include "upscalers/xess/XeSSFeature_Dx12.h"
#include "FeatureProvider_Dx11.h"
#include <proxies/FfxApi_Proxy.h>
#include <misc/IdentifyGpu.h>
#include <misc/CustomProviders.h>
#include <upscalers/nvngx/Nvngx_RR.h>

bool FeatureProvider_Dx12::GetFeature(Upscaler upscaler, UINT handleId, NVSDK_NGX_Parameter* parameters,
                                      std::unique_ptr<IFeature_Dx12>* feature, bool rayReconstruction)
{
    State& state = State::Instance();
    Config& cfg = *Config::Instance();
    auto primaryGpu = IdentifyGpu::getPrimaryGpu();
    // AmdPreSr NeuralHub host: DLSS-SR/DLSS-RR become providers on an AMD GPU once the host
    // module's present publish and gate arm succeeded; NVIDIA keeps its own dlssCapable path.
    const bool dlssCapableForThisProcess = primaryGpu.dlssCapable || state.NeuralHubArmOk;
    ScopedSkipHeapCapture skipHeapCapture {};

    const auto custom = CustomProviders::Selected(API::DX12, upscaler);
    const Upscaler requested = upscaler;

    switch (upscaler)
    {
    case Upscaler::XeSS:
        *feature = std::make_unique<XeSSFeatureDx12>(handleId, parameters);
        break;

    case Upscaler::FSR21:
        *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
        break;

    case Upscaler::FSR22:
        *feature = std::make_unique<FSR2FeatureDx12>(handleId, parameters);
        break;

    case Upscaler::FFX:
        *feature = std::make_unique<FFXFeatureDx12>(handleId, parameters, custom);
        break;

    case Upscaler::DLSS:
        if (!custom.empty())
        {
            *feature = std::make_unique<DLSSFeatureDx12>(handleId, parameters, custom);
            break;
        }
        else if (dlssCapableForThisProcess && state.NVNGX_DLSS_Path.has_value())
        {
            *feature = std::make_unique<DLSSFeatureDx12>(handleId, parameters);
            break;
        }
        else
        {
            *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
            upscaler = Upscaler::FSR21;
            break;
        }

    case Upscaler::DLSSD:
        if (auto customRR = rayReconstruction ? Nvngx_RR::SelectedName(API::DX12) : std::string(); !customRR.empty())
        {
            *feature = std::make_unique<DLSSDFeatureDx12>(handleId, parameters, customRR);
            break;
        }
        else if (dlssCapableForThisProcess && state.NVNGX_DLSSD_Path.has_value())
        {
            *feature = std::make_unique<DLSSDFeatureDx12>(handleId, parameters);
            break;
        }
        else
        {
            *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
            upscaler = Upscaler::FSR21;
            break;
        }

    case Upscaler::OpenSr:
        *feature = std::make_unique<OpenSrFeatureDx12>(handleId, parameters);

        if ((*feature)->ModuleLoaded())
            break;

        *feature = std::make_unique<FFXFeatureDx12>(handleId, parameters);
        upscaler = Upscaler::FFX;
        break;

    case Upscaler::OpenNrRr:
        *feature = std::make_unique<OpenNrRrFeatureDx12>(handleId, parameters);

        if ((*feature)->ModuleLoaded())
            break;

        upscaler = Upscaler::FSR_RR;
        [[fallthrough]];

    case Upscaler::FSR_RR:
        if (FfxApiProxy::IsDenoiserApiImplementedDx12())
        {
            *feature = std::make_unique<FSRDFeatureDx12>(handleId, parameters);
            break;
        }
        else
        {
            // FSR-RR has no upscaler fallback: a Ray Reconstruction request without
            // the denoiser API is a failure, not a quality downgrade. UpscalerOnly
            // opts into creating the feature anyway with the denoiser skipped.
            LOG_ERROR("FfxApi denoiser API is not implemented for Dx12");
            return false;
        }

    default:
        *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
        upscaler = Upscaler::FSR21;
        break;
    }

    bool loaded = (*feature)->ModuleLoaded();

    if (!loaded)
    {
        // Fail after the constructor
        ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "Falling back to FSR 2.1.2" });
        *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
        upscaler = Upscaler::FSR21;
        loaded = true; // Assuming the fallback always loads successfully
    }
    else if (!custom.empty())
    {
        (*feature)->SetCustomName(custom);
    }

    // Ray reconstruction's DLSSD isn't one of the upscalers, nor is a regular one picked for it.
    // FSR-RR and OpenRR are OpenNR's ray reconstruction providers, only a DLSSD that fell back to FSR counts here
    if (rayReconstruction)
    {
        if (requested == Upscaler::DLSSD && upscaler != Upscaler::DLSSD && !Nvngx_RR::Regular().has_value())
            Nvngx_RR::Fallback();

        return loaded;
    }

    // DLSSD is stored in the config as DLSS
    if (upscaler == Upscaler::DLSSD)
        upscaler = Upscaler::DLSS;

    cfg.Dx12Upscaler = upscaler;

    return loaded;
}

// The old feature's sizes, flags and quality, written into the block the new feature is created from.
static void ApplyCreateSize(ContextData<IFeature_Dx12>* contextData)
{
    auto* params = contextData->createParams;
    params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, contextData->createFlags);
    params->Set(NVSDK_NGX_Parameter_Width, contextData->createWidth);
    params->Set(NVSDK_NGX_Parameter_Height, contextData->createHeight);
    params->Set(NVSDK_NGX_Parameter_OutWidth, contextData->createOutWidth);
    params->Set(NVSDK_NGX_Parameter_OutHeight, contextData->createOutHeight);
    params->Set(NVSDK_NGX_Parameter_PerfQualityValue, contextData->createQuality);
    if (contextData->featureID == NVSDK_NGX_Feature_RayReconstruction)
        DLSSDFeature::SyncCreateParams(params);
}

bool FeatureProvider_Dx12::ChangeFeature(Upscaler upscaler, ID3D12Device* device, ID3D12GraphicsCommandList* cmdList,
                                         UINT handleId, NVSDK_NGX_Parameter* parameters,
                                         ContextData<IFeature_Dx12>* contextData)
{
    State& state = State::Instance();
    Config& cfg = *Config::Instance();

    if (!state.changeBackend[handleId])
        return false;

    // Ray reconstruction runs on DLSSD, FSR-RR or OpenRR, picked through the request and the context's featureKey
    // (below); a custom DLSSD comes from Nvngx_RR
    const bool rayReconstruction =
        contextData->featureID == NVSDK_NGX_Feature_RayReconstruction || state.rrHandles.contains(handleId);
    Upscaler& backend = contextData->newBackend;

    if (contextData->changeBackendCounter == 0)
    {
        // Without a request it is a recreation, or the fallback a failed init left here
        if (auto request = std::exchange(state.backendRequests[handleId], std::nullopt); request.has_value())
        {
            backend = request.value();
            state.newBackend = Upscaler::Reset;
        }
    }

    // danielblnc 0.8.0's host left out beside another NR runtime: DLSS picked in the menu loads it now.
    if ((backend == Upscaler::DLSS || backend == Upscaler::DLSSD) && DlssNr::AmdBridge::NgxHostDeferred())
        DlssNr::AmdBridge::EnsureNgxHost(device, nullptr, true);

    const bool dlssOnNonCapable = !IdentifyGpu::getPrimaryGpu().dlssCapable && !state.NeuralHubArmOk &&
                                  (backend == Upscaler::DLSS || backend == Upscaler::DLSSD) &&
                                  CustomProviders::Selected(API::DX12, backend).empty() &&
                                  !(rayReconstruction && !Nvngx_RR::SelectedName(API::DX12).empty());
    const bool recreate = backend == Upscaler::Reset;
    // A recreated Ray Reconstruction stays on its provider; the config only names Super Resolution upscalers
    if (recreate && contextData->featureID == NVSDK_NGX_Feature_RayReconstruction &&
        (contextData->featureKey == Upscaler::OpenNrRr || contextData->featureKey == Upscaler::FSR_RR))
        backend = contextData->featureKey;
    else if (recreate || dlssOnNonCapable)
        backend = cfg.Dx12Upscaler.value_or_default();

    if (contextData->featureID == NVSDK_NGX_Feature_RayReconstruction)
    {
        const auto primaryGpu = IdentifyGpu::getPrimaryGpu();
        // NVIDIA's (or NeuralHub's) DLSSD, or a custom one (custom/<name>/dlssd or a plugin provider)
        const bool dlssdCapable =
            ((primaryGpu.dlssCapable || state.NeuralHubArmOk) && state.NVNGX_DLSSD_Path.has_value()) ||
            !Nvngx_RR::SelectedName(API::DX12).empty();
        const bool fsrRrCapable =
            primaryGpu.vendorId != VendorId::Nvidia && FfxApiProxy::IsDenoiserApiImplementedDx12();
        const bool openNrRrCapable =
            backend == Upscaler::OpenNrRr && device != nullptr && OpenNrRr::Usable(device->GetAdapterLuid());

        if ((backend == Upscaler::DLSS || backend == Upscaler::DLSSD ||
             (recreate && contextData->featureKey == Upscaler::DLSSD)) &&
            dlssdCapable)
        {
            backend = Upscaler::DLSSD;
            contextData->featureKey = Upscaler::DLSSD;
        }
        else if ((backend == Upscaler::FFX || backend == Upscaler::FSR_RR) && fsrRrCapable)
        {
            backend = Upscaler::FSR_RR;
            contextData->featureKey = Upscaler::FSR_RR;
        }
        else if (openNrRrCapable)
        {
            contextData->featureKey = Upscaler::OpenNrRr;
        }
        // OpenSR picked for Super Resolution marks this handle too; Ray Reconstruction keeps OpenRR (below)
        else if (contextData->featureKey == Upscaler::OpenNrRr && backend != Upscaler::OpenSr)
        {
            // Leaving OpenRR, by choice or after a failure: the provider Ray Reconstruction had before it.
            backend = fsrRrCapable ? Upscaler::FSR_RR : dlssdCapable ? Upscaler::DLSSD : Upscaler::FSR21;
            contextData->featureKey = backend;
        }
        else if (backend != contextData->featureKey)
        {
            backend = contextData->featureKey;
        }
    }
    else if (backend == Upscaler::OpenNrRr || backend == Upscaler::FSR_RR)
    {
        // These are for Ray Reconstruction only. A Super Resolution feature recreated while the config names it
        // runs FFX; one asked to switch to it keeps what it runs.
        if (!recreate)
        {
            backend = Upscaler::Reset;
            state.changeBackend[handleId] = false;
            return false;
        }

        backend = Upscaler::FFX;
    }
    else if (backend == Upscaler::OpenSr &&
             (device == nullptr || !OpenSr::Usable(device->GetAdapterLuid())))
    {
        // OpenSR picked (or recreated) where it cannot run: FSR instead
        LOG_INFO("OpenSR not used: {}", OpenSr::Reason());
        ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "OpenSR cannot run here, see the log" });
        backend = Upscaler::FFX;
    }

    contextData->changeBackendCounter++;

    LOG_INFO("changeBackend is true, counter: {0}", contextData->changeBackendCounter);

    // first release everything
    if (contextData->changeBackendCounter == 1)
    {
        if (state.currentFG != nullptr && state.activeFgInput == FGInput::Upscaler)
        {
            state.fgChanged = true;
            state.clearCapturedHudlesses = true;
        }

        if (contextData->feature != nullptr)
        {
            LOG_INFO("changing backend to {}", UpscalerDisplayName(backend));

            auto* dc = contextData->feature.get();
            // Use given params if using DLSS passthrough
            const bool isPassthrough = backend == Upscaler::DLSSD || backend == Upscaler::DLSS;

            // A retry after a failed init still has the previous ones
            if (!contextData->createParamsFromGame)
                TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::D3D12_DestroyParameters());

            contextData->createParams = isPassthrough ? parameters : GetNGXParameters(API::DX12, false);
            contextData->createParamsOwned = !isPassthrough;
            contextData->createParamsFromGame = isPassthrough;
            contextData->createFlags = dc->GetFeatureFlags();
            contextData->createWidth = dc->RenderWidth();
            contextData->createHeight = dc->RenderHeight();
            contextData->createOutWidth = dc->DisplayWidth();
            contextData->createOutHeight = dc->DisplayHeight();
            contextData->createQuality = dc->PerfQualityValue();
            ApplyCreateSize(contextData);

            // The FFX inputs' padding, set on the game's parameters
            int padToMax = 0;
            parameters->Get("OptiScaler.PadToMaxUpscaleSize", &padToMax);

            if (padToMax)
            {
                // Our parameter store converts the int flags
                if (!isPassthrough)
                {
                    for (const char* name :
                         { "OptiScaler.PadToMaxUpscaleSize", "OptiScaler.PadExactUpscaleSize",
                           "OptiScaler.PadExactWidth", "OptiScaler.PadExactHeight", "FSR.maxRenderSize.width",
                           "FSR.maxRenderSize.height", "FSR.maxUpscaleSize.width", "FSR.maxUpscaleSize.height" })
                    {
                        unsigned int value = 0;
                        parameters->Get(name, &value);
                        contextData->createParams->Set(name, value);
                    }
                }

                // Backends that handle upscaleSize themselves take these as their max, not an exact size
                unsigned int maxWidth = 0;
                unsigned int maxHeight = 0;
                unsigned int maxRenderWidth = 0;
                unsigned int maxRenderHeight = 0;
                parameters->Get("FSR.maxUpscaleSize.width", &maxWidth);
                parameters->Get("FSR.maxUpscaleSize.height", &maxHeight);
                parameters->Get("FSR.maxRenderSize.width", &maxRenderWidth);
                parameters->Get("FSR.maxRenderSize.height", &maxRenderHeight);

                if (maxWidth > 0 && maxHeight > 0 && maxRenderWidth > 0 && maxRenderHeight > 0)
                {
                    contextData->createParams->Set(NVSDK_NGX_Parameter_Width, maxRenderWidth);
                    contextData->createParams->Set(NVSDK_NGX_Parameter_Height, maxRenderHeight);
                    contextData->createParams->Set(NVSDK_NGX_Parameter_OutWidth, maxWidth);
                    contextData->createParams->Set(NVSDK_NGX_Parameter_OutHeight, maxHeight);
                }
            }

            dc = nullptr;

            State::Instance().currentFeature = nullptr;

            Util::DelayedDestroy(std::move(contextData->feature));

            // LOG_DEBUG("sleeping before reset of current feature for 1000ms");
            // std::this_thread::sleep_for(std::chrono::milliseconds(1000));

            // contextData->feature.reset();
            // contextData->feature = nullptr;
        }
        else // Clean up state if no feature is set
        {
            LOG_ERROR("can't find handle {0} in Dx12Contexts!", handleId);

            backend = Upscaler::Reset;
            state.changeBackend[handleId] = false;

            if (contextData->createParamsOwned && contextData->createParams != nullptr)
            {
                TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::D3D12_DestroyParameters());
                contextData->createParams = nullptr;
                contextData->createParamsOwned = false;
            }
            else
            {
                contextData->createParams = nullptr;
            }

            contextData->changeBackendCounter = 0;

            return false;
        }

        return true;
    }

    // create new feature
    if (contextData->changeBackendCounter == 2)
    {
        LOG_INFO("Creating new {} upscaler", UpscalerDisplayName(backend));
        contextData->feature.reset();

        // The game's block was refilled by the evaluates since: a Ray Reconstruction switched back from FSR-RR was
        // created at display size (1920x1080 for a 1280x720 frame in Cyberpunk) and the GPU hung.
        if (!contextData->createParamsOwned)
            ApplyCreateSize(contextData);

        if (!GetFeature(backend, handleId, contextData->createParams, &contextData->feature, rayReconstruction))
        {
            LOG_ERROR("Upscaler can't created");

            // End the change, phase 3 would Init a null feature
            contextData->feature.reset();
            backend = Upscaler::Reset;
            state.changeBackend[handleId] = false;

            if (!contextData->createParamsFromGame)
                TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::D3D12_DestroyParameters());

            contextData->createParams = nullptr;
            contextData->changeBackendCounter = 0;

            return false;
        }

        return true;
    }

    // init feature
    if (contextData->changeBackendCounter == 3)
    {
        if (!contextData->createParamsOwned)
            ApplyCreateSize(contextData);

        auto initResult = contextData->feature->Init(device, cmdList, contextData->createParams);

        contextData->changeBackendCounter = 0;

        if (!initResult)
        {
            LOG_ERROR("init failed with {0} feature", UpscalerDisplayName(backend));

            if (backend == Upscaler::OpenSr)
            {
                backend = Upscaler::FFX;
                ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "OpenSR did not start, FSR instead (see the log)" });
            }
            else if (backend == Upscaler::OpenNrRr)
            {
                OpenNrRr::InitFailed();
                backend = FfxApiProxy::IsDenoiserApiImplementedDx12() ? Upscaler::FSR_RR : Upscaler::FSR21;
                contextData->featureKey = backend;
            }
            else if (rayReconstruction && backend == Upscaler::DLSSD)
            {
                // A failed custom DLSSD isn't used again (NVIDIA's runs next), NVIDIA's failing goes to FSR.
                // The FSR fallback isn't retried
                if (!Nvngx_RR::InitFailed(contextData->feature.get()))
                {
                    state.changeBackend[handleId] = false;
                    return false;
                }

                if (Nvngx_RR::Backend(API::DX12) != Upscaler::DLSSD)
                {
                    backend = FfxApiProxy::IsDenoiserApiImplementedDx12() ? Upscaler::FSR_RR : Upscaler::FSR21;
                    contextData->featureKey = backend;
                }
            }
            else if (backend == Upscaler::FSR_RR)
            {
                // As at creation: OpenRR when it can run (not one that stopped this session), else FSR 2.1.2
                backend = OpenNrRr::SplitReady() && OpenNrRr::Usable(device->GetAdapterLuid()) ? Upscaler::OpenNrRr
                                                                                               : Upscaler::FSR21;
                contextData->featureKey = backend;
                ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "FSR-RR did not start, see the log" });
            }
            else if (rayReconstruction)
            {
                // A regular upscaler failed for ray reconstruction, it isn't retried
                state.changeBackend[handleId] = false;
                return false;
            }
            else if (cfg.Dx12Upscaler == Upscaler::DLSS)
            {
                backend = Upscaler::XeSS;
                ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "Falling back to XeSS" });
            }
            else if (backend != Upscaler::FSR21)
            {
                backend = Upscaler::FSR21;
                ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "Falling back to FSR 2.1.2" });
            }
            else
            {
                // The last fallback, the evaluate says when to try again
                state.changeBackend[handleId] = false;
                return false;
            }

            state.changeBackend[handleId] = true;

            return false;
        }
        else
        {
            LOG_INFO("init successful for {0}, upscaler changed", UpscalerDisplayName(backend));

            backend = Upscaler::Reset;
            state.changeBackend[handleId] = state.backendRequests[handleId].has_value(); // Asked meanwhile
            contextData->givenUp = 0;
        }

        // Delete only the temporary table this provider created. The game's own table is
        // still referenced by the feature during Evaluate and must outlive ChangeFeature.
        if (contextData->createParamsOwned && contextData->createParams != nullptr)
        {
            TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::D3D12_DestroyParameters());
            contextData->createParams = nullptr;
            contextData->createParamsOwned = false;
        }
    }

    // if initial feature can't be inited
    state.currentFeature = contextData->feature.get();

    if (state.currentFG != nullptr && state.activeFgInput == FGInput::Upscaler)
        state.currentFG->UpdateTarget();

    return true;
}
