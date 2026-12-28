// The hidden window of the D3D11 frame generation swapchain is the thread's that made it: a game that makes its next
// swapchain on another thread, the first gone, needs a new one. tools\test-x86-bridge.cmd runs it.
#include "../OptiScaler/misc/HiddenWindow.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <cstdio>
#include <thread>

int main()
{
    using Microsoft::WRL::ComPtr;
    HWND first = nullptr;
    std::thread([&] { first = CreateHiddenSwapchainWindow(); }).join();
    const HWND second = CreateHiddenSwapchainWindow();
    ComPtr<ID3D11Device> device;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, nullptr)) ||
        FAILED(device.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))))
        return 2;
    DXGI_SWAP_CHAIN_DESC1 desc { 640, 360, DXGI_FORMAT_R8G8B8A8_UNORM };
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> swap;
    const HRESULT hr = factory->CreateSwapChainForHwnd(device.Get(), second, &desc, nullptr, nullptr, &swap);
    const bool ok = first && second && IsWindow(second) && SUCCEEDED(hr);
    std::printf("%s the hidden window after its thread ended: %p, then %p, swapchain on it %08lX\n",
                ok ? "PASS" : "FAIL", first, second, hr);
    return ok ? 0 : 1;
}
