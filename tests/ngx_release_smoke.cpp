// A game that changes resolution releases its DLSS feature with the last frames still on the GPU (Streamline before 2.9
// does): what the upscaler made has to outlive NVSDK_NGX_D3D12_ReleaseFeature, and to be gone a few seconds later.
// Counts the device's live objects with the debug layer; the GPU is idle at the release, so nothing is ever freed under
// it here. OptiScaler.dll is dxgi.dll beside the test (tools\test-ngx-release.cmd).
//
//   ngx_release_smoke.exe <sr|rr>
//
// Exit code: the number of failed checks.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssd.h>

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")

namespace
{
constexpr UINT kOutW = 1920, kOutH = 1080;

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
template <class F> F Export(const char* name)
{
    auto f = reinterpret_cast<F>(GetProcAddress(GetModuleHandleW(L"dxgi.dll"), name));
    if (!f)
        throw std::runtime_error(std::string("OptiScaler lacks ") + name);
    return f;
}

struct Game
{
    ID3D12Device* device = nullptr;
    ID3D12InfoQueue* messages = nullptr;
    ID3D12DebugDevice* debug = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    IDXGISwapChain1* swapchain = nullptr;
    UINT64 value = 0;
    struct Texture
    {
        const char* key;
        UINT w, h;
        DXGI_FORMAT format;
        ID3D12Resource* resource = nullptr;
    };
    std::vector<Texture> textures {
        { NVSDK_NGX_Parameter_Color, 1920, 1080, DXGI_FORMAT_R16G16B16A16_FLOAT },
        { NVSDK_NGX_Parameter_Depth, 1920, 1080, DXGI_FORMAT_R32_FLOAT },
        { NVSDK_NGX_Parameter_MotionVectors, 1920, 1080, DXGI_FORMAT_R16G16_FLOAT },
        { NVSDK_NGX_Parameter_GBuffer_Normals, 1920, 1080, DXGI_FORMAT_R16G16B16A16_FLOAT },
        { NVSDK_NGX_Parameter_GBuffer_Roughness, 1920, 1080, DXGI_FORMAT_R16_FLOAT },
        { "DLSS.Input.DiffuseAlbedo", 1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM },
        { "DLSS.Input.SpecularAlbedo", 1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM },
        { NVSDK_NGX_Parameter_ExposureTexture, 1, 1, DXGI_FORMAT_R32_FLOAT },
        { NVSDK_NGX_Parameter_Output, kOutW, kOutH, DXGI_FORMAT_R16G16B16A16_FLOAT },
    };

    Game()
    {
        ID3D12Debug* layer = nullptr;
        Must(D3D12GetDebugInterface(IID_PPV_ARGS(&layer)), "the D3D12 debug layer (Graphics Tools)");
        layer->EnableDebugLayer();
        IDXGIFactory6* f = nullptr;
        Must(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        IDXGIAdapter1* a = nullptr;
        Must(f->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)), "adapter");
        Must(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
        Must(device->QueryInterface(IID_PPV_ARGS(&messages)), "ID3D12InfoQueue");
        Must(device->QueryInterface(IID_PPV_ARGS(&debug)), "ID3D12DebugDevice");
        messages->SetMessageCountLimit(~0ull);
        D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
        Must(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
        WNDCLASSW wc {};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"ngx_release_smoke";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, wc.lpszClassName, WS_OVERLAPPEDWINDOW, 0, 0, 640, 360, nullptr,
                                    nullptr, wc.hInstance, nullptr);
        DXGI_SWAP_CHAIN_DESC1 sd {};
        sd.Width = 640, sd.Height = 360, sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.SampleDesc = { 1, 0 };
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        Must(f->CreateSwapChainForHwnd(queue, hwnd, &sd, nullptr, nullptr, &swapchain), "CreateSwapChainForHwnd");
        Must(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator)), "allocator");
        Must(device->CreateCommandList(0, qd.Type, allocator, nullptr, IID_PPV_ARGS(&list)), "list");
        Must(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        for (auto& t : textures)
        {
            D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, t.w, t.h, 1, 1, t.format, { 1, 0 },
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
            const bool output = !strcmp(t.key, NVSDK_NGX_Parameter_Output);
            Must(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                 output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                                                        : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                 nullptr, IID_PPV_ARGS(&t.resource)),
                 t.key);
        }
    }
    void Present()
    {
        swapchain->Present(0, 0);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            DispatchMessageW(&msg);
    }
    void Submit()
    {
        Must(list->Close(), "Close");
        ID3D12CommandList* l = list;
        queue->ExecuteCommandLists(1, &l);
        Must(queue->Signal(fence, ++value), "Signal");
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(value, done);
        if (WaitForSingleObject(done, 20000) != WAIT_OBJECT_0)
            throw std::runtime_error("GPU wait timed out");
        CloseHandle(done);
        Must(device->GetDeviceRemovedReason(), "the device");
        Must(allocator->Reset(), "allocator Reset");
        Must(list->Reset(allocator, nullptr), "list Reset");
    }
    // Resources, heaps and pipelines alive on the device
    int Live()
    {
        messages->ClearStoredMessages();
        debug->ReportLiveDeviceObjects(D3D12_RLDO_DETAIL | D3D12_RLDO_IGNORE_INTERNAL);
        int n = 0;
        for (UINT64 i = 0, end = messages->GetNumStoredMessages(); i < end; ++i)
        {
            SIZE_T size = 0;
            messages->GetMessage(i, nullptr, &size);
            std::vector<char> bytes(size);
            auto m = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            if (FAILED(messages->GetMessage(i, m, &size)))
                continue;
            n += m->ID == D3D12_MESSAGE_ID_LIVE_RESOURCE || m->ID == D3D12_MESSAGE_ID_LIVE_HEAP ||
                 m->ID == D3D12_MESSAGE_ID_LIVE_PIPELINESTATE || m->ID == D3D12_MESSAGE_ID_LIVE_DESCRIPTORHEAP;
        }
        messages->ClearStoredMessages();
        return n;
    }
};

