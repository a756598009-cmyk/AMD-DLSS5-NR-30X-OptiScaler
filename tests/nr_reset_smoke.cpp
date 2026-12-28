// The game's history resets reach the NR's network, whatever the frame they come in: a small D3D12 or D3D11 game that
// drives OptiScaler's NGX exports, with a stand-in for the mochizuki runtime (tests\nr_reset_runtime.cpp) that says on
// which frame's history each frame ran. OptiScaler.dll is dxgi.dll beside the test (tools\test-nr-reset.cmd).
//
//   nr_reset_smoke.exe <d3d12|d3d11> [cut | live | exit <return|exitprocess|inflight|freelibrary>]
//
// live: [DlssNr] Enabled=false; the NR is switched on after 60 frames, as the menu does, and off and on again later.
// cut: [DlssNr] SceneCutReset=true; another picture without a reset has to restart the history within four frames.
// exit: the process ends after 30 frames of NR (tools\test-nr-exit.ps1), and its exit code is the result: 0 when it ended
// in order, 3 when the NR did not run, the exception's otherwise. inflight: with the GPU still on the last frame.
//
// Three rules: no frame runs on a history from before the last reset, none on the history of another view, and none
// on one that is not the frame right before it. A frame evaluated twice keeps the history as well.
// Exit code: the number of failed checks.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define _NO_CVCONST_H
#include <dbghelp.h>
#include "opti_config.h"
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>

#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")

namespace
{
constexpr UINT kRenderW = 960, kRenderH = 540, kOutW = 1920, kOutH = 1080;
int failures = 0;

void Must(HRESULT hr, const char* what)
{
    if (FAILED(hr))
        throw std::runtime_error(std::string(what) + " failed, HRESULT " + std::to_string(unsigned(hr)));
}
void Must(NVSDK_NGX_Result r, const char* what)
{
    if (NVSDK_NGX_FAILED(r))
        throw std::runtime_error(std::string(what) + " failed, NGX " + std::to_string(unsigned(r)));
}

// What a frame does, by default an evaluate of the first view that is submitted.
struct Shot
{
    bool reset = false;
    int view = 0;
    bool offset = false;   // the colour lies at an offset the NR does not take
    bool discard = false;  // the list is thrown away before it is submitted (D3D12)
    bool exposure = true;  // false: without its exposure texture, the upscaler is made again
    int alsoView = -1;     // a second view's evaluate on the same list
    int again = 0;         // the view evaluated twice, the NR refusing the first (1) or the second (2)
    bool between = false;  // with a present between the two, as from another thread
};
struct Played
{
    int view;
    bool reset;
};
std::vector<Played> played;

struct Game
{
    HMODULE opti = nullptr;
    IDXGISwapChain1* swapchain = nullptr;
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* views[2] {};
    virtual ~Game() = default;
    virtual void Frame(const Shot& shot) = 0;
    virtual void InFlight() {}         // a frame the GPU takes a while over, not waited for
    virtual void Paint(int scene) = 0; // the first view's colour

    // Blocks of random brightness, half floats.
    static std::vector<uint16_t> Picture(int scene)
    {
        std::vector<uint16_t> p(size_t(kRenderW) * kRenderH * 4);
        for (UINT y = 0; y < kRenderH; ++y)
            for (UINT x = 0; x < kRenderW; ++x)
            {
                UINT h = (x / 24 * 73856093u) ^ (y / 24 * 19349663u) ^ (UINT(scene) * 83492791u);
                h = (h ^ (h >> 13)) * 1274126177u;
                h ^= h >> 16;
                uint16_t* c = &p[(size_t(y) * kRenderW + x) * 4];
                c[0] = c[1] = c[2] = uint16_t(0x2400 + h % 0x1800); // about 0.016 to 1
                c[3] = 0x3c00;
            }
        return p;
    }

