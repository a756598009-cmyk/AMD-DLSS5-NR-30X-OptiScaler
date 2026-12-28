// OptiFG (FGInput=upscaler) in a D3D12 game with an upscaler and a HUD: OptiScaler is dxgi.dll beside the test, with its
// PDB. Each frame: a panning scene with depth and motion vectors, the DLSS upscaler through NGX, a tonemap into an RGBA8
// target (the frame without HUD, what HUDFix looks for), that target drawn on the backbuffer and a static HUD over it.
//   dx12_optifg_hudfix_smoke.exe <phase,phase,...> [seconds 8] [cap N] [load N] [speed N] [x N] [dump]
//                                [enhanced] [behind]
// Phases set the menu's options through the PDB: hudoff (FG on, HUDFix off), hudon (both on), hudalt (HUDFix finds the
// frame on every other one only), hudgap (misses it on one in 8), hudrun (misses 4 in a row, finds the next 4), hudrc,
// hudaltrc, hudgaprc, hudrunrc (the same with OpenFG's HUD recompose on), hudrace / offrace (every other frame presented
// after the next one's upscaler was recorded, HUDFix on / off), hudahead / offahead (every frame), hudsent / offsent
// (every frame, that upscaler already submitted), huddup / offdup (two calls of the one upscaler on one list), huddup2 /
// offdup2 (of two upscalers, as two views have; needs "views"), hudpan / offpan (none), these with uneven motion; off
// (FG off). Each prints the real and presented rates and the spacing of the presents; dump compares generated frames with
// what they should show, from OpenFG's own dump (openfg-dump): the still HUD with the real frame's, the scene (speed *
// 1.5 / x whole, x OpenFG's multiplier) with the real frame's moved back to the last generated one, and the real frame
// with the previous one's moved ("real to real": what the upscaler itself changes, a floor for the scene's error).
// enhanced: the backbuffer's barriers through ID3D12GraphicsCommandList7::Barrier. behind: the window under the others.
// views: a second upscaler, for the dup2 phases.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dbghelp.h>
#include <dxgi1_6.h>
#include <timeapi.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "winmm.lib")

using Clock = std::chrono::steady_clock;

static void check(HRESULT hr, const char* w)
{
    if (FAILED(hr))
    {
        char b[160];
        snprintf(b, sizeof b, "%s failed 0x%08lx", w, (unsigned long) hr);
        throw std::runtime_error(b);
    }
}

static double Ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

constexpr uint32_t W = 1920, H = 1080, RW = 1280, RH = 720, FRAMES = 2, BUFFERS = 3;

static const char* kShaders = R"(
cbuffer C : register(b0) { uint frame; uint loops; float speed; float pan; }
RWTexture2D<float4> colour : register(u0);
RWTexture2D<float> depth : register(u1);
RWTexture2D<float2> motion : register(u2);
Texture2D<float4> src : register(t0);
float hash(float2 p) { return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453); }
[numthreads(8, 8, 1)] void scene(uint3 id : SV_DispatchThreadID)
{
    float2 w = float2(id.xy) + float2(pan, 0);
    float n = hash(floor(w / 24)), m = hash(floor(w / 7) + 9);
    colour[id.xy] = float4(0.15 + 0.5 * n, 0.1 + 0.4 * m, 0.3 + 0.3 * n * m, 1);
    depth[id.xy] = 0.02;
    motion[id.xy] = float2(speed, 0);
}
[numthreads(8, 8, 1)] void load(uint3 id : SV_DispatchThreadID)
{
    float a = id.x * 0.001 + frame;
    for (uint i = 0; i < loops; ++i) a = sin(a) * 1.0001 + 0.1;
    if (a == 12345.0) motion[id.xy] = a;
}
float4 full(uint i : SV_VertexID) : SV_Position { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }
float4 tonemap(float4 p : SV_Position) : SV_Target { float3 c = src.Load(int3(p.xy, 0)).rgb; return float4(pow(saturate(c), 1 / 2.2), 1); }
float4 copy(float4 p : SV_Position) : SV_Target { return src.Load(int3(p.xy, 0)); }
float4 hud(float4 p : SV_Position) : SV_Target
{
    uint2 q = uint2(p.xy);
    bool ink = ((q.x / 3) ^ (q.y / 5)) % 3 == 0;
    return ink ? float4(1, 1, 1, 1) : float4(0.05, 0.05, 0.05, 0.6);
}
float4 thin(float4 p : SV_Position) : SV_Target
{
    uint2 q = uint2(p.xy) % uint2(16, 24);
    return (q.y >= 4 && q.y < 18 && (q.x < 2 || (q.x < 9 && (q.y == 4 || q.y == 10)))) ? float4(1, 1, 1, 1) : float4(0, 0, 0, 0);
}
)";

