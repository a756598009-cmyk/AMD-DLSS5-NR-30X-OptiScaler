#include <pch.h>
#include "FeatureProvider_Vk.h"

#include "Util.h"
#include "Config.h"

#include "NVNGX_Parameter.h"

#include "upscalers/fsr2/FSR2Feature_Vk.h"
#include "upscalers/dlss/DLSSFeature_Vk.h"
#include "upscalers/dlss/DLSSFeature_VkOnDx12.h"
#include "upscalers/dlssd/DLSSDFeature_Vk.h"
#include "upscalers/fsr2_212/FSR2Feature_Vk_212.h"
#include "upscalers/fsr2_212/FSR2Feature_VkOnDx12_212.h"
#include "upscalers/ffx/FFXFeature_Vk.h"
#include "upscalers/xess/XeSSFeature_Vk.h"
#include "upscalers/ffx/FFXFeature_VkOn12.h"
#include <misc/IdentifyGpu.h>
#include <dlssnr/amd/AmdBridge.h>
#include "upscalers/opennr_rr/OpenNrRrFeature_Dx12.h"
#include "upscalers/opennr_rr/OpenNrRrFeature_Vk.h"
#include "upscalers/opensr/OpenSrFeature_Vk.h"
#include <misc/CustomProviders.h>
#include <upscalers/nvngx/Nvngx_RR.h>

