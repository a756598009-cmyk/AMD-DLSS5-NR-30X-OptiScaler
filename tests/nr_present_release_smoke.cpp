// NR without upscaling hands its mochizuki network over to the upscaler path and builds it again after: OptiScaler is
// dxgi.dll beside the test, NrBackend=mochizuki, PresentWithoutUpscaler=true and an upscaler OptiScaler has built in
// (Dx12Upscaler=fsr22). Three phases of presents on the AMD adapter, with the process's VRAM (QueryVideoMemoryInfo,
// local segment) printed through each:
//   present   no upscaler: the Present path builds its network at the swapchain's size;
//   upscaler  a SuperSampling feature evaluated every frame: the Present path's network is freed and the upscaler
//             path builds its own at the render size;
//   after     the feature released: the Present path builds again.
// What each path did is in OptiScaler.log and mochizuki_nr.log; the test drives the frames, samples the VRAM and fails
// when a phase that should build a network did not (a cold pipeline cache takes about half a minute: raise --seconds).
//
//   nr_present_release_smoke.exe [--size W H] [--render W H] [--seconds S] [--cycles N] [--created] [--r11]
//
// --created adds a phase after each CreateFeature with presents and no evaluate (an upscaler made at a menu);
// --r11 hands an R11G11B10 colour instead of RGBA16F.
// --cycles runs the upscaler and after phases N times (a game that makes and frees its upscaler on every menu).
//
// MZ_TEST_VRAM_BUDGET_MB in the environment gives mochizuki's VRAM check a smaller budget.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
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

static int ngxFailures = 0, notBuilt = 0;