static HMODULE Opti() { return GetModuleHandleW(L"dxgi.dll"); }

static DWORD64 SymbolBase()
{
    static DWORD64 base = 0;
    if (!base)
    {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(Opti(), path, MAX_PATH);
        if (SymInitializeW(GetCurrentProcess(), nullptr, FALSE))
            base = SymLoadModuleExW(GetCurrentProcess(), nullptr, path, nullptr, (DWORD64) Opti(), 0, nullptr, 0);
    }
    return base;
}

// A Config setting (CustomOptional<T> = optional<T>: the value, then its flag)
template <class T> static T* SetConfig(const wchar_t* setting, T value)
{
    const HANDLE process = GetCurrentProcess();
    const DWORD64 base = SymbolBase();
    std::vector<BYTE> storage(sizeof(SYMBOL_INFOW) + MAX_SYM_NAME * sizeof(wchar_t));
    auto symbol = (SYMBOL_INFOW*) storage.data();
    symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
    symbol->MaxNameLen = MAX_SYM_NAME;
    SYMBOL_INFOW type {};
    type.SizeOfStruct = sizeof(type);
    if (!base || !SymFromNameW(process, L"Config::_config", symbol) || !SymGetTypeFromNameW(process, base, L"Config", &type))
        throw std::runtime_error("no PDB of OptiScaler beside dxgi.dll");
    BYTE* config = *(BYTE**) symbol->Address;
    DWORD count = 0;
    SymGetTypeInfo(process, type.ModBase, type.TypeIndex, TI_GET_CHILDRENCOUNT, &count);
    std::vector<BYTE> list(sizeof(TI_FINDCHILDREN_PARAMS) + count * sizeof(ULONG));
    auto children = (TI_FINDCHILDREN_PARAMS*) list.data();
    children->Count = count;
    SymGetTypeInfo(process, type.ModBase, type.TypeIndex, TI_FINDCHILDREN, children);
    for (DWORD i = 0; i < count; ++i)
    {
        WCHAR* name = nullptr;
        DWORD offset = 0;
        if (!SymGetTypeInfo(process, type.ModBase, children->ChildId[i], TI_GET_SYMNAME, &name))
            continue;
        const bool found = wcscmp(name, setting) == 0 && SymGetTypeInfo(process, type.ModBase, children->ChildId[i], TI_GET_OFFSET, &offset);
        LocalFree(name);
        if (found)
        {
            *(T*) (config + offset) = value;
            config[offset + sizeof(T)] = 1;
            return (T*) (config + offset);
        }
    }
    throw std::runtime_error("setting not found in the PDB");
}

static std::vector<uint8_t> ReadAll(const std::filesystem::path& p)
{
    std::ifstream f(p, std::ios::binary);
    return { std::istreambuf_iterator<char>(f), {} };
}

