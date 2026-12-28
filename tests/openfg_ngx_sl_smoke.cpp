// OpenFG behind OptiScaler's NGX FrameGeneration, driven as Streamline's DLSS-FG plugin drives it (Pragmata,
// FGInput=DLSSG / FGOutput=OpenFG): OptiScaler is dxgi.dll beside the test, a swapchain presents every frame, and
// after it the "dlss_g command buffer" is made (so OptiScaler's command list hooks see it as they see Streamline's),
// then every frame: Reset, Evaluate (DLSSG keys, one generated frame), Close() checked, ExecuteCommandLists, Present.
// Textures in Pragmata's formats, sizes and states. The first real evaluation comes when the runtime is built.
//
//   openfg_ngx_sl_smoke.exe [--frames N]
//
// The folder holds OptiScaler.dll renamed dxgi.dll, OptiScaler.ini, OpenFgRuntime.dll, openfg\ and nvngx_dlssg.dll
// (NVIDIA's, never leaves the test machine). OFG_SL_DEBUG=1: D3D12 debug layer, its messages printed. Exit code 0
// when every Close() succeeded, OpenFG generated frames and DLSSG.OutputDisableInterpolation, made with garbage as
// Streamline's after a resize, came back zero (Streamline drops the generated frame otherwise).
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "user32.lib")

static void check(HRESULT hr, const char* w)
{
    if (FAILED(hr))
    {
        char b[160];
        snprintf(b, sizeof b, "%s failed 0x%08lx", w, (unsigned long) hr);
        throw std::runtime_error(b);
    }
}

// No message box may hold the run: user32's MessageBoxA/W print and answer OK
static int WINAPI QuietBoxA(HWND, LPCSTR text, LPCSTR caption, UINT)
{
    printf("message box (%s): %s\n", caption ? caption : "", text ? text : "");
    return IDOK;
}
static int WINAPI QuietBoxW(HWND, LPCWSTR text, LPCWSTR caption, UINT)
{
    printf("message box (%ls): %ls\n", caption ? caption : L"", text ? text : L"");
    return IDOK;
}
static void Redirect(const char* name, void* to)
{
    auto* at = reinterpret_cast<uint8_t*>(GetProcAddress(LoadLibraryW(L"user32.dll"), name));
    uint8_t jump[12] { 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0 }; // mov rax, to; jmp rax
    memcpy(jump + 2, &to, 8);
    DWORD old = 0;
    if (at && VirtualProtect(at, sizeof jump, PAGE_EXECUTE_READWRITE, &old))
    {
        memcpy(at, jump, sizeof jump);
        VirtualProtect(at, sizeof jump, old, &old);
        FlushInstructionCache(GetCurrentProcess(), at, sizeof jump);
    }
}

// An access violation says where: module and offset (OptiScaler's map file names the function)
static LONG WINAPI Where(EXCEPTION_POINTERS* e)
{
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    void* at = e->ExceptionRecord->ExceptionAddress;
    HMODULE m = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR) at, &m))
        GetModuleFileNameA(m, name, MAX_PATH);
    printf("access violation at %s+0x%llx (reading 0x%llx)\n", name, (unsigned long long) ((uint8_t*) at - (uint8_t*) m),
           (unsigned long long) e->ExceptionRecord->ExceptionInformation[1]);
    return EXCEPTION_CONTINUE_SEARCH;
}

static bool LogHas(const char* text)
{
    std::ifstream log("OptiScaler.log", std::ios::binary);
    std::string line;
    while (std::getline(log, line))
        if (line.find(text) != std::string::npos)
            return true;
    return false;
}

// Buffers of the size OptiScaler clears the flag from come with garbage, as they did in Cyberpunk
using PFN_CreateCommitted = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                        const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                        const D3D12_CLEAR_VALUE*, REFIID, void**);
static PFN_CreateCommitted o_CreateCommitted = nullptr;
static int dirtied = 0;
static HRESULT STDMETHODCALLTYPE DirtyCreateCommitted(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* heap,
                                                      D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* desc,
                                                      D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                      REFIID iid, void** out)
{
    const HRESULT hr = o_CreateCommitted(device, heap, flags, desc, state, clear, iid, out);
    void* data = nullptr;

    if (SUCCEEDED(hr) && out && heap->Type == D3D12_HEAP_TYPE_UPLOAD && desc->Width == 256 &&
        SUCCEEDED(static_cast<ID3D12Resource*>(*out)->Map(0, nullptr, &data)))
    {
        memset(data, 0x5a, 256);
        static_cast<ID3D12Resource*>(*out)->Unmap(0, nullptr);
        ++dirtied;
    }

    return hr;
}

