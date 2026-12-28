// OpenRR's Compiler switch (LLPC / ACO) through OptiScaler's NGX entry points, as a game asks for DLSS Ray
// Reconstruction: OptiScaler.dll is loaded from this folder, a D3D12 device is made on the AMD adapter, a
// RayReconstruction feature is created and evaluated on an OpenRR scene (OpenNR-Denoiser make_scenes.py), and between
// frames the menu's own call (OpenNrRr::SetCompiler, found through OptiScaler.pdb) flips the kernel set, <switches>
// times (ACO, the default, -> LLPC -> ACO ...). Then the feature is released and created again <resizes> times at
// another output size (5/6 of the scene's, and back), as a game does on a resolution change. Each phase runs until
// GetInfo says the asked kernel set runs and the network is ready, then a few frames more. The process's local VRAM is
// printed after each phase; the run fails when, 3 s after the last release, it is over 150 MB above the first phase's
// (the runtime frees a destroyed feature 2 s after its Destroy). Then the Mode flips <modes> times between Legacy and
// New (the menu's OpenNrRr::SetMode), live, without a new feature: with ACO, Legacy runs the LLPC kernels (GetInfo
// compiler 2) and New the ACO ones.
//
//   openrr_compiler_smoke.exe <scene dir> <out dir> [frames after ready = 8] [max frames a phase = 600]
//                             [switches = 2] [resizes = 0] [modes = 0] [end = 0] [nr = 0] [scaling = -]
//                             [drs = -] [create = -] [memory = 0]
//
// memory: this many allocations are refused in the first CreateFeature, as without memory (no_memory.h). All of them
// (1000000): OpenRR does not start, and 11 s later the feature is released and made again, on OpenRR. One, with an
// Output Scaling over the output size (scaling = the output size): OpenRR is made without it.
//
// scaling: the size OpenRR has to write with the ini's [OutputScaling], as WxH. Then, over the output size, it is switched off in
// the config with the feature running, as the menu does from another thread, and OpenRR has to go on at the scene's
// output size.
//
// drs: WxH, dynamic resolution from the scene's frame 8 on, drs_sizes.h (use end). create: WxH, the render size the
// feature is made with. A switch then makes it again with the render size of that moment. The last frame of a phase has
// to be that of a run without create.
//
// end: a phase shows the scene's first frame, with Reset, until the kernels run, then <end> frames of the scene, so
// two runs end on the same picture whatever time the kernels took. The scene starts a multiple of 8 frames after the
// one the network was first seen ready on: OpenRR's output then repeats from run to run (mochizuki's on top of it
// in some runs only). nr 1: a phase also waits until mochizuki on the denoised image
// (NrOnDenoised=display) has run for as many frames (tools\test-openrr-denoised-reshade.cmd).
//
// The folder holds OptiScaler.dll + .pdb, OptiScaler.ini ([OpenNR-RR] Enabled=true, NrOnDenoised=off), the runtime
// (OpenNrRrRuntime.dll) and opennr-rr\ (shaders, shaders-aco, aco, nvngx_dlssd.dll). Exit code 0 when every phase
// took. Outputs: <out dir>\<phase>_f####.rgba16f, the last frame of each phase (none when <out dir> is -).
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <dbghelp.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssd.h>

#include "../OptiScaler/upscalers/opennr_rr/opennr_rr_api.h"
#include "opti_config.h"
#include "drs_sizes.h"
#include "no_memory.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dbghelp.lib")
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

static std::vector<uint8_t> read_file(const std::string& p)
{
    std::ifstream f(p, std::ios::binary);
    if (!f)
        throw std::runtime_error("cannot open " + p);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), {});
}