struct App
{
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* q = nullptr;
    IDXGISwapChain3* sc = nullptr;
    HWND hwnd = nullptr;
    ID3D12DescriptorHeap *srvs = nullptr, *rtvs = nullptr;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState *scene = nullptr, *load = nullptr, *tonemap = nullptr, *copy = nullptr, *hud = nullptr, *thin = nullptr;
    ID3D12CommandAllocator *ca[FRAMES] {}, *ca2[FRAMES] {};
    ID3D12GraphicsCommandList* cl = nullptr;
    bool enhanced = false, behind = false, views = false;
    ID3D12Fence* fence = nullptr;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uint64_t fv = 0, done[FRAMES] {};
    ID3D12Resource *colour = nullptr, *depth = nullptr, *motion = nullptr, *output = nullptr, *output2 = nullptr, *ldr = nullptr, *bb[BUFFERS] {};
    decltype(&NVSDK_NGX_D3D12_EvaluateFeature) evaluate = nullptr;
    NVSDK_NGX_Parameter* p = nullptr;
    NVSDK_NGX_Handle *handle = nullptr, *handle2 = nullptr; // the second one: another view's upscaler
    UINT inc = 0, rinc = 0, loops = 0, every = 0; // HUDFix finds nothing on one frame in "every" (1: on 4 of every 8, in a row)
    bool* hudfix = nullptr;
    bool race = false, ahead = false, late = false; // every other / every frame presented after the next one's upscaler was recorded
    // ahead with that upscaler already on the queue / two upscaler calls on one list, of one upscaler / of two
    bool sent = false, dup = false, two = false;
    bool uneven = false; // the scene moves 1x and 3x speed on alternate frames, so another frame's motion shows
    uint32_t frame = 0;
    double cap = 0;
    int multiplier = 2;
    float speed = 6, pan = 0;
    Clock::time_point next = Clock::now();
    int failures = 0;

