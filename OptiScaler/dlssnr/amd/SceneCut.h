#pragma once
#include "AmdPreSr.h"
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cmath>
#include <stdexcept>
#include <string>
namespace AmdPreSr
{
// Finds the scene cuts a game does not report as an upscaler reset. The frame becomes 160x90 cells of mean log
// luminance, and each of 16x9 tiles is correlated with the previous frame's cells where the motion vectors say they
// came from. The correlation drops a tile's mean and contrast, so a flash, a fade or an exposure step is no cut, and a
// tile with no detail in either frame does not vote. The counts come back on the CPU one or two frames later.
inline constexpr char SceneCutShader[] = R"(
Texture2D<float4> colour:register(t0);Texture2D<float2> motion:register(t1);Texture2D<float> last:register(t2);
RWTexture2D<float> cells:register(u0);RWByteAddressBuffer votes:register(u1);
cbuffer Params:register(b0){uint w,h,mvW,mvH;float2 mvScale;float preExposure;uint compare,frame;}
static const uint2 kCells=uint2(160,90);
groupshared float3 pair[100];
float Cell(uint2 c){
 float2 size=float2(w,h)/kCells;float sum=0;
 for(uint y=0;y<4;++y)for(uint x=0;x<4;++x){
  uint2 p=min(uint2((float2(c)+(float2(x,y)+.5)/4)*size),uint2(w-1,h-1));
  float3 v=colour.Load(int3(p,0)).rgb;v=isfinite(v)?clamp(v,0,65504):0;
  sum+=dot(v,float3(.2126,.7152,.0722))/preExposure;}
 return log2(sum/16+1e-3);}
float Last(float2 uv){
 float2 p=clamp(uv*kCells-.5,0,float2(kCells-1));uint2 a=uint2(p),b=min(a+1,kCells-1);float2 f=p-a;
 return lerp(lerp(last.Load(int3(a,0)),last.Load(int3(b.x,a.y,0)),f.x),
             lerp(last.Load(int3(a.x,b.y,0)),last.Load(int3(b,0)),f.x),f.y);}
[numthreads(10,10,1)]void main(uint3 id:SV_DispatchThreadID,uint i:SV_GroupIndex){
 if(all(id==0))votes.Store(12,frame);
 float now=Cell(id.xy);cells[id.xy]=now;
 float2 uv=(id.xy+.5)/kCells;
 float2 mv=motion.Load(int3(min(uint2(uv*float2(mvW,mvH)),uint2(mvW-1,mvH-1)),0))*mvScale;
 float2 from=uv+(all(isfinite(mv))?mv:0);
 bool seen=compare&&all(from>=0)&&all(from<=1);
 pair[i]=seen?float3(now,Last(from),1):0;
 GroupMemoryBarrierWithGroupSync();
 if(i)return;
 float n=0;float2 m=0;uint k;
 for(k=0;k<100;++k){n+=pair[k].z;m+=pair[k].xy*pair[k].z;}
 if(n<50){votes.InterlockedAdd(8,1);return;}
 m/=n;float2 v=0;float c=0;
 for(k=0;k<100;++k){float2 d=(pair[k].xy-m)*pair[k].z;v+=d*d;c+=d.x*d.y;}
 v/=n;c/=n;
 if(min(v.x,v.y)<.01)votes.InterlockedAdd(8,1);
 else votes.InterlockedAdd(c*c<.16*v.x*v.y||c<0?0:4,1);
}
)";
class SceneCut
{
    using Resource = Microsoft::WRL::ComPtr<ID3D12Resource>;
    static constexpr UINT kSets = 8, kViews = 5, kSlot = 16, kCellsW = 160, kCellsH = 90;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    Resource cells[2], votes, zeros, readback;
    const volatile UINT* mapped = nullptr;
    UINT frame = 0, read = 0; // frames recorded, and the last one whose counts were read
    UINT current = 0;
    bool other = false; // the last counts read
    static void Check(HRESULT hr)
    {
        if (FAILED(hr))
            throw std::runtime_error("scene cut D3D12 error " + std::to_string((UINT) hr));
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
    Resource Make(D3D12_HEAP_TYPE type, D3D12_RESOURCE_DIMENSION dimension, UINT64 w, UINT h, DXGI_FORMAT format,
                  D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state)
    {
        D3D12_HEAP_PROPERTIES hp { type };
        D3D12_RESOURCE_DESC rd { dimension, 0, w, h, 1, 1, format, { 1, 0 } };
        rd.Layout = dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                                                                 : D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = flags;
        Resource r;
        Check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r)));
        return r;
    }
    void Build()
    {
        D3D12_DESCRIPTOR_RANGE ranges[2] = { { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0 },
                                             { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 3 } };
        D3D12_ROOT_PARAMETER params[2] {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = { 2, ranges };
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = { 0, 0, 9 };
        D3D12_ROOT_SIGNATURE_DESC rd {};
        rd.NumParameters = 2;
        rd.pParameters = params;
        Microsoft::WRL::ComPtr<ID3DBlob> b, e;
        Check(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e));
        Check(device->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&root)));
        Check(D3DCompile(SceneCutShader, sizeof(SceneCutShader), "scene cut", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                         &b, &e));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
        pd.pRootSignature = root.Get();
        pd.CS = { b->GetBufferPointer(), b->GetBufferSize() };
        Check(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pipeline)));
        D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSets * kViews,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
        Check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
        const auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        for (auto& t : cells)
            t = Make(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_DIMENSION_TEXTURE2D, kCellsW, kCellsH,
                     DXGI_FORMAT_R32_FLOAT, uav, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        votes = Make(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_DIMENSION_BUFFER, 16, 1, DXGI_FORMAT_UNKNOWN, uav,
                     D3D12_RESOURCE_STATE_COPY_DEST);
        zeros = Make(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_DIMENSION_BUFFER, 16, 1, DXGI_FORMAT_UNKNOWN,
                     D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        readback = Make(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_DIMENSION_BUFFER, kSets * kSlot, 1,
                        DXGI_FORMAT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        void* p = nullptr;
        Check(readback->Map(0, nullptr, &p));
        mapped = static_cast<const volatile UINT*>(p);
    }

  public:
    struct Votes
    {
        UINT changed = 0, same = 0, silent = 0; // of the 144 tiles
        bool again = false;                     // the frame before was another picture too
        // Most tiles that can tell say the picture is another one, and there are enough of them to be a scene.
        bool Other() const { return changed + same >= 24 && changed * 4 >= (changed + same) * 3; }
        // A cut is one frame. Frame after frame it is motion without its vectors, which a restart does not help.
        bool Cut() const { return Other() && !again; }
    };
    explicit SceneCut(ID3D12Device* d) : device(d) {}

    // The oldest recorded frame whose counts have arrived and were not read yet; false when there is none. frameOf is
    // that frame's Record result.
    bool Read(Votes& v, UINT& frameOf)
    {
        while (read < frame)
        {
            const UINT next = read + 1;
            const volatile UINT* slot = mapped + (next % kSets) * kSlot / 4;
            if (slot[3] != next)
            {
                if (frame - next < kSets - 1)
                    return false;
                read = next; // its slot is about to be written again: the list never ran
                continue;
            }
            read = next;
            v = { slot[0], slot[1], slot[2], other };
            other = v.Other();
            frameOf = next;
            return true;
        }
        return false;
    }
    // Records the frame's comparison with the last one recorded (continuous false: only its cells) and returns its
    // number.
    UINT Record(ID3D12GraphicsCommandList* c, const Frame& f, bool continuous)
    {
        if (!pipeline)
            Build();
        ++frame;
        const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(frame % kSets) * kViews * stride;
        gpu.ptr += UINT64(frame % kSets) * kViews * stride;
        const auto view = [&](ID3D12Resource* r, DXGI_FORMAT format)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC v {};
            v.Format = format;
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            v.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(r, &v, cpu);
            cpu.ptr += stride;
        };
        ID3D12Resource* next = cells[1 - current].Get();
        view(f.colour, ReadFormat(f.colour->GetDesc().Format));
        view(f.motion, ReadFormat(f.motion->GetDesc().Format));
        view(cells[current].Get(), DXGI_FORMAT_R32_FLOAT);
        D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
        u.Format = DXGI_FORMAT_R32_FLOAT;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(next, nullptr, &u, cpu);
        cpu.ptr += stride;
        u = {};
        u.Format = DXGI_FORMAT_R32_TYPELESS;
        u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        u.Buffer = { 0, 4, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW };
        device->CreateUnorderedAccessView(votes.Get(), nullptr, &u, cpu);
        const UINT mvW = f.motionWidth ? f.motionWidth : f.width, mvH = f.motionHeight ? f.motionHeight : f.height;
        struct
        {
            UINT w, h, mvW, mvH;
            float mvScaleX, mvScaleY, preExposure;
            UINT compare, frame;
        } k { f.width,
              f.height,
              mvW,
              mvH,
              f.motionScaleX / mvW,
              f.motionScaleY / mvH,
              std::isfinite(f.preExposure) && f.preExposure > 0 ? f.preExposure : 1.f,
              continuous ? 1u : 0u,
              frame };
        static_assert(sizeof(k) == 9 * sizeof(UINT));
        const auto srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        Barrier(c, f.colour, f.colourState, srv);
        Barrier(c, f.motion, f.motionState, srv);
        Barrier(c, next, srv, uav);
        c->CopyBufferRegion(votes.Get(), 0, zeros.Get(), 0, 16);
        Barrier(c, votes.Get(), D3D12_RESOURCE_STATE_COPY_DEST, uav);
        auto hh = heap.Get();
        c->SetDescriptorHeaps(1, &hh);
        c->SetComputeRootSignature(root.Get());
        c->SetPipelineState(pipeline.Get());
        c->SetComputeRootDescriptorTable(0, gpu);
        c->SetComputeRoot32BitConstants(1, 9, &k, 0);
        c->Dispatch(kCellsW / 10, kCellsH / 10, 1);
        Barrier(c, votes.Get(), uav, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Barrier(c, next, uav, srv);
        Barrier(c, f.motion, srv, f.motionState);
        Barrier(c, f.colour, srv, f.colourState);
        const UINT64 slot = UINT64(frame % kSets) * kSlot;
        c->CopyBufferRegion(readback.Get(), slot, votes.Get(), 0, 16);
        Barrier(c, votes.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        current = 1 - current;
        return frame;
    }
};
} // namespace AmdPreSr
