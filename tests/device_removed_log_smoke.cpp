// A session whose D3D12 device goes away, for what stays in OptiScaler.log and in the logs beside it. No GPU fault:
// ID3D12Device5::RemoveDevice on a device of this process, on WARP. tools\test-device-removed-log.py runs it.
//
//   device_removed_log_smoke.exe remove|clean|crash
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")

static void check(HRESULT hr, const char* what)
{
    if (SUCCEEDED(hr))
        return;
    printf("FAIL: %s 0x%08lX\n", what, (unsigned long) hr);
    exit(2);
}

int main(int argc, char** argv)
{
    const char* mode = argc > 1 ? argv[1] : "remove";
    HMODULE opti = LoadLibraryW(L"OptiScaler.dll");
    if (!opti)
        return printf("FAIL: OptiScaler.dll did not load\n"), 2;
    auto init = (NVSDK_NGX_Result(*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Init");
    auto alloc = (decltype(&NVSDK_NGX_D3D12_AllocateParameters)) GetProcAddress(opti, "NVSDK_NGX_D3D12_AllocateParameters");
    auto create = (decltype(&NVSDK_NGX_D3D12_CreateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_CreateFeature");
    auto release = (decltype(&NVSDK_NGX_D3D12_ReleaseFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_ReleaseFeature");

    IDXGIFactory4* factory = nullptr;
    check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "factory");
    IDXGIAdapter* warp = nullptr;
    check(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "WARP");
    ID3D12Device5* device = nullptr;
    check(D3D12CreateDevice(warp, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "device");
    D3D12_COMMAND_QUEUE_DESC qd {};
    ID3D12CommandQueue* queue = nullptr;
    check(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
    ID3D12CommandAllocator* allocator = nullptr;
    check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "allocator");
    ID3D12GraphicsCommandList* list = nullptr;
    check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list)), "list");

    // never shown
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"device removed", WS_POPUP, 0, 0, 640, 360,
                                  nullptr, nullptr, nullptr, nullptr);
    DXGI_SWAP_CHAIN_DESC1 sd { 640, 360, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, { 1, 0 }, DXGI_USAGE_RENDER_TARGET_OUTPUT, 2,
                               DXGI_SCALING_STRETCH, DXGI_SWAP_EFFECT_FLIP_DISCARD };
    IDXGISwapChain1* swapchain = nullptr;
    check(factory->CreateSwapChainForHwnd(queue, window, &sd, nullptr, nullptr, &swapchain), "swapchain");
    for (int i = 0; i < 3; ++i)
        check(swapchain->Present(0, 0), "present"), Sleep(20);

    if (NVSDK_NGX_Parameter* p = nullptr; init && alloc && create && release)
    {
        init(0x5e5e, L".", device, NVSDK_NGX_Version_API);
        alloc(&p);
        for (int i = 0; i < 2; ++i)
        {
            p->Set(NVSDK_NGX_Parameter_Width, i ? 640u : 320u), p->Set(NVSDK_NGX_Parameter_Height, i ? 360u : 180u);
            p->Set(NVSDK_NGX_Parameter_OutWidth, 640u), p->Set(NVSDK_NGX_Parameter_OutHeight, 360u);
            p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) (i ? NVSDK_NGX_PerfQuality_Value_DLAA : NVSDK_NGX_PerfQuality_Value_MaxPerf));
            p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, (int) NVSDK_NGX_DLSS_Feature_Flags_MVLowRes);
            NVSDK_NGX_Handle* handle = nullptr;
            const auto r = create(list, NVSDK_NGX_Feature_SuperSampling, p, &handle);
            printf("feature %d: 0x%X\n", i, (unsigned) r);
            Sleep(100);
            if (!i && handle)
                release(handle);
        }
    }

    if (!strcmp(mode, "remove"))
    {
        device->RemoveDevice();
        const HRESULT hr = swapchain->Present(0, 0);
        printf("present after RemoveDevice: 0x%08lX\n", (unsigned long) hr);
        fflush(stdout);
        TerminateProcess(GetCurrentProcess(), 3); // as a game's own message box and exit
    }
    if (!strcmp(mode, "crash"))
        *(volatile int*) nullptr = 1;
    fflush(stdout);
    ExitProcess(0);
}
