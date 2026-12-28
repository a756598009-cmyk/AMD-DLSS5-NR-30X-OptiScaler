#pragma once
#include "AmdPreSr.h"
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <stdexcept>
#include <string>
#include <utility>
namespace AmdPreSr
{
// Boiling filter (MochizukiBoilFilter): the network's answer moves from frame to frame on a picture that does not (its
// noise input has a new seed every frame, as NVIDIA's DLL), yet it also takes some of the game's own noise out. So the
// last frame's answer is carried along the motion vectors with the share k of the game's change that the network lets
// through here (a regression over 7 x 7 pixels: 1 is a filter on the network's edit alone, 0 one on the whole answer),
// and this frame's answer moves it by alpha. Dropped where the carried picture is not in this one's 3 x 3 range (a
// disocclusion, the test RenoDX's Detail stability uses) or the mean over 7 x 7, where noise averages out, changed
// (light, a particle, a caption without vectors).
// E(c) = sRGB(c' / (1 + c')), c' the colour over the frame's pre-exposure; the history keeps answer - picture in E, so
// highlights keep FP16's precision.
inline constexpr char BoilFilterShader[] = R"(
Texture2D<float4> colour:register(t0);Texture2D<float4> result:register(t1);Texture2D<float2> motion:register(t2);
Texture2D<float4> lastIn:register(t3);Texture2D<float4> lastEdit:register(t4);Texture2D<float4> curIn:register(t5);
Texture2D<float2> change:register(t6);SamplerState linearClamp:register(s0);
RWTexture2D<float4> output:register(u0);RWTexture2D<float4> nextEdit:register(u1);RWTexture2D<float4> nextIn:register(u2);
RWTexture2D<float2> nextChange:register(u3);
cbuffer Params:register(b0){uint w,h,mvW,mvH;float2 mvScale,jitterStep;float alpha,preExposure;uint history,pad;}
static const float3 luma=float3(.2126,.7152,.0722);
float3 E(float3 c){c=min(max(c,0),65504)/preExposure;c/=1+c;return c<=.0031308?c*12.92:1.055*pow(c,1/2.4)-.055;}
float3 Einv(float3 y){float3 s=clamp(y,0,.99999326);s=s<=.04045?s/12.92:pow((s+.055)/1.055,2.4);
 return min(s/max(1-s,1e-7),65504)*preExposure;}
float2 Last(uint2 p){uint2 m=min(uint2((float2(p)+.5)*float2(mvW,mvH)/float2(w,h)),uint2(mvW-1,mvH-1));
 return float2(p)+.5+motion.Load(int3(m,0))*mvScale+jitterStep;}
bool Inside(float2 x){return history&&all(x>=0)&&all(x<float2(w,h));}
void Axis(float p,float extent,out float3 pos,out float3 weight){
 float c=floor(p-.5)+.5,t=saturate(p-c),t2=t*t,t3=t2*t;
 float l=t2-.5*(t+t3),m=1.5*t3-2.5*t2+1,r=.5*(t3-t2),o=1-l-m-r,s=m+o;
 pos=clamp(float3(c-1,c+o/s,c+2),.5,extent-.5)/extent;weight=float3(l,s,r);}
float4 Cubic(Texture2D<float4> t,float2 x){float3 px,py,wx,wy;Axis(x.x,w,px,wx);Axis(x.y,h,py,wy);
 float a=wx.x*wy.y,b=wx.y*wy.x,c=wx.y*wy.y,d=wx.y*wy.z,e=wx.z*wy.y;
 return(t.SampleLevel(linearClamp,float2(px.x,py.y),0)*a+t.SampleLevel(linearClamp,float2(px.y,py.x),0)*b+
  t.SampleLevel(linearClamp,float2(px.y,py.y),0)*c+t.SampleLevel(linearClamp,float2(px.y,py.z),0)*d+
  t.SampleLevel(linearClamp,float2(px.z,py.y),0)*e)/(a+b+c+d+e);}
int2 Clamp(int2 p){return clamp(p,0,int2(w,h)-1);}
[numthreads(8,8,1)]void Prepare(uint3 id:SV_DispatchThreadID){
 if(id.x>=w||id.y>=h)return;
 float3 e=E(colour.Load(int3(id.xy,0)).rgb);float o=dot(E(result.Load(int3(id.xy,0)).rgb),luma);
 nextIn[id.xy]=float4(e,o);
 float2 x=Last(id.xy),d=0;
 if(Inside(x)){float4 l=lastIn.SampleLevel(linearClamp,x/float2(w,h),0);d=255*float2(dot(e-l.rgb,luma),o-l.a);}
 nextChange[id.xy]=d;
}
[numthreads(8,8,1)]void Filter(uint3 id:SV_DispatchThreadID){
 uint ow,oh;output.GetDimensions(ow,oh);
 if(id.x>=ow||id.y>=oh)return;
 float4 o=result.Load(int3(id.xy,0));
 if(id.x>=w||id.y>=h){output[id.xy]=o;return;}
 int2 p=int2(id.xy);float3 e=curIn.Load(int3(p,0)).rgb,eo=E(o.rgb),r=eo-e;float2 x=Last(id.xy);float keep=0;
 if(Inside(x)){
  float n=0,cross=0,var=0,mean=0;
  for(int j=-3;j<=3;++j)for(int i=-3;i<=3;++i){if((i^j)&1)continue;
   float2 d=change.Load(int3(Clamp(p+int2(i,j)),0));float g=exp(-.173*float(i*i+j*j));
   n+=g;cross+=g*d.x*d.y;var+=g*d.x*d.x;mean+=g*d.x;}
  float k=saturate((cross/n+.06)/(var/n+.06));
  float3 lo=eo,hi=eo;float ilo=1e9,ihi=-1e9;
  for(int b=-1;b<=1;++b)for(int a=-1;a<=1;++a){int2 q=Clamp(p+int2(a,b));
   float3 v=E(result.Load(int3(q,0)).rgb);lo=min(lo,v);hi=max(hi,v);
   float y=dot(curIn.Load(int3(q,0)).rgb,luma);ilo=min(ilo,y);ihi=max(ihi,y);}
  float3 li=Cubic(lastIn,x).rgb;float ly=dot(li,luma),y=dot(e,luma)+.0235;
  float off=log2(1+max(max(ilo-ly,ly-ihi),0)/y),moved=log2(1+abs(mean/n)/(255*y));
  keep=(1-alpha)*(1-saturate((off-.05)/.1))*(1-saturate((moved-.015)/.045));
  float3 carried=clamp(e+Cubic(lastEdit,x).rgb+(k-1)*(e-li),lo,hi)-e;
  r+=keep*(carried-r);}
 output[id.xy]=keep>0?float4(Einv(e+r),o.a):o;
 nextEdit[id.xy]=float4(r,1);
}
)";
class BoilFilter
{
    using Resource = Microsoft::WRL::ComPtr<ID3D12Resource>;
    // Descriptor sets in flight: the game's resources rotate and a pending list reads its descriptors when it runs.
    static constexpr UINT kSets = 8, kViews = 11;
    enum
    {
        LastIn,
        NextIn,
        LastEdit,
        NextEdit,
        Change,
        Output,
        Count
    };
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> prepare, filter;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    Resource textures[Count];
    // Textures replaced on a size change, kept as long as the descriptor set that last used them.
    Resource retired[kSets][Count];
    UINT set = 0, idle = 0;
    float jitterX = 0, jitterY = 0;
    std::atomic<bool> invalid { false };
    static void Check(HRESULT hr)
    {
        if (FAILED(hr))
            throw std::runtime_error("boiling filter D3D12 error " + std::to_string((UINT) hr));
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
    void Make(UINT w, UINT h, int which, DXGI_FORMAT format)
    {
        if (textures[which])
        {
            const auto d = textures[which]->GetDesc();
            if (d.Width == w && d.Height == h)
                return;
        }
        D3D12_HEAP_PROPERTIES hp {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = format;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Resource r;
        Check(device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&r)));
        retired[set][which] = std::exchange(textures[which], r);
    }
    void Build()
    {
        D3D12_DESCRIPTOR_RANGE ranges[2] = { { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 7, 0, 0, 0 },
                                             { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, 0, 0, 7 } };
        D3D12_ROOT_PARAMETER params[2] {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = { 2, ranges };
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = { 0, 0, 12 };
        D3D12_STATIC_SAMPLER_DESC sampler {};
        sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC rd {};
        rd.NumParameters = 2;
        rd.pParameters = params;
        rd.NumStaticSamplers = 1;
        rd.pStaticSamplers = &sampler;
        Microsoft::WRL::ComPtr<ID3DBlob> b, e;
        Check(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e));
        Check(device->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&root)));
        for (auto [entry, pipeline] : { std::pair { "Prepare", prepare.ReleaseAndGetAddressOf() },
                                        std::pair { "Filter", filter.ReleaseAndGetAddressOf() } })
        {
            Check(D3DCompile(BoilFilterShader, sizeof(BoilFilterShader), "NR boiling filter", nullptr, nullptr, entry,
                             "cs_5_0", 0, 0, &b, &e));
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
            pd.pRootSignature = root.Get();
            pd.CS = { b->GetBufferPointer(), b->GetBufferSize() };
            Check(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(pipeline)));
        }
        D3D12_DESCRIPTOR_HEAP_DESC hd {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = kSets * kViews;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        Check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
    }

  public:
    // Keeps the device only: the pipelines and the textures come with the first Record.
    explicit BoilFilter(ID3D12Device* d) : device(d) {}
    // Records the filter over result (NON_PIXEL_SHADER_RESOURCE, the frame at its top left) and returns an FP16 texture
    // of result's size in the same state; result itself without motion vectors. strength 0..1: how much of a change is
    // held back. Throws before recording anything on failure.
    ID3D12Resource* Record(ID3D12GraphicsCommandList* c, const Frame& f, ID3D12Resource* result, bool continuous,
                           float strength)
    {
        const UINT w = f.width, h = f.height;
        if (!f.motion || !w || !h)
            return result;
        if (!filter)
            Build();
        const auto size = result->GetDesc();
        for (auto& r : retired[set])
            r.Reset();
        const auto old = textures[LastIn];
        for (int t : { LastIn, NextIn, LastEdit, NextEdit })
            Make(w, h, t, DXGI_FORMAT_R16G16B16A16_FLOAT);
        Make(w, h, Change, DXGI_FORMAT_R16G16_FLOAT);
        Make(static_cast<UINT>(size.Width), size.Height, Output, DXGI_FORMAT_R16G16B16A16_FLOAT);
        continuous = !invalid.exchange(false) && continuous && old == textures[LastIn];
        const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(set) * kViews * stride;
        gpu.ptr += UINT64(set) * kViews * stride;
        set = (set + 1) % kSets;
        for (auto* r : { f.colour, result, f.motion, textures[LastIn].Get(), textures[LastEdit].Get(),
                         textures[NextIn].Get(), textures[Change].Get() })
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC v {};
            v.Format = ReadFormat(r->GetDesc().Format);
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            v.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(r, &v, cpu);
            cpu.ptr += stride;
        }
        for (int t : { Output, NextEdit, NextIn, Change })
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
            u.Format = textures[t]->GetDesc().Format;
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(textures[t].Get(), nullptr, &u, cpu);
            cpu.ptr += stride;
        }
        const UINT mvW = f.motionWidth ? f.motionWidth : w, mvH = f.motionHeight ? f.motionHeight : h;
        const float jx = f.afterUpscale ? 0.f : f.jitterX, jy = f.afterUpscale ? 0.f : f.jitterY;
        struct
        {
            UINT w, h, mvW, mvH;
            float mvScaleX, mvScaleY, jitterStepX, jitterStepY, alpha, preExposure;
            UINT history, pad;
        } k { w,
              h,
              mvW,
              mvH,
              f.motionScaleX * w / mvW,
              f.motionScaleY * h / mvH,
              jitterX - jx,
              jitterY - jy,
              1.f - .9f * std::clamp(strength, 0.f, 1.f),
              std::isfinite(f.preExposure) && f.preExposure > 0 ? f.preExposure : 1.f,
              continuous ? 1u : 0u,
              0u };
        static_assert(sizeof(k) == 12 * sizeof(UINT));
        const auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        Barrier(c, f.colour, f.colourState, read);
        Barrier(c, f.motion, f.motionState, read);
        auto hh = heap.Get();
        c->SetDescriptorHeaps(1, &hh);
        c->SetComputeRootSignature(root.Get());
        c->SetComputeRootDescriptorTable(0, gpu);
        c->SetComputeRoot32BitConstants(1, 12, &k, 0);
        for (int t : { NextIn, Change })
            Barrier(c, textures[t].Get(), read, write);
        c->SetPipelineState(prepare.Get());
        c->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        for (int t : { NextIn, Change })
            Barrier(c, textures[t].Get(), write, read);
        for (int t : { Output, NextEdit })
            Barrier(c, textures[t].Get(), read, write);
        c->SetPipelineState(filter.Get());
        c->Dispatch((static_cast<UINT>(size.Width) + 7) / 8, (size.Height + 7) / 8, 1);
        for (int t : { Output, NextEdit })
            Barrier(c, textures[t].Get(), write, read);
        Barrier(c, f.motion, read, f.motionState);
        Barrier(c, f.colour, read, f.colourState);
        std::swap(textures[LastIn], textures[NextIn]);
        std::swap(textures[LastEdit], textures[NextEdit]);
        jitterX = jx;
        jitterY = jy;
        idle = 0;
        return textures[Output].Get();
    }
    // Any thread: the next Record starts without history.
    void Invalidate() { invalid = true; }
    // A frame without the pass. The textures go once no list that used them can still be pending, the same depth
    // the descriptor sets rely on.
    void Idle()
    {
        if (textures[Output] && ++idle > kSets)
        {
            for (auto& r : textures)
                r.Reset();
            for (auto& s : retired)
                for (auto& r : s)
                    r.Reset();
        }
    }
};
} // namespace AmdPreSr
