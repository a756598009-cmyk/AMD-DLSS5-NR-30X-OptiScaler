// danielblnc's NeuralHub host (0.8.0, 0.9.0) serving DLSS-SR, DLSS-RR and DLSS-FG through OptiScaler's NGX entry
// points, as a game asks for them: OptiScaler is dxgi.dll beside the test, the D3D12 device is made on the AMD
// adapter, a hidden window's swapchain presents every frame (the host's present stage runs on those presents, as in a
// game), the feature is created and evaluated on a synthetic moving scene, and the host's own log
// (dlssnr_amd_host\dlssnr_on_amd.log) must show it served the feature.
//
//   neuralhub_ngx_smoke.exe <sr|rr|fg> [--frames N] [--render W H] [--out W H] [--mfg N] [--preset L] [--perf Q]
//
// sr: SuperSampling (colour, depth, motion vectors, exposure). rr: RayReconstruction with the G-buffer guides. fg:
// FrameGeneration with the DLSSG keys Streamline sends, N generated frames per real one (--mfg, 1 by default).
// --preset sets the DLSS preset hint (a letter, J to M) for every quality mode, --perf the NGX quality value.
// The folder holds OptiScaler.dll renamed dxgi.dll, OptiScaler.ini (an AMD NR runtime other than danielblnc, Dx12Upscaler=dlss),
// dlssnr_amd_pass1.dll (the host) and NVIDIA's nvngx_dlss.dll, nvngx_dlssd.dll and nvngx_dlssg.dll, which never
// leave the test machine. Prints the GPU time of each evaluate (timestamps) and submit-to-fence time, the medians of
// the second half; exit code 0 when every call succeeded, the output is not empty and the host log shows the feature.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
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

static int ngxFailures = 0;
static void ngx(NVSDK_NGX_Result r, const char* w)
{
    if (NVSDK_NGX_FAILED(r))
    {
        printf("%s failed 0x%08x\n", w, (unsigned) r);
        ++ngxFailures;
    }
}

static uint16_t f2h(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    const uint32_t s = (u >> 16) & 0x8000u, a = u & 0x7fffffffu;
    if (a >= 0x477ff000u)
        return uint16_t(s | 0x7c00u);
    if (a < 0x38800000u)
        return uint16_t(s | uint32_t(std::nearbyint(std::fabs(f) * 16777216.0f)));
    uint32_t r = a - 0x38000000u;
    const uint32_t lo = r & 0x1fffu;
    r >>= 13;
    if (lo > 0x1000u || (lo == 0x1000u && (r & 1)))
        ++r;
    return uint16_t(s | r);
}

// No message box from anything in this process may stop the run (the user sees it): user32's MessageBoxA/W jump to
// these, which print the text and answer OK.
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