    template <class F> F Export(const char* name)
    {
        auto f = reinterpret_cast<F>(GetProcAddress(opti, name));
        if (!f)
            throw std::runtime_error(std::string("OptiScaler lacks ") + name);
        return f;
    }
    IDXGIAdapter1* Adapter(IDXGIFactory6* f)
    {
        IDXGIAdapter1* a = nullptr;
        for (UINT i = 0;
             f->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)) == S_OK; ++i)
        {
            DXGI_ADAPTER_DESC1 d;
            a->GetDesc1(&d);
            if (d.VendorId == 0x1002)
                return a;
            a->Release();
        }
        throw std::runtime_error("no AMD adapter");
    }
    void Swapchain(IDXGIFactory6* f, IUnknown* presenter)
    {
        WNDCLASSW wc {};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"nr_reset_smoke";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"nr_reset_smoke", WS_OVERLAPPEDWINDOW, 0, 0, 640, 360, nullptr,
                                    nullptr, wc.hInstance, nullptr);
        DXGI_SWAP_CHAIN_DESC1 sd {};
        sd.Width = 640, sd.Height = 360, sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.SampleDesc = { 1, 0 };
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        Must(f->CreateSwapChainForHwnd(presenter, hwnd, &sd, nullptr, nullptr, &swapchain), "CreateSwapChainForHwnd");
    }
    void Present()
    {
        swapchain->Present(0, 0);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            DispatchMessageW(&msg);
    }
    void CreateParams()
    {
        params->Set(NVSDK_NGX_Parameter_Width, kRenderW);
        params->Set(NVSDK_NGX_Parameter_Height, kRenderH);
        params->Set(NVSDK_NGX_Parameter_OutWidth, kOutW);
        params->Set(NVSDK_NGX_Parameter_OutHeight, kOutH);
        params->Set(NVSDK_NGX_Parameter_PerfQualityValue, int(NVSDK_NGX_PerfQuality_Value_MaxPerf));
        params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
                    int(NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes));
    }
    // The frame's own values; its number goes in the vectors' scale (nr_reset_runtime.cpp).
    void FrameParams(const Shot& shot, int view, bool reset, bool repeat)
    {
        if (!repeat)
            played.push_back({ view, reset });
        const int n = int(played.size()) - 1;
        params->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.f + n / 1024.f);
        params->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.f);
        params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, (n % 8) / 8.f - .4375f);
        params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, (n * 3 % 8) / 8.f - .4375f);
        params->Set(NVSDK_NGX_Parameter_Reset, reset ? 1 : 0);
        params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, kRenderW);
        params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, kRenderH);
        const bool refused = shot.offset || shot.again == (repeat ? 2 : 1);
        params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, refused ? 8u : 0u);
        params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0u);
        params->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.f);
        params->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.f);
        params->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, 5.f);
    }
};

struct Game12 : Game
{
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 value = 0;
    ID3D12Resource *colour[2] {}, *depth[2] {}, *motion[2] {}, *output[2] {}, *exposure = nullptr;
    decltype(&NVSDK_NGX_D3D12_EvaluateFeature) evaluate = nullptr;