    ID3D12Resource* Tex(uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS flags)
    {
        D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, fmt, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags };
        ID3D12Resource* r = nullptr;
        check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "texture");
        return r;
    }
    void Barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
    {
        D3D12_RESOURCE_BARRIER x { D3D12_RESOURCE_BARRIER_TYPE_TRANSITION };
        x.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
        cl->ResourceBarrier(1, &x);
    }
    // The backbuffer, from or to the state it is presented in
    void BackbufferBarrier(ID3D12Resource* r, bool present)
    {
        const auto P = D3D12_RESOURCE_STATE_PRESENT, RT = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (!enhanced)
            return Barrier(r, present ? RT : P, present ? P : RT);
        D3D12_TEXTURE_BARRIER t {};
        t.SyncBefore = present ? D3D12_BARRIER_SYNC_RENDER_TARGET : D3D12_BARRIER_SYNC_NONE;
        t.SyncAfter = present ? D3D12_BARRIER_SYNC_NONE : D3D12_BARRIER_SYNC_RENDER_TARGET;
        t.AccessBefore = present ? D3D12_BARRIER_ACCESS_RENDER_TARGET : D3D12_BARRIER_ACCESS_NO_ACCESS;
        t.AccessAfter = present ? D3D12_BARRIER_ACCESS_NO_ACCESS : D3D12_BARRIER_ACCESS_RENDER_TARGET;
        t.LayoutBefore = present ? D3D12_BARRIER_LAYOUT_RENDER_TARGET : D3D12_BARRIER_LAYOUT_PRESENT;
        t.LayoutAfter = present ? D3D12_BARRIER_LAYOUT_PRESENT : D3D12_BARRIER_LAYOUT_RENDER_TARGET;
        t.pResource = r;
        t.Subresources.IndexOrFirstMipLevel = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        D3D12_BARRIER_GROUP g { D3D12_BARRIER_TYPE_TEXTURE, 1 };
        g.pTextureBarriers = &t;
        ID3D12GraphicsCommandList7* list = nullptr;
        check(cl->QueryInterface(IID_PPV_ARGS(&list)), "ID3D12GraphicsCommandList7");
        list->Barrier(1, &g);
        list->Release();
    }
    ID3DBlob* Compile(const char* entry, const char* target)
    {
        ID3DBlob *code = nullptr, *error = nullptr;
        if (FAILED(D3DCompile(kShaders, strlen(kShaders), nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &error)))
            throw std::runtime_error((const char*) error->GetBufferPointer());
        return code;
    }
    ID3D12PipelineState* Cs(const char* entry)
    {
        auto* c = Compile(entry, "cs_5_1");
        D3D12_COMPUTE_PIPELINE_STATE_DESC d {};
        d.pRootSignature = root;
        d.CS = { c->GetBufferPointer(), c->GetBufferSize() };
        ID3D12PipelineState* o = nullptr;
        check(dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&o)), entry);
        return o;
    }
    ID3D12PipelineState* Ps(const char* entry, bool blend)
    {
        auto *v = Compile("full", "vs_5_1"), *c = Compile(entry, "ps_5_1");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d {};
        d.pRootSignature = root;
        d.VS = { v->GetBufferPointer(), v->GetBufferSize() };
        d.PS = { c->GetBufferPointer(), c->GetBufferSize() };
        auto& t = d.BlendState.RenderTarget[0];
        t.RenderTargetWriteMask = 15;
        t.BlendEnable = blend;
        t.SrcBlend = D3D12_BLEND_SRC_ALPHA, t.DestBlend = D3D12_BLEND_INV_SRC_ALPHA, t.BlendOp = D3D12_BLEND_OP_ADD;
        t.SrcBlendAlpha = D3D12_BLEND_ONE, t.DestBlendAlpha = D3D12_BLEND_ZERO, t.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        d.SampleMask = ~0u;
        d.RasterizerState = { D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE };
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1, d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM, d.SampleDesc = { 1, 0 };
        ID3D12PipelineState* o = nullptr;
        check(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&o)), entry);
        return o;
    }
    void Wait(uint64_t v)
    {
        if (fence->GetCompletedValue() >= v)
            return;
        fence->SetEventOnCompletion(v, event);
        if (WaitForSingleObject(event, 20000) != WAIT_OBJECT_0)
            throw std::runtime_error("GPU wait timed out");
    }

    void Init()
    {
        IDXGIFactory6* f = nullptr;
        check(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        IDXGIAdapter1* ad = nullptr;
        for (UINT i = 0; f->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad)) == S_OK; ++i)
        {
            DXGI_ADAPTER_DESC1 d;
            ad->GetDesc1(&d);
            if (d.VendorId == 0x1002)
                break;
            ad->Release(), ad = nullptr;
        }
        check(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
        check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)), "queue");
        WNDCLASSW wc {};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"dx12_optifg_hudfix_smoke";
        RegisterClassW(&wc);
        hwnd = CreateWindowExW(WS_EX_NOACTIVATE, wc.lpszClassName, L"dx12_optifg_hudfix_smoke", WS_POPUP, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        SetWindowPos(hwnd, behind ? HWND_BOTTOM : HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        DXGI_SWAP_CHAIN_DESC1 sd {};
        sd.Width = W, sd.Height = H, sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.SampleDesc = { 1, 0 };
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = BUFFERS, sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        IDXGISwapChain1* s1 = nullptr;
        check(f->CreateSwapChainForHwnd(q, hwnd, &sd, nullptr, nullptr, &s1), "CreateSwapChainForHwnd");
        check(s1->QueryInterface(IID_PPV_ARGS(&sc)), "IDXGISwapChain3");

        D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
        check(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvs)), "heap");
        D3D12_DESCRIPTOR_HEAP_DESC rh { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8 };
        check(dev->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtvs)), "rtv heap");
        inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        rinc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        D3D12_DESCRIPTOR_RANGE uav { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 0 }, srv { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
        D3D12_ROOT_PARAMETER rp[3] {};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, rp[0].Constants = { 0, 0, 4 };
        rp[1].ParameterType = rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[1].DescriptorTable = { 1, &uav }, rp[2].DescriptorTable = { 1, &srv };
        D3D12_ROOT_SIGNATURE_DESC rsd { 3, rp };
        ID3DBlob *blob = nullptr, *err = nullptr;
        check(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "root signature");
        check(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)), "root");
        scene = Cs("scene"), load = Cs("load");
        tonemap = Ps("tonemap", false), copy = Ps("copy", false), hud = Ps("hud", true), thin = Ps("thin", true);

        const auto UA = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, SR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto U = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        colour = Tex(RW, RH, DXGI_FORMAT_R16G16B16A16_FLOAT, SR, U);
        depth = Tex(RW, RH, DXGI_FORMAT_R32_FLOAT, SR, U);
        motion = Tex(RW, RH, DXGI_FORMAT_R16G16_FLOAT, SR, U);
        output = Tex(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, UA, U);
        output2 = Tex(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, UA, U);
        ldr = Tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        auto cpu = srvs->GetCPUDescriptorHandleForHeapStart();
        for (auto* r : { colour, depth, motion })
            dev->CreateUnorderedAccessView(r, nullptr, nullptr, cpu), cpu.ptr += inc;
        for (auto* r : { output, ldr })
            dev->CreateShaderResourceView(r, nullptr, cpu), cpu.ptr += inc;
        auto rt = rtvs->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < BUFFERS; ++i)
        {
            check(sc->GetBuffer(i, IID_PPV_ARGS(&bb[i])), "GetBuffer");
            dev->CreateRenderTargetView(bb[i], nullptr, rt), rt.ptr += rinc;
        }
        dev->CreateRenderTargetView(ldr, nullptr, rt);
        for (auto* set : { ca, ca2 })
            for (UINT i = 0; i < FRAMES; ++i)
                check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&set[i])), "alloc");
        check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca[0], nullptr, IID_PPV_ARGS(&cl)), "list");
        check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");

        const auto init = (NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version)) GetProcAddress(Opti(), "NVSDK_NGX_D3D12_Init");
        const auto alloc = (decltype(&NVSDK_NGX_D3D12_AllocateParameters)) GetProcAddress(Opti(), "NVSDK_NGX_D3D12_AllocateParameters");
        const auto create = (decltype(&NVSDK_NGX_D3D12_CreateFeature)) GetProcAddress(Opti(), "NVSDK_NGX_D3D12_CreateFeature");
        evaluate = (decltype(&NVSDK_NGX_D3D12_EvaluateFeature)) GetProcAddress(Opti(), "NVSDK_NGX_D3D12_EvaluateFeature");
        if (!init || !alloc || !create || !evaluate)
            throw std::runtime_error("dxgi.dll beside the test is not OptiScaler");
        init(0x5e5e, L".", dev, NVSDK_NGX_Version_API);
        alloc(&p);
        p->Set(NVSDK_NGX_Parameter_Width, RW);
        p->Set(NVSDK_NGX_Parameter_Height, RH);
        p->Set(NVSDK_NGX_Parameter_OutWidth, W);
        p->Set(NVSDK_NGX_Parameter_OutHeight, H);
        p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) NVSDK_NGX_PerfQuality_Value_MaxQuality);
        p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, (int) (NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes));
        for (auto* h : { &handle, &handle2 })
            if ((h == &handle || views) && (NVSDK_NGX_FAILED(create(cl, NVSDK_NGX_Feature_SuperSampling, p, h)) || !*h))
                throw std::runtime_error("CreateFeature failed");
        check(cl->Close(), "close");
        ID3D12CommandList* l = cl;
        q->ExecuteCommandLists(1, &l);
        check(q->Signal(fence, ++fv), "signal");
        Wait(fv);
    }

    void Draw(ID3D12PipelineState* pso, UINT rtv, UINT srvIndex, D3D12_RECT rect)
    {
        auto rt = rtvs->GetCPUDescriptorHandleForHeapStart();
        rt.ptr += SIZE_T(rtv) * rinc;
        cl->OMSetRenderTargets(1, &rt, FALSE, nullptr);
        cl->SetGraphicsRootSignature(root);
        cl->SetPipelineState(pso);
        auto g = srvs->GetGPUDescriptorHandleForHeapStart();
        g.ptr += UINT64(srvIndex) * inc;
        cl->SetGraphicsRootDescriptorTable(2, g);
        D3D12_VIEWPORT vp { 0, 0, float(W), float(H), 0, 1 };
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &rect);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->DrawInstanced(3, 1, 0, 0);
    }

    void Frame()
    {
        if (cap > 0)
        {
            next += std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / cap));
            const auto now = Clock::now();
            if (next < now)
                next = now;
            while (Clock::now() < next)
                if (Ms(next - Clock::now()) > 2)
                    Sleep(1);
        }
        if (every)
            *hudfix = every == 1 ? frame / 4 % 2 == 0 : frame % every != 0;
        const uint32_t i = frame % FRAMES;
        Wait(done[i]);
        check(ca[i]->Reset(), "alloc reset");
        check(cl->Reset(ca[i], nullptr), "list reset");
        const auto UA = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, SR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto RT = D3D12_RESOURCE_STATE_RENDER_TARGET, PS = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        const float step = uneven && frame % 2 ? speed * 3 : speed;
        pan += step;
        const uint32_t constants[4] { frame, loops, std::bit_cast<uint32_t>(step), std::bit_cast<uint32_t>(pan) };
        cl->SetDescriptorHeaps(1, &srvs);
        cl->SetComputeRootSignature(root);
        cl->SetComputeRoot32BitConstants(0, 4, constants, 0);
        cl->SetComputeRootDescriptorTable(1, srvs->GetGPUDescriptorHandleForHeapStart());
        for (auto* r : { colour, depth, motion })
            Barrier(r, SR, UA);
        cl->SetPipelineState(scene);
        cl->Dispatch(RW / 8, RH / 8, 1);
        if (loops)
        {
            cl->SetPipelineState(load);
            cl->Dispatch(RW / 8, RH / 8, 1);
        }
        for (auto* r : { colour, depth, motion })
            Barrier(r, UA, SR);
        p->Set(NVSDK_NGX_Parameter_Color, colour);
        p->Set(NVSDK_NGX_Parameter_Depth, depth);
        p->Set(NVSDK_NGX_Parameter_MotionVectors, motion);
        p->Set(NVSDK_NGX_Parameter_Output, output);
        p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, 0.0f);
        p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.0f);
        p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
        p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
        p->Set(NVSDK_NGX_Parameter_Reset, frame == 0 ? 1 : 0);
        p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, RW);
        p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, RH);
        p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
        p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
        p->Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
        if (dup) // another view first, its motion the other way
        {
            p->Set(NVSDK_NGX_Parameter_MV_Scale_X, -1.0f);
            p->Set(NVSDK_NGX_Parameter_Output, two ? output2 : output);
            if (NVSDK_NGX_FAILED(evaluate(cl, two ? handle2 : handle, p, nullptr)))
                ++failures;
            p->Set(NVSDK_NGX_Parameter_Output, output);
            p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
        }
        if (NVSDK_NGX_FAILED(evaluate(cl, handle, p, nullptr)))
            ++failures;
        if (sent)
        {
            check(cl->Close(), "close");
            ID3D12CommandList* upscale = cl;
            q->ExecuteCommandLists(1, &upscale);
            check(ca2[i]->Reset(), "alloc reset");
            check(cl->Reset(ca2[i], nullptr), "list reset");
        }
        if (late)
            check(sc->Present(0, DXGI_PRESENT_ALLOW_TEARING), "Present");
        late = false;
        cl->SetDescriptorHeaps(1, &srvs);
        const UINT b = sc->GetCurrentBackBufferIndex();
        const D3D12_RECT all { 0, 0, LONG(W), LONG(H) };
        Barrier(output, UA, PS);
        Draw(tonemap, BUFFERS, 3, all);
        Barrier(output, PS, UA);
        Barrier(ldr, RT, PS);
        BackbufferBarrier(bb[b], false);
        Draw(copy, b, 4, all);
        Draw(hud, b, 4, { 100, 100, 500, 260 });
        Draw(thin, b, 4, { 1400, 800, 1800, 1000 });
        BackbufferBarrier(bb[b], true);
        Barrier(ldr, PS, RT);
        check(cl->Close(), "close");
        ID3D12CommandList* l = cl;
        q->ExecuteCommandLists(1, &l);
        check(q->Signal(fence, done[i] = ++fv), "signal");
        late = ahead || (race && frame % 2 == 0);
        if (!late)
            check(sc->Present(0, DXGI_PRESENT_ALLOW_TEARING), "Present");
        ++frame;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            DispatchMessageW(&msg);
    }

    // Mean |difference| (0..255) of the HUD and of the scene in the generated frames, and the same frame shown twice
    void Hud(const char* name, const std::filesystem::path& run)
    {
        const size_t pitch = size_t(W) * 4;
        const auto panel = [](LONG x, LONG y) { return ((x / 3) ^ (y / 5)) % 3 == 0; };
        const auto thin = [](LONG x, LONG y) { x %= 16, y %= 24; return y >= 4 && y < 18 && (x < 2 || (x < 9 && (y == 4 || y == 10))); };
        for (int f = 1; f < 8; ++f)
        {
            const auto dir = run / ("f" + std::to_string(f));
            const auto g = ReadAll(dir / "out_raw.bin"), r = ReadAll(dir / "bb_raw.bin");
            const auto before = uneven ? ReadAll(run / ("f" + std::to_string(f - 1)) / "bb_raw.bin") : r;
            if (g.size() < pitch * H || r.size() < pitch * H || before.size() < pitch * H)
            {
                printf("%-8s f%d dump missing (%zu, %zu bytes)\n", name, f, g.size(), r.size());
                continue;
            }
            // how far the scene moved since the previous dumped frame, from their pixels
            LONG moved = LONG(speed * W / RW);
            if (uneven)
            {
                double best = 1e9;
                for (LONG k = 0; k <= 8; ++k)
                {
                    const LONG by = LONG(k * speed * W / RW);
                    double e = 0;
                    for (LONG x = by; x < LONG(W); ++x)
                        for (int c = 0; c < 3; ++c)
                            e += abs(int(r[600 * pitch + (x - by) * 4 + c]) - int(before[600 * pitch + x * 4 + c]));
                    if (e / (W - by) < best)
                        best = e / (W - by), moved = by;
                }
                printf("moved %2ld px, ", moved);
            }
            const LONG back = moved / multiplier;
            // the HUD's ink, the text's ink, the scene 64 px around both, the scene far from them
            double sum[4] {};
            size_t n[4] {}, same = 0;
            double drift = 0; // the real frame against the previous one moved: the upscaler's own change, a floor for the scene's error
            for (LONG y = 0; y < LONG(H); ++y)
                for (LONG x = back; x < LONG(W); ++x)
                {
                    const auto in = [&](LONG l, LONG t, LONG rr, LONG b, LONG m) { return x >= l - m && x < rr + m + back && y >= t - m && y < b + m; };
                    const bool a = x >= 100 && x < 500 && y >= 100 && y < 260, b = x >= 1400 && x < 1800 && y >= 800 && y < 1000;
                    int k = 3, d = 0;
                    if (a || b)
                    {
                        if (!(b ? thin(x, y) : panel(x, y))) // the ink only: the rest shows the scene through
                            continue;
                        k = b;
                    }
                    else if (in(100, 100, 500, 260, 0) || in(1400, 800, 1800, 1000, 0)) // its source is under the HUD
                        continue;
                    else if (in(100, 100, 500, 260, 64) || in(1400, 800, 1800, 1000, 64))
                        k = 2;
                    const size_t o = y * pitch + x * 4, from = k < 2 ? o : o - back * 4;
                    for (int c = 0; c < 3; ++c)
                        d += abs(int(g[o + c]) - int(r[from + c]));
                    sum[k] += d / 3.0, ++n[k];
                    same += k == 3 && !memcmp(&g[o], &r[o], 3);
                    if (k == 3 && x >= moved)
                        for (int c = 0; c < 3; ++c)
                            drift += abs(int(r[o - moved * 4 + c]) - int(before[o + c])) / 3.0;
                }
            printf("%-8s f%d: panel %.2f, text %.2f, scene around the HUD %.2f, scene %.2f / 255, real to real %.2f%s\n", name, f, sum[0] / n[0], sum[1] / n[1], sum[2] / n[2], sum[3] / n[3], uneven ? drift / n[3] : 0.0, same > n[3] * 95 / 100 ? " (the real frame again)" : "");
        }
    }

    void Phase(const std::string& name, double seconds, bool dump)
    {
        SetConfig(L"FGEnabled", name != "off"); // IsFGEnabled for this input
        SetConfig(L"OpenFGEnabled", name != "off");
        hudfix = SetConfig(L"FGHUDFix", name != "hudoff" && !name.starts_with("off"));
        every = name.starts_with("hudalt") ? 2 : name.starts_with("hudgap") ? 8 : name.starts_with("hudrun") ? 1 : 0;
        race = name.ends_with("race"), sent = name.ends_with("sent"), two = name.ends_with("dup2"), dup = two || name.ends_with("dup");
        ahead = name.ends_with("ahead") || sent, uneven = race || ahead || dup || name.ends_with("pan");
        SetConfig(L"OpenFGUiRecompose", name.ends_with("rc"));
        for (const auto t = Clock::now(); Ms(Clock::now() - t) < 3000;)
            Frame();
        std::atomic<bool> polling = true;
        std::vector<double> at, frames;
        UINT start = 0, end = 0;
        sc->GetLastPresentCount(&start);
        std::thread poller(
            [&]
            {
                UINT last = start, count = 0;
                while (polling)
                {
                    const auto t = Clock::now();
                    if (SUCCEEDED(sc->GetLastPresentCount(&count)))
                        for (; last != count; ++last)
                            at.push_back(Ms(t.time_since_epoch()));
                    while (Clock::now() - t < std::chrono::microseconds(100))
                        YieldProcessor();
                }
            });
        const auto t0 = Clock::now();
        auto last = t0;
        while (Ms(Clock::now() - t0) < seconds * 1000)
        {
            Frame();
            const auto now = Clock::now();
            frames.push_back(Ms(now - last)), last = now;
        }
        const double s = Ms(Clock::now() - t0) / 1000;
        sc->GetLastPresentCount(&end);
        polling = false;
        poller.join();
        std::vector<double> gaps;
        for (size_t i = 1; i < at.size(); ++i)
            gaps.push_back(at[i] - at[i - 1]);
        std::sort(gaps.begin(), gaps.end()), std::sort(frames.begin(), frames.end());
        const auto of = [](const std::vector<double>& v, double q) { return v.empty() ? 0.0 : v[size_t(q * (v.size() - 1))]; };
        SYSTEMTIME now;
        GetLocalTime(&now);
        printf("%02d:%02d:%02d %-7s real %6.1f/s, presented %6.1f/s, frame p50 %.2f p99 %.2f max %.1f ms, presents apart p10 %.2f p50 %.2f p90 %.2f p99 %.2f ms\n",
               now.wHour, now.wMinute, now.wSecond, name.c_str(), frames.size() / s, (end - start) / s, of(frames, .5), of(frames, .99), of(frames, 1), of(gaps, .1), of(gaps, .5), of(gaps, .9), of(gaps, .99));
        if (dump && name != "off")
        {
            namespace fs = std::filesystem;
            fs::remove_all("openfg-dump");
            fs::create_directories("openfg-dump");
            std::ofstream("openfg-dump/go") << "1";
            // OpenFG writes a frame's files (160 MB) inside a present: on a busy disk the rest of them would fall in the
            // next phase and be measured as its frame rate
            for (const auto t = Clock::now(); !fs::exists("openfg-dump/run1/f7/meta.txt") && Ms(Clock::now() - t) < 120000;)
                Frame();
            Hud(name.c_str(), "openfg-dump/run1");
            fs::remove_all("openfg-dump");
        }
        fflush(stdout);
    }
};

