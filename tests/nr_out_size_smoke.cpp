// NR after the upscale through OptiScaler's NGX entry points, on a parameter block whose OutWidth/OutHeight the optimal
// settings callback overwrote with the render size, as Streamline does each time a game asks for them (The Witcher 3 in
// a cutscene): the model must keep the whole output.
//
//   nr_out_size_smoke.exe <rw> <rh> <ow> <oh> <seconds> [--mvhi] [--pad W H] [--shrink W H] [--live] [--swap]
//
// --live: with [DlssNr] Enabled=false in the INI, 60 frames without NR, then it is switched on as the menu does (needs
// OptiScaler.pdb); off and on again before the second phase.
// --swap: a swapchain on a hidden window, presented after every frame, as a game has.
// --mvhi: motion vectors at output size, without MVLowRes. --pad: the output texture is this much larger than the
// output. --shrink: the render subrect of the last phase (dynamic resolution).
// The folder holds OptiScaler.dll, OptiScaler.ini ([DlssNr] Enabled=true, NrBackend, MochizukiPlacement=after, [Log]
// LogToFile=true, LogLevel=1) and the NR runtime. shot<phase>.f32: the luminance of each phase's last frame. Static
// frames run for <seconds>, the callback runs, and they run for 3 s more. Exit code 0 when the network ran in every phase
// and the picture is the same before and after the callback.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define _NO_CVCONST_H
#include <dbghelp.h>
#include "opti_config.h"
#include <d3d12.h>
#include <dxgi1_6.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")

static void check(HRESULT hr, const char* w)
{
    if (FAILED(hr))
    {
        char b[128];
        snprintf(b, sizeof b, "%s failed 0x%08lx", w, (unsigned long) hr);
        throw std::runtime_error(b);
    }
}

static void ngx(NVSDK_NGX_Result r, const char* w)
{
    if (NVSDK_NGX_FAILED(r))
    {
        char b[128];
        snprintf(b, sizeof b, "%s failed 0x%08x", w, (unsigned) r);
        throw std::runtime_error(b);
    }
}