int main(int argc, char** argv)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    setvbuf(stdout, nullptr, _IONBF, 0);
    AddVectoredExceptionHandler(1, Where);
    Redirect("MessageBoxA", reinterpret_cast<void*>(&QuietBoxA));
    Redirect("MessageBoxW", reinterpret_cast<void*>(&QuietBoxW));
    int frames = 600;
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--frames") && i + 1 < argc)
            frames = atoi(argv[++i]);

    std::atomic<int> debugErrors { 0 };
    try
    {
        const char* dbgEnv = getenv("OFG_SL_DEBUG");
        if (dbgEnv && atoi(dbgEnv) > 0)
        {
            ID3D12Debug* d = nullptr;
            check(D3D12GetDebugInterface(IID_PPV_ARGS(&d)), "D3D12GetDebugInterface");
            d->EnableDebugLayer();
            d->Release();
        }
        IDXGIFactory6* f = nullptr;
        check(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        HMODULE opti = GetModuleHandleW(L"dxgi.dll");
        if (!opti || !GetProcAddress(opti, "NVSDK_NGX_D3D12_Init"))
            throw std::runtime_error("dxgi.dll beside the test is not OptiScaler");
        auto init = (NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Init");
        auto allocParams = (decltype(&NVSDK_NGX_D3D12_AllocateParameters)) GetProcAddress(opti, "NVSDK_NGX_D3D12_AllocateParameters");
        auto create = (decltype(&NVSDK_NGX_D3D12_CreateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_CreateFeature");
        auto evaluate = (decltype(&NVSDK_NGX_D3D12_EvaluateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_EvaluateFeature");
        auto release = (decltype(&NVSDK_NGX_D3D12_ReleaseFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_ReleaseFeature");
        auto shutdown = (decltype(&NVSDK_NGX_D3D12_Shutdown1)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Shutdown1");
        if (!init || !allocParams || !create || !evaluate || !release || !shutdown)
            throw std::runtime_error("OptiScaler.dll lacks the NGX D3D12 exports");

        IDXGIAdapter1* ad = nullptr;
        for (UINT i = 0; f->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad)) == S_OK; ++i)
        {
            DXGI_ADAPTER_DESC1 d;
            ad->GetDesc1(&d);
            if (d.VendorId == 0x1002)
                break;
            ad->Release(), ad = nullptr;
        }
        if (!ad)
            throw std::runtime_error("no AMD adapter");
        ID3D12Device* dev = nullptr;
        check(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
        ID3D12InfoQueue1* iq = nullptr;
        DWORD cookie = 0;
        if (dbgEnv && atoi(dbgEnv) > 0 && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&iq))))
        {
            auto cb = [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY sev, D3D12_MESSAGE_ID id, LPCSTR text, void* ctx)
            {
                if (sev > D3D12_MESSAGE_SEVERITY_WARNING)
                    return;
                printf("d3d12 sev %d id %d: %s\n", (int) sev, (int) id, text);
                if (sev <= D3D12_MESSAGE_SEVERITY_ERROR &&
                    id != D3D12_MESSAGE_ID_COMMAND_LIST_DISPATCH_ROOT_SIGNATURE_MISMATCH)
                    ++*static_cast<std::atomic<int>*>(ctx);
            };
            check(iq->RegisterMessageCallback(cb, D3D12_MESSAGE_CALLBACK_FLAG_NONE, &debugErrors, &cookie), "callback");
        }
        D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
        ID3D12CommandQueue* q = nullptr;
        check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)), "queue");
        WNDCLASSW wc {};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"openfg_ngx_sl_smoke";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"openfg_ngx_sl_smoke", WS_OVERLAPPEDWINDOW, 0, 0, 640, 360,
                                    nullptr, nullptr, wc.hInstance, nullptr);
        DXGI_SWAP_CHAIN_DESC1 sd {};
        sd.Width = 640, sd.Height = 360, sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.SampleDesc = { 1, 0 };
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = 2, sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        IDXGISwapChain1* sc = nullptr;
        check(f->CreateSwapChainForHwnd(q, hwnd, &sd, nullptr, nullptr, &sc), "CreateSwapChainForHwnd");
        auto present = [&]
        {
            sc->Present(0, 0);
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
                DispatchMessageW(&msg);
        };
        printf("step: swapchain presented\n");
        for (int i = 0; i < 3; ++i)
            present();

        // Streamline's DLSS-FG list, made after the swapchain as the plugin makes it
        // Streamline's command list context: a closed list from CreateCommandList1, one allocator per frame in flight
        ID3D12CommandAllocator* cas[3] {};
        for (auto& a : cas)
            check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)), "alloc");
        ID3D12CommandAllocator* ca = cas[0];
        ID3D12Device4* dev4 = nullptr;
        check(dev->QueryInterface(IID_PPV_ARGS(&dev4)), "ID3D12Device4");
        ID3D12GraphicsCommandList* cl = nullptr;
        check(dev4->CreateCommandList1(0, D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(&cl)), "list");
        check(cl->Reset(ca, nullptr), "first reset");
        {
            // OptiScaler's CommandListProxy answers its ILogicalCommandList
            static const GUID logicalIid = { 0xb3c0e9a1, 0x4d2f, 0x4c77, { 0x9a, 0x18, 0x6f, 0x2d, 0x8e, 0x1b, 0x4c, 0x01 } };
            IUnknown* logical = nullptr;
            const bool proxied = SUCCEEDED(cl->QueryInterface(logicalIid, (void**) &logical));
            if (logical)
                logical->Release();
            printf("step: the list is %s\n", proxied ? "OptiScaler's CommandListProxy" : "a native list");
        }
        ID3D12Fence* fence = nullptr;
        check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        printf("step: SL list made\n");
        uint64_t fv = 0;
        auto run = [&]
        {
            ID3D12CommandList* l = cl;
            q->ExecuteCommandLists(1, &l);
            check(q->Signal(fence, ++fv), "signal");
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(fv, ev);
            if (WaitForSingleObject(ev, 30000) != WAIT_OBJECT_0)
                throw std::runtime_error("GPU wait timed out");
            CloseHandle(ev);
            check(dev->GetDeviceRemovedReason(), "device removed");
        };

        // Pragmata: backbuffer / HUD-less / outputs 2560x1440 R10G10B10A2_UNORM, UI RGBA8 sRGB, depth 1506x848
        // R32G8X24_TYPELESS, MVs R16G16_FLOAT; inputs in COPY_DEST, the backbuffer NON_PIXEL_SHADER_RESOURCE, outputs UAV
        const UINT W = 2560, H = 1440, RW = 1506, RH = 848;
        auto tex = [&](UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st)
        {
            D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, fmt, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN, fl };
            ID3D12Resource* r = nullptr;
            check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "texture");
            return r;
        };
        const auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const auto stIn = D3D12_RESOURCE_STATE_COPY_DEST, stBb = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   stOut = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ID3D12Resource* bb = tex(W, H, DXGI_FORMAT_R10G10B10A2_UNORM, uav, stBb);
        ID3D12Resource* hudless = tex(W, H, DXGI_FORMAT_R10G10B10A2_UNORM, uav, stIn);
        ID3D12Resource* ui = tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, uav, stIn);
        ID3D12Resource* depth = tex(RW, RH, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, stIn);
        ID3D12Resource* mv = tex(RW, RH, DXGI_FORMAT_R16G16_FLOAT, uav, stIn);
        ID3D12Resource* output = tex(W, H, DXGI_FORMAT_R10G10B10A2_UNORM, uav, stOut);
        ID3D12Resource* outputReal = tex(W, H, DXGI_FORMAT_R10G10B10A2_UNORM, uav, stOut);

        auto buffer = [&](D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st)
        {
            D3D12_HEAP_PROPERTIES hp { heap };
            D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_BUFFER, 0, 16, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, fl };
            ID3D12Resource* r = nullptr;
            check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "buffer");
            return r;
        };
        ID3D12Resource* disable = buffer(D3D12_HEAP_TYPE_DEFAULT, uav, D3D12_RESOURCE_STATE_COMMON);
        ID3D12Resource* garbage = buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        ID3D12Resource* readback = buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        void* mapped = nullptr;
        check(garbage->Map(0, nullptr, &mapped), "map");
        memset(mapped, 0x5a, 16);
        garbage->Unmap(0, nullptr);
        auto turn = [&](D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
        {
            D3D12_RESOURCE_BARRIER b {};
            b.Transition = { disable, 0, from, to };
            cl->ResourceBarrier(1, &b);
        };

        void** slot = &(*reinterpret_cast<void***>(dev))[27];
        DWORD protection = 0;
        VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection);
        o_CreateCommitted = reinterpret_cast<PFN_CreateCommitted>(*slot);
        *slot = reinterpret_cast<void*>(DirtyCreateCommitted);
        VirtualProtect(slot, sizeof(*slot), protection, &protection);

        printf("step: textures made\n");
        check(init(0x5e5e, L".", dev, NVSDK_NGX_Version_API) == NVSDK_NGX_Result_Success ? S_OK : E_FAIL, "NVSDK_NGX_D3D12_Init");
        NVSDK_NGX_Parameter* p = nullptr;
        check(allocParams(&p) == NVSDK_NGX_Result_Success ? S_OK : E_FAIL, "AllocateParameters");
        p->Set(NVSDK_NGX_Parameter_Width, W);
        p->Set(NVSDK_NGX_Parameter_Height, H);
        p->Set("DLSSG.BackbufferFormat", (unsigned) DXGI_FORMAT_R10G10B10A2_UNORM);
        NVSDK_NGX_Handle* handle = nullptr;
        const NVSDK_NGX_Result cr = create(cl, NVSDK_NGX_Feature_FrameGeneration, p, &handle);
        check(cl->Close(), "close after create");
        run();
        if (NVSDK_NGX_FAILED(cr) || !handle)
            throw std::runtime_error("CreateFeature FrameGeneration failed");

        printf("step: FG feature created\n");
        static float clip[32] { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
        int closeFailures = 0, after = -1, fi = 0, dropped = 0;
        bool ready = false;
        for (; fi < frames; ++fi)
        {
            ca = cas[fi % 3]; // the GPU is idle here: every frame waits for its fence
            check(ca->Reset(), "alloc reset");
            check(cl->Reset(ca, nullptr), "list reset");
            p->Set("DLSSG.Backbuffer", bb);
            p->Set("DLSSG.HUDLess", hudless);
            p->Set("DLSSG.UI", ui);
            p->Set("DLSSG.Depth", depth);
            p->Set("DLSSG.MVecs", mv);
            p->Set("DLSSG.OutputInterpolated", output);
            p->Set("DLSSG.OutputReal", outputReal);
            p->Set("DLSSG.OutputDisableInterpolation", disable);
            cl->CopyBufferRegion(disable, 0, garbage, 0, 16);
            turn(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            p->Set("DLSSG.DepthSubrectWidth", RW);
            p->Set("DLSSG.DepthSubrectHeight", RH);
            p->Set("DLSSG.MvecScaleX", float(RW));
            p->Set("DLSSG.MvecScaleY", float(RH));
            p->Set("DLSSG.ClipToPrevClip", static_cast<void*>(clip));
            p->Set("DLSSG.PrevClipToClip", static_cast<void*>(clip + 16));
            p->Set("DLSSG.DepthInverted", 1u);
            p->Set("DLSSG.Reset", 0u);
            p->Set("DLSSG.MultiFrameIndex", 1u);
            p->Set("DLSSG.MultiFrameCount", 1u);
            const auto t0 = GetTickCount64();
            const NVSDK_NGX_Result er = evaluate(cl, handle, p, nullptr);
            const auto ms = GetTickCount64() - t0;
            turn(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            cl->CopyBufferRegion(readback, 0, disable, 0, 16);
            const HRESULT hr = cl->Close();
            if (FAILED(hr) || NVSDK_NGX_FAILED(er) || ms > 30)
                printf("frame %d: Evaluate 0x%08x in %llu ms, Close() hr=0x%08lx\n", fi, (unsigned) er, ms, (unsigned long) hr);
            if (FAILED(hr))
            {
                ++closeFailures; // as Streamline: the list stays open
                break;
            }
            run();
            check(readback->Map(0, nullptr, &mapped), "map");
            const auto* flag = static_cast<const uint32_t*>(mapped);
            dropped += (flag[0] | flag[1] | flag[2] | flag[3]) ? 1 : 0;
            readback->Unmap(0, nullptr);
            present();
            Sleep(15); // a game's frame pace: the runtime builds on its thread meanwhile
            if (!ready && fi % 10 == 0 && LogHas("OpenFG: running"))
            {
                ready = true;
                after = fi + 30; // 30 frames more with OpenFG running
                printf("frame %d: OpenFG running\n", fi);
            }
            if (ready && fi >= after)
                break;
        }
        // OFG_SL_CLOSE_TWICE=1: the list closed once more (D3D12 refuses it), for OptiScaler's failed Close() log
        if (getenv("OFG_SL_CLOSE_TWICE"))
        {
            const HRESULT hr = cl->Close();
            Sleep(100);
            printf("second Close() hr=0x%08lx, logged by OptiScaler %d\n", (unsigned long) hr, LogHas("Close failed on list") ? 1 : 0);
        }
        release(handle);
        shutdown(dev);
        sc->Release();
        DestroyWindow(hwnd);
        const bool generating = LogHas("OpenFG: generating") || LogHas("OpenFG eval #");
        printf("%d buffers handed over with garbage\n", dirtied);
        printf("%d frames, OpenFG running %d, Close() failures %d, debug errors %d, generated frames Streamline would drop %d\n",
               fi, ready ? 1 : 0, closeFailures, debugErrors.load(), dropped);
        const bool ok = closeFailures == 0 && dropped == 0 && ready && generating && debugErrors == 0;
        printf("%s\n", ok ? "PASS" : "FAIL");
        fflush(stdout);
        TerminateProcess(GetCurrentProcess(), ok ? 0 : 1); // OptiScaler's threads and hooks: no orderly unload
        return ok ? 0 : 1;
    }
    catch (const std::exception& e)
    {
        printf("FAIL: %s\n", e.what());
        fflush(stdout);
        TerminateProcess(GetCurrentProcess(), 1);
        return 1;
    }
}
