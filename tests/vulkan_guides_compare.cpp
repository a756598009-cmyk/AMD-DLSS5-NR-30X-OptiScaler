#define NOMINMAX
#include <vulkan/vulkan.h>
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "../OptiScaler/framegen/openfg/OpenFG_VkGuides.h"

// The final image's guides on Vulkan (OpenFG::VkGuides) against the D3D12 ones for the same synthetic frames. The
// D3D12 side runs RecordFlow / ReadSceneCut / QueueSceneCut of dlssnr\amd\PresentExperimental.h step by step, with its
// compose and densify shaders read from that file and FidelityFX Optical Flow (SDK 2.3, DX12) built as OptiScaler builds
// it. Scenes: a pan, the pan stopped, a block moving alone over a still background, a flash (Optical Flow's scene
// change), a cut to another picture, a slow diagonal pan. Per frame: valid and scene cut flags must match, and the
// motion of the two must agree within tolerance.
//   vulkan_guides_compare.exe <PresentExperimental.h> [bgra] [validate] [time] [dump folder]
// Exit code: failed checks.

#define ffxGetCommandListDX12 OptiFfxGetCommandListDX12
#define ffxGetDeviceDX12 OptiFfxGetDeviceDX12
#define ffxGetResourceDX12 OptiFfxGetResourceDX12
#define ffxOpticalflowContextCreate OptiFfxOpticalflowContextCreate
#define ffxOpticalflowContextDestroy OptiFfxOpticalflowContextDestroy
#define ffxOpticalflowContextDispatch OptiFfxOpticalflowContextDispatch
#define ffxOpticalflowGetSharedResourceDescriptions OptiFfxOpticalflowGetSharedResourceDescriptions
#include "../external/FidelityFX-SDK-v2.3/Kits/FidelityFX/backend/dx12/ffx_dx12.h"
#include "../external/FidelityFX-SDK-v2.3/Kits/FidelityFX/framegeneration/fsr3/include/ffx_opticalflow.h"

using Microsoft::WRL::ComPtr;

namespace
{
uint32_t W = 1280, H = 720;
constexpr uint32_t FRAMES = 48;
int failures = 0;

void Check(HRESULT h, const char* what)
{
    if (FAILED(h))
        throw std::runtime_error(std::string("D3D12: ") + what);
}
void Check(VkResult r, const char* what)
{
    if (r != VK_SUCCESS)
        throw std::runtime_error(std::string("Vulkan: ") + what);
}

// ---- synthetic frames -------------------------------------------------------------------------------------------

float Hash(int x, int y, int seed)
{
    uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + uint32_t(seed) * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return float((h ^ (h >> 16)) & 0xffff) / 65535.f;
}
float Noise(float x, float y, int cell, int seed)
{
    const float fx = x / cell, fy = y / cell;
    const int ix = (int) std::floor(fx), iy = (int) std::floor(fy);
    float tx = fx - ix, ty = fy - iy;
    tx = tx * tx * (3 - 2 * tx);
    ty = ty * ty * (3 - 2 * ty);
    const float a = Hash(ix, iy, seed), b = Hash(ix + 1, iy, seed), c = Hash(ix, iy + 1, seed),
                d = Hash(ix + 1, iy + 1, seed);
    return (a * (1 - tx) + b * tx) * (1 - ty) + (c * (1 - tx) + d * tx) * ty;
}
// A textured world point: noise at three scales and some hard edges.
void World(float x, float y, int seed, float rgb[3])
{
    const float n = .5f * Noise(x, y, 64, seed) + .3f * Noise(x, y, 16, seed + 1) + .2f * Noise(x, y, 5, seed + 2);
    const bool stripe = (int(std::floor(x / 97.f)) + int(std::floor(y / 61.f))) % 5 == 0;
    rgb[0] = std::clamp(n + (stripe ? .25f : 0), 0.f, 1.f);
    rgb[1] = std::clamp(.8f * n + .1f * Noise(x, y, 23, seed + 3), 0.f, 1.f);
    rgb[2] = std::clamp(1.f - n * .9f, 0.f, 1.f);
}

struct Shot
{
    float camX, camY;   // world position of the frame's corner
    float blockX;       // the block's left edge on screen (-1: none)
    float flash;        // added to every channel
    int seed;           // world picture
    const char* scene;
};

Shot ShotAt(uint32_t f)
{
    // 0-13 pan (6, 2) px a frame, 14-19 still, 20-29 block moving 12 px a frame over a still background, 30 flash,
    // 31-37 still after it, 38 cut to another picture, 39-47 slow diagonal pan (1.5, -1)
    if (f < 14)
        return { 6.f * f, 2.f * f, -1, 0, 7, "pan" };
    if (f < 20)
        return { 6.f * 13, 2.f * 13, -1, 0, 7, "still" };
    if (f < 30)
        return { 6.f * 13, 2.f * 13, 200.f + 12.f * (f - 20), 0, 7, "block" };
    if (f == 30)
        return { 6.f * 13, 2.f * 13, -1, .35f, 7, "flash" };
    if (f < 38)
        return { 6.f * 13, 2.f * 13, -1, 0, 7, "after flash" };
    return { 1.5f * (f - 38), -1.f * (f - 38), -1, 0, 11, f == 38 ? "cut" : "slow pan" };
}

std::vector<uint8_t> Frame(uint32_t f, bool bgra)
{
    const Shot s = ShotAt(f);
    std::vector<uint8_t> px(size_t(W) * H * 4);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++)
        {
            float rgb[3];
            const bool block = s.blockX >= 0 && x >= s.blockX && x < s.blockX + 180 && y >= 250 && y < 430;
            if (block) // its own texture, moving with it
                World(x - s.blockX + 5000.f, float(y), 3, rgb);
            else
                World(x + s.camX, y + s.camY, s.seed, rgb);
            uint8_t* p = &px[(size_t(y) * W + x) * 4];
            for (int c = 0; c < 3; c++)
                p[bgra ? 2 - c : c] = (uint8_t) std::lround(std::clamp(rgb[c] + s.flash, 0.f, 1.f) * 255);
            p[3] = 255;
        }
    return px;
}

