#pragma once
#include "AmdPreSr.h"
#include <Config.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <d3dx/d3dx12.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>
namespace AmdPreSr
{
// The before/after divider ([DlssNr] Compare=2, CompareSplit, CompareSwap: the NVIDIA pass's wipe, for the AMD
// runtimes). Every NR stage writes its own columns only and leaves the others as the game made them. The line is the
// overlay's (MenuCommon::RenderNrCompareTags).
struct Divider
{
    // Columns [from, to) of a picture w wide.
    struct Columns
    {
        UINT from, to;
        D3D12_BOX Box(UINT h) const { return { from, 0, 0, to, h, 1 }; }
    };
    static bool On() { return Config::Instance()->DlssNrCompare.value_or_default() == 2; }
    static UINT Cut(UINT w)
    {
        return static_cast<UINT>(
            std::lround(std::clamp(Config::Instance()->DlssNrCompareSplit.value_or_default(), 0.f, 1.f) * w));
    }
    static Columns With(UINT w, bool nr)
    {
        return Config::Instance()->DlssNrCompareSwap.value_or_default() == nr ? Columns { 0, Cut(w) }
                                                                              : Columns { Cut(w), w };
    }
    // The columns that take the NR: all of them with the divider off.
    static Columns Nr(UINT w) { return On() ? With(w, true) : Columns { 0, w }; }
    // The columns that stay the game's.
    static Columns Game(UINT w) { return With(w, false); }
};

// Before the upscaler, whose input has to be one texture: the runtime's answer with the game's colour in the game's
// columns.
class DividerPass
{
    using Resource = Microsoft::WRL::ComPtr<ID3D12Resource>;
    // Descriptor sets in flight: the game's resources rotate and a pending list reads its descriptors when it runs.
    static constexpr UINT kSets = 8, kViews = 3;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    Resource output, retired[kSets];
    UINT set = 0, idle = 0;
    static void Check(HRESULT hr)
    {
        if (FAILED(hr))
            throw std::runtime_error("divider D3D12 error " + std::to_string((UINT) hr));
    }
    static void Barrier(ID3D12GraphicsCommandList* c, ID3D12Resource* r, D3D12_RESOURCE_STATES a,
                        D3D12_RESOURCE_STATES b)
    {
        if (a == b)
            return;
        D3D12_RESOURCE_BARRIER v {};
        v.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        v.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
        c->ResourceBarrier(1, &v);
    }
    void Build()
    {
        D3D12_DESCRIPTOR_RANGE ranges[2] = { { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 },
                                             { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 2 } };
        D3D12_ROOT_PARAMETER params[2] {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = { 2, ranges };
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = { 0, 0, 2 };
        D3D12_ROOT_SIGNATURE_DESC rd {};
        rd.NumParameters = 2;
        rd.pParameters = params;
        Microsoft::WRL::ComPtr<ID3DBlob> b, e;
        Check(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e));
        Check(device->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&root)));
        static constexpr char shader[] =
            "Texture2D<float4> colour:register(t0);Texture2D<float4> result:register(t1);"
            "RWTexture2D<float4> output:register(u0);cbuffer Params:register(b0){uint from,to;}"
            "[numthreads(8,8,1)]void main(uint3 id:SV_DispatchThreadID){int3 p=int3(id.xy,0);"
            "output[id.xy]=id.x>=from&&id.x<to?result.Load(p):colour.Load(p);}";
        Check(D3DCompile(shader, sizeof(shader) - 1, "NR divider", nullptr, nullptr, "main", "cs_5_0", 0, 0, &b, &e));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
        pd.pRootSignature = root.Get();
        pd.CS = { b->GetBufferPointer(), b->GetBufferSize() };
        Check(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pipeline)));
        D3D12_DESCRIPTOR_HEAP_DESC hd {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = kSets * kViews;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        Check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
    }

  public:
    // Keeps the device only: the pipeline and the texture come with the first Record.
    explicit DividerPass(ID3D12Device* d) : device(d) {}
    // result is NON_PIXEL_SHADER_RESOURCE, the frame's render subrect at its top left; returns an FP16 texture of its
    // size in the same state. Throws before recording anything on failure.
    ID3D12Resource* Record(ID3D12GraphicsCommandList* c, const Frame& f, ID3D12Resource* result)
    {
        if (!heap)
            Build();
        auto size = result->GetDesc();
        retired[set].Reset();
        if (!output || output->GetDesc().Width != size.Width || output->GetDesc().Height != size.Height)
        {
            retired[set] = std::move(output);
            D3D12_HEAP_PROPERTIES hp {};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            auto rd = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R16G16B16A16_FLOAT, size.Width, size.Height, 1, 1, 1, 0,
                                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            Check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                  IID_PPV_ARGS(&output)));
        }
        const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(set) * kViews * stride;
        gpu.ptr += UINT64(set) * kViews * stride;
        set = (set + 1) % kSets;
        for (auto* r : { f.colour, result })
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC v {};
            v.Format = ReadFormat(r->GetDesc().Format);
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            v.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(r, &v, cpu);
            cpu.ptr += stride;
        }
        device->CreateUnorderedAccessView(output.Get(), nullptr, nullptr, cpu);
        const auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const auto nr = Divider::Nr(f.width);
        Barrier(c, f.colour, f.colourState, read);
        Barrier(c, output.Get(), read, write);
        auto hh = heap.Get();
        c->SetDescriptorHeaps(1, &hh);
        c->SetComputeRootSignature(root.Get());
        c->SetPipelineState(pipeline.Get());
        c->SetComputeRootDescriptorTable(0, gpu);
        c->SetComputeRoot32BitConstants(1, 2, &nr, 0);
        c->Dispatch((static_cast<UINT>(size.Width) + 7) / 8, (size.Height + 7) / 8, 1);
        Barrier(c, output.Get(), write, read);
        Barrier(c, f.colour, read, f.colourState);
        idle = 0;
        return output.Get();
    }
    // A frame without the pass: the textures go once no list that used them can still be pending.
    void Idle()
    {
        if (output && ++idle > kSets)
        {
            output.Reset();
            for (auto& r : retired)
                r.Reset();
        }
    }
};
} // namespace AmdPreSr