int Run(bool rr)
{
    Game g;
    using Init = NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version);
    Must(Export<Init>("NVSDK_NGX_D3D12_Init")(0x5e5e, L".", g.device, NVSDK_NGX_Version_API), "Init");
    NVSDK_NGX_Parameter* p = nullptr;
    Must(Export<decltype(&NVSDK_NGX_D3D12_AllocateParameters)>("NVSDK_NGX_D3D12_AllocateParameters")(&p), "parameters");
    auto create = Export<decltype(&NVSDK_NGX_D3D12_CreateFeature)>("NVSDK_NGX_D3D12_CreateFeature");
    auto evaluate = Export<decltype(&NVSDK_NGX_D3D12_EvaluateFeature)>("NVSDK_NGX_D3D12_EvaluateFeature");
    auto release = Export<decltype(&NVSDK_NGX_D3D12_ReleaseFeature)>("NVSDK_NGX_D3D12_ReleaseFeature");

    auto make = [&](UINT w, UINT h)
    {
        p->Set(NVSDK_NGX_Parameter_Width, w);
        p->Set(NVSDK_NGX_Parameter_Height, h);
        p->Set(NVSDK_NGX_Parameter_OutWidth, kOutW);
        p->Set(NVSDK_NGX_Parameter_OutHeight, kOutH);
        p->Set(NVSDK_NGX_Parameter_PerfQualityValue,
               int(w == kOutW ? NVSDK_NGX_PerfQuality_Value_DLAA : NVSDK_NGX_PerfQuality_Value_MaxQuality));
        p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
               int(NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes));
        p->Set(NVSDK_NGX_Parameter_DLSS_Denoise_Mode, int(NVSDK_NGX_DLSS_Denoise_Mode_DLUnified));
        p->Set(NVSDK_NGX_Parameter_DLSS_Roughness_Mode, int(NVSDK_NGX_DLSS_Roughness_Mode_Unpacked));
        p->Set(NVSDK_NGX_Parameter_Use_HW_Depth, int(NVSDK_NGX_DLSS_Depth_Type_HW));
        NVSDK_NGX_Handle* handle = nullptr;
        Must(create(g.list, rr ? NVSDK_NGX_Feature_RayReconstruction : NVSDK_NGX_Feature_SuperSampling, p, &handle),
             "CreateFeature");
        g.Submit();
        return handle;
    };
    auto play = [&](NVSDK_NGX_Handle* handle, UINT w, UINT h, int frames)
    {
        for (int i = 0; i < frames; ++i)
        {
            for (auto& t : g.textures)
                p->Set(t.key, t.resource);
            p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, (i % 8) / 8.f - .4375f);
            p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, (i * 3 % 8) / 8.f - .4375f);
            p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.f);
            p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.f);
            p->Set(NVSDK_NGX_Parameter_Reset, i == 0 ? 1 : 0);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, w);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, h);
            p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.f);
            p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.f);
            p->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, 16.f);
            Must(evaluate(g.list, handle, p, nullptr), "EvaluateFeature");
            g.Submit();
            g.Present();
        }
    };
    auto rest = [&]
    {
        for (int i = 0; i < 300; ++i)
            g.Present(), Sleep(20);
    };

    // Quality to DLAA and back; what the first round leaves behind for good (shared objects) is not counted
    int failures = 0, before = 0;
    for (int round = 0; round < 3; ++round)
    {
        const UINT w = round % 2 ? 1920 : 1280, h = round % 2 ? 1080 : 720;
        const int empty = g.Live();
        auto handle = make(w, h);
        play(handle, w, h, 20);
        const int made = g.Live();
        Must(release(handle), "ReleaseFeature");
        const int released = g.Live();
        rest();
        const int after = g.Live();
        const bool kept = released >= made, gone = after < made, leaked = round > 0 && after > before;
        std::printf("%s %ux%u: %d objects before, %d with the feature, %d right after its release, %d later: %s\n",
                    kept && gone && !leaked ? "ok  " : "FAIL", w, h, empty, made, released, after,
                    !kept    ? "freed inside ReleaseFeature"
                    : !gone  ? "never freed"
                    : leaked ? "the count grows"
                             : "outlives the release");
        failures += !kept || !gone || leaked;
        before = after;
    }

    // The game's own order: the old feature released, the next one made and evaluated at once
    auto handle = make(1280, 720);
    play(handle, 1280, 720, 5);
    for (int i = 0; i < 6; ++i)
    {
        const UINT w = i % 2 ? 1280 : 1920, h = i % 2 ? 720 : 1080;
        Must(release(handle), "ReleaseFeature");
        handle = make(w, h);
        play(handle, w, h, 5);
    }
    Must(release(handle), "ReleaseFeature");
    rest();
    const int after = g.Live();
    std::printf("%s six changes in a row: %d objects left, %d expected\n", after > before ? "FAIL" : "ok  ", after, before);
    return failures + (after > before);
}
} // namespace

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    try
    {
        return Run(argc > 1 && !strcmp(argv[1], "rr"));
    }
    catch (const std::exception& e)
    {
        std::printf("FAIL %s\n", e.what());
        return 100;
    }
}