int main(int argc, char** argv)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    timeBeginPeriod(1);
    App app;
    double seconds = 8;
    bool dump = false;
    std::vector<std::string> phases;
    std::string list = argc > 1 ? argv[1] : "hudoff,hudon,off,hudon";
    for (size_t a = 0; a <= list.size();)
    {
        const size_t e = std::min(list.find(',', a), list.size());
        phases.push_back(list.substr(a, e - a)), a = e + 1;
    }
    for (int i = 2; i < argc; ++i)
        if (!strcmp(argv[i], "seconds") && i + 1 < argc)
            seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "cap") && i + 1 < argc)
            app.cap = atof(argv[++i]);
        else if (!strcmp(argv[i], "load") && i + 1 < argc)
            app.loops = atoi(argv[++i]);
        else if (!strcmp(argv[i], "x") && i + 1 < argc)
            app.multiplier = atoi(argv[++i]);
        else if (!strcmp(argv[i], "speed") && i + 1 < argc)
            app.speed = float(atof(argv[++i]));
        else if (!strcmp(argv[i], "dump"))
            dump = true;
        else if (!strcmp(argv[i], "enhanced"))
            app.enhanced = true;
        else if (!strcmp(argv[i], "behind"))
            app.behind = true;
        else if (!strcmp(argv[i], "views"))
            app.views = true;
    // OpenFG 0.1.4 and later read and write the textures in place, and then its dump has no frames in it
    if (dump)
        SetEnvironmentVariableA("OFG_DIRECT", "0");
    try
    {
        app.Init();
        for (const auto t = Clock::now(); Ms(Clock::now() - t) < 12000;) // OpenFG builds
            app.Frame();
        for (auto& p : phases)
            app.Phase(p, seconds, dump);
        app.Wait(app.fv);
        printf("frames %u, upscaler failures %d\nDONE\n", app.frame, app.failures);
        fflush(stdout);
        return app.failures ? 1 : 0;
    }
    catch (const std::exception& e)
    {
        printf("FAIL %s\n", e.what());
        return 1;
    }
}