static double median(std::vector<double> v)
{
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

int main(int argc, char** argv)
{
    if (argc < 2 || (strcmp(argv[1], "sr") && strcmp(argv[1], "rr") && strcmp(argv[1], "fg")))
    {
        fprintf(stderr, "usage: neuralhub_ngx_smoke <sr|rr|fg> [--frames N] [--render W H] [--out W H] [--mfg N] "
                        "[--preset L] [--perf Q]\n");
        return 2;
    }
    // A DLL that fails to load is a log line, never a dialog that holds the run.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    Redirect("MessageBoxA", reinterpret_cast<void*>(&QuietBoxA));
    Redirect("MessageBoxW", reinterpret_cast<void*>(&QuietBoxW));
    const std::string mode = argv[1];
    int frames = 60, mfg = 1, perf = (int) NVSDK_NGX_PerfQuality_Value_MaxQuality;
    uint32_t rw = 960, rh = 540, ow = 1920, oh = 1080;
    char preset = 0;
    for (int i = 2; i < argc; ++i)
    {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc)
            frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--render") && i + 2 < argc)
            rw = atoi(argv[i + 1]), rh = atoi(argv[i + 2]), i += 2;
        else if (!strcmp(argv[i], "--out") && i + 2 < argc)
            ow = atoi(argv[i + 1]), oh = atoi(argv[i + 2]), i += 2;
        else if (!strcmp(argv[i], "--mfg") && i + 1 < argc)
            mfg = std::clamp(atoi(argv[++i]), 1, 5);
        else if (!strcmp(argv[i], "--preset") && i + 1 < argc)
            preset = argv[++i][0];
        else if (!strcmp(argv[i], "--perf") && i + 1 < argc)
            perf = atoi(argv[++i]);
    }
    if (mode == "fg")
        rw = ow, rh = oh;
    // The host appends to its log: only what this run adds counts.
    std::streamoff logStart = 0;
    {
        std::ifstream before("dlssnr_amd_host\\dlssnr_on_amd.log", std::ios::binary | std::ios::ate);
        if (before)
            logStart = before.tellg();
    }

    try
    {
        IDXGIFactory6* f = nullptr;
        check(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        HMODULE opti = GetModuleHandleW(L"dxgi.dll");
        if (!opti || !GetProcAddress(opti, "NVSDK_NGX_D3D12_Init"))
            throw std::runtime_error("dxgi.dll beside the test is not OptiScaler");
        auto init = (NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Init");
        auto alloc = (decltype(&NVSDK_NGX_D3D12_AllocateParameters)) GetProcAddress(opti, "NVSDK_NGX_D3D12_AllocateParameters");
        auto caps = (decltype(&NVSDK_NGX_D3D12_GetCapabilityParameters)) GetProcAddress(opti, "NVSDK_NGX_D3D12_GetCapabilityParameters");
        auto create = (decltype(&NVSDK_NGX_D3D12_CreateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_CreateFeature");
        auto evaluate = (decltype(&NVSDK_NGX_D3D12_EvaluateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_EvaluateFeature");
        auto release = (decltype(&NVSDK_NGX_D3D12_ReleaseFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_ReleaseFeature");
        auto shutdown = (decltype(&NVSDK_NGX_D3D12_Shutdown1)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Shutdown1");
        if (!init || !alloc || !caps || !create || !evaluate || !release || !shutdown)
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
        D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
        ID3D12CommandQueue* q = nullptr;
        check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)), "queue");
        WNDCLASSW wc {};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"neuralhub_ngx_smoke";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"neuralhub_ngx_smoke", WS_OVERLAPPEDWINDOW, 0, 0, 640, 360,
                                    nullptr, nullptr, wc.hInstance, nullptr);
        DXGI_SWAP_CHAIN_DESC1 sd {};
        sd.Width = 640, sd.Height = 360, sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.SampleDesc = { 1, 0 };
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
        D3D12_QUERY_HEAP_DESC qhd { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0 };
        ID3D12QueryHeap* qh = nullptr;
        check(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qh)), "query heap");
        UINT64 tsFreq = 1;
        q->GetTimestampFrequency(&tsFreq);
        uint64_t fv = 0;
        double lastSubmitMs = 0;
        auto submit = [&]
        {
            check(cl->Close(), "close");
            ID3D12CommandList* l = cl;
            const auto t0 = std::chrono::steady_clock::now();
            q->ExecuteCommandLists(1, &l);
            check(q->Signal(fence, ++fv), "signal");
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(fv, ev);
            if (WaitForSingleObject(ev, 30000) != WAIT_OBJECT_0)
                throw std::runtime_error("GPU wait timed out");
            CloseHandle(ev);
            lastSubmitMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            check(dev->GetDeviceRemovedReason(), "device removed");
            check(ca->Reset(), "alloc reset");
            check(cl->Reset(ca, nullptr), "list reset");
        };
        auto tex = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D12_RESOURCE_STATES st)
        {
            D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, fmt, { 1, 0 },
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
            ID3D12Resource* r = nullptr;
            check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "texture");
            return r;
        };
        auto buf = [&](uint64_t size, D3D12_HEAP_TYPE t, D3D12_RESOURCE_STATES st)
        {
            D3D12_HEAP_PROPERTIES hp { t };
            D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
            ID3D12Resource* r = nullptr;
            check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "buffer");
            return r;
        };
        auto barrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
        {
            D3D12_RESOURCE_BARRIER x {};
            x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            x.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
            cl->ResourceBarrier(1, &x);
        };

        // One upload buffer per guide, refilled each frame: a pattern that moves two pixels a frame to the right.
        struct Guide
        {
            const char* key;
            uint32_t w, h, bpp;
            DXGI_FORMAT format;
            int kind; // 0 colour, 1 depth, 2 motion, 3 exposure, 4 normals, 5 roughness, 6 albedo, 7 ldr colour
            ID3D12Resource* t = nullptr;
            ID3D12Resource* up = nullptr;
        };
        const auto SRV = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        std::vector<Guide> guides;
        if (mode == "fg")
            guides = { { "DLSSG.Backbuffer", ow, oh, 4, DXGI_FORMAT_R8G8B8A8_UNORM, 7 },
                       { "DLSSG.HUDLess", ow, oh, 4, DXGI_FORMAT_R8G8B8A8_UNORM, 7 },
                       { "DLSSG.Depth", rw, rh, 4, DXGI_FORMAT_R32_FLOAT, 1 },
                       { "DLSSG.MVecs", rw, rh, 4, DXGI_FORMAT_R16G16_FLOAT, 2 } };
        else
        {
            guides = { { NVSDK_NGX_Parameter_Color, rw, rh, 8, DXGI_FORMAT_R16G16B16A16_FLOAT, 0 },
                       { NVSDK_NGX_Parameter_Depth, rw, rh, 4, DXGI_FORMAT_R32_FLOAT, 1 },
                       { NVSDK_NGX_Parameter_MotionVectors, rw, rh, 4, DXGI_FORMAT_R16G16_FLOAT, 2 },
                       { NVSDK_NGX_Parameter_ExposureTexture, 1, 1, 4, DXGI_FORMAT_R32_FLOAT, 3 } };
            if (mode == "rr")
                guides.insert(guides.end(), { { NVSDK_NGX_Parameter_GBuffer_Normals, rw, rh, 8, DXGI_FORMAT_R16G16B16A16_FLOAT, 4 },
                                              { NVSDK_NGX_Parameter_GBuffer_Roughness, rw, rh, 2, DXGI_FORMAT_R16_FLOAT, 5 },
                                              { NVSDK_NGX_Parameter_DiffuseAlbedo, rw, rh, 4, DXGI_FORMAT_R8G8B8A8_UNORM, 6 },
                                              { NVSDK_NGX_Parameter_SpecularAlbedo, rw, rh, 4, DXGI_FORMAT_R8G8B8A8_UNORM, 6 } });
        }
        for (auto& g : guides)
        {
            g.t = tex(g.w, g.h, g.format, SRV);
            g.up = buf(uint64_t((g.w * g.bpp + 255) & ~255u) * g.h, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        }
        auto fill = [&](Guide& g, int frame)
        {
            const uint32_t pitch = (g.w * g.bpp + 255) & ~255u;
            uint8_t* m = nullptr;
            check(g.up->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map");
            const float shift = 2.0f * frame * float(g.w) / float(ow);
            for (uint32_t y = 0; y < g.h; ++y)
            {
                uint8_t* row = m + uint64_t(y) * pitch;
                for (uint32_t x = 0; x < g.w; ++x)
                {
                    const float u = (x - shift) * float(ow) / float(g.w), v = y * float(oh) / float(g.h);
                    const float c = 0.5f + 0.35f * std::sin(u * 0.11f) * std::cos(v * 0.07f) +
                                    0.15f * (((int(u) >> 4) ^ (int(v) >> 4)) & 1);
                    switch (g.kind)
                    {
                    case 0:
                    {
                        const uint16_t px[4] { f2h(c), f2h(c * 0.8f), f2h(1.0f - c * 0.5f), f2h(1.0f) };
                        memcpy(row + x * 8, px, 8);
                        break;
                    }
                    case 1:
                    {
                        const float d = 0.5f;
                        memcpy(row + x * 4, &d, 4);
                        break;
                    }
                    case 2:
                    {
                        const uint16_t mv[2] { f2h(-2.0f * float(g.w) / float(ow)), f2h(0.0f) };
                        memcpy(row + x * 4, mv, 4);
                        break;
                    }
                    case 3:
                    {
                        const float e = 1.0f;
                        memcpy(row, &e, 4);
                        break;
                    }
                    case 4:
                    {
                        const uint16_t n[4] { f2h(0.0f), f2h(0.0f), f2h(1.0f), f2h(0.0f) };
                        memcpy(row + x * 8, n, 8);
                        break;
                    }
                    case 5:
                    {
                        const uint16_t r = f2h(0.5f);
                        memcpy(row + x * 2, &r, 2);
                        break;
                    }
                    case 6:
                    {
                        const uint8_t a[4] { 128, 128, 128, 255 };
                        memcpy(row + x * 4, a, 4);
                        break;
                    }
                    default:
                    {
                        const uint8_t a[4] { uint8_t(std::clamp(c, 0.f, 1.f) * 255), uint8_t(std::clamp(c * 0.8f, 0.f, 1.f) * 255),
                                             uint8_t(std::clamp(1 - c * 0.5f, 0.f, 1.f) * 255), 255 };
                        memcpy(row + x * 4, a, 4);
                    }
                    }
                }
            }
            g.up->Unmap(0, nullptr);
            barrier(g.t, SRV, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_RESOURCE_DESC rd = g.t->GetDesc();
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp {};
            dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
            D3D12_TEXTURE_COPY_LOCATION from { g.up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
            from.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION to { g.t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier(g.t, D3D12_RESOURCE_STATE_COPY_DEST, SRV);
        };

        const DXGI_FORMAT outFormat = mode == "fg" ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
        const uint32_t outBpp = mode == "fg" ? 4 : 8;
        std::vector<ID3D12Resource*> outs;
        for (int k = 0; k < (mode == "fg" ? mfg : 1); ++k)
            outs.push_back(tex(ow, oh, outFormat, UAV));
        ID3D12Resource* real = mode == "fg" ? tex(ow, oh, outFormat, UAV) : nullptr;
        const uint32_t opitch = (ow * outBpp + 255) & ~255u;
        ID3D12Resource* rb = buf(uint64_t(opitch) * oh, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        ID3D12Resource* tsb = buf(16, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

        for (int i = 0; i < 3; ++i)
            present();
        ngx(init(0x5e5e, L".", dev, NVSDK_NGX_Version_API), "NVSDK_NGX_D3D12_Init");
        NVSDK_NGX_Parameter* cap = nullptr;
        ngx(caps(&cap), "GetCapabilityParameters");
        int srAvail = -1, rrAvail = -1, fgAvail = -1, fgMax = -1;
        if (cap)
        {
            cap->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &srAvail);
            cap->Get("SuperSamplingDenoising.Available", &rrAvail);
            cap->Get("FrameGeneration.Available", &fgAvail);
            cap->Get("DLSSG.MultiFrameCountMax", &fgMax);
        }
        printf("capabilities: SuperSampling %d, RayReconstruction %d, FrameGeneration %d, DLSSG.MultiFrameCountMax %d\n",
               srAvail, rrAvail, fgAvail, fgMax);

        NVSDK_NGX_Parameter* p = nullptr;
        ngx(alloc(&p), "AllocateParameters");
        NVSDK_NGX_Feature feature = NVSDK_NGX_Feature_SuperSampling;
        if (mode == "fg")
        {
            feature = NVSDK_NGX_Feature_FrameGeneration;
            p->Set(NVSDK_NGX_Parameter_Width, ow);
            p->Set(NVSDK_NGX_Parameter_Height, oh);
            p->Set("DLSSG.BackbufferFormat", (unsigned) DXGI_FORMAT_R8G8B8A8_UNORM);
        }
        else
        {
            p->Set(NVSDK_NGX_Parameter_Width, rw);
            p->Set(NVSDK_NGX_Parameter_Height, rh);
            p->Set(NVSDK_NGX_Parameter_OutWidth, ow);
            p->Set(NVSDK_NGX_Parameter_OutHeight, oh);
            p->Set(NVSDK_NGX_Parameter_PerfQualityValue, perf);
            p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
                   (int) (NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes));
            if (preset)
            {
                const unsigned hint = unsigned(preset - 'A' + 1);
                for (const char* key : { NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,
                                         NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
                                         NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
                                         NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
                                         NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
                                         NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality })
                    p->Set(key, hint);
            }
            if (mode == "rr")
            {
                feature = NVSDK_NGX_Feature_RayReconstruction;
                p->Set(NVSDK_NGX_Parameter_DLSS_Denoise_Mode, (int) NVSDK_NGX_DLSS_Denoise_Mode_DLUnified);
                p->Set(NVSDK_NGX_Parameter_DLSS_Roughness_Mode, (int) NVSDK_NGX_DLSS_Roughness_Mode_Unpacked);
                p->Set(NVSDK_NGX_Parameter_Use_HW_Depth, (int) NVSDK_NGX_DLSS_Depth_Type_Linear);
            }
        }
        NVSDK_NGX_Handle* handle = nullptr;
        ngx(create(cl, feature, p, &handle), "CreateFeature");
        submit();
        if (!handle)
            throw std::runtime_error("CreateFeature gave no handle");
        printf("feature %d created, handle %u\n", (int) feature, handle->Id);

        std::vector<double> gpuMs, submitMs;
        for (int fi = 0; fi < frames; ++fi)
        {
            for (auto& g : guides)
                fill(g, fi);
            for (const auto& g : guides)
                p->Set(g.key, g.t);
            cl->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, 0);
            if (mode == "fg")
            {
                static float clip[32] { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1,
                                        1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
                for (int k = 1; k <= mfg; ++k)
                {
                    p->Set("DLSSG.OutputInterpolated", outs[k - 1]);
                    p->Set("DLSSG.OutputReal", real);
                    p->Set("DLSSG.DepthSubrectWidth", rw);
                    p->Set("DLSSG.DepthSubrectHeight", rh);
                    p->Set("DLSSG.MvecScaleX", 1.0f);
                    p->Set("DLSSG.MvecScaleY", 1.0f);
                    p->Set("DLSSG.ClipToPrevClip", static_cast<void*>(clip));
                    p->Set("DLSSG.PrevClipToClip", static_cast<void*>(clip + 16));
                    p->Set("DLSSG.DepthInverted", 1u);
                    p->Set("DLSSG.Reset", fi == 0 ? 1u : 0u);
                    p->Set("DLSSG.MultiFrameIndex", unsigned(k));
                    p->Set("DLSSG.MultiFrameCount", unsigned(mfg));
                    ngx(evaluate(cl, handle, p, nullptr), "EvaluateFeature");
                }
            }
            else
            {
                const float jx = (fi % 8) / 8.0f - 0.4375f, jy = ((fi * 3) % 8) / 8.0f - 0.4375f;
                p->Set(NVSDK_NGX_Parameter_Output, outs[0]);
                p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, jx);
                p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, jy);
                p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
                p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
                p->Set(NVSDK_NGX_Parameter_Reset, fi == 0 ? 1 : 0);
                p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, rw);
                p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, rh);
                p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
                p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
                p->Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
                ngx(evaluate(cl, handle, p, nullptr), "EvaluateFeature");
            }
            cl->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, 1);
            cl->ResolveQueryData(qh, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, tsb, 0);
            submit();
            present();
            UINT64* ts = nullptr;
            check(tsb->Map(0, nullptr, reinterpret_cast<void**>(&ts)), "map timestamps");
            const double ms = double(ts[1] - ts[0]) * 1000.0 / double(tsFreq);
            tsb->Unmap(0, nullptr);
            if (fi >= frames / 2)
                gpuMs.push_back(ms), submitMs.push_back(lastSubmitMs);
        }
        printf("timing: GPU %.3f ms per %s, submit to fence %.3f ms (medians of %zu frames, %ux%u -> %ux%u%s)\n",
               median(gpuMs), mode == "fg" ? "real frame" : "evaluate", median(submitMs), gpuMs.size(), rw, rh, ow, oh,
               mode == "fg" ? (", " + std::to_string(mfg) + " generated").c_str() : "");

        // The last output: not empty, and not one flat value
        barrier(outs.back(), UAV, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_RESOURCE_DESC rd = outs.back()->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp {};
        dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
        D3D12_TEXTURE_COPY_LOCATION to { rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
        to.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION from { outs.back(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
        cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        barrier(outs.back(), D3D12_RESOURCE_STATE_COPY_SOURCE, UAV);
        submit();
        uint8_t* m = nullptr;
        check(rb->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map output");
        size_t nonzero = 0, distinct = 0;
        uint64_t first = 0;
        for (uint32_t y = 0; y < oh; y += 4)
            for (uint32_t x = 0; x < ow; x += 4)
            {
                uint64_t v = 0;
                memcpy(&v, m + uint64_t(y) * opitch + uint64_t(x) * outBpp, outBpp);
                v &= outBpp == 8 ? 0x0000ffffffffffffull : 0x00ffffffull;
                if (v)
                    ++nonzero;
                if (!first)
                    first = v;
                else if (v != first)
                    ++distinct;
            }
        rb->Unmap(0, nullptr);
        const size_t samples = size_t((oh + 3) / 4) * ((ow + 3) / 4);
        printf("output: %zu of %zu samples not black, %zu differ from the first\n", nonzero, samples, distinct);

        ngx(release(handle), "ReleaseFeature");
        shutdown(dev);
        sc->Release();
        DestroyWindow(hwnd);
        printf("presents: %d\n", presents);

        // What the host says it did
        const char* expect = mode == "sr" ? "SR job" : mode == "rr" ? "RR job" : "FG: real frame";
        const char* expectAlt = mode == "sr" ? "SR: active" : mode == "rr" ? "RR: active" : "generated";
        std::ifstream log("dlssnr_amd_host\\dlssnr_on_amd.log", std::ios::binary);
        log.seekg(logStart);
        std::string line;
        int served = 0, shown = 0;
        while (std::getline(log, line))
        {
            const bool hit = line.find(expect) != std::string::npos || line.find(expectAlt) != std::string::npos;
            served += hit;
            const bool interesting = hit || line.find("not replacing") != std::string::npos ||
                                     line.find("weights") != std::string::npos ||
                                     line.find("CreateFeature") != std::string::npos ||
                                     line.find("preset") != std::string::npos ||
                                     line.find("FAIL") != std::string::npos || line.find("error") != std::string::npos;
            if (interesting && shown < 24)
                printf("host: %s\n", line.c_str()), ++shown;
        }
        printf("host log: %d line(s) with \"%s\" or \"%s\"\n", served, expect, expectAlt);
        const bool ok = !ngxFailures && served > 0 && nonzero > samples / 2 && distinct > samples / 10;
        printf("%s\n", ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
    catch (const std::exception& e)
    {
        fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
