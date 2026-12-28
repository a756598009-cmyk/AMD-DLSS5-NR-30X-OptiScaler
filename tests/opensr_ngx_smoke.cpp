// OpenSR through OptiScaler's NGX entry points, as a game asks for DLSS Super Resolution: OptiScaler.dll is loaded from
// this folder, the D3D12 device is made on the AMD adapter, a SuperSampling feature is created with the kit's sizes and
// flags (HDR, render-size motion vectors, reversed Z) and evaluated on the OpenSR kit's raw frames. The output frames go
// to <out dir>, for a byte compare with OpenSrRuntime.dll driven alone (OpenSR tools/sr_rt.py).
//
//   opensr_ngx_smoke.exe <kit dir> <rw> <rh> <ow> <oh> <frames> <jitter file> <out dir> [--flags N] [--subrect W H]
//
// --flags replaces the create flags; --subrect renders a smaller part of the frame each evaluate, as dynamic resolution
// does. --ldr, --mvhi and --nodepth make the same inputs as OpenSR's osr_rt_validate with those switches (colour
// c / (1 + c) without IsHDR; motion vectors at output size from the nearest render pixel, in output pixels, without
// MVLowRes; no depth), so the output compares byte for byte with the runtime driven alone.
//
// --drs W H N: dynamic resolution, drs_sizes.h: W x H before frame N, then up to the kit's size and back, with Reset on
// frame N. --create W H: the feature is made with that render size. --remake N W H: on frame N the output becomes W x H as
// with FSR's upscaleSize, so OptiScaler makes the feature again (three frames) with the render size of that moment, as a
// switch in the menu does. The frames from the Reset on have to be those of a run with --create at the output's size, with N a
// multiple of 8: the context's frame count picks the window shift, and a new one starts at 0.
//
// --debug: the D3D12 debug layer, any error fails the run. --rtuav: the game keeps the colour as a render
// target and the motion vectors as a UAV, as Unreal's NGX plugin does. --outstate N: it keeps the output in that state (the
// INI's [Hotfix] OutputResourceBarrier=N then says so). --unreal: the engine type given to NGX is Unreal.
// Copied as Smoke-Win64-Shipping.exe, and built with a version resource, OptiScaler takes it for an Unreal game by name.
//
// --scaling W H: with the ini's [OutputScaling] and OptiScaler.pdb beside the DLL, the size OpenSR has to write; over the
// output size, Output Scaling is then switched off in the config with the feature running and OpenSR has to go on at the
// output size. --loop N: N more frames on the last inputs before that, then the video memory in use (the GPU time is in
// opensr.log every 120 frames). --upscalesize: the output size also comes as FSR 3.1's upscaleSize, as OptiScaler's FFX
// inputs give it: OpenSR is made once, and again only when it changes. --then M W H: Output Scaling's multiplier is M when
// it is made again, and W H the size to write then.
//
// The folder holds OptiScaler.dll, OptiScaler.ini ([OpenSR] Enabled=true, sharpening and output scaling off),
// OpenSrRuntime.dll and opensr\ (kernels and an nvngx_dlss*.dll). Exit code 0 when every frame ran through OpenSR.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include "opti_config.h"

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>

#include "drs_sizes.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dbghelp.lib")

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