float Half(uint16_t h)
{
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp(float(m), -24) : e == 31 ? INFINITY : std::ldexp(float(m | 1024), int(e) - 25);
    return s ? -v : v;
}

struct Result
{
    bool valid = false, sceneCut = false;
    std::vector<float> motion; // x, y per pixel
    double ms = 0;             // GPU time of the guides (with "time")
};
bool timing = false;

// ---- D3D12: RecordFlow as PresentExperimental.h has it --------------------------------------------------------

std::string ReadText(const char* path)
{
    std::ifstream in(path, std::ios::binary);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

// densify: the raw string; compose: the adjacent string literals of the Context constructor
void Shaders(const std::string& source, std::string& compose, std::string& densify)
{
    const auto d = source.find("const char* shader = R\"(Texture2D<int2>");
    if (d == std::string::npos)
        throw std::runtime_error("densify shader not found");
    const auto start = source.find("R\"(", d) + 3;
    densify = source.substr(start, source.find(")\";", start) - start);
    auto c = source.find("const char* shader = \"Texture2D<float4> src");
    if (c == std::string::npos)
        throw std::runtime_error("compose shader not found");
    const auto end = source.find("\";", c) + 1;
    for (c = source.find('"', c); c < end; c = source.find('"', c))
    {
        const auto close = source.find('"', c + 1);
        compose += source.substr(c + 1, close - c - 1);
        c = close + 1;
    }
}

void Transition(ID3D12GraphicsCommandList* c, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER v {};
    v.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    v.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
    c->ResourceBarrier(1, &v);
}

struct Dx12
{
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12Fence> fence;
    UINT64 serial = 0;
    ComPtr<ID3D12Resource> back, upload, input, motion, depth, motionReadback, times;
    ComPtr<ID3D12QueryHeap> queries;
    ComPtr<ID3D12DescriptorHeap> heap, clearCpu;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    FfxOpticalflowContext flowContext {};
    std::vector<unsigned char> flowScratch;
    ComPtr<ID3D12Resource> flowInput, flowSparse, flowScd, flowHeld, flowScdReadback;
    ComPtr<ID3D12DescriptorHeap> flowHeap, flowScdClear;
    ComPtr<ID3D12RootSignature> flowRoot;
    ComPtr<ID3D12PipelineState> flowDensify;
    bool sceneReadbackPending = false;
    UINT flowFrames = 0;
    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
    UINT width = W, height = H;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT uploadPrint {}, motionPrint {};

    ComPtr<ID3D12Resource> Texture(DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags, UINT w = 0, UINT h = 0)
    {
        D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC r {};
        r.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        r.Width = w ? w : width;
        r.Height = h ? h : height;
        r.DepthOrArraySize = r.MipLevels = 1;
        r.Format = f;
        r.SampleDesc.Count = 1;
        r.Flags = flags;
        ComPtr<ID3D12Resource> out;
        Check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &r, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&out)),
              "texture");
        return out;
    }
    ComPtr<ID3D12Resource> Buffer(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state)
    {
        D3D12_HEAP_PROPERTIES hp { type };
        D3D12_RESOURCE_DESC r {};
        r.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        r.Width = size;
        r.Height = r.DepthOrArraySize = r.MipLevels = 1;
        r.SampleDesc.Count = 1;
        r.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> out;
        Check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &r, state, nullptr, IID_PPV_ARGS(&out)),
              "buffer");
        return out;
    }
    ComPtr<ID3DBlob> Compile(const std::string& text, const char* name)
    {
        ComPtr<ID3DBlob> b, e;
        if (FAILED(D3DCompile(text.data(), text.size(), name, nullptr, nullptr, "main", "cs_5_0", 0, 0, &b, &e)))
            throw std::runtime_error(std::string(name) + ": " + (e ? (const char*) e->GetBufferPointer() : ""));
        return b;
    }

    void Init(IDXGIAdapter1* adapter, const std::string& compose, const std::string& densify)
    {
        Check(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "device");
        D3D12_COMMAND_QUEUE_DESC qd {};
        Check(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
        Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "allocator");
        Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                        IID_PPV_ARGS(&cmd)),
              "list");
        Check(cmd->Close(), "close");
        Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        D3D12_QUERY_HEAP_DESC qh { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 };
        Check(device->CreateQueryHeap(&qh, IID_PPV_ARGS(&queries)), "queries");
        times = Buffer(D3D12_HEAP_TYPE_READBACK, 16, D3D12_RESOURCE_STATE_COPY_DEST);
        // Context constructor
        D3D12_DESCRIPTOR_HEAP_DESC hd {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 2;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        Check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)), "heap");
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        Check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&clearCpu)), "heap");
        D3D12_DESCRIPTOR_RANGE ranges[2] {};
        ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
        ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1 };
        D3D12_ROOT_PARAMETER params[2] {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = { 2, ranges };
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = { 0, 0, 2 };
        D3D12_ROOT_SIGNATURE_DESC rd {};
        rd.NumParameters = 2;
        rd.pParameters = params;
        ComPtr<ID3DBlob> b;
        Check(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &b, nullptr), "root");
        Check(device->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&root)), "root");
        auto cs = Compile(compose, "compose");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
        pd.pRootSignature = root.Get();
        pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        Check(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pipeline)), "compose pipeline");
        // Frame: the size's resources
        back = Texture(format, D3D12_RESOURCE_FLAG_NONE);
        input = Texture(format, D3D12_RESOURCE_FLAG_NONE);
        motion = Texture(DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        depth = Texture(DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        UINT64 total = 0;
        auto desc = back->GetDesc();
        device->GetCopyableFootprints(&desc, 0, 1, 0, &uploadPrint, nullptr, nullptr, &total);
        upload = Buffer(D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
        desc = motion->GetDesc();
        device->GetCopyableFootprints(&desc, 0, 1, 0, &motionPrint, nullptr, nullptr, &total);
        motionReadback = Buffer(D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
        FlowReady(densify);
    }

    // FlowReady
    void FlowReady(const std::string& densify)
    {
        flowScratch.resize(ffxGetScratchMemorySizeDX12(FFX_OPTICALFLOW_CONTEXT_COUNT));
        FfxOpticalflowContextDescription desc {};
        desc.resolution = { width, height };
        if (ffxGetInterfaceDX12(&desc.backendInterface, OptiFfxGetDeviceDX12(device.Get()), flowScratch.data(),
                                flowScratch.size(), FFX_OPTICALFLOW_CONTEXT_COUNT) != FFX_OK ||
            OptiFfxOpticalflowContextCreate(&flowContext, &desc) != FFX_OK)
            throw std::runtime_error("FidelityFX Optical Flow initialization failed");
        FfxOpticalflowSharedResourceDescriptions shared {};
        if (OptiFfxOpticalflowGetSharedResourceDescriptions(&flowContext, &shared) != FFX_OK)
            throw std::runtime_error("FidelityFX Optical Flow resources failed");
        auto v = shared.opticalFlowVector.resourceDescription;
        auto s = shared.opticalFlowSCD.resourceDescription;
        flowInput = Texture(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        flowSparse = Texture(DXGI_FORMAT_R16G16_SINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, v.width, v.height);
        flowScd = Texture(DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, s.width,
                          std::max(s.height, 1u));
        flowHeld = Texture(DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        flowScdReadback = Buffer(D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_DESCRIPTOR_HEAP_DESC hd {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 8;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        Check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&flowHeap)), "flow heap");
        hd.NumDescriptors = 1;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        Check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&flowScdClear)), "flow heap");
        D3D12_DESCRIPTOR_RANGE ranges[4] {};
        ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 };
        ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 2 };
        ranges[2] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2, 0, 3 };
        ranges[3] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 4 };
        D3D12_ROOT_PARAMETER params[2] {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = { 4, ranges };
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = { 0, 0, 4 };
        D3D12_ROOT_SIGNATURE_DESC signature {};
        signature.NumParameters = 2;
        signature.pParameters = params;
        ComPtr<ID3DBlob> sig;
        Check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &sig, nullptr), "flow root");
        Check(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&flowRoot)),
              "flow root");
        auto b = Compile(densify, "Optical Flow densify");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
        pd.pRootSignature = flowRoot.Get();
        pd.CS = { b->GetBufferPointer(), b->GetBufferSize() };
        Check(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&flowDensify)), "densify");
    }
    void FlowView(UINT slot, ID3D12Resource* resource, DXGI_FORMAT fmt, bool uav)
    {
        auto handle = flowHeap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T(slot) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (uav)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC v {};
            v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            v.Format = fmt;
            device->CreateUnorderedAccessView(resource, nullptr, &v, handle);
        }
        else
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC v {};
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Format = fmt;
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            v.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(resource, &v, handle);
        }
    }
    bool RecordFlow()
    {
        auto table = flowHeap->GetGPUDescriptorHandleForHeapStart();
        const auto inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        FlowView(0, input.Get(), format, false);
        FlowView(1, flowInput.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, true);
        FlowView(2, flowSparse.Get(), DXGI_FORMAT_R16G16_SINT, false);
        FlowView(3, depth.Get(), DXGI_FORMAT_R32_FLOAT, false);
        FlowView(4, motion.Get(), DXGI_FORMAT_R16G16_FLOAT, true);
        FlowView(5, flowScd.Get(), DXGI_FORMAT_R32_UINT, false);
        FlowView(6, flowHeld.Get(), DXGI_FORMAT_R32_UINT, true);
        FlowView(7, flowScd.Get(), DXGI_FORMAT_R32_UINT, true);
        D3D12_UNORDERED_ACCESS_VIEW_DESC scdView {};
        scdView.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        scdView.Format = DXGI_FORMAT_R32_UINT;
        device->CreateUnorderedAccessView(flowScd.Get(), nullptr, &scdView,
                                          flowScdClear->GetCPUDescriptorHandleForHeapStart());
        ID3D12DescriptorHeap* heaps[] = { flowHeap.Get() };
        cmd->SetDescriptorHeaps(1, heaps);
        Transition(cmd.Get(), flowScd.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const UINT zero[4] = {};
        cmd->ClearUnorderedAccessViewUint({ table.ptr + UINT64(7) * inc },
                                          flowScdClear->GetCPUDescriptorHandleForHeapStart(), flowScd.Get(), zero, 0,
                                          nullptr);
        Transition(cmd.Get(), flowScd.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        cmd->SetComputeRootSignature(root.Get());
        const UINT size[] = { width, height };
        cmd->SetComputeRoot32BitConstants(1, 2, size, 0);
        cmd->SetComputeRootDescriptorTable(0, table);
        cmd->SetPipelineState(pipeline.Get());
        Transition(cmd.Get(), flowInput.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        Transition(cmd.Get(), flowInput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        FfxOpticalflowDispatchDescription dispatch {};
        dispatch.commandList = OptiFfxGetCommandListDX12(cmd.Get());
        dispatch.color = OptiFfxGetResourceDX12(flowInput.Get(), ffxGetResourceDescriptionDX12(flowInput.Get()),
                                                L"OptiScaler flow input", FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dispatch.opticalFlowVector = OptiFfxGetResourceDX12(
            flowSparse.Get(), ffxGetResourceDescriptionDX12(flowSparse.Get(), FFX_API_RESOURCE_USAGE_UAV),
            L"OptiScaler flow vectors", FFX_API_RESOURCE_STATE_COMMON);
        dispatch.opticalFlowSCD = OptiFfxGetResourceDX12(
            flowScd.Get(), ffxGetResourceDescriptionDX12(flowScd.Get(), FFX_API_RESOURCE_USAGE_UAV),
            L"OptiScaler scene change", FFX_API_RESOURCE_STATE_COMMON);
        dispatch.reset = flowFrames == 0;
        dispatch.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        dispatch.minMaxLuminance = { 0.f, 1.f };
        if (OptiFfxOpticalflowContextDispatch(&flowContext, &dispatch) != FFX_OK)
            throw std::runtime_error("Optical Flow dispatch failed");
        const bool valid = flowFrames++ >= 6;
        Transition(cmd.Get(), flowSparse.Get(), D3D12_RESOURCE_STATE_COMMON,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (valid)
        {
            cmd->SetDescriptorHeaps(1, heaps);
            cmd->SetComputeRootSignature(flowRoot.Get());
            cmd->SetPipelineState(flowDensify.Get());
            const UINT constants[] = { width, height, 0u, flowFrames > 7 ? 1u : 0u };
            cmd->SetComputeRoot32BitConstants(1, 4, constants, 0);
            table.ptr += UINT64(2) * inc;
            cmd->SetComputeRootDescriptorTable(0, table);
            Transition(cmd.Get(), motion.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Transition(cmd.Get(), flowHeld.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Transition(cmd.Get(), flowScd.Get(), D3D12_RESOURCE_STATE_COMMON,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            cmd->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
            Transition(cmd.Get(), motion.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Transition(cmd.Get(), flowHeld.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
            Transition(cmd.Get(), flowScd.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                       D3D12_RESOURCE_STATE_COMMON);
        }
        Transition(cmd.Get(), flowSparse.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_COMMON);
        Transition(cmd.Get(), flowInput.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_COMMON);
        return valid;
    }
    bool ReadSceneCut()
    {
        if (!sceneReadbackPending)
            return false;
        sceneReadbackPending = false;
        void* mapped = nullptr;
        const D3D12_RANGE range { 0, sizeof(UINT) };
        Check(flowScdReadback->Map(0, &range, &mapped), "map");
        float score = 0;
        std::memcpy(&score, mapped, sizeof(score));
        flowScdReadback->Unmap(0, nullptr);
        return std::isfinite(score) && score > .45f;
    }
    void QueueSceneCut()
    {
        if (flowFrames <= 6)
            return;
        Transition(cmd.Get(), flowScd.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION src {};
        src.pResource = flowScd.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION dst {};
        dst.pResource = flowScdReadback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_UINT;
        dst.PlacedFootprint.Footprint.Width = 3;
        dst.PlacedFootprint.Footprint.Height = dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = 256;
        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        Transition(cmd.Get(), flowScd.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        sceneReadbackPending = true;
    }

    Result Run(const std::vector<uint8_t>& pixels)
    {
        uint8_t* mapped = nullptr;
        Check(upload->Map(0, nullptr, (void**) &mapped), "map upload");
        for (UINT y = 0; y < height; y++)
            std::memcpy(mapped + uploadPrint.Offset + size_t(y) * uploadPrint.Footprint.RowPitch, &pixels[size_t(y) * W * 4],
                        size_t(W) * 4);
        upload->Unmap(0, nullptr);
        Check(allocator->Reset(), "reset");
        Check(cmd->Reset(allocator.Get(), nullptr), "reset");
        D3D12_TEXTURE_COPY_LOCATION src {}, dst {};
        src.pResource = upload.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = uploadPrint;
        dst.pResource = back.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        Transition(cmd.Get(), back.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        Transition(cmd.Get(), back.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        // Frame, as far as the guides go (no real depth, NR off)
        cmd->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        Transition(cmd.Get(), back.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(cmd.Get(), input.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd->CopyResource(input.Get(), back.Get());
        Transition(cmd.Get(), back.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        Transition(cmd.Get(), input.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ID3D12DescriptorHeap* heaps[] = { heap.Get() };
        cmd->SetDescriptorHeaps(1, heaps);
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
        auto clear = clearCpu->GetCPUDescriptorHandleForHeapStart();
        for (auto r : { motion.Get(), depth.Get() })
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
            u.Format = r->GetDesc().Format;
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(r, nullptr, &u, cpu);
            device->CreateUnorderedAccessView(r, nullptr, &u, clear);
            Transition(cmd.Get(), r, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            float values[4] = { r == depth.Get() ? 0.5f : 0.f, 0, 0, 0 };
            cmd->ClearUnorderedAccessViewFloat(gpu, clear, r, values, 0, nullptr);
            Transition(cmd.Get(), r, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            const auto inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            clear.ptr += inc;
            cpu.ptr += inc;
            gpu.ptr += inc;
        }
        Result out;
        out.valid = RecordFlow();
        out.sceneCut = ReadSceneCut();
        QueueSceneCut();
        cmd->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        cmd->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, times.Get(), 0);
        Transition(cmd.Get(), input.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        Transition(cmd.Get(), depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        Transition(cmd.Get(), motion.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        src = {};
        src.pResource = motion.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst = {};
        dst.pResource = motionReadback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = motionPrint;
        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        Transition(cmd.Get(), motion.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        Check(cmd->Close(), "close");
        ID3D12CommandList* lists[] = { cmd.Get() };
        queue->ExecuteCommandLists(1, lists);
        Check(queue->Signal(fence.Get(), ++serial), "signal");
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(serial, done);
        WaitForSingleObject(done, 10000);
        CloseHandle(done);
        Check(device->GetDeviceRemovedReason(), "device removed");
        UINT64* stamps = nullptr, frequency = 1;
        Check(times->Map(0, nullptr, (void**) &stamps), "map times");
        queue->GetTimestampFrequency(&frequency);
        out.ms = double(stamps[1] - stamps[0]) * 1000.0 / double(frequency);
        times->Unmap(0, nullptr);
        Check(motionReadback->Map(0, nullptr, (void**) &mapped), "map motion");
        out.motion.resize(size_t(W) * H * 2);
        for (UINT y = 0; y < H; y++)
        {
            auto row = (const uint16_t*) (mapped + motionPrint.Offset + size_t(y) * motionPrint.Footprint.RowPitch);
            for (UINT x = 0; x < W * 2; x++)
                out.motion[size_t(y) * W * 2 + x] = Half(row[x]);
        }
        motionReadback->Unmap(0, nullptr);
        return out;
    }
};

// ---- Vulkan ---------------------------------------------------------------------------------------------------

uint32_t validationErrors = 0;
VKAPI_ATTR VkBool32 VKAPI_CALL OnMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                         VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data,
                                         void*)
{
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
    {
        std::printf("VALIDATION %s: %s\n", severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? "error" : "warning",
                    data->pMessage);
        if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
            validationErrors++;
    }
    return VK_FALSE;
}

struct Vk
{
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkQueryPool queries = VK_NULL_HANDLE;
    float period = 1;
    VkImage color = VK_NULL_HANDLE;
    VkDeviceMemory colorMemory = VK_NULL_HANDLE;
    VkImageView colorView = VK_NULL_HANDLE;
    VkBuffer staging = VK_NULL_HANDLE, readback = VK_NULL_HANDLE;
    VkDeviceMemory stagingMemory = VK_NULL_HANDLE, readbackMemory = VK_NULL_HANDLE;
    void *stagingMapped = nullptr, *readbackMapped = nullptr;
    OpenFG::VkGuides guides;
    bool first = true;

    uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags flags)
    {
        VkPhysicalDeviceMemoryProperties props {};
        vkGetPhysicalDeviceMemoryProperties(physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; i++)
            if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags)
                return i;
        throw std::runtime_error("no memory type");
    }
    void HostBuffer(VkBuffer& buffer, VkDeviceMemory& memory, void*& mapped, VkDeviceSize size, VkBufferUsageFlags usage)
    {
        VkBufferCreateInfo info { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        info.size = size;
        info.usage = usage;
        Check(vkCreateBuffer(device, &info, nullptr, &buffer), "buffer");
        VkMemoryRequirements req {};
        vkGetBufferMemoryRequirements(device, buffer, &req);
        VkMemoryAllocateInfo alloc { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex =
            MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        Check(vkAllocateMemory(device, &alloc, nullptr, &memory), "memory");
        Check(vkBindBufferMemory(device, buffer, memory, 0), "bind");
        Check(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped), "map");
    }

    void Init(bool validate, bool bgra, const uint8_t luid[8])
    {
        VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO };
        app.apiVersion = VK_API_VERSION_1_3;
        const char* layer = "VK_LAYER_KHRONOS_validation";
        const char* extension = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        VkInstanceCreateInfo info { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
        info.pApplicationInfo = &app;
        if (validate)
        {
            info.enabledLayerCount = 1;
            info.ppEnabledLayerNames = &layer;
            info.enabledExtensionCount = 1;
            info.ppEnabledExtensionNames = &extension;
        }
        Check(vkCreateInstance(&info, nullptr, &instance), "instance (validation layer installed?)");
        if (validate)
        {
            VkDebugUtilsMessengerCreateInfoEXT m { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
            m.messageSeverity =
                VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            m.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
            m.pfnUserCallback = OnMessage;
            auto create = (PFN_vkCreateDebugUtilsMessengerEXT) vkGetInstanceProcAddr(instance,
                                                                                    "vkCreateDebugUtilsMessengerEXT");
            Check(create(instance, &m, nullptr, &messenger), "messenger");
        }
        // the GPU the D3D12 side runs on
        uint32_t count = 0;
        vkEnumeratePhysicalDevices(instance, &count, nullptr);
        std::vector<VkPhysicalDevice> all(count);
        vkEnumeratePhysicalDevices(instance, &count, all.data());
        for (auto p : all)
        {
            VkPhysicalDeviceIDProperties id { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
            VkPhysicalDeviceProperties2 props { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id };
            vkGetPhysicalDeviceProperties2(p, &props);
            if (id.deviceLUIDValid && std::memcmp(id.deviceLUID, luid, 8) == 0)
            {
                physical = p;
                std::printf("Vulkan: %s, driver %u.%u.%u\n", props.properties.deviceName,
                            VK_API_VERSION_MAJOR(props.properties.driverVersion),
                            VK_API_VERSION_MINOR(props.properties.driverVersion),
                            VK_API_VERSION_PATCH(props.properties.driverVersion));
            }
        }
        if (!physical)
            throw std::runtime_error("no Vulkan device with the D3D12 adapter's LUID");
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        while (!(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            family++;
        // A device as a game makes it: one graphics queue, no extensions or features asked for.
        const float priority = 1;
        VkDeviceQueueCreateInfo q { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
        q.queueFamilyIndex = family;
        q.queueCount = 1;
        q.pQueuePriorities = &priority;
        VkDeviceCreateInfo d { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
        d.queueCreateInfoCount = 1;
        d.pQueueCreateInfos = &q;
        Check(vkCreateDevice(physical, &d, nullptr, &device), "device");
        vkGetDeviceQueue(device, family, 0, &queue);
        VkCommandPoolCreateInfo p { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        p.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        p.queueFamilyIndex = family;
        Check(vkCreateCommandPool(device, &p, nullptr, &pool), "pool");
        VkCommandBufferAllocateInfo a { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        a.commandPool = pool;
        a.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        a.commandBufferCount = 1;
        Check(vkAllocateCommandBuffers(device, &a, &cmd), "command buffer");
        VkFenceCreateInfo f { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        Check(vkCreateFence(device, &f, nullptr, &fence), "fence");
        VkQueryPoolCreateInfo qp { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        qp.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qp.queryCount = 2;
        Check(vkCreateQueryPool(device, &qp, nullptr, &queries), "queries");
        VkPhysicalDeviceProperties pp {};
        vkGetPhysicalDeviceProperties(physical, &pp);
        period = pp.limits.timestampPeriod;

        VkImageCreateInfo image { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = { W, H, 1 };
        image.mipLevels = image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        Check(vkCreateImage(device, &image, nullptr, &color), "color");
        VkMemoryRequirements req {};
        vkGetImageMemoryRequirements(device, color, &req);
        VkMemoryAllocateInfo alloc { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        Check(vkAllocateMemory(device, &alloc, nullptr, &colorMemory), "color memory");
        Check(vkBindImageMemory(device, color, colorMemory, 0), "color bind");
        VkImageViewCreateInfo view { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = color;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = image.format;
        view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        Check(vkCreateImageView(device, &view, nullptr, &colorView), "color view");
        HostBuffer(staging, stagingMemory, stagingMapped, VkDeviceSize(W) * H * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        HostBuffer(readback, readbackMemory, readbackMapped, VkDeviceSize(W) * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        if (!guides.Create(physical, device, vkGetDeviceProcAddr, W, H))
            throw std::runtime_error(guides.Status());
    }

    Result Run(const std::vector<uint8_t>& pixels)
    {
        std::memcpy(stagingMapped, pixels.data(), pixels.size());
        Check(vkResetCommandBuffer(cmd, 0), "reset");
        VkCommandBufferBeginInfo begin { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        Check(vkBeginCommandBuffer(cmd, &begin), "begin");
        VkImageMemoryBarrier b { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = color;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &b);
        first = false;
        VkBufferImageCopy region {};
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageExtent = { W, H, 1 };
        vkCmdCopyBufferToImage(cmd, staging, color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &b);
        Result out;
        vkCmdResetQueryPool(cmd, queries, 0, 2);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
        out.valid = guides.Record(cmd, colorView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
        out.sceneCut = guides.SceneCut();
        VkMemoryBarrier m { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
        m.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        m.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &m, 0,
                             nullptr, 0, nullptr);
        region.imageExtent = { W, H, 1 };
        vkCmdCopyImageToBuffer(cmd, guides.Motion(), VK_IMAGE_LAYOUT_GENERAL, readback, 1, &region);
        m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        m.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &m, 0, nullptr, 0,
                             nullptr);
        Check(vkEndCommandBuffer(cmd), "end");
        VkSubmitInfo submit { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        Check(vkQueueSubmit(queue, 1, &submit, fence), "submit");
        Check(vkWaitForFences(device, 1, &fence, VK_TRUE, 10'000'000'000ull), "wait");
        Check(vkResetFences(device, 1, &fence), "reset fence");
        uint64_t stamps[2] {};
        if (vkGetQueryPoolResults(device, queries, 0, 2, sizeof(stamps), stamps, 8, VK_QUERY_RESULT_64_BIT) ==
            VK_SUCCESS)
            out.ms = double(stamps[1] - stamps[0]) * period / 1e6;
        out.motion.resize(size_t(W) * H * 2);
        auto data = (const uint16_t*) readbackMapped;
        for (size_t i = 0; i < out.motion.size(); i++)
            out.motion[i] = Half(data[i]);
        return out;
    }

    void Destroy()
    {
        if (!device)
            return;
        vkDeviceWaitIdle(device);
        guides.Destroy();
        vkDestroyImageView(device, colorView, nullptr);
        vkDestroyImage(device, color, nullptr);
        vkFreeMemory(device, colorMemory, nullptr);
        vkDestroyBuffer(device, staging, nullptr);
        vkFreeMemory(device, stagingMemory, nullptr);
        vkDestroyBuffer(device, readback, nullptr);
        vkFreeMemory(device, readbackMemory, nullptr);
        vkDestroyFence(device, fence, nullptr);
        vkDestroyQueryPool(device, queries, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroyDevice(device, nullptr);
        if (messenger)
            ((PFN_vkDestroyDebugUtilsMessengerEXT) vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"))(
                instance, messenger, nullptr);
        vkDestroyInstance(instance, nullptr);
    }
};

void Step(const char* name, bool ok)
{
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    failures += ok ? 0 : 1;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::printf("usage: vulkan_guides_compare <PresentExperimental.h> [bgra] [validate] [time] [WxH] [dump folder]\n");
        return 2;
    }
    bool bgra = false, validate = false;
    std::string dump;
    for (int i = 2; i < argc; i++)
        if (!std::strcmp(argv[i], "bgra"))
            bgra = true;
        else if (!std::strcmp(argv[i], "time"))
            timing = true;
        else if (!std::strcmp(argv[i], "validate"))
            validate = true;
        else if (std::sscanf(argv[i], "%ux%u", &W, &H) == 2)
            ;
        else
            dump = argv[i];
    try
    {
        std::string compose, densify;
        Shaders(ReadText(argv[1]), compose, densify);
        ComPtr<IDXGIFactory4> factory;
        Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "factory");
        ComPtr<IDXGIAdapter1> adapter;
        Check(factory->EnumAdapters1(0, &adapter), "adapter");
        DXGI_ADAPTER_DESC1 ad {};
        adapter->GetDesc1(&ad);
        std::printf("D3D12: %ls; Vulkan source %s%s\n", ad.Description, bgra ? "B8G8R8A8" : "R8G8B8A8",
                    validate ? ", validation layer on" : "");
        auto dx = std::make_unique<Dx12>(); // Optical Flow's context is too big for the stack
        dx->Init(adapter.Get(), compose, densify);
        Vk vk;
        vk.Init(validate, bgra, reinterpret_cast<const uint8_t*>(&ad.AdapterLuid));

        double worstMean = 0, worstP999 = 0;
        std::vector<double> msD3d12, msVulkan;
        int flagMismatch = 0, validFrames = 0, cuts = 0;
        for (uint32_t f = 0; f < FRAMES; f++)
        {
            const auto rgba = Frame(f, false);
            const auto a = dx->Run(rgba);
            const auto b = vk.Run(bgra ? Frame(f, true) : rgba);
            if (a.valid != b.valid || a.sceneCut != b.sceneCut)
                flagMismatch++;
            cuts += a.sceneCut;
            std::vector<float> err(size_t(W) * H);
            double sum = 0, mx = 0, meanX = 0, meanY = 0, exact = 0;
            for (size_t i = 0; i < err.size(); i++)
            {
                const float dx_ = a.motion[i * 2] - b.motion[i * 2], dy_ = a.motion[i * 2 + 1] - b.motion[i * 2 + 1];
                err[i] = std::sqrt(dx_ * dx_ + dy_ * dy_);
                sum += err[i];
                mx = std::max(mx, (double) err[i]);
                exact += err[i] == 0;
                meanX += a.motion[i * 2];
                meanY += a.motion[i * 2 + 1];
            }
            std::nth_element(err.begin(), err.begin() + err.size() * 999 / 1000, err.end());
            const double p999 = err[err.size() * 999 / 1000], mean = sum / err.size();
            std::printf("frame %2u %-11s valid %d/%d cut %d/%d  D3D12 mean motion (%6.2f, %6.2f)  |diff| mean %.5f "
                        "p99.9 %.4f max %.3f px, exact %.2f%%\n",
                        f, ShotAt(f).scene, a.valid, b.valid, a.sceneCut, b.sceneCut, meanX / err.size(),
                        meanY / err.size(), mean, p999, mx, 100 * exact / err.size());
            if (a.valid)
            {
                msD3d12.push_back(a.ms);
                msVulkan.push_back(b.ms);
                validFrames++;
                worstMean = std::max(worstMean, mean);
                worstP999 = std::max(worstP999, p999);
            }
            if (!dump.empty() && a.valid)
            {
                std::ofstream(dump + "\\d3d12_" + std::to_string(f) + ".bin", std::ios::binary)
                    .write((const char*) a.motion.data(), a.motion.size() * 4);
                std::ofstream(dump + "\\vulkan_" + std::to_string(f) + ".bin", std::ios::binary)
                    .write((const char*) b.motion.data(), b.motion.size() * 4);
            }
        }
        vk.Destroy();
        if (timing)
        {
            std::sort(msD3d12.begin(), msD3d12.end());
            std::sort(msVulkan.begin(), msVulkan.end());
            std::printf("GPU time of the guides at %ux%u, median of the valid frames: D3D12 %.3f ms, Vulkan %.3f ms\n",
                        W, H, msD3d12[msD3d12.size() / 2], msVulkan[msVulkan.size() / 2]);
        }
        std::printf("valid frames %d, scene cuts on D3D12 %d, worst |diff| mean %.5f px, worst p99.9 %.4f px\n",
                    validFrames, cuts, worstMean, worstP999);
        Step("valid and scene cut flags the same on every frame", flagMismatch == 0);
        Step("motion made (42 valid frames)", validFrames == int(FRAMES) - 6);
        Step("Optical Flow saw the flash or the cut", cuts > 0);
        Step("motion within tolerance (mean < 0.02 px, p99.9 < 0.5 px on every valid frame)",
             worstMean < .02 && worstP999 < .5);
        if (validate)
            Step("no validation errors", validationErrors == 0);
    }
    catch (const std::exception& e)
    {
        std::printf("FAIL %s\n", e.what());
        return 100;
    }
    std::printf(failures ? "SOME FAILED\n" : "ALL PASSED\n");
    return failures;
}