    ID3D12Resource* Texture(UINT w, UINT h, DXGI_FORMAT format, D3D12_RESOURCE_STATES state)
    {
        D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, format, { 1, 0 },
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
        ID3D12Resource* r = nullptr;
        Must(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r)),
             "texture");
        return r;
    }
    void InFlight() override
    {
        // About 100 ms of copies ahead of the frame
        const auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        D3D12_RESOURCE_BARRIER b[2] {};
        for (int v = 0; v < 2; ++v)
            b[v].Transition = { output[v], 0, uav, v ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE };
        list->ResourceBarrier(2, b);
        for (int i = 0; i < 2000; ++i)
            list->CopyResource(output[1], output[0]);
        for (auto& t : b)
            std::swap(t.Transition.StateBefore, t.Transition.StateAfter);
        list->ResourceBarrier(2, b);
        Evaluate({}, 0, false);
        Must(list->Close(), "Close");
        ID3D12CommandList* l = list;
        queue->ExecuteCommandLists(1, &l);
        Must(queue->Signal(fence, ++value), "Signal");
        std::printf("the GPU is %s the last frame\n", fence->GetCompletedValue() < value ? "still on" : "done with");
    }
    void Submit(bool discard = false)
    {
        Must(list->Close(), "Close");
        if (!discard)
        {
            ID3D12CommandList* l = list;
            queue->ExecuteCommandLists(1, &l);
            Must(queue->Signal(fence, ++value), "Signal");
            HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(value, done);
            if (WaitForSingleObject(done, 20000) != WAIT_OBJECT_0)
                throw std::runtime_error("GPU wait timed out");
            CloseHandle(done);
        }
        Must(allocator->Reset(), "allocator Reset");
        Must(list->Reset(allocator, nullptr), "list Reset");
    }
    Game12()
    {
        IDXGIFactory6* f = nullptr;
        Must(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        opti = GetModuleHandleW(L"dxgi.dll");
        Must(D3D12CreateDevice(Adapter(f), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
        Must(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
        Swapchain(f, queue);
        Must(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "allocator");
        Must(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list)),
             "list");
        Must(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        for (int i = 0; i < 3; ++i)
            Present();
        const auto srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        for (int v = 0; v < 2; ++v)
        {
            colour[v] = Texture(kRenderW, kRenderH, DXGI_FORMAT_R16G16B16A16_FLOAT, srv);
            depth[v] = Texture(kRenderW, kRenderH, DXGI_FORMAT_R32_FLOAT, srv);
            motion[v] = Texture(kRenderW, kRenderH, DXGI_FORMAT_R16G16_FLOAT, srv);
            output[v] = Texture(kOutW, kOutH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        exposure = Texture(1, 1, DXGI_FORMAT_R32_FLOAT, srv);
        using Init = NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version);
        Must(Export<Init>("NVSDK_NGX_D3D12_Init")(0x5e5e, L".", device, NVSDK_NGX_Version_API), "Init");
        Must(Export<decltype(&NVSDK_NGX_D3D12_AllocateParameters)>("NVSDK_NGX_D3D12_AllocateParameters")(&params),
             "AllocateParameters");
        evaluate = Export<decltype(evaluate)>("NVSDK_NGX_D3D12_EvaluateFeature");
        for (auto& v : views)
        {
            CreateParams();
            Must(Export<decltype(&NVSDK_NGX_D3D12_CreateFeature)>("NVSDK_NGX_D3D12_CreateFeature")(
                     list, NVSDK_NGX_Feature_SuperSampling, params, &v),
                 "CreateFeature");
            Submit();
        }
    }
    void Paint(int scene) override
    {
        const auto picture = Picture(scene);
        constexpr UINT pitch = kRenderW * 8;
        static_assert(pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0);
        D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_BUFFER, 0, UINT64(pitch) * kRenderH, 1, 1, 1,
                                 DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
        ID3D12Resource* upload = nullptr;
        Must(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(&upload)),
             "upload");
        void* m = nullptr;
        Must(upload->Map(0, nullptr, &m), "Map");
        memcpy(m, picture.data(), size_t(pitch) * kRenderH);
        upload->Unmap(0, nullptr);
        D3D12_RESOURCE_BARRIER b { D3D12_RESOURCE_BARRIER_TYPE_TRANSITION };
        b.Transition = { colour[0], 0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST };
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION to { colour[0], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX },
            from { upload, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
        from.PlacedFootprint = { 0, { DXGI_FORMAT_R16G16B16A16_FLOAT, kRenderW, kRenderH, 1, pitch } };
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list->ResourceBarrier(1, &b);
        Submit();
        upload->Release();
    }
    void Evaluate(const Shot& shot, int view, bool reset, bool repeat = false)
    {
        FrameParams(shot, view, reset, repeat);
        params->Set(NVSDK_NGX_Parameter_Color, colour[view]);
        params->Set(NVSDK_NGX_Parameter_Depth, depth[view]);
        params->Set(NVSDK_NGX_Parameter_MotionVectors, motion[view]);
        params->Set(NVSDK_NGX_Parameter_Output, output[view]);
        params->Set(NVSDK_NGX_Parameter_ExposureTexture, shot.exposure ? exposure : nullptr);
        evaluate(list, views[view], params, nullptr);
    }
    void Frame(const Shot& shot) override
    {
        Evaluate(shot, shot.view, shot.reset);
        if (shot.between)
            Present();
        if (shot.again)
            Evaluate(shot, shot.view, shot.reset, true);
        if (shot.alsoView >= 0)
            Evaluate(shot, shot.alsoView, false);
        Submit(shot.discard);
        Present();
    }
};

struct Game11 : Game
{
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    ID3D11Texture2D *colour[2] {}, *depth[2] {}, *motion[2] {}, *output[2] {}, *exposure = nullptr;
    decltype(&NVSDK_NGX_D3D11_EvaluateFeature) evaluate = nullptr;

    ID3D11Texture2D* Texture(UINT w, UINT h, DXGI_FORMAT format)
    {
        const D3D11_TEXTURE2D_DESC td { w, h, 1, 1, format, { 1, 0 }, D3D11_USAGE_DEFAULT,
                                        D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
        ID3D11Texture2D* t = nullptr;
        Must(device->CreateTexture2D(&td, nullptr, &t), "texture");
        return t;
    }
    Game11()
    {
        IDXGIFactory6* f = nullptr;
        Must(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        opti = GetModuleHandleW(L"dxgi.dll");
        const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
        Must(D3D11CreateDevice(Adapter(f), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device,
                               nullptr, &context),
             "D3D11CreateDevice");
        Swapchain(f, device);
        for (int i = 0; i < 3; ++i)
            Present();
        for (int v = 0; v < 2; ++v)
        {
            colour[v] = Texture(kRenderW, kRenderH, DXGI_FORMAT_R16G16B16A16_FLOAT);
            depth[v] = Texture(kRenderW, kRenderH, DXGI_FORMAT_R32_FLOAT);
            motion[v] = Texture(kRenderW, kRenderH, DXGI_FORMAT_R16G16_FLOAT);
            output[v] = Texture(kOutW, kOutH, DXGI_FORMAT_R16G16B16A16_FLOAT);
        }
        exposure = Texture(1, 1, DXGI_FORMAT_R32_FLOAT);
        using Init = NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D11Device*, NVSDK_NGX_Version);
        Must(Export<Init>("NVSDK_NGX_D3D11_Init")(0x5e5e, L".", device, NVSDK_NGX_Version_API), "Init");
        Must(Export<decltype(&NVSDK_NGX_D3D11_AllocateParameters)>("NVSDK_NGX_D3D11_AllocateParameters")(&params),
             "AllocateParameters");
        evaluate = Export<decltype(evaluate)>("NVSDK_NGX_D3D11_EvaluateFeature");
        for (auto& v : views)
        {
            CreateParams();
            Must(Export<decltype(&NVSDK_NGX_D3D11_CreateFeature)>("NVSDK_NGX_D3D11_CreateFeature")(
                     context, NVSDK_NGX_Feature_SuperSampling, params, &v),
                 "CreateFeature");
        }
    }
    void Paint(int scene) override
    {
        context->UpdateSubresource(colour[0], 0, nullptr, Picture(scene).data(), kRenderW * 8, 0);
    }
    void Evaluate(const Shot& shot, int view, bool reset, bool repeat = false)
    {
        FrameParams(shot, view, reset, repeat);
        params->Set(NVSDK_NGX_Parameter_Color, static_cast<ID3D11Resource*>(colour[view]));
        params->Set(NVSDK_NGX_Parameter_Depth, static_cast<ID3D11Resource*>(depth[view]));
        params->Set(NVSDK_NGX_Parameter_MotionVectors, static_cast<ID3D11Resource*>(motion[view]));
        params->Set(NVSDK_NGX_Parameter_Output, static_cast<ID3D11Resource*>(output[view]));
        params->Set(NVSDK_NGX_Parameter_ExposureTexture,
                    static_cast<ID3D11Resource*>(shot.exposure ? exposure : nullptr));
        evaluate(context, views[view], params, nullptr);
    }
    void Frame(const Shot& shot) override
    {
        Evaluate(shot, shot.view, shot.reset);
        if (shot.between)
            Present();
        if (shot.again)
            Evaluate(shot, shot.view, shot.reset, true);
        if (shot.alsoView >= 0)
            Evaluate(shot, shot.alsoView, false);
        Present();
    }
};

int (*stubFrame)(int, int*) = nullptr;
void (*stubRefuse)(int, int) = nullptr;

// Plays the scenario between frames that ran with the history of the frame before, and holds its frames to the rules.
// keeps: no frame of the play may restart the history either.
void Scenario(Game& game, const char* name, const std::function<void()>& play, bool keeps = false)
{
    const auto settle = [&]
    {
        const ULONGLONG until = GetTickCount64() + 8000;
        for (int streak = 0; streak < 8 && GetTickCount64() < until;)
        {
            game.Frame({});
            int history = -1;
            streak = stubFrame && stubFrame(int(played.size()) - 1, &history) == 2 ? streak + 1 : 0;
            if (!stubFrame)
                if (HMODULE stub = GetModuleHandleW(L"MochizukiNrRuntime.dll"))
                {
                    stubFrame = reinterpret_cast<decltype(stubFrame)>(GetProcAddress(stub, "NrStubFrame"));
                    stubRefuse = reinterpret_cast<decltype(stubRefuse)>(GetProcAddress(stub, "NrStubRefuse"));
                }
            if (streak == 8)
                return true;
        }
        return false;
    };
    if (!settle())
    {
        std::printf("FAIL %s: the NR does not run on the frames before it\n", name);
        ++failures;
        return;
    }
    const int from = int(played.size());
    play();
    const int end = int(played.size());
    for (int i = 0; i < 12; ++i)
        game.Frame({});
    int stale = 0, other = 0, skipped = 0, ran = 0, restarts = 0;
    std::string first;
    for (int n = from; n < int(played.size()); ++n)
    {
        int history = -1;
        const int state = stubFrame(n, &history);
        ran += state != 0;
        restarts += n < end && state != 2;
        if (state != 2)
            continue;
        int cut = -1, before = -1;
        for (int k = n; k >= 0 && cut < 0; --k)
            if (played[k].view == played[n].view && played[k].reset)
                cut = k;
        for (int k = n - 1; k >= 0 && before < 0; --k)
            if (played[k].view == played[n].view)
                before = k;
        const char* why = history < cut                                ? (++stale, "from before the reset")
                          : played[history].view != played[n].view     ? (++other, "of the other view")
                          : history != before                          ? (++skipped, "from before frames without NR")
                                                                       : nullptr;
        if (why && first.empty())
            first = "; frame +" + std::to_string(n - from) + " ran on the history of frame " +
                    std::to_string(history - from) + ", " + why;
    }
    const bool ok = !stale && !other && !skipped && !(keeps && restarts);
    failures += !ok;
    std::printf("%s %s: %d frames of play, %d ran in all; on a history from before a reset %d, of another view %d, "
                "from before skipped frames %d; %d frames of play without a history%s\n",
                ok ? "PASS" : "FAIL", name, end - from, ran, stale, other, skipped, restarts, first.c_str());
    std::fflush(stdout);
}
} // namespace

int main(int argc, char** argv)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    const std::string api = argc > 1 ? argv[1] : "";
    try
    {
        const auto game = api == "d3d11" ? std::unique_ptr<Game>(new Game11) : std::unique_ptr<Game>(new Game12);
        Game& g = *game;
        if (argc > 3 && !strcmp(argv[2], "exit"))
        {
            const std::string how = argv[3];
            int ran = 0;
            for (const ULONGLONG until = GetTickCount64() + 15000; ran < 30 && GetTickCount64() < until;)
            {
                g.Frame({});
                HMODULE stub = GetModuleHandleW(L"MochizukiNrRuntime.dll");
                if (!stub)
                    stub = GetModuleHandleW(L"LmxxfNrRuntime.dll");
                if (stub)
                    ran = reinterpret_cast<int (*)()>(GetProcAddress(stub, "NrStubFrames"))();
            }
            std::printf("NR ran on %d frames\n", ran);
            if (ran < 30)
                TerminateProcess(GetCurrentProcess(), 3);
            if (how == "inflight")
                g.InFlight();
            if (how == "freelibrary")
            {
                for (int i = 0; i < 20; ++i)
                    FreeLibrary(g.opti);
                std::printf("OptiScaler is %s after FreeLibrary\n", GetModuleHandleW(L"dxgi.dll") ? "still loaded" : "gone");
            }
            std::fflush(stdout);
            if (how == "exitprocess" || how == "inflight")
                ExitProcess(0);
            return 0;
        }
        if (argc > 2 && !strcmp(argv[2], "cut"))
        {
            g.Paint(0);
            for (int scene = 1; scene <= 4; ++scene)
            {
                Scenario(g, "another picture without a reset", [&] { g.Paint(scene); });
                int restarts = 0, last = 0;
                for (int n = int(played.size()) - 12; n < int(played.size()); ++n)
                {
                    int history = -1;
                    if (stubFrame && stubFrame(n, &history) == 1)
                        ++restarts, last = n - (int(played.size()) - 12);
                }
                const bool ok = restarts == 1 && last <= 4;
                failures += !ok;
                std::printf("%s %d restarts, the last %d frames after the picture changed\n", ok ? "PASS" : "FAIL",
                            restarts, last);
            }
            std::printf("%s (%d failed)\n", failures ? "FAILED" : "PASSED", failures);
            std::fflush(stdout);
            TerminateProcess(GetCurrentProcess(), UINT(failures));
        }
        const bool live = argc > 2 && !strcmp(argv[2], "live");
        if (live)
        {
            for (int i = 0; i < 60; ++i)
                g.Frame({});
            if (GetModuleHandleW(L"MochizukiNrRuntime.dll"))
                throw std::runtime_error("the NR runs before it is switched on");
            SetOptiConfig(g.opti, L"DlssNrEnabled", true);
            Scenario(g, "switched on during the game", [] {}, true);
            if (failures)
                throw std::runtime_error("the NR does not run");
            const auto frames = reinterpret_cast<int (*)()>(
                GetProcAddress(GetModuleHandleW(L"MochizukiNrRuntime.dll"), "NrStubFrames"));
            SetOptiConfig(g.opti, L"DlssNrEnabled", false);
            const int ran = frames();
            for (int i = 0; i < 60; ++i)
                g.Frame({});
            const bool off = frames() == ran;
            failures += !off;
            std::printf("%s switched off: the NR ran on %d of 60 frames\n", off ? "PASS" : "FAIL", frames() - ran);
            SetOptiConfig(g.opti, L"DlssNrEnabled", true);
        }
        Scenario(g, "a reset on a frame NR runs on", [&] { g.Frame({ .reset = true }); });
        Scenario(g, "a reset while the network is being built",
                 [&]
                 {
                     const int n = int(played.size());
                     stubRefuse(n, n + 3);
                     g.Frame({});
                     g.Frame({ .reset = true });
                     g.Frame({});
                 });
        Scenario(g, "a reset on a frame with an offset colour", [&] { g.Frame({ .reset = true, .offset = true }); });
        Scenario(g, "a frame with an offset colour, no reset", [&] { g.Frame({ .offset = true }); });
        if (api == "d3d12")
            Scenario(g, "a reset on a list thrown away", [&] { g.Frame({ .reset = true, .discard = true }); });
        Scenario(g, "two views in turn",
                 [&]
                 {
                     for (int i = 0; i < 12; ++i)
                         g.Frame({ .view = i & 1 });
                 });
        Scenario(g, "two views on one list, a reset on the second frame",
                 [&]
                 {
                     for (int i = 0; i < 12; ++i)
                         g.Frame({ .reset = i == 1, .alsoView = 1 });
                 });
        for (const bool between : { false, true })
            for (int refused = 1; refused <= 2; ++refused)
                Scenario(
                    g,
                    (std::string("a frame evaluated twice") + (between ? ", a present between them" : "") +
                     (refused == 1 ? ", NR on the second" : ", NR on the first"))
                        .c_str(),
                    [&]
                    {
                        for (int i = 0; i < 12; ++i)
                            g.Frame({ .again = refused, .between = between });
                    },
                    true);
        Scenario(g, "a reset while the upscaler is made again",
                 [&]
                 {
                     g.Frame({ .exposure = false });
                     g.Frame({ .reset = true, .exposure = false });
                     g.Frame({ .exposure = false });
                     g.Frame({ .exposure = false });
                 });
        // Only a native D3D12 game has NR after the upscaler (Backend::MochizukiPlacementNow).
        char place[16] {};
        GetPrivateProfileStringA("DlssNr", "MochizukiPlacement", "", place, sizeof place, ".\\OptiScaler.ini");
        const HMODULE stub = GetModuleHandleW(L"MochizukiNrRuntime.dll");
        const auto count = [&](const char* name) { return reinterpret_cast<int (*)()>(GetProcAddress(stub, name))(); };
        const int ran = count("NrStubFrames"), after = count("NrStubFramesAfterUpscale");
        const bool ok = ran > 0 && after == (api == "d3d12" && !strcmp(place, "after") ? ran : 0);
        failures += !ok;
        std::printf("%s %d of %d frames marked as the upscaler's output\n", ok ? "PASS" : "FAIL", after, ran);
    }
    catch (const std::exception& e)
    {
        std::printf("FAIL %s\n", e.what());
        ++failures;
    }
    std::printf("%s (%d failed)\n", failures ? "FAILED" : "PASSED", failures);
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), UINT(failures));
}