// The bridge's last word on the network in OptiScaler.log (mochizuki, lmxxf) is that it recorded a frame; danielblnc
// says it in amd_presr.log. While the network is being built the game's frame goes through, and it is not black either.
static bool NetworkRuns()
{
    const auto read = [](const char* name)
    {
        std::ifstream file(name, std::ios::binary);
        return std::string { std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
    };
    const std::string log = read("OptiScaler.log");
    const size_t at = log.rfind("lmxxf status: ");
    if (at == std::string::npos)
        return read("amd_presr.log").find("Completed AMD pre-SR") != std::string::npos;
    const std::string status = log.substr(at, log.find('\n', at) - at);
    printf("  %s\n", status.c_str());
    return status.find("Record ok") != std::string::npos || status.find(": running") != std::string::npos;
}

static float DirectX_h2f(uint16_t x) {
    uint32_t s = (x & 0x8000u) << 16, e = (x >> 10) & 31, m = x & 1023;
    float v;
    if (e == 31) { uint32_t u = s | 0x7f800000u | (m << 13); memcpy(&v, &u, 4); return v; }
    v = e ? std::ldexp(float(m | 1024), int(e) - 25) : std::ldexp(float(m), -24);
    return s ? -v : v;
}
static uint16_t DirectX_f2h(float f) {   // round to nearest even, finite inputs
    uint32_t u;
    memcpy(&u, &f, 4);
    uint32_t s = (u >> 16) & 0x8000u, a = u & 0x7fffffffu;
    if (a >= 0x477ff000u) return uint16_t(s | 0x7c00u);
    if (a < 0x38800000u) {   // subnormal
        float t = std::fabs(f) * 16777216.0f;
        return uint16_t(s | uint32_t(std::nearbyint(t)));
    }
    uint32_t r = a - 0x38000000u, lo = r & 0x1fffu;
    r >>= 13;
    if (lo > 0x1000u || (lo == 0x1000u && (r & 1))) ++r;
    return uint16_t(s | r);
}

static D3D12_RESOURCE_BARRIER tr(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER x {};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
    return x;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 6)
    {
        fprintf(stderr, "usage: nr_out_size_smoke <rw> <rh> <ow> <oh> <seconds> [--mvhi] [--pad W H] [--shrink W H]\n");
        return 2;
    }

    try
    {
        const uint32_t rw = atoi(argv[1]), rh = atoi(argv[2]), ow = atoi(argv[3]), oh = atoi(argv[4]);
        const int seconds = atoi(argv[5]);
        int flags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                    NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
        uint32_t sw = rw, sh = rh, padW = 0, padH = 0, shrinkW = 0, shrinkH = 0;
        bool mvhi = false, live = false, swap = false;
        for (int i = 6; i < argc; ++i)
        {
            if (!strcmp(argv[i], "--mvhi"))
                mvhi = true, flags &= ~NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
            else if (!strcmp(argv[i], "--live"))
                live = true;
            else if (!strcmp(argv[i], "--swap"))
                swap = true;
            else if (!strcmp(argv[i], "--pad") && i + 2 < argc)
                padW = atoi(argv[i + 1]), padH = atoi(argv[i + 2]), i += 2;
            else if (!strcmp(argv[i], "--shrink") && i + 2 < argc)
                shrinkW = atoi(argv[i + 1]), shrinkH = atoi(argv[i + 2]), i += 2;
        }
        const uint32_t aw = ow + padW, ah = oh + padH;

        for (const char* old : { "OptiScaler.log", "amd_presr.log" })
            std::remove(old);
        HMODULE opti = LoadLibraryW(L"OptiScaler.dll");
        if (!opti)
            throw std::runtime_error("OptiScaler.dll did not load");
        auto init = (NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Init");
        auto alloc = (decltype(&NVSDK_NGX_D3D12_GetCapabilityParameters)) GetProcAddress(opti, "NVSDK_NGX_D3D12_GetCapabilityParameters");
        auto create = (decltype(&NVSDK_NGX_D3D12_CreateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_CreateFeature");
        auto evaluate = (decltype(&NVSDK_NGX_D3D12_EvaluateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_EvaluateFeature");
        auto release = (decltype(&NVSDK_NGX_D3D12_ReleaseFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_ReleaseFeature");
        auto shutdown = (decltype(&NVSDK_NGX_D3D12_Shutdown1)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Shutdown1");
        if (!init || !alloc || !create || !evaluate || !release || !shutdown)
            throw std::runtime_error("OptiScaler.dll lacks the NGX D3D12 exports");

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
        if (!ad)
            throw std::runtime_error("no AMD adapter");
        ID3D12Device* dev = nullptr;
        check(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
        ID3D12CommandQueue* q = nullptr;
        check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)), "queue");
        ID3D12CommandAllocator* ca = nullptr;
        check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca)), "alloc");
        ID3D12GraphicsCommandList* cl = nullptr;
        check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl)), "list");
        ID3D12Fence* fence = nullptr;
        check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        uint64_t fv = 0;
        IDXGISwapChain1* swapchain = nullptr;
        if (swap)
        {
            HWND hwnd = CreateWindowExW(0, L"STATIC", L"nr_out_size_smoke", WS_OVERLAPPEDWINDOW, 0, 0, 640, 360, nullptr,
                                        nullptr, nullptr, nullptr);
            DXGI_SWAP_CHAIN_DESC1 sd {};
            sd.Width = 640, sd.Height = 360, sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.SampleDesc = { 1, 0 };
            sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = 2;
            sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            check(f->CreateSwapChainForHwnd(q, hwnd, &sd, nullptr, nullptr, &swapchain), "swapchain");
        }
        auto submit = [&]
        {
            check(cl->Close(), "close");
            ID3D12CommandList* l = cl;
            q->ExecuteCommandLists(1, &l);
            if (swapchain)
                check(swapchain->Present(0, 0), "present");
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
                DispatchMessageW(&msg);
            check(q->Signal(fence, ++fv), "signal");
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(fv, ev);
            WaitForSingleObject(ev, 30000);
            CloseHandle(ev);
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

        const auto SRV = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ID3D12Resource* color = tex(rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT, SRV);
        ID3D12Resource* depth = tex(rw, rh, DXGI_FORMAT_R32_FLOAT, SRV);
        const uint32_t mw = mvhi ? ow : rw, mh = mvhi ? oh : rh;
        ID3D12Resource* mv = tex(mw, mh, DXGI_FORMAT_R16G16_FLOAT, SRV);
        ID3D12Resource* out = tex(aw, ah, DXGI_FORMAT_R16G16B16A16_FLOAT, UAV);
        const uint64_t cp = (uint64_t(rw) * 8 + 255) & ~255ull, dp = (uint64_t(rw) * 4 + 255) & ~255ull, mp = (uint64_t(mw) * 4 + 255) & ~255ull;
        const uint64_t o_c = 0, o_d = (o_c + cp * rh + 511) & ~511ull, o_m = (o_d + dp * rh + 511) & ~511ull;
        ID3D12Resource* up = buf(o_m + mp * mh, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        const uint32_t opitch = (aw * 8 + 255) & ~255u;
        ID3D12Resource* rb = buf(uint64_t(opitch) * ah, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

        auto upload = [&](uint64_t off, ID3D12Resource* t, const std::vector<uint8_t>& data, uint32_t w, uint32_t h, uint32_t bpp)
        {
            const uint32_t pitch = (w * bpp + 255) & ~255u;
            uint8_t* m = nullptr;
            check(up->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map");
            for (uint32_t y = 0; y < h; ++y)
                memcpy(m + off + uint64_t(y) * pitch, data.data() + uint64_t(y) * w * bpp, size_t(w) * bpp);
            up->Unmap(0, nullptr);
            D3D12_RESOURCE_BARRIER b = tr(t, SRV, D3D12_RESOURCE_STATE_COPY_DEST);
            cl->ResourceBarrier(1, &b);
            D3D12_RESOURCE_DESC rd = t->GetDesc();
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp {};
            dev->GetCopyableFootprints(&rd, 0, 1, off, &fp, nullptr, nullptr, nullptr);
            fp.Footprint.RowPitch = pitch;
            D3D12_TEXTURE_COPY_LOCATION from { up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
            from.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION to { t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cl->ResourceBarrier(1, &b);
        };

        ngx(init(0x5e5e, L".", dev, NVSDK_NGX_Version_API), "NVSDK_NGX_D3D12_Init");
        NVSDK_NGX_Parameter* p = nullptr;
        ngx(alloc(&p), "GetCapabilityParameters");
        p->Set(NVSDK_NGX_Parameter_Width, rw);
        p->Set(NVSDK_NGX_Parameter_Height, rh);
        p->Set(NVSDK_NGX_Parameter_OutWidth, ow);
        p->Set(NVSDK_NGX_Parameter_OutHeight, oh);
        p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) NVSDK_NGX_PerfQuality_Value_MaxPerf);
        p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        NVSDK_NGX_Handle* handle = nullptr;
        ngx(create(cl, NVSDK_NGX_Feature_SuperSampling, p, &handle), "CreateFeature");
        submit();
        printf("feature created\n");

        {
            // Bricks over a gradient, lit everywhere: a black pixel in the output is one nobody wrote.
            std::vector<uint8_t> c(size_t(rw) * rh * 8), d(size_t(rw) * rh * 4), m(size_t(mw) * mh * 4);
            for (uint32_t y = 0; y < rh; ++y)
                for (uint32_t x = 0; x < rw; ++x)
                {
                    const uint32_t row = y * 24 / rh, bx = (x * 40 / rw + (row & 1) * 3) % 6, by = (y * 24 * 8 / rh) % 8;
                    const float k = bx && by ? 0.35f + 0.25f * float((row * 7 + x * 40 / rw / 6 * 5) % 4) / 4 : 0.12f;
                    const uint16_t px[4] = { DirectX_f2h(k * (0.6f + 0.4f * x / rw)), DirectX_f2h(k * 0.8f), DirectX_f2h(k * (0.5f + 0.5f * y / rh)), 0x3c00 };
                    memcpy(c.data() + (size_t(y) * rw + x) * 8, px, 8);
                    const float z = 0.02f + 0.1f * y / rh;
                    memcpy(d.data() + (size_t(y) * rw + x) * 4, &z, 4);
                }
            upload(o_c, color, c, rw, rh, 8);
            upload(o_d, depth, d, rw, rh, 4);
            upload(o_m, mv, m, mw, mh, 4);
            submit();
        }

        std::vector<float> shot[3];
        int fi = 0, resetAt = 0;
        auto run = [&](double secs, std::vector<float>& keep, bool nr = true)
        {
            const ULONGLONG end = GetTickCount64() + ULONGLONG(secs * 1000);
            const int first = fi;
            const bool ranBefore = !nr || NetworkRuns();
            for (bool last = false; !last; ++fi)
            {
                last = GetTickCount64() >= end;
                p->Set(NVSDK_NGX_Parameter_Color, color);
                p->Set(NVSDK_NGX_Parameter_Depth, depth);
                p->Set(NVSDK_NGX_Parameter_MotionVectors, mv);
                p->Set(NVSDK_NGX_Parameter_Output, out);
                p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, 0.0f);
                p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.0f);
                p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
                p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
                p->Set(NVSDK_NGX_Parameter_Reset, fi == resetAt ? 1 : 0);
                p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, sw);
                p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, sh);
                p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
                p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
                p->Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
                ngx(evaluate(cl, handle, p, nullptr), "EvaluateFeature");
                if (last)
                {
                    D3D12_RESOURCE_BARRIER b = tr(out, UAV, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    cl->ResourceBarrier(1, &b);
                    D3D12_RESOURCE_DESC rd = out->GetDesc();
                    D3D12_TEXTURE_COPY_LOCATION to { rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
                    dev->GetCopyableFootprints(&rd, 0, 1, 0, &to.PlacedFootprint, nullptr, nullptr, nullptr);
                    D3D12_TEXTURE_COPY_LOCATION from { out, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
                    cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    cl->ResourceBarrier(1, &b);
                }
                submit();
                Sleep(5);
            }
            uint8_t* m = nullptr;
            check(rb->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map rb");
            keep.resize(size_t(ow) * oh);
            size_t black = 0, blackIn = 0;
            for (uint32_t y = 0; y < oh; ++y)
                for (uint32_t x = 0; x < ow; ++x)
                {
                    const uint16_t* px = reinterpret_cast<const uint16_t*>(m + uint64_t(y) * opitch) + x * 4;
                    const float l = DirectX_h2f(px[0]) * .2126f + DirectX_h2f(px[1]) * .7152f + DirectX_h2f(px[2]) * .0722f;
                    keep[size_t(y) * ow + x] = l;
                    black += !(l > 1e-4f), blackIn += !(l > 1e-4f) && x < rw && y < rh;
                }
            rb->Unmap(0, nullptr);
            printf("  %d frames, black %.2f%% of the %ux%u output (%.2f%% of its top left %ux%u)\n", fi - first,
                   100. * black / keep.size(), ow, oh, 100. * blackIn / (double(rw) * rh), rw, rh);
            // Before the first phase it is still being made
            if (nr && (!NetworkRuns() || (first && !live && !ranBefore)))
                throw std::runtime_error("the network did not run (LogToFile off, or a cold cache: raise <seconds>)");
            return black;
        };
        auto difference = [&](const std::vector<float>& a, const std::vector<float>& b)
        {
            double sum = 0;
            for (size_t i = 0; i < a.size(); ++i)
                sum += std::fabs(a[i] - b[i]);
            return sum / a.size();
        };
        // What sl.dlss does in slDLSSGetOptimalSettings, on the block it also evaluates with
        auto optimal = [&]
        {
            void* callback = nullptr;
            ngx(p->Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &callback), "DLSSOptimalSettingsCallback");
            p->Set(NVSDK_NGX_Parameter_Width, ow);
            p->Set(NVSDK_NGX_Parameter_Height, oh);
            p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) NVSDK_NGX_PerfQuality_Value_MaxPerf);
            ngx(reinterpret_cast<NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter*)>(callback)(p), "GetOptimalSettings");
            unsigned w = 0, h = 0;
            p->Get(NVSDK_NGX_Parameter_OutWidth, &w);
            p->Get(NVSDK_NGX_Parameter_OutHeight, &h);
            printf("GetOptimalSettings(%ux%u): the block's OutWidth x OutHeight is now %ux%u\n", ow, oh, w, h);
        };
        std::vector<float> off[2];
        if (live)
        {
            run(1, off[0], false);
            SetOptiConfig(opti, L"DlssNrEnabled", true);
        }
        const size_t before = run(seconds, shot[0]);
        if (live)
        {
            SetOptiConfig(opti, L"DlssNrEnabled", false);
            resetAt = fi; // the upscaler's history holds NR's picture when NR runs before it
            run(1, off[1], false);
            printf("%s: mean luminance change by NR %.5f, back off %.5f\n",
                   difference(off[0], shot[0]) > 0.0005 && difference(off[0], off[1]) < 0.0005 ? "PASS" : "FAIL",
                   difference(off[0], shot[0]), difference(off[0], off[1]));
            SetOptiConfig(opti, L"DlssNrEnabled", true);
        }
        optimal();
        const size_t after = run(3, shot[1]);
        const double moved = difference(shot[0], shot[1]);
        bool ok = before == 0 && after == 0 && moved < 0.01;
        printf("%s: mean luminance change %.5f\n", ok ? "PASS" : "FAIL", moved);
        if (shrinkW)
        {
            sw = shrinkW, sh = shrinkH;
            printf("render subrect %ux%u\n", sw, sh);
            const bool good = run(3, shot[2]) == 0;
            printf("%s: dynamic resolution step\n", good ? "PASS" : "FAIL");
            ok = ok && good;
        }

        for (int i = 0; i < 3; ++i)
            if (!shot[i].empty())
                std::ofstream("shot" + std::to_string(i) + ".f32", std::ios::binary)
                    .write(reinterpret_cast<const char*>(shot[i].data()), std::streamsize(shot[i].size() * 4));

        ngx(release(handle), "ReleaseFeature");
        shutdown(dev);
        return ok ? 0 : 1;
    }
    catch (const std::exception& e)
    {
        fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