bool FeatureProvider_Vk::GetFeature(Upscaler upscaler, UINT handleId, NVSDK_NGX_Parameter* parameters,
                                    std::unique_ptr<IFeature_Vk>* feature, bool rayReconstruction)
{
    State& state = State::Instance();
    Config& cfg = *Config::Instance();
    auto primaryGpu = IdentifyGpu::getPrimaryGpu();
    // The NeuralHub host answers NGX for D3D12 only (NVSDK_NGX_VULKAN_Init is refused), so on an AMD GPU native
    // Vulkan DLSS always failed and fell back to XeSS. It runs as DLSS w/Dx12 instead. A Vulkan game never makes the
    // NGX D3D12 calls that arm the host, so it is armed here, on the D3D12 device the w/Dx12 bridge uses.
    const bool wantsDlss = upscaler == Upscaler::DLSS || upscaler == Upscaler::DLSS_on12;
    if (wantsDlss && !primaryGpu.dlssCapable && DlssNr::AmdBridge::NgxHostInstalled())
    {
        DlssNr::AmdBridge::EnsureNgxHostForInterop();
        if (upscaler == Upscaler::DLSS)
        {
            LOG_INFO("DLSS on Vulkan runs w/Dx12: the NeuralHub host serves DLSS on D3D12 only");
            upscaler = Upscaler::DLSS_on12;
        }
    }

    // AmdPreSr NeuralHub host: the armed host module serves DLSS on an AMD GPU too.
    const bool dlssCapableForThisProcess = primaryGpu.dlssCapable || state.NeuralHubArmOk;

    const auto custom = CustomProviders::Selected(API::Vulkan, upscaler);
    const Upscaler requested = upscaler;

    switch (upscaler)
    {
    case Upscaler::XeSS:
        *feature = std::make_unique<XeSSFeature_Vk>(handleId, parameters);
        break;

    case Upscaler::FSR21:
        *feature = std::make_unique<FSR2FeatureVk212>(handleId, parameters);
        break;

    case Upscaler::FSR21_on12:
        // An ini that still names fsr21_12 gets the native one: the w/Dx12 FSR is no longer offered on Vulkan.
        *feature = std::make_unique<FSR2FeatureVk212>(handleId, parameters);
        upscaler = Upscaler::FSR21;
        break;

    case Upscaler::FSR22:
        *feature = std::make_unique<FSR2FeatureVk>(handleId, parameters);
        break;

    case Upscaler::FFX:
        *feature = std::make_unique<FFXFeatureVk>(handleId, parameters, custom);
        break;

    case Upscaler::FFX_on12:
        // An ini that still names the w/Dx12 FFX gets the native one: it is no longer offered on Vulkan
        *feature = std::make_unique<FFXFeatureVk>(handleId, parameters,
                                                  CustomProviders::Selected(API::Vulkan, Upscaler::FFX));
        upscaler = Upscaler::FFX;
        break;

    case Upscaler::DLSS:
        // A custom DLSS doesn't need a DLSS capable GPU
        if (!custom.empty() || (dlssCapableForThisProcess && state.NVNGX_DLSS_Path.has_value()))
        {
            *feature = std::make_unique<DLSSFeatureVk>(handleId, parameters, custom);
            break;
        }
        else
        {
            *feature = std::make_unique<FSR2FeatureVk>(handleId, parameters);
            upscaler = Upscaler::FSR22;
            break;
        }

    case Upscaler::DLSS_on12:
        if (dlssCapableForThisProcess && state.NVNGX_DLSS_Path.has_value())
        {
            *feature = std::make_unique<DLSSFeatureVkOnDx12>(handleId, parameters);
            break;
        }
        else
        {
            *feature = std::make_unique<FSR2FeatureVk>(handleId, parameters);
            upscaler = Upscaler::FSR22;
            break;
        }

    case Upscaler::OpenNrRr:
        *feature = std::make_unique<OpenNrRrFeatureVk>(handleId, parameters);

        if ((*feature)->ModuleLoaded())
            break;

        *feature = std::make_unique<FSR2FeatureVk>(handleId, parameters);
        upscaler = Upscaler::FSR22;
        break;

    case Upscaler::OpenSr:
        *feature = std::make_unique<OpenSrFeatureVk>(handleId, parameters);

        if ((*feature)->ModuleLoaded())
            break;

        *feature = std::make_unique<FFXFeatureVk>(handleId, parameters, CustomProviders::Selected(API::Vulkan, Upscaler::FFX));
        upscaler = Upscaler::FFX;
        break;

    case Upscaler::DLSSD:
        if (auto customRR = rayReconstruction ? Nvngx_RR::SelectedName(API::Vulkan) : std::string(); !customRR.empty())
        {
            *feature = std::make_unique<DLSSDFeatureVk>(handleId, parameters, customRR);
            break;
        }
        else if (dlssCapableForThisProcess && state.NVNGX_DLSSD_Path.has_value())
        {
            *feature = std::make_unique<DLSSDFeatureVk>(handleId, parameters);
            break;
        }
        else
        {
            *feature = std::make_unique<FSR2FeatureVk>(handleId, parameters);
            upscaler = Upscaler::FSR22;
            break;
        }

    default:
        *feature = std::make_unique<FSR2FeatureVk>(handleId, parameters);
        upscaler = Upscaler::FSR22;
        break;
    }

    bool loaded = (*feature)->ModuleLoaded();

    if (!loaded)
    {
        // Fail after the constructor
        ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "Falling back to FSR 2.2" });
        *feature = std::make_unique<FSR2FeatureVk>(handleId, parameters);
        upscaler = Upscaler::FSR22;
        loaded = true; // Assuming the fallback always loads successfully
    }
    else if (!custom.empty())
    {
        (*feature)->SetCustomName(custom);
    }

    // Ray reconstruction's DLSSD isn't one of the upscalers, nor is a regular one picked for it.
    // OpenRR is OpenNR's ray reconstruction provider, only a DLSSD that fell back to FSR counts here
    if (rayReconstruction)
    {
        if (requested == Upscaler::DLSSD && upscaler != Upscaler::DLSSD && !Nvngx_RR::Regular().has_value())
            Nvngx_RR::Fallback();

        return loaded;
    }

    // DLSSD is stored in the config as DLSS; OpenRR is never the upscaler a Super Resolution request gets
    if (upscaler == Upscaler::DLSSD)
        upscaler = Upscaler::DLSS;

    if (upscaler != Upscaler::OpenNrRr)
        cfg.VulkanUpscaler = upscaler;

    return loaded;
}

