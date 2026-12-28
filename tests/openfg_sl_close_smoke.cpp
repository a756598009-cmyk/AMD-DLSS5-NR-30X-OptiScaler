// OpenFG as Streamline's DLSS-FG drives it through OptiScaler's Nvngx_OpenFG (Pragmata, 0.7.1): one command list per
// frame, the Evaluate's recording, then Close() checked and ExecuteCommandLists. Until the runtime is built (on a
// thread, as OpenFG_Bridge's StartBuild) the frame only gets the copies Nvngx_OpenFG records then; after it, the frame
// inputs and OfgRecordGenerateIndexed (index 1 of 1) as well. Textures in Pragmata's formats, sizes and states.
//
//   openfg_sl_close_smoke.exe <folder with OpenFgRuntime.dll and openfg\> <nvngx_dlssg.dll> <cache dir> [frames]
//                             [--proxy] [--sync] [--out file]
//
// --proxy records into OptiScaler's CommandListProxy, as every DIRECT list once OpenRR arms the submission hooks
// (Pragmata runs OpenRR). --sync builds before the first frame. --out writes the last generated frame (raw RGB10A2).
// OFG_SL_DEBUG=1: D3D12 debug layer, every message printed. Exit 0 when every Close() succeeded and frames were
// generated.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#define LOG_WARN(...) ((void) 0)
#include "../OptiScaler/dlssnr/submission/LogicalList.h"
#include "../OptiScaler/dlssnr/submission/CommandListProxy.h"
#include "../OptiScaler/framegen/openfg/openfg_api.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "d3d12.lib")

#ifdef AGILITY_SDK // the D3D12 Agility SDK in .\D3D12\ (games ship one): its D3D12Core instead of the system's
extern "C" __declspec(dllexport) extern const UINT D3D12SDKVersion = AGILITY_SDK;
extern "C" __declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
#endif

using PFN_Create = OfgResult (*)(const OfgCreateInfo*, OfgContext**);
using PFN_Inputs = OfgResult (*)(OfgContext*, void*, uint32_t, const OfgFrameInputs*);
using PFN_Indexed = OfgResult (*)(OfgContext*, void*, uint32_t, const OfgTexture*, const OfgTexture*, uint32_t, uint32_t,
                                  uint32_t*);
using PFN_Error = const char* (*) (OfgContext*);
using PFN_Destroy = void (*)(OfgContext*);

static void Check(HRESULT hr, const char* what)
{
    if (FAILED(hr))
    {
        fprintf(stderr, "FAIL: %s hr=%08lx\n", what, (unsigned long) hr);
        exit(1);
    }
}

static void RuntimeLog(int level, const char* m) { fprintf(stderr, "[ofg %d] %s\n", level, m); }

// Nvngx_OpenFG's Copy
static void Copy(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, D3D12_RESOURCE_STATES dstState,
                 ID3D12Resource* src, D3D12_RESOURCE_STATES srcState)
{
    D3D12_RESOURCE_BARRIER b[2] {};
    b[0].Transition = { dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, dstState, D3D12_RESOURCE_STATE_COPY_DEST };
    b[1].Transition = { src, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE };
    list->ResourceBarrier(2, b);
    list->CopyResource(dst, src);
    for (auto& x : b)
        std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    list->ResourceBarrier(2, b);
}