// Networks mochizuki_nr.log says were built since the last call.
static int Built()
{
    static size_t from = 0;
    std::ifstream file("mochizuki_nr.log", std::ios::binary);
    const std::string log { std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
    int n = 0;
    for (; (from = log.find("network ready at", from)) != std::string::npos; ++from)
        ++n;
    from = log.size();
    return n;
}
static void ngx(NVSDK_NGX_Result r, const char* w)
{
    if (NVSDK_NGX_FAILED(r))
    {
        printf("%s failed 0x%08x\n", w, (unsigned) r);
        ++ngxFailures;
    }
}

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

int main(int argc, char** argv)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    Redirect("MessageBoxA", reinterpret_cast<void*>(&QuietBoxA));
    Redirect("MessageBoxW", reinterpret_cast<void*>(&QuietBoxW));
    uint32_t sw = 1920, sh = 1080, rw = 1920, rh = 1080;
    double seconds = 12;
    int cycles = 1;
    bool created = false, r11 = false;
    for (int i = 1; i < argc; ++i)
    {
        if (!strcmp(argv[i], "--size") && i + 2 < argc)
            sw = atoi(argv[i + 1]), sh = atoi(argv[i + 2]), i += 2;
        else if (!strcmp(argv[i], "--render") && i + 2 < argc)
            rw = atoi(argv[i + 1]), rh = atoi(argv[i + 2]), i += 2;
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
            seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--cycles") && i + 1 < argc)
            cycles = std::max(1, atoi(argv[++i]));
        else if (!strcmp(argv[i], "--created"))
            created = true;
        else if (!strcmp(argv[i], "--r11"))
            r11 = true;
    }
    try
    {
        IDXGIFactory6* f = nullptr;
        check(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        HMODULE opti = GetModuleHandleW(L"dxgi.dll");
        if (!opti || !GetProcAddress(opti, "NVSDK_NGX_D3D12_Init"))
            throw std::runtime_error("dxgi.dll beside the test is not OptiScaler");
        auto init = (NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version))
            GetProcAddress(opti, "NVSDK_NGX_D3D12_Init");
        auto alloc = (decltype(&NVSDK_NGX_D3D12_AllocateParameters)) GetProcAddress(opti, "NVSDK_NGX_D3D12_AllocateParameters");
        auto create = (decltype(&NVSDK_NGX_D3D12_CreateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_CreateFeature");
        auto evaluate = (decltype(&NVSDK_NGX_D3D12_EvaluateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_EvaluateFeature");
        auto release = (decltype(&NVSDK_NGX_D3D12_ReleaseFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_ReleaseFeature");
        auto shutdown = (decltype(&NVSDK_NGX_D3D12_Shutdown1)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Shutdown1");
        if (!init || !alloc || !create || !evaluate || !release || !shutdown)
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
        IDXGIAdapter3* ad3 = nullptr;
        check(ad->QueryInterface(IID_PPV_ARGS(&ad3)), "IDXGIAdapter3");
        auto vram = [&](const char* when)
        {
            DXGI_QUERY_VIDEO_MEMORY_INFO m {};
            ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &m);
            printf("vram %-24s usage %6llu MB, budget %6llu MB\n", when, m.CurrentUsage >> 20, m.Budget >> 20);
            fflush(stdout);
        };
        ID3D12Device* dev = nullptr;
        check(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
        ID3D12CommandQueue* q = nullptr;
        check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)), "queue");
        WNDCLASSW wc {};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"nr_present_release_smoke";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"nr_present_release_smoke", WS_OVERLAPPEDWINDOW, 0, 0, 640,
                                    360, nullptr, nullptr, wc.hInstance, nullptr);
        DXGI_SWAP_CHAIN_DESC1 sd {};
        sd.Width = sw, sd.Height = sh, sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.SampleDesc = { 1, 0 };
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = 2, sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        IDXGISwapChain1* sc = nullptr;
        check(f->CreateSwapChainForHwnd(q, hwnd, &sd, nullptr, nullptr, &sc), "CreateSwapChainForHwnd");
        int presents = 0;
        auto present = [&]
        {
            sc->Present(0, 0);
            ++presents;
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
                DispatchMessageW(&msg);
        };
        ID3D12CommandAllocator* ca = nullptr;
        check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca)), "alloc");
        ID3D12GraphicsCommandList* cl = nullptr;
        check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl)), "list");
        ID3D12Fence* fence = nullptr;
        check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        uint64_t fv = 0;
        auto submit = [&]
        {
            check(cl->Close(), "close");
            ID3D12CommandList* l = cl;
            q->ExecuteCommandLists(1, &l);
            check(q->Signal(fence, ++fv), "signal");
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(fv, ev);
            if (WaitForSingleObject(ev, 30000) != WAIT_OBJECT_0)
                throw std::runtime_error("GPU wait timed out");
            CloseHandle(ev);
            check(dev->GetDeviceRemovedReason(), "device removed");
            check(ca->Reset(), "alloc reset");
            check(cl->Reset(ca, nullptr), "list reset");
        };
        const auto SRV = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        auto tex = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D12_RESOURCE_STATES st)
        {
            D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, fmt, { 1, 0 },
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
            ID3D12Resource* r = nullptr;
            check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "texture");
            return r;
        };
        // The inputs stay as made (cleared): this checks who holds the network, not the picture.
        ID3D12Resource* colour = tex(rw, rh, r11 ? DXGI_FORMAT_R11G11B10_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT, SRV);
        ID3D12Resource* depth = tex(rw, rh, DXGI_FORMAT_R32_FLOAT, SRV);
        ID3D12Resource* motion = tex(rw, rh, DXGI_FORMAT_R16G16_FLOAT, SRV);
        ID3D12Resource* exposure = tex(1, 1, DXGI_FORMAT_R32_FLOAT, SRV);
        ID3D12Resource* output = tex(sw, sh, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        using clock = std::chrono::steady_clock;
        auto run = [&](const char* phase, auto&& frame)
        {
            printf("phase %s\n", phase);
            vram((std::string(phase) + " start").c_str());
            const auto start = clock::now();
            double nextSample = 2;
            int frames = 0;
            for (;;)
            {
                const double t = std::chrono::duration<double>(clock::now() - start).count();
                if (t >= seconds)
                    break;
                if (t >= nextSample)
                {
                    vram((std::string(phase) + " +" + std::to_string(int(nextSample)) + " s").c_str());
                    nextSample += 2;
                }
                frame(frames++);
                present();
                Sleep(4);
            }
            vram((std::string(phase) + " end").c_str());
            printf("phase %s frames=%d\n", phase, frames);
            if (!strcmp(phase, "created"))
                return;
            const int built = Built();
            printf("%s: %d networks built by the end of phase %s\n", built ? "PASS" : "FAIL", built, phase);
            notBuilt += !built;
        };

        vram("before OptiScaler work");
        Built(); // skips the runs before this one, the runtime appends
        run("present", [](int) {});
        ngx(init(0x5e5e, L".", dev, NVSDK_NGX_Version_API), "NVSDK_NGX_D3D12_Init");
        NVSDK_NGX_Parameter* p = nullptr;
        ngx(alloc(&p), "AllocateParameters");
        p->Set(NVSDK_NGX_Parameter_Width, rw);
        p->Set(NVSDK_NGX_Parameter_Height, rh);
        p->Set(NVSDK_NGX_Parameter_OutWidth, sw);
        p->Set(NVSDK_NGX_Parameter_OutHeight, sh);
        p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) NVSDK_NGX_PerfQuality_Value_MaxQuality);
        p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
               (int) (NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes));
        for (int cycle = 0; cycle < cycles; ++cycle)
        {
            NVSDK_NGX_Handle* handle = nullptr;
            ngx(create(cl, NVSDK_NGX_Feature_SuperSampling, p, &handle), "CreateFeature");
            submit();
            if (!handle)
                throw std::runtime_error("CreateFeature gave no handle");
            printf("feature created, handle %u\n", handle->Id);
            if (created)
                run("created", [](int) {});
            run("upscaler",
                [&](int fi)
                {
                    p->Set(NVSDK_NGX_Parameter_Color, colour);
                    p->Set(NVSDK_NGX_Parameter_Depth, depth);
                    p->Set(NVSDK_NGX_Parameter_MotionVectors, motion);
                    p->Set(NVSDK_NGX_Parameter_ExposureTexture, exposure);
                    p->Set(NVSDK_NGX_Parameter_Output, output);
                    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, (fi % 8) / 8.0f - 0.4375f);
                    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, ((fi * 3) % 8) / 8.0f - 0.4375f);
                    p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
                    p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
                    p->Set(NVSDK_NGX_Parameter_Reset, fi == 0 ? 1 : 0);
                    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, rw);
                    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, rh);
                    p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
                    p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
                    p->Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
                    ngx(evaluate(cl, handle, p, nullptr), "EvaluateFeature");
                    submit();
                });
            ngx(release(handle), "ReleaseFeature");
            printf("feature released\n");
            run("after", [](int) {});
        }
        shutdown(dev);
        sc->Release();
        DestroyWindow(hwnd);
        printf("presents: %d, NGX failures: %d\n", presents, ngxFailures);
        printf("%s\n", ngxFailures || notBuilt ? "FAIL" : "DONE");
        return ngxFailures || notBuilt ? 1 : 0;
    }
    catch (const std::exception& e)
    {
        fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
