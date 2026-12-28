#pragma once
#include "CommandListProxy.h"
#include <Util.h>
#include <misc/IdentifyGpu.h>

namespace DlssNr::Submission
{
// The list under Streamline's or ReShade's wrapper or our proxy, the one being recorded now
inline ID3D12GraphicsCommandList* NativeList(ID3D12GraphicsCommandList* list)
{
    // {ADEC44E2-61F0-45C3-AD9F-1B37379284FF}: Streamline's interposer gives its base interface for it
    static constexpr GUID kStreamlineBase = {
        0xADEC44E2, 0x61F0, 0x45C3, { 0xAD, 0x9F, 0x1B, 0x37, 0x37, 0x92, 0x84, 0xFF }
    };

    for (int depth = 0; depth < 4; ++depth)
    {
        ILogicalCommandList* logical = nullptr;

        if (SUCCEEDED(list->QueryInterface(__uuidof(ILogicalCommandList), reinterpret_cast<void**>(&logical))) &&
            logical != nullptr)
        {
            ID3D12GraphicsCommandList* native = logical->CurrentNativeList();
            logical->Release();

            if (native == nullptr)
                break;

            list = native;
            continue;
        }

        IUnknown* base = nullptr;

        if (FAILED(list->QueryInterface(kStreamlineBase, reinterpret_cast<void**>(&base))) || base == nullptr)
            base = Util::GetReShadeOriginal(list);

        if (base == nullptr)
            break;

        // the wrappers hand out their base with a reference; the game holds the list for this call
        ID3D12GraphicsCommandList* inner = nullptr;
        base->QueryInterface(IID_PPV_ARGS(&inner));
        base->Release();

        if (inner == nullptr || inner == list)
        {
            if (inner != nullptr)
                inner->Release();
            break;
        }

        inner->Release();
        list = inner;
    }

    return list;
}

// vkd3d-proton's BeginVkCommandBufferInterop takes only its own lists. Under Proton the list OpenSR, OpenRR or OpenFG
// gets may be wrapped (our proxy is armed by mochizuki): hand the runtime the vkd3d-proton list underneath. Anywhere
// else the list is returned as it came.
inline ID3D12GraphicsCommandList* InteropList(ID3D12GraphicsCommandList* list)
{
    static const bool vkd3d = IdentifyGpu::getPrimaryGpu().d3d12IsVkd3dProton;

    return vkd3d && list != nullptr ? NativeList(list) : list;
}
} // namespace DlssNr::Submission