int main(int argc, char** argv)
{
    if (argc < 4)
    {
        fprintf(stderr, "usage: see openfg_sl_close_smoke.cpp\n");
        return 2;
    }
    const std::string stage = argv[1];
    const std::wstring dlssg(argv[2], argv[2] + strlen(argv[2]));
    const std::wstring cache(argv[3], argv[3] + strlen(argv[3]));
    int frames = 40;
    bool proxy = false, sync = false, callerState = false;
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    std::string outFile;
    for (int i = 4; i < argc; ++i)
    {
        if (!strcmp(argv[i], "--proxy"))
            proxy = true;
        else if (!strcmp(argv[i], "--sync"))
            sync = true;
        else if (!strcmp(argv[i], "--caller-state"))
            callerState = true;
        else if (!strcmp(argv[i], "--compute"))
            type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        else if (!strcmp(argv[i], "--copy"))
            type = D3D12_COMMAND_LIST_TYPE_COPY;
        else if (!strcmp(argv[i], "--out") && i + 1 < argc)
            outFile = argv[++i];
        else
            frames = atoi(argv[i]);
    }

    HMODULE rt = LoadLibraryA((stage + "\\OpenFgRuntime.dll").c_str());
    if (!rt)
    {
        fprintf(stderr, "FAIL: OpenFgRuntime.dll not loaded from %s\n", stage.c_str());
        return 1;
    }
    auto create = (PFN_Create) GetProcAddress(rt, "OfgCreate");
    auto inputs = (PFN_Inputs) GetProcAddress(rt, "OfgRecordFrameInputs");
    auto indexed = (PFN_Indexed) GetProcAddress(rt, "OfgRecordGenerateIndexed");
    auto lastError = (PFN_Error) GetProcAddress(rt, "OfgGetLastError");
    auto destroy = (PFN_Destroy) GetProcAddress(rt, "OfgDestroy");

    const char* dbgEnv = getenv("OFG_SL_DEBUG");
    const bool debug = dbgEnv && atoi(dbgEnv) > 0;
    if (debug)
    {
        ID3D12Debug* d = nullptr;
        Check(D3D12GetDebugInterface(IID_PPV_ARGS(&d)), "D3D12GetDebugInterface");
        d->EnableDebugLayer();
        d->Release();
    }

    IDXGIFactory6* factory = nullptr;
    Check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "factory");
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) ==
                     S_OK;
         ++i)
    {
        DXGI_ADAPTER_DESC1 d;
        adapter->GetDesc1(&d);
        if (d.VendorId == 0x1002)
            break;
        adapter->Release();
        adapter = nullptr;
    }
    if (!adapter)
    {
        fprintf(stderr, "FAIL: no AMD adapter\n");
        return 1;
    }
    ID3D12Device* dev = nullptr;
    Check(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
    {
        char core[MAX_PATH] = "?";
        GetModuleFileNameA(GetModuleHandleA("D3D12Core.dll"), core, MAX_PATH);
        printf("D3D12 runtime: %s\n", core);
    }

    std::atomic<int> debugErrors { 0 };
    ID3D12InfoQueue1* iq = nullptr;
    DWORD cookie = 0;
    if (debug && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&iq))))
    {
        auto cb = [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY sev, D3D12_MESSAGE_ID id, LPCSTR text, void* ctx)
        {
            fprintf(stderr, "d3d12 sev %d id %d: %s\n", (int) sev, (int) id, text);
            if (sev <= D3D12_MESSAGE_SEVERITY_ERROR && id != D3D12_MESSAGE_ID_COMMAND_LIST_DISPATCH_ROOT_SIGNATURE_MISMATCH)
                ++*static_cast<std::atomic<int>*>(ctx);
        };
        Check(iq->RegisterMessageCallback(cb, D3D12_MESSAGE_CALLBACK_FLAG_NONE, &debugErrors, &cookie), "callback");
    }

    D3D12_COMMAND_QUEUE_DESC qd { type };
    ID3D12CommandQueue* queue = nullptr;
    Check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
    ID3D12CommandAllocator* alloc = nullptr;
    Check(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&alloc)), "allocator");
    ID3D12GraphicsCommandList* real = nullptr;
    Check(dev->CreateCommandList(0, type, alloc, nullptr, IID_PPV_ARGS(&real)), "list");
    ID3D12GraphicsCommandList* list = real;
    DlssNr::Submission::CommandListProxy* logical = nullptr;
    // a proxy goes to the queue as OptiScaler's ExecuteCommandLists hook sends it: through its logical face
    auto execute = [&]
    {
        if (logical)
            Check(logical->ExecuteOn(queue), "ExecuteOn");
        else
        {
            ID3D12CommandList* l = list;
            queue->ExecuteCommandLists(1, &l);
        }
    };
    if (proxy)
    {
        DlssNr::Submission::CommandListProxy* p = nullptr;
        Check(DlssNr::Submission::CommandListProxy::Create(dev, alloc, real, &p), "proxy");
        list = logical = p;
    }
    Check(list->Close(), "first close");
    ID3D12Fence* fence = nullptr;
    Check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
    uint64_t fv = 0;

    // Pragmata: backbuffer / HUD-less / outputs 2560x1440 R10G10B10A2_TYPELESS, UI RGBA8 sRGB, depth 1506x848
    // R32G8X24_TYPELESS, MVs R16G16_FLOAT; inputs in COPY_DEST, the backbuffer NON_PIXEL_SHADER_RESOURCE, outputs UAV
    const UINT W = 2560, H = 1440, RW = 1506, RH = 848;
    auto tex = [&](UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st)
    {
        D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, f, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN, fl };
        ID3D12Resource* r = nullptr;
        Check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "texture");
        return r;
    };
    constexpr auto ST_BB = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto ST_IN = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr auto ST_OUT = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* bb = tex(W, H, DXGI_FORMAT_R10G10B10A2_TYPELESS, uav, ST_BB);
    ID3D12Resource* hudless = tex(W, H, DXGI_FORMAT_R10G10B10A2_TYPELESS, uav, ST_IN);
    ID3D12Resource* ui = tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, uav, ST_IN);
    ID3D12Resource* depth = tex(RW, RH, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, ST_IN);
    ID3D12Resource* mv = tex(RW, RH, DXGI_FORMAT_R16G16_FLOAT, uav, ST_IN);
    ID3D12Resource* output = tex(W, H, DXGI_FORMAT_R10G10B10A2_TYPELESS, uav, ST_OUT);
    ID3D12Resource* outputReal = tex(W, H, DXGI_FORMAT_R10G10B10A2_TYPELESS, uav, ST_OUT);

    // --caller-state: the caller's own compute state around the Evaluate, as a host that binds a root signature with a
    // descriptor table before it and sets the table again after it without binding the signature again
    ID3D12RootSignature* callerRs = nullptr;
    ID3D12DescriptorHeap* callerHeap = nullptr;
    if (callerState)
    {
        D3D12_DESCRIPTOR_RANGE range { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
        D3D12_ROOT_PARAMETER rp {};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp.DescriptorTable = { 1, &range };
        D3D12_ROOT_SIGNATURE_DESC rsd { 1, &rp };
        ID3DBlob *blob = nullptr, *err = nullptr;
        Check(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "serialize");
        Check(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&callerRs)), "root signature");
        D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
        Check(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&callerHeap)), "heap");
    }

    std::atomic<OfgContext*> ready { nullptr };
    std::atomic<bool> failed { false };
    std::thread build(
        [&]
        {
            OfgCreateInfo ci {};
            ci.size = sizeof(ci);
            ci.device = dev;
            ci.width = W;
            ci.height = H;
            ci.format = DXGI_FORMAT_R10G10B10A2_UNORM; // OpenFG_Bridge's RuntimeFormat
            ci.dlssg_dll = dlssg.c_str();
            const std::wstring sd = std::wstring(stage.begin(), stage.end()) + L"\\openfg";
            ci.shader_dir = sd.c_str();
            ci.cache_dir = cache.c_str();
            ci.log = RuntimeLog;
            ci.preset = OFG_PRESET_C;
            ci.ui_recompose = 3;
            ci.estimate_camera = 1;
            OfgContext* ctx = nullptr;
            if (create(&ci, &ctx) != OFG_OK)
            {
                fprintf(stderr, "FAIL: OfgCreate: %s\n", lastError(nullptr));
                failed = true;
                return;
            }
            ready = ctx;
        });
    if (sync)
        build.join();

    int closeFailures = 0, generated = 0, firstReal = -1;
    for (int f = 0; f < frames && !failed; ++f)
    {
        if (f == frames / 2 && build.joinable())
            build.join(); // the runtime ready before the frames run out
        Check(alloc->Reset(), "allocator reset");
        Check(list->Reset(alloc, nullptr), "list reset");
        OfgContext* ctx = ready.load();
        bool made = false;
        if (callerState)
        {
            list->SetDescriptorHeaps(1, &callerHeap);
            list->SetComputeRootSignature(callerRs);
            list->SetComputeRootDescriptorTable(0, callerHeap->GetGPUDescriptorHandleForHeapStart());
        }
        const auto t0 = std::chrono::steady_clock::now();
        double msInputs = 0;
        if (ctx)
        {
            if (firstReal < 0)
                firstReal = f;
            OfgFrameInputs in {};
            in.size = sizeof(in);
            in.depth = { depth, (uint32_t) ST_IN };
            in.motion_vectors = { mv, (uint32_t) ST_IN };
            in.hudless = { hudless, (uint32_t) ST_IN };
            in.ui = { ui, (uint32_t) ST_IN };
            in.render_width = RW;
            in.render_height = RH;
            in.mv_scale[0] = in.mv_scale[1] = 1.0f;
            for (int i = 0; i < 16; ++i)
                in.clip_to_prev_clip[i] = in.prev_clip_to_clip[i] = i % 5 == 0 ? 1.0f : 0.0f;
            const uint32_t slot = uint32_t(f) % OFG_SLOTS;
            const auto ti = std::chrono::steady_clock::now();
            const OfgResult ri = inputs(ctx, list, slot, &in);
            msInputs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ti).count();
            if (ri != OFG_OK)
                fprintf(stderr, "frame %d: inputs: %s\n", f, lastError(ctx));
            const OfgTexture b { bb, (uint32_t) ST_BB }, o { output, (uint32_t) ST_OUT };
            uint32_t interpolated = 0;
            const OfgResult r = indexed(ctx, list, slot, &b, &o, 1, 1, &interpolated);
            if (r != OFG_OK)
                fprintf(stderr, "frame %d: generate: %d %s\n", f, (int) r, lastError(ctx));
            made = r == OFG_OK;
            generated += interpolated;
        }
        if (!made)
            Copy(list, output, ST_OUT, bb, ST_BB);
        Copy(list, outputReal, ST_OUT, bb, ST_BB);
        if (callerState)
            list->SetComputeRootDescriptorTable(0, callerHeap->GetGPUDescriptorHandleForHeapStart());
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const HRESULT hr = list->Close();
        if (FAILED(hr) || (firstReal >= 0 && f <= firstReal + 2))
            printf("frame %d%s: recording %.2f ms (inputs %.2f), Close() hr=%08lx\n", f,
                   f == firstReal ? " (first real)" : "", ms, msInputs, (unsigned long) hr);
        if (FAILED(hr))
        {
            ++closeFailures;
            break; // as Streamline: the list stays open, nothing runs
        }
        execute();
        Check(queue->Signal(fence, ++fv), "signal");
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(fv, ev);
        WaitForSingleObject(ev, 20000);
        CloseHandle(ev);
        Check(dev->GetDeviceRemovedReason(), "device removed");
        Sleep(16);
    }
    if (build.joinable())
        build.join();

    if (!outFile.empty() && closeFailures == 0)
    {
        D3D12_RESOURCE_DESC rd = output->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
        UINT64 total = 0;
        dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC bd { D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
        ID3D12Resource* rb = nullptr;
        Check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)), "readback");
        Check(alloc->Reset(), "allocator reset");
        Check(list->Reset(alloc, nullptr), "list reset");
        D3D12_RESOURCE_BARRIER b {};
        b.Transition = { output, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, ST_OUT, D3D12_RESOURCE_STATE_COPY_SOURCE };
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION from { output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} }, to { rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
        to.PlacedFootprint = fp;
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        Check(list->Close(), "readback close");
        execute();
        Check(queue->Signal(fence, ++fv), "signal");
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(fv, ev);
        WaitForSingleObject(ev, 20000);
        CloseHandle(ev);
        char* m = nullptr;
        rb->Map(0, nullptr, (void**) &m);
        std::ofstream o(outFile, std::ios::binary);
        for (UINT y = 0; y < H; ++y)
            o.write(m + size_t(y) * fp.Footprint.RowPitch, W * 4);
        rb->Unmap(0, nullptr);
        rb->Release();
    }

    if (OfgContext* ctx = ready.load())
        destroy(ctx);
    printf("%s, %s build: %d frames, first real %d, generated %d, Close() failures %d, debug errors %d\n",
           proxy ? "proxy list" : "native list", sync ? "sync" : "async", frames, firstReal, generated, closeFailures,
           debugErrors.load());
    const bool ok = closeFailures == 0 && generated > 0 && debugErrors == 0 && !failed;
    printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