static std::vector<uint8_t> read_file(const std::string& p)
{
    std::ifstream f(p, std::ios::binary);
    if (!f)
        throw std::runtime_error("cannot open " + p);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), {});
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
    if (argc < 9)
    {
        fprintf(stderr, "usage: opensr_ngx_smoke <kit dir> <rw> <rh> <ow> <oh> <frames> <jitter file> <out dir>\n");
        return 2;
    }

    try
    {
        const std::string kit = argv[1], outdir = argv[8];
        const uint32_t rw = atoi(argv[2]), rh = atoi(argv[3]), ow = atoi(argv[4]), oh = atoi(argv[5]);
        const int nf = atoi(argv[6]);
        uint32_t cw = rw, ch = rh;
        DrsSizes drs, remake;
        int flags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                    NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
        uint32_t sw = rw, sh = rh, tw = 0, th = 0, thenW = 0, thenH = 0;
        float thenMult = 0;
        int loop = 0;
        bool upscaleSize = false, ldr = false, mvhi = false, nodepth = false, debug = false, rtuav = false, unreal = false;
        D3D12_RESOURCE_STATES outState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        for (int i = 9; i < argc; ++i)
        {
            if (!strcmp(argv[i], "--flags") && i + 1 < argc)
                flags = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--subrect") && i + 2 < argc)
                sw = atoi(argv[i + 1]), sh = atoi(argv[i + 2]), i += 2;
            else if (!strcmp(argv[i], "--drs") && i + 3 < argc)
                drs = { (uint32_t) atoi(argv[i + 1]), (uint32_t) atoi(argv[i + 2]), atoi(argv[i + 3]) }, i += 3;
            else if (!strcmp(argv[i], "--create") && i + 2 < argc)
                cw = atoi(argv[i + 1]), ch = atoi(argv[i + 2]), i += 2;
            else if (!strcmp(argv[i], "--remake") && i + 3 < argc)
                remake = { (uint32_t) atoi(argv[i + 2]), (uint32_t) atoi(argv[i + 3]), atoi(argv[i + 1]) }, i += 3;
            else if (!strcmp(argv[i], "--ldr"))
                ldr = true, flags &= ~NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
            else if (!strcmp(argv[i], "--mvhi"))
                mvhi = true, flags &= ~NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
            else if (!strcmp(argv[i], "--nodepth"))
                nodepth = true;
            else if (!strcmp(argv[i], "--debug"))
                debug = true;
            else if (!strcmp(argv[i], "--rtuav"))
                rtuav = true;
            else if (!strcmp(argv[i], "--outstate") && i + 1 < argc)
                outState = (D3D12_RESOURCE_STATES) atoi(argv[++i]);
            else if (!strcmp(argv[i], "--unreal"))
                unreal = true;
            else if (!strcmp(argv[i], "--scaling") && i + 2 < argc)
                tw = atoi(argv[i + 1]), th = atoi(argv[i + 2]), i += 2;
            else if (!strcmp(argv[i], "--upscalesize"))
                upscaleSize = true;
            else if (!strcmp(argv[i], "--then") && i + 3 < argc)
                thenMult = float(atof(argv[i + 1])), thenW = atoi(argv[i + 2]), thenH = atoi(argv[i + 3]), i += 3;
            else if (!strcmp(argv[i], "--loop") && i + 1 < argc)
                loop = atoi(argv[++i]);
        }
        std::vector<float> jit;
        {
            std::ifstream jf(argv[7]);
            float a, b;
            while (jf >> a >> b)
                jit.push_back(a), jit.push_back(b);
        }
        if (int(jit.size()) < 2 * nf)
            throw std::runtime_error("jitter file has fewer frames");

        HMODULE opti = LoadLibraryW(L"OptiScaler.dll");
        if (!opti)
            throw std::runtime_error("OptiScaler.dll did not load");
        auto init = (NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Init");
        auto initProject = (NVSDK_NGX_Result (*)(const char*, NVSDK_NGX_EngineType, const char*, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Init_ProjectID");
        auto alloc = (decltype(&NVSDK_NGX_D3D12_AllocateParameters)) GetProcAddress(opti, "NVSDK_NGX_D3D12_AllocateParameters");
        auto create = (decltype(&NVSDK_NGX_D3D12_CreateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_CreateFeature");
        auto evaluate = (decltype(&NVSDK_NGX_D3D12_EvaluateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_EvaluateFeature");
        auto release = (decltype(&NVSDK_NGX_D3D12_ReleaseFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_ReleaseFeature");
        auto shutdown = (decltype(&NVSDK_NGX_D3D12_Shutdown1)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Shutdown1");
        if (!init || !initProject || !alloc || !create || !evaluate || !release || !shutdown)
            throw std::runtime_error("OptiScaler.dll lacks the NGX D3D12 exports");

        if (ID3D12Debug* layer = nullptr; debug)
        {
            check(D3D12GetDebugInterface(IID_PPV_ARGS(&layer)), "D3D12GetDebugInterface");
            layer->EnableDebugLayer();
        }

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
        ID3D12InfoQueue* messages = nullptr;
        if (debug)
        {
            check(dev->QueryInterface(IID_PPV_ARGS(&messages)), "ID3D12InfoQueue");
            messages->SetMessageCountLimit(~0ull);
        }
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
        auto submit = [&]
        {
            check(cl->Close(), "close");
            ID3D12CommandList* l = cl;
            q->ExecuteCommandLists(1, &l);
            check(q->Signal(fence, ++fv), "signal");
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(fv, ev);
            WaitForSingleObject(ev, 30000);
            CloseHandle(ev);
            check(dev->GetDeviceRemovedReason(), "device removed");
            check(ca->Reset(), "alloc reset");
            check(cl->Reset(ca, nullptr), "list reset");
        };

        auto tex = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS more = D3D12_RESOURCE_FLAG_NONE)
        {
            D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, fmt, { 1, 0 },
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | more };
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
        const auto colorState = rtuav ? D3D12_RESOURCE_STATE_RENDER_TARGET : SRV, mvState = rtuav ? UAV : SRV;
        ID3D12Resource* color = tex(rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT, colorState, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        ID3D12Resource* depth = tex(rw, rh, DXGI_FORMAT_R32_FLOAT, SRV);
        ID3D12Resource* mv = mvhi ? tex(ow, oh, DXGI_FORMAT_R32G32_FLOAT, mvState) : tex(rw, rh, DXGI_FORMAT_R16G16_FLOAT, mvState);
        ID3D12Resource* expo = tex(1, 1, DXGI_FORMAT_R32_FLOAT, SRV);
        ID3D12Resource* out = tex(ow, oh, DXGI_FORMAT_R16G16B16A16_FLOAT, outState, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        const uint64_t cp = (uint64_t(rw) * 8 + 255) & ~255ull, dp = (uint64_t(rw) * 4 + 255) & ~255ull;
        const uint64_t o_c = 0, o_d = o_c + cp * rh, o_m = (o_d + dp * rh + 511) & ~511ull, o_e = (o_m + (mvhi ? ((uint64_t(ow) * 8 + 255) & ~255ull) * oh : dp * rh) + 511) & ~511ull;
        ID3D12Resource* up = buf(o_e + 512, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        const uint32_t opitch = (ow * 8 + 255) & ~255u;
        ID3D12Resource* rb = buf(uint64_t(opitch) * oh, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

        auto upload = [&](uint64_t off, ID3D12Resource* t, const std::vector<uint8_t>& data, uint32_t w, uint32_t h, uint32_t bpp, D3D12_RESOURCE_STATES st)
        {
            const uint32_t pitch = (w * bpp + 255) & ~255u;
            uint8_t* m = nullptr;
            check(up->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map");
            for (uint32_t y = 0; y < h; ++y)
                memcpy(m + off + uint64_t(y) * pitch, data.data() + uint64_t(y) * w * bpp, size_t(w) * bpp);
            up->Unmap(0, nullptr);
            D3D12_RESOURCE_BARRIER b = tr(t, st, D3D12_RESOURCE_STATE_COPY_DEST);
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

        if (unreal)
            ngx(initProject("5e5e5e5e-0000-4000-8000-000000000000", NVSDK_NGX_ENGINE_TYPE_UNREAL, "5.4", L".", dev, NVSDK_NGX_Version_API, nullptr),
                "NVSDK_NGX_D3D12_Init_ProjectID");
        else
            ngx(init(0x5e5e, L".", dev, NVSDK_NGX_Version_API), "NVSDK_NGX_D3D12_Init");
        NVSDK_NGX_Parameter* p = nullptr;
        ngx(alloc(&p), "AllocateParameters");
        p->Set(NVSDK_NGX_Parameter_Width, cw);
        p->Set(NVSDK_NGX_Parameter_Height, ch);
        p->Set(NVSDK_NGX_Parameter_OutWidth, ow);
        p->Set(NVSDK_NGX_Parameter_OutHeight, oh);
        p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) NVSDK_NGX_PerfQuality_Value_MaxQuality);
        p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        NVSDK_NGX_Handle* handle = nullptr;
        ngx(create(cl, NVSDK_NGX_Feature_SuperSampling, p, &handle), "CreateFeature");
        submit();
        printf("feature created\n");

        auto setUpscaleSize = [&](uint32_t w, uint32_t h)
        {
            p->Set("FSR.upscaleSize.width", w);
            p->Set("FSR.upscaleSize.height", h);
        };
        if (upscaleSize)
            setUpscaleSize(ow, oh);

        Longest longest;
        for (int fi = 0; fi < nf; ++fi)
        {
            char n[32];
            snprintf(n, sizeof n, "%04d.raw", fi);
            std::vector<uint8_t> col = read_file(kit + "/color/" + n);
            if (ldr)
            {
                uint16_t* px = reinterpret_cast<uint16_t*>(col.data());
                for (size_t i = 0; i < col.size() / 2; ++i)
                    if (i % 4 != 3)
                    {
                        const float v = DirectX_h2f(px[i]);
                        px[i] = DirectX_f2h(v > 0 ? v / (1.0f + v) : 0.0f);
                    }
            }
            upload(o_c, color, col, rw, rh, 8, colorState);
            upload(o_d, depth, read_file(kit + "/depth/" + n), rw, rh, 4, SRV);
            if (mvhi)
            {
                std::vector<uint8_t> m = read_file(kit + "/motion_vectors/" + n), o(size_t(ow) * oh * 8);
                for (uint32_t y = 0; y < oh; ++y)
                    for (uint32_t x = 0; x < ow; ++x)
                    {
                        uint32_t sx = uint32_t((x + 0.5) * rw / ow), sy = uint32_t((y + 0.5) * rh / oh);
                        sx = sx < rw ? sx : rw - 1, sy = sy < rh ? sy : rh - 1;
                        const uint16_t* src = reinterpret_cast<const uint16_t*>(m.data()) + (size_t(sy) * rw + sx) * 2;
                        const float v[2] = { DirectX_h2f(src[0]) * float(ow) / float(rw), DirectX_h2f(src[1]) * float(oh) / float(rh) };
                        memcpy(o.data() + (size_t(y) * ow + x) * 8, v, 8);
                    }
                upload(o_m, mv, o, ow, oh, 8, mvState);
            }
            else
                upload(o_m, mv, read_file(kit + "/motion_vectors/" + n), rw, rh, 4, mvState);
            upload(o_e, expo, read_file(kit + "/exposure/" + n), 1, 1, 4, SRV);

            p->Set(NVSDK_NGX_Parameter_Color, color);
            p->Set(NVSDK_NGX_Parameter_Depth, nodepth ? nullptr : depth);
            p->Set(NVSDK_NGX_Parameter_MotionVectors, mv);
            p->Set(NVSDK_NGX_Parameter_ExposureTexture, expo);
            p->Set(NVSDK_NGX_Parameter_Output, out);
            p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, jit[2 * fi]);
            p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, jit[2 * fi + 1]);
            p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
            p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
            p->Set(NVSDK_NGX_Parameter_Reset, fi == 0 || drs.starts(fi) ? 1 : 0);
            if (drs.w)
                drs.at(fi, rw, rh, sw, sh);
            if (remake.starts(fi))
                p->Set("FSR.upscaleSize.width", remake.w), p->Set("FSR.upscaleSize.height", remake.h);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, sw);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, sh);
            p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
            p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
            p->Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
            ngx(longest.time(fi, fi > 0 && fi >= drs.from, [&] { return evaluate(cl, handle, p, nullptr); }), "EvaluateFeature");

            D3D12_RESOURCE_BARRIER b = tr(out, outState, D3D12_RESOURCE_STATE_COPY_SOURCE);
            cl->ResourceBarrier(1, &b);
            D3D12_RESOURCE_DESC rd = out->GetDesc();
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp {};
            dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
            D3D12_TEXTURE_COPY_LOCATION to { rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
            to.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION from { out, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cl->ResourceBarrier(1, &b);
            submit();

            uint8_t* m = nullptr;
            check(rb->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map rb");
            snprintf(n, sizeof n, "/f%04d.rgba16f", fi);
            std::ofstream o(outdir + n, std::ios::binary);
            for (uint32_t y = 0; y < oh; ++y)
                o.write(reinterpret_cast<const char*>(m + uint64_t(y) * opitch), std::streamsize(ow) * 8);
            rb->Unmap(0, nullptr);
        }

        longest.print();

        auto again = [&](int frames)
        {
            p->Set(NVSDK_NGX_Parameter_Reset, 0);
            for (int i = 0; i < frames; ++i)
                ngx(evaluate(cl, handle, p, nullptr), "EvaluateFeature"), submit();
        };
        // how many times OpenSR was made to write w x h, or for that display size
        auto made = [](uint32_t w, uint32_t h, bool display = false)
        {
            const auto log = read_file("OptiScaler.log");
            const std::string text(log.begin(), log.end());
            const std::string size = (display ? " (display " : " -> output ") + std::to_string(w) + "x" + std::to_string(h) + (display ? ")" : " (display");
            int n = 0;
            for (size_t at = text.find(size); at != std::string::npos; at = text.find(size, at + 1))
                ++n;
            return n;
        };
        if (loop)
        {
            const auto t0 = std::chrono::steady_clock::now();
            again(loop);
            printf("%d frames more in %.1f s\n", loop, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
            IDXGIAdapter3* ad3 = nullptr;
            check(ad->QueryInterface(IID_PPV_ARGS(&ad3)), "IDXGIAdapter3");
            DXGI_QUERY_VIDEO_MEMORY_INFO mem {};
            check(ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mem), "QueryVideoMemoryInfo");
            printf("process VRAM %.0f MB\n", mem.CurrentUsage / 1048576.0);
            ad3->Release();
        }
        if (tw && made(tw, th) != 1)
            throw std::runtime_error("OpenSR was not made to write the --scaling size");
        if (upscaleSize)
        {
            const uint32_t w = rw + (ow - rw) / 2, h = rh + (oh - rh) / 2;
            setUpscaleSize(w, h);
            again(60);
            if (made(w, h, true) != 1)
                throw std::runtime_error("upscaleSize changed: OpenSR was not made again once");
            if (thenW)
                SetOptiConfig(opti, L"OutputScalingMultiplier", thenMult);
            setUpscaleSize(ow, oh);
            again(60);
            if (thenW && made(thenW, thenH) != 1)
                throw std::runtime_error("OpenSR was not made to write the --then size");
            if (made(ow, oh, true) != 2)
                throw std::runtime_error("upscaleSize back: OpenSR was not made again once");
            printf("upscaleSize %ux%u and back: OpenSR made once each\n", w, h);
        }
        if (tw > ow)
        {
            SetOptiConfig(opti, L"OutputScalingEnabled", false);
            again(60);
            if (made(ow, oh) != 1)
                throw std::runtime_error("Output Scaling switched off: OpenSR was not made again at the output size");
            printf("Output Scaling switched off: OpenSR goes on at %ux%u\n", ow, oh);
        }

        ngx(release(handle), "ReleaseFeature");
        shutdown(dev);
        if (debug)
        {
            uint64_t errors = 0;
            for (UINT64 i = 0; i < messages->GetNumStoredMessages(); ++i)
            {
                SIZE_T size = 0;
                messages->GetMessage(i, nullptr, &size);
                std::vector<char> data(size);
                auto* m = reinterpret_cast<D3D12_MESSAGE*>(data.data());
                if (FAILED(messages->GetMessage(i, m, &size)))
                    continue;
                if (m->Severity > D3D12_MESSAGE_SEVERITY_ERROR)
                    continue;
                if (errors++ < 4)
                    printf("debug layer: %s\n", m->pDescription);
            }
            printf("%llu debug layer errors\n", errors);
            if (errors)
                throw std::runtime_error("the debug layer found errors");
        }
        printf("ok, %d frames\n", nf);
        return 0;
    }
    catch (const std::exception& e)
    {
        fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