bool FeatureProvider_Vk::ChangeFeature(Upscaler upscaler, VkInstance instance, VkPhysicalDevice pd, VkDevice device,
                                       VkCommandBuffer cmdBuffer, PFN_vkGetInstanceProcAddr gipa,
                                       PFN_vkGetDeviceProcAddr gdpa, UINT handleId, NVSDK_NGX_Parameter* parameters,
                                       ContextData<IFeature_Vk>* contextData)
{
    State& state = State::Instance();
    Config& cfg = *Config::Instance();

    // Ray reconstruction runs on DLSSD (NVIDIA's, NeuralHub's or a custom one from Nvngx_RR) or OpenRR, picked
    // through the request
    const bool rrFeature = contextData->featureID == NVSDK_NGX_Feature_RayReconstruction;
    const bool rayReconstruction = rrFeature || state.rrHandles.contains(handleId);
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

    const bool dlssOnNonCapable = !IdentifyGpu::getPrimaryGpu().dlssCapable && !DlssNr::AmdBridge::NgxHostInstalled() &&
                                  (backend == Upscaler::DLSS || backend == Upscaler::DLSS_on12) &&
                                  CustomProviders::Selected(API::Vulkan, backend).empty();

    // A recreated Ray Reconstruction stays on what it runs; the config only names Super Resolution upscalers
    if (auto* running = contextData->feature.get(); backend == Upscaler::Reset && rrFeature && running != nullptr &&
        running->IsInited() && IdentifyGpu::getPrimaryGpu().vendorId != VendorId::Nvidia)
        backend = running->IsWithDx12() ? Upscaler::DLSS_on12 : running->GetUpscalerType();

    if (backend == Upscaler::Reset || dlssOnNonCapable)
        backend = cfg.VulkanUpscaler.value_or_default();

    // OpenRR only takes a Ray Reconstruction feature on the device made for it
    if (backend == Upscaler::OpenNrRr && contextData->changeBackendCounter == 0)
    {
        std::string why;
        if (!rrFeature || !OpenNrRr::VkUsable(device, pd, &why))
        {
            LOG_WARN("OpenRR not taken: {}", rrFeature ? why : "not a Ray Reconstruction feature");
            backend = Upscaler::Reset;
            state.changeBackend[handleId] = false;
            return true;
        }
    }

    // OpenSR picked (or recreated) where it cannot run: FSR instead
    if (backend == Upscaler::OpenSr && contextData->changeBackendCounter == 0)
    {
        if (std::string why; rrFeature || !OpenSr::VkUsable(device, pd, &why))
        {
            LOG_INFO("OpenSR not used: {}", rrFeature ? "a Ray Reconstruction feature" : why);
            ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "OpenSR cannot run here, see the log" });
            backend = Upscaler::FFX;
        }
    }

    contextData->changeBackendCounter++;

    LOG_INFO("changeBackend is true, counter: {0}", contextData->changeBackendCounter);

    // first release everything
    if (contextData->changeBackendCounter == 1)
    {
        if (contextData->feature != nullptr)
        {
            LOG_INFO("changing backend to {0}", UpscalerDisplayName(backend));

            auto* dc = contextData->feature.get();
            // Use given params if using DLSS passthrough
            const bool isPassthrough =
                backend == Upscaler::DLSSD || backend == Upscaler::DLSS || backend == Upscaler::DLSS_on12;

            // A retry after a failed init still has the previous ones
            if (!contextData->createParamsFromGame)
                TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::VULKAN_DestroyParameters());

            contextData->createParams = isPassthrough ? parameters : GetNGXParameters(API::Vulkan, false);
            contextData->createParamsOwned = !isPassthrough;
            contextData->createParamsFromGame = isPassthrough;
            contextData->createParams->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, dc->GetFeatureFlags());
            contextData->createParams->Set(NVSDK_NGX_Parameter_Width, dc->RenderWidth());
            contextData->createParams->Set(NVSDK_NGX_Parameter_Height, dc->RenderHeight());
            contextData->createParams->Set(NVSDK_NGX_Parameter_OutWidth, dc->DisplayWidth());
            contextData->createParams->Set(NVSDK_NGX_Parameter_OutHeight, dc->DisplayHeight());
            contextData->createParams->Set(NVSDK_NGX_Parameter_PerfQualityValue, dc->PerfQualityValue());
            if (rrFeature)
                DLSSDFeature::SyncCreateParams(contextData->createParams);

            dc = nullptr;

            vkDeviceWaitIdle(device);

            State::Instance().currentFeature = nullptr;

            Util::DelayedDestroy(std::move(contextData->feature));

            // LOG_DEBUG("sleeping before reset of current feature for 1000ms");
            // std::this_thread::sleep_for(std::chrono::milliseconds(1000));

            // contextData->feature.reset();
            // contextData->feature = nullptr;
        }
        else
        {
            LOG_ERROR("can't find handle {0} in VkContexts!", handleId);

            backend = Upscaler::Reset;
            state.changeBackend[handleId] = false;

            if (!contextData->createParamsFromGame)
                TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::VULKAN_DestroyParameters());

            contextData->createParams = nullptr;

            contextData->changeBackendCounter = 0;

            return false;
        }

        return true;
    }

    if (contextData->changeBackendCounter == 2)
    {
        LOG_INFO("Creating new {} upscaler", UpscalerDisplayName(backend));

        contextData->feature.reset();

        if (!GetFeature(backend, handleId, contextData->createParams, &contextData->feature, rayReconstruction))
        {
            LOG_ERROR("Upscaler can't created");

            // End the change, phase 3 would Init a null feature
            contextData->feature.reset();
            backend = Upscaler::Reset;
            state.changeBackend[handleId] = false;

            if (!contextData->createParamsFromGame)
                TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::VULKAN_DestroyParameters());

            contextData->createParams = nullptr;
            contextData->changeBackendCounter = 0;

            return false;
        }

        return true;
    }

    if (contextData->changeBackendCounter == 3)
    {
        // next frame create context
        auto initResult = false;
        {
            ScopedSkipSpoofingGlobal skipSpoofingGlobal {};
            initResult =
                contextData->feature->Init(instance, pd, device, cmdBuffer, gipa, gdpa, contextData->createParams);
        }

        contextData->changeBackendCounter = 0;

        if (!initResult || !contextData->feature->ModuleLoaded())
        {
            LOG_ERROR("init failed with {0} feature", UpscalerDisplayName(backend));

            if (backend == Upscaler::OpenNrRr)
            {
                OpenNrRr::InitFailed();
                backend = Upscaler::FSR22;
            }
            else if (backend == Upscaler::OpenSr)
            {
                backend = Upscaler::FFX;
                ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "OpenSR did not start, FSR instead (see the log)" });
            }
            else if (rayReconstruction && backend != Upscaler::DLSSD)
            {
                // A regular upscaler failed for ray reconstruction, it isn't retried
                Nvngx_RR::InitFailed(contextData->feature.get());
                state.changeBackend[handleId] = false;
                return false;
            }
            else if (rayReconstruction)
            {
                // A failed custom DLSSD isn't used again (NVIDIA's runs next), NVIDIA's failing goes to FSR.
                // The FSR fallback isn't retried
                if (!Nvngx_RR::InitFailed(contextData->feature.get()))
                {
                    state.changeBackend[handleId] = false;
                    return false;
                }

                backend = Nvngx_RR::Backend(API::Vulkan);
            }
            else if (cfg.VulkanUpscaler == Upscaler::DLSS || cfg.VulkanUpscaler == Upscaler::DLSS_on12)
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
            TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::VULKAN_DestroyParameters());
            contextData->createParams = nullptr;
            contextData->createParamsOwned = false;
        }
    }

    // if initial feature can't be inited
    state.currentFeature = contextData->feature.get();

    return true;
}