static void* symbol(HMODULE module, const wchar_t* name)
{
    static bool loaded = false;
    if (!loaded)
    {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(module, path, MAX_PATH);
        std::wstring dir(path);
        dir.resize(dir.find_last_of(L'\\'));
        if (!SymInitializeW(GetCurrentProcess(), dir.c_str(), FALSE) ||
            !SymLoadModuleExW(GetCurrentProcess(), nullptr, path, nullptr, (DWORD64) module, 0, nullptr, 0))
            throw std::runtime_error("OptiScaler symbols not loaded (OptiScaler.pdb beside it?)");
        loaded = true;
    }
    std::vector<BYTE> storage(sizeof(SYMBOL_INFOW) + MAX_SYM_NAME * sizeof(wchar_t));
    auto s = (SYMBOL_INFOW*) storage.data();
    s->SizeOfStruct = sizeof(SYMBOL_INFOW);
    s->MaxNameLen = MAX_SYM_NAME;
    if (!SymFromNameW(GetCurrentProcess(), name, s))
        throw std::runtime_error("symbol not found in OptiScaler.pdb");
    return (void*) s->Address;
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
    if (argc < 3)
    {
        fprintf(stderr, "usage: openrr_compiler_smoke <scene dir> <out dir> [frames after ready] [max frames]\n");
        return 2;
    }

    try
    {
        const std::string scene = argv[1], outdir = argv[2];
        const int after = argc > 3 ? atoi(argv[3]) : 8, maxFrames = argc > 4 ? atoi(argv[4]) : 600;
        const int switches = argc > 5 ? atoi(argv[5]) : 2, resizes = argc > 6 ? atoi(argv[6]) : 0;
        const int modes = argc > 7 ? atoi(argv[7]) : 0;
        const uint32_t end = argc > 8 ? atoi(argv[8]) : 0;
        const bool nr = argc > 9 && atoi(argv[9]) != 0;
        uint32_t tw = 0, th = 0;
        const bool scaling = argc > 10 && sscanf_s(argv[10], "%ux%u", &tw, &th) == 2;
        DrsSizes drs;
        uint32_t cw = 0, ch = 0;
        if (argc > 11 && sscanf_s(argv[11], "%ux%u", &drs.w, &drs.h) == 2)
            drs.from = 8;
        const bool created = argc > 12 && sscanf_s(argv[12], "%ux%u", &cw, &ch) == 2;
        const int memory = argc > 13 ? atoi(argv[13]) : 0;
        // the scene's sizes and frame count, from sequence.json (no JSON parser needed for three numbers)
        const std::string seq(reinterpret_cast<const char*>(read_file(scene + "/sequence.json").data()));
        auto pair = [&](const char* key, uint32_t& a, uint32_t& b)
        {
            const size_t at = seq.find(key);
            if (at == std::string::npos || sscanf_s(seq.c_str() + seq.find('[', at), "[ %u , %u", &a, &b) != 2)
                throw std::runtime_error(std::string("sequence.json: ") + key);
        };
        uint32_t rw, rh, ow, oh, nf = 0;
        pair("\"render_size\"", rw, rh);
        pair("\"output_size\"", ow, oh);
        sscanf_s(seq.c_str() + seq.find(':', seq.find("\"frame_count\"")) + 1, "%u", &nf);
        if (!nf)
            throw std::runtime_error("sequence.json: frame_count");

        HMODULE opti = LoadLibraryW(L"OptiScaler.dll");
        if (!opti)
            throw std::runtime_error("OptiScaler.dll did not load");
        auto init = (NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Init");
        auto alloc = (decltype(&NVSDK_NGX_D3D12_AllocateParameters)) GetProcAddress(opti, "NVSDK_NGX_D3D12_AllocateParameters");
        auto create = (decltype(&NVSDK_NGX_D3D12_CreateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_CreateFeature");
        auto evaluate = (decltype(&NVSDK_NGX_D3D12_EvaluateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_EvaluateFeature");
        auto release = (decltype(&NVSDK_NGX_D3D12_ReleaseFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_ReleaseFeature");
        auto shutdown = (decltype(&NVSDK_NGX_D3D12_Shutdown1)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Shutdown1");
        if (!init || !alloc || !create || !evaluate || !release || !shutdown)
            throw std::runtime_error("OptiScaler.dll lacks the NGX D3D12 exports");
        auto setCompiler = (void (*)(uint32_t, unsigned int)) symbol(opti, L"OpenNrRr::SetCompiler");
        auto info = (bool (*)(OnrRrInfo&)) symbol(opti, L"OpenNrRr::Info");
        auto acoMissing = (const std::string& (*) ()) symbol(opti, L"OpenNrRr::AcoMissing");
        auto setMode = modes ? (void (*)(const char*)) symbol(opti, L"OpenNrRr::SetMode") : nullptr;
        auto fastState = (int (*)()) symbol(opti, L"OpenNrRr::FastModeState");
        auto nrStatus = nr ? (std::string (*)()) symbol(opti, L"OpenNrRr::DenoisedNrStatus") : nullptr;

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
        // a swapchain first, as a game has: OptiScaler makes the command lists split proxies (what OpenRR records
        // into) only once one exists
        WNDCLASSW wc {};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"openrr_compiler_smoke";
        RegisterClassW(&wc);
        HWND wnd = CreateWindowW(wc.lpszClassName, L"openrr_compiler_smoke", WS_OVERLAPPEDWINDOW, 0, 0, 320, 180, nullptr,
                                 nullptr, wc.hInstance, nullptr);
        DXGI_SWAP_CHAIN_DESC1 sd {};
        sd.Width = 320, sd.Height = 180, sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.SampleDesc = { 1, 0 };
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = 2, sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        IDXGISwapChain1* sc = nullptr;
        check(f->CreateSwapChainForHwnd(q, wnd, &sd, nullptr, nullptr, &sc), "swapchain");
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
                throw std::runtime_error("GPU wait over 30 s");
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
        struct Guide
        {
            const char* key;
            const char* dir;
            uint32_t w, h, bpp;
            DXGI_FORMAT format;
            ID3D12Resource* t = nullptr;
            uint64_t offset = 0;
        };
        std::vector<Guide> guides = {
            { NVSDK_NGX_Parameter_Color, "color", rw, rh, 8, DXGI_FORMAT_R16G16B16A16_FLOAT },
            { NVSDK_NGX_Parameter_Depth, "depth", rw, rh, 4, DXGI_FORMAT_R32_FLOAT },
            { NVSDK_NGX_Parameter_MotionVectors, "motion_vectors", rw, rh, 4, DXGI_FORMAT_R16G16_FLOAT },
            { NVSDK_NGX_Parameter_ExposureTexture, "exposure", 1, 1, 4, DXGI_FORMAT_R32_FLOAT },
            { NVSDK_NGX_Parameter_GBuffer_Normals, "normals", rw, rh, 8, DXGI_FORMAT_R16G16B16A16_FLOAT },
            { NVSDK_NGX_Parameter_GBuffer_Roughness, "roughness", rw, rh, 2, DXGI_FORMAT_R16_FLOAT },
            { "DLSS.Input.DiffuseAlbedo", "diffuse_albedo", rw, rh, 4, DXGI_FORMAT_R8G8B8A8_UNORM },
            { "DLSS.Input.SpecularAlbedo", "specular_albedo", rw, rh, 4, DXGI_FORMAT_R8G8B8A8_UNORM },
        };
        uint64_t total = 0;
        for (auto& g : guides)
        {
            g.t = tex(g.w, g.h, g.format, SRV);
            g.offset = total;
            total = (total + ((uint64_t(g.w) * g.bpp + 255) & ~255ull) * g.h + 511) & ~511ull;
        }
        // the scene's output size and 5/6 of it, for the resizes
        const uint32_t sizes[2][2] = { { ow, oh }, { std::max(rw, ow * 5 / 6 & ~1u), std::max(rh, oh * 5 / 6 & ~1u) } };
        ID3D12Resource *outs[2], *rbs[2];
        for (int k = 0; k < 2; ++k)
        {
            outs[k] = tex(sizes[k][0], sizes[k][1], DXGI_FORMAT_R16G16B16A16_FLOAT, UAV);
            rbs[k] = buf(uint64_t((sizes[k][0] * 8 + 255) & ~255u) * sizes[k][1], D3D12_HEAP_TYPE_READBACK,
                         D3D12_RESOURCE_STATE_COPY_DEST);
        }
        ID3D12Resource* out = outs[0];
        ID3D12Resource* rb = rbs[0];
        uint32_t opitch = (ow * 8 + 255) & ~255u;
        ID3D12Resource* up = buf(total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        IDXGIAdapter3* ad3 = nullptr;
        ad->QueryInterface(IID_PPV_ARGS(&ad3));
        auto vramMb = [&]
        {
            DXGI_QUERY_VIDEO_MEMORY_INFO vi {};
            if (ad3)
                ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vi);
            return double(vi.CurrentUsage) / (1 << 20);
        };

        auto upload = [&](const Guide& g, const std::vector<uint8_t>& data)
        {
            const uint32_t pitch = (g.w * g.bpp + 255) & ~255u;
            uint8_t* m = nullptr;
            check(up->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map");
            for (uint32_t y = 0; y < g.h; ++y)
                memcpy(m + g.offset + uint64_t(y) * pitch, data.data() + uint64_t(y) * g.w * g.bpp, size_t(g.w) * g.bpp);
            up->Unmap(0, nullptr);
            D3D12_RESOURCE_BARRIER b = tr(g.t, SRV, D3D12_RESOURCE_STATE_COPY_DEST);
            cl->ResourceBarrier(1, &b);
            D3D12_RESOURCE_DESC rd = g.t->GetDesc();
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp {};
            dev->GetCopyableFootprints(&rd, 0, 1, g.offset, &fp, nullptr, nullptr, nullptr);
            fp.Footprint.RowPitch = pitch;
            D3D12_TEXTURE_COPY_LOCATION from { up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
            from.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION to { g.t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cl->ResourceBarrier(1, &b);
        };

        ngx(init(0x5e5e, L".", dev, NVSDK_NGX_Version_API), "NVSDK_NGX_D3D12_Init");
        NVSDK_NGX_Parameter* p = nullptr;
        ngx(alloc(&p), "AllocateParameters");
        p->Set(NVSDK_NGX_Parameter_Width, created ? cw : rw);
        p->Set(NVSDK_NGX_Parameter_Height, created ? ch : rh);
        p->Set(NVSDK_NGX_Parameter_OutWidth, ow);
        p->Set(NVSDK_NGX_Parameter_OutHeight, oh);
        p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) NVSDK_NGX_PerfQuality_Value_MaxQuality);
        p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
               (int) (NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes));
        p->Set(NVSDK_NGX_Parameter_DLSS_Denoise_Mode, (int) NVSDK_NGX_DLSS_Denoise_Mode_DLUnified);
        p->Set(NVSDK_NGX_Parameter_DLSS_Roughness_Mode, (int) NVSDK_NGX_DLSS_Roughness_Mode_Unpacked);
        p->Set(NVSDK_NGX_Parameter_Use_HW_Depth, (int) NVSDK_NGX_DLSS_Depth_Type_Linear);
        NVSDK_NGX_Handle* handle = nullptr;
        if (memory > 0)
            NoMemory::Device(dev), NoMemory::Refuse(memory);
        ngx(create(cl, NVSDK_NGX_Feature_RayReconstruction, p, &handle), "CreateFeature");
        submit();
        // the Vulkan bridge allocates in the first frame, not in Create. The provider after OpenRR gets its memory
        OnrRrInfo made {};
        const bool bridge = memory > 0 && info(made) && made.backend == ONR_RR_BACKEND_VULKAN;
        for (int i = 0; bridge && memory > 1 && i < 60; ++i)
        {
            p->Set(NVSDK_NGX_Parameter_Output, out);
            for (const auto& g : guides)
                p->Set(g.key, g.t);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, rw);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, rh);
            p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
            p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
            evaluate(cl, handle, p, nullptr);
            submit();
            if (NoMemory::refused > 0)
                NoMemory::left = 0;
            Sleep(16);
        }
        if (memory > 0)
            NoMemory::Refuse(0), printf("CreateFeature: %d allocations refused\n", NoMemory::refused);
        if (memory > 1)
        {
            Sleep(11000);
            ngx(release(handle), "ReleaseFeature");
            ngx(create(cl, NVSDK_NGX_Feature_RayReconstruction, p, &handle), "CreateFeature with memory");
            submit();
        }
        printf("feature created, handle %u; ACO files: %s\n", handle->Id, acoMissing().empty() ? "there" : acoMissing().c_str());

        uint32_t frame = 0;
        // want: 1 the ACO set (GetInfo compiler 1 or 2), 0 LLPC; mode: the fast mode state asked for (0 Legacy, 1 New),
        // -1 any
        auto run = [&](const char* phase, uint32_t want, int mode = -1) -> bool
        {
            int readyFrames = -1, nrFrames = 0, refusedFrames = 0;
            int64_t start = -1; // end: the frame the scene starts on
            std::string lastNr;
            uint32_t lastCompiler = 99, lastState = 99;
            int lastFast = 99;
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < maxFrames; ++i, ++frame)
            {
                const uint32_t sf = end == 0 ? frame % nf : start < 0 ? 0 : uint32_t(frame - start) % nf;
                char n[32];
                snprintf(n, sizeof n, "/%04u.raw", sf);
                for (const auto& g : guides)
                {
                    // a static guide (the exposure) has only its first frame
                    const std::string file = scene + "/" + g.dir + n;
                    upload(g, read_file(GetFileAttributesA(file.c_str()) != INVALID_FILE_ATTRIBUTES
                                            ? file
                                            : scene + "/" + g.dir + "/0000.raw"));
                }
                for (const auto& g : guides)
                    p->Set(g.key, g.t);
                p->Set(NVSDK_NGX_Parameter_Output, out);
                p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, 0.0f);
                p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.0f);
                p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
                p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
                p->Set(NVSDK_NGX_Parameter_Reset, sf == 0 || drs.starts(sf) ? 1 : 0);
                uint32_t sw = rw, sh = rh;
                drs.at(sf, rw, rh, sw, sh);
                p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, sw);
                p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, sh);
                p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
                p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
                ngx(evaluate(cl, handle, p, nullptr), "EvaluateFeature");

                D3D12_RESOURCE_BARRIER b = tr(out, UAV, D3D12_RESOURCE_STATE_COPY_SOURCE);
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
                sc->Present(0, 0);

                OnrRrInfo in {};
                const bool have = info(in);
                const int fast = fastState();
                if (have && (in.compiler != lastCompiler || in.state != lastState || fast != lastFast))
                {
                    printf("  %s frame %u (+%.1f s): state %u, kernels %s%s%s, mode %d, %s\n", phase, frame,
                           std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), in.state,
                           in.compiler == 2 ? "ACO (Legacy: LLPC)" : in.compiler == 1 ? "ACO" : "LLPC",
                           in.compiler_message[0] ? ", ACO not used: " : "", in.compiler_message, fast, in.message);
                    lastCompiler = in.compiler, lastState = in.state, lastFast = fast;
                }
                if (nrStatus)
                {
                    const std::string status = nrStatus();
                    if (status != lastNr)
                        printf("  %s frame %u: NR on the denoised image: %s\n", phase, frame, status.c_str());
                    lastNr = status;
                    nrFrames = status.ends_with(": running") ? nrFrames + 1 : 0;
                    refusedFrames = status.rfind("not running", 0) == 0 ? refusedFrames + 1 : 0;
                    if (refusedFrames > after)
                    {
                        printf("%s: FAIL, NR on the denoised image %s\n", phase, status.c_str());
                        return false;
                    }
                }
                if (readyFrames < 0 && have && in.state == ONR_RR_STATE_READY && (in.compiler != 0) == (want != 0) &&
                    (mode < 0 || fast == mode))
                    readyFrames = 0;
                const bool settled = readyFrames >= 0 && ++readyFrames > after && (!nrStatus || nrFrames > after);
                if (settled && end != 0 && start < 0)
                    start = readyFrames % 8 == 0 ? int64_t(frame) + 1 : -1;
                else if (settled && (end == 0 || frame - start + 1 == end))
                {
                    uint8_t* m = nullptr;
                    check(rb->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map rb");
                    uint64_t hash = 1469598103934665603ull;
                    char fn[64];
                    snprintf(fn, sizeof fn, "/%s_f%04u.rgba16f", phase, frame);
                    std::ofstream o;
                    if (outdir != "-")
                        o.open(outdir + fn, std::ios::binary);
                    for (uint32_t y = 0; y < oh; ++y)
                    {
                        if (o)
                            o.write(reinterpret_cast<const char*>(m + uint64_t(y) * opitch), std::streamsize(ow) * 8);
                        for (uint32_t x = 0; x < ow * 8; ++x)
                            hash = (hash ^ m[uint64_t(y) * opitch + x]) * 1099511628211ull;
                    }
                    rb->Unmap(0, nullptr);
                    printf("%s: OK at frame %u, output hash %016llx (scene frame %u), %ux%u, process VRAM %.0f MB\n", phase,
                           frame, (unsigned long long) hash, sf, ow, oh, vramMb());
                    if (scaling)
                        printf("%s: OpenRR writes %ux%u, GPU %.3f ms\n", phase, in.output_width, in.output_height,
                               in.gpu_ms_average);
                    ++frame;
                    return true;
                }
            }
            printf("%s: FAIL, the asked kernel set (%s, mode %d) never ran in %d frames\n", phase, want ? "ACO" : "LLPC",
                   mode, maxFrames);
            return false;
        };

        // ACO is the default when its files are there
        uint32_t want = acoMissing().empty() && !bridge ? 1 : 0;
        bool ok = run(want ? "aco" : "llpc", want);
        if (scaling)
        {
            OnrRrInfo in {};
            if (!info(in) || in.output_width != tw || in.output_height != th)
                printf("FAIL: OpenRR writes %ux%u, not %ux%u\n", in.output_width, in.output_height, tw, th), ok = false;
            if (tw > ow)
                SetOptiConfig(opti, L"OutputScalingEnabled", false), ok = run("scaling_off", want) && ok;
            if (tw > ow && (!info(in) || in.output_width != ow || in.output_height != oh))
                printf("FAIL: OpenRR writes %ux%u, not %ux%u\n", in.output_width, in.output_height, ow, oh), ok = false;
        }
        const double vram0 = vramMb();
        double vramMax = vram0;
        char phase[32];
        for (int i = 0; i < switches; ++i)
        {
            want ^= 1;
            setCompiler(want, handle->Id);
            snprintf(phase, sizeof phase, "s%02d_%s", i + 1, want ? "aco" : "llpc");
            ok = run(phase, want) && ok;
            vramMax = std::max(vramMax, vramMb());
        }
        for (int i = 0; i < resizes; ++i)
        {
            const int k = (i + 1) & 1;
            ngx(release(handle), "ReleaseFeature");
            ow = sizes[k][0], oh = sizes[k][1];
            out = outs[k], rb = rbs[k], opitch = (ow * 8 + 255) & ~255u;
            p->Set(NVSDK_NGX_Parameter_OutWidth, ow);
            p->Set(NVSDK_NGX_Parameter_OutHeight, oh);
            ngx(create(cl, NVSDK_NGX_Feature_RayReconstruction, p, &handle), "CreateFeature (resize)");
            submit();
            snprintf(phase, sizeof phase, "r%02d_%ux%u", i + 1, ow, oh);
            ok = run(phase, want) && ok;
            vramMax = std::max(vramMax, vramMb());
        }
        for (int i = 0; i < modes; ++i)
        {
            const bool legacy = (i & 1) == 0;
            setMode(legacy ? "legacy" : "new");
            snprintf(phase, sizeof phase, "m%02d_%s", i + 1, legacy ? "legacy" : "new");
            ok = run(phase, want, legacy ? 0 : 1) && ok;
            vramMax = std::max(vramMax, vramMb());
        }
        printf("process VRAM: %.0f MB after the first phase, at most %.0f MB after the others\n", vram0, vramMax);

        ngx(release(handle), "ReleaseFeature");
        // a feature the runtime retired goes 2 s after its Destroy, also with nothing recording
        Sleep(3000);
        const double vramEnd = vramMb();
        printf("process VRAM 3 s after the last release: %.0f MB\n", vramEnd);
        if (vramEnd > vram0 + 150)
        {
            printf("FAIL: %.0f MB more than after the first phase\n", vramEnd - vram0);
            ok = false;
        }
        shutdown(dev);
        printf(ok ? "ok\n" : "FAIL\n");
        return ok ? 0 : 1;
    }
    catch (const std::exception& e)
    {
        fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
