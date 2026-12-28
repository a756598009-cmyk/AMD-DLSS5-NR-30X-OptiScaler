// The queue OptiScaler gives the D3D11On12 device RTSS makes to draw on a D3D12 swapchain: the one RTSS asked for while a
// live swapchain presents on it, the current swapchain's when RTSS asks for one whose swapchain is gone. RTSS is an empty
// RTSSHooks64.dll beside the test and nothing is drawn or presented.
//   tools\test-rtss-queue.cmd
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11on12.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdio>

using Microsoft::WRL::ComPtr;

static int failures = 0;

static void Check(HRESULT hr, const char* what)
{
    if (SUCCEEDED(hr))
        return;
    printf("%s: %08lX\n", what, hr);
    exit(2);
}

static ULONG References(IUnknown* object)
{
    object->AddRef();
    return object->Release();
}

struct Window
{
    HWND handle = CreateWindowW(L"STATIC", L"rtss queue", WS_POPUP, 0, 0, 640, 360, nullptr, nullptr, nullptr, nullptr);
    ComPtr<IDXGISwapChain1> swapchain;

    void Create(IDXGIFactory4* factory, ID3D12CommandQueue* queue)
    {
        DXGI_SWAP_CHAIN_DESC1 desc { .Width = 640, .Height = 360, .Format = DXGI_FORMAT_R8G8B8A8_UNORM };
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        Check(factory->CreateSwapChainForHwnd(queue, handle, &desc, nullptr, nullptr, &swapchain), "swapchain");
    }
};

int main()
{
    if (!LoadLibraryW(L"RTSSHooks64.dll"))
        return printf("no RTSSHooks64.dll\n"), 2;

    ComPtr<IDXGIFactory4> factory;
    ComPtr<ID3D12Device> device;
    Check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "factory");
    Check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "device");

    ComPtr<ID3D12CommandQueue> queues[3];
    D3D12_COMMAND_QUEUE_DESC queueDesc {};
    for (auto& queue : queues)
        Check(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "queue");

    const auto on12 =
        (PFN_D3D11ON12_CREATE_DEVICE) GetProcAddress(LoadLibraryW(L"d3d11.dll"), "D3D11On12CreateDevice");

    const auto expect = [&](const char* what, int asked, int expected)
    {
        ULONG before[3];
        for (int i = 0; i < 3; ++i)
            before[i] = References(queues[i].Get());

        ComPtr<ID3D11Device> d3d11;
        IUnknown* queue = queues[asked].Get();
        Check(on12(device.Get(), D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, &queue, 1, 0, &d3d11, nullptr, nullptr),
              "D3D11On12");

        int got = -1;
        for (int i = 0; i < 3; ++i)
            if (References(queues[i].Get()) > before[i])
                got = i;

        printf("%s: asked for queue %d, got %d, expected %d: %s\n", what, asked, got, expected,
               got == expected ? "PASS" : "FAIL");
        failures += got != expected;
    };

    Window first, second;
    first.Create(factory.Get(), queues[0].Get());
    expect("one swapchain", 0, 0);
    second.Create(factory.Get(), queues[1].Get());
    expect("two swapchains, the second one's", 1, 1);
    expect("two swapchains, the first one's", 0, 0);
    first.swapchain.Reset();
    first.Create(factory.Get(), queues[2].Get());
    expect("first swapchain made again, its old queue", 0, 2);
    expect("first swapchain made again, the second one's", 1, 1);

    printf(failures ? "FAILED\n" : "ALL PASSED\n");
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), failures != 0);
}
