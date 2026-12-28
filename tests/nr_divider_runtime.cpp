// A stand-in for MochizukiNrRuntime.dll for tests\nr_divider_smoke.cpp: no network, an edit with no memory whose result
// is known from the pixel alone (channels rotated, darker).
#define LMXXF_NR_RUNTIME_EXPORTS
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>

#include "../OptiScaler/dlssnr/backend/lmxxf_runtime/LmxxfNrApi.h"

#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "d3d12.lib")

namespace
{
constexpr UINT kSets = 8;
struct Session
{
    ID3D12Device* device = nullptr;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pipeline = nullptr;
    ID3D12DescriptorHeap* heap = nullptr;
    ID3D12Resource* output = nullptr;
    UINT64 width = 0;
    UINT height = 0;
    UINT set = 0;
    LmxxfNrFrameInfo frame {};
    uintptr_t generation = 0, recorded = 0;
};

bool Build(Session* s)
{
    D3D12_DESCRIPTOR_RANGE ranges[2] = { { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 },
                                         { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1 } };
    D3D12_ROOT_PARAMETER table { D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE };
    table.DescriptorTable = { 2, ranges };
    D3D12_ROOT_SIGNATURE_DESC rd { 1, &table };
    ID3DBlob *b = nullptr, *e = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e)) ||
        FAILED(s->device->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&s->root))))
        return false;
    const char code[] = "Texture2D<float4> i:register(t0);RWTexture2D<float4> o:register(u0);[numthreads(8,8,1)]"
                        "void main(uint3 p:SV_DispatchThreadID){float4 c=i.Load(p);o[p.xy]=float4(c.gbr*.6,c.a);}";
    if (FAILED(D3DCompile(code, sizeof code - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &b, &e)))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
    pd.pRootSignature = s->root;
    pd.CS = { b->GetBufferPointer(), b->GetBufferSize() };
    D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSets * 2,
                                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
    return SUCCEEDED(s->device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&s->pipeline))) &&
           SUCCEEDED(s->device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s->heap)));
}

int32_t Query(LmxxfNrCapabilities* c)
{
    c->abi_version = LMXXF_NR_ABI_VERSION;
    c->hip_ready = c->gfx1201_target = c->history_supported = 1;
    return LMXXF_NR_OK;
}
int32_t Create(const LmxxfNrCreateInfo* info, void** context)
{
    auto* s = new Session;
    s->device = static_cast<ID3D12Device*>(info->device);
    *context = s;
    return Build(s) ? LMXXF_NR_OK : LMXXF_NR_FAILED;
}
int32_t Destroy(void* c)
{
    delete static_cast<Session*>(c);
    return LMXXF_NR_OK;
}
int32_t Ok(void*) { return LMXXF_NR_OK; }
int32_t PrepareFrame(void* c, const LmxxfNrFrameInfo* info, LmxxfNrJob* job)
{
    auto* s = static_cast<Session*>(c);
    if (info->flags & LMXXF_NR_FRAME_FLAG_RESERVE)
        return LMXXF_NR_OK;
    if (!s->output || s->width != info->color_width || s->height != info->color_height)
    {
        D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, info->color_width, info->color_height, 1, 1,
                                 DXGI_FORMAT_R16G16B16A16_FLOAT, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
        if (FAILED(s->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                      IID_PPV_ARGS(&s->output)))) // the old one may be in flight: kept
            return LMXXF_NR_FAILED;
        s->width = info->color_width;
        s->height = info->color_height;
    }
    memcpy(&s->frame, info, info->struct_size < sizeof s->frame ? info->struct_size : sizeof s->frame);
    job->handle = reinterpret_cast<void*>(++s->generation);
    job->private_output = s->output;
    return LMXXF_NR_OK;
}
void Turn(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    if (a == b)
        return;
    D3D12_RESOURCE_BARRIER v { D3D12_RESOURCE_BARRIER_TYPE_TRANSITION };
    v.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
    list->ResourceBarrier(1, &v);
}
int32_t RecordInputs(void* c, void* job, void* command)
{
    auto* s = static_cast<Session*>(c);
    auto* list = static_cast<ID3D12GraphicsCommandList*>(command);
    if (reinterpret_cast<uintptr_t>(job) != s->generation)
        return LMXXF_NR_FAILED;
    auto* colour = static_cast<ID3D12Resource*>(s->frame.color);
    const auto state = D3D12_RESOURCE_STATES(s->frame.color_state);
    const auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const UINT stride = s->device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpu = s->heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = s->heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(s->set) * 2 * stride;
    gpu.ptr += UINT64(s->set) * 2 * stride;
    s->set = (s->set + 1) % kSets;
    s->device->CreateShaderResourceView(colour, nullptr, cpu);
    cpu.ptr += stride;
    s->device->CreateUnorderedAccessView(s->output, nullptr, nullptr, cpu);
    Turn(list, colour, state, read);
    Turn(list, s->output, read, write);
    list->SetDescriptorHeaps(1, &s->heap);
    list->SetComputeRootSignature(s->root);
    list->SetPipelineState(s->pipeline);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->Dispatch((s->frame.color_width + 7) / 8, (s->frame.color_height + 7) / 8, 1);
    Turn(list, s->output, write, read);
    Turn(list, colour, read, state);
    return LMXXF_NR_OK;
}
int32_t Job(void*, void*, void*) { return LMXXF_NR_OK; }
int32_t Cancel(void*, void*) { return LMXXF_NR_OK; }
int32_t Poll(void*, void*, uint32_t* state)
{
    *state = LMXXF_NR_JOB_RETIRED;
    return LMXXF_NR_OK;
}
int32_t Status(void*, char* text, uint32_t n)
{
    std::snprintf(text, n, "stub");
    return LMXXF_NR_OK;
}
int32_t LastError(char* text, uint32_t n)
{
    std::snprintf(text, n, "stub");
    return LMXXF_NR_OK;
}
} // namespace

extern "C" int32_t LmxxfNrGetApi(uint32_t, LmxxfNrApi* out)
{
    *out = { sizeof(LmxxfNrApi), LMXXF_NR_ABI_VERSION, Query, Create, Destroy, Ok, PrepareFrame, RecordInputs, Job,
             Job, Job, Cancel, Poll, Cancel, Ok, Ok, Status, LastError };
    return LMXXF_NR_OK;
}
