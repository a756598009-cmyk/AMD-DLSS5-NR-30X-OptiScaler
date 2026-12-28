// NR without upscaling on a half float (scRGB) back buffer, with the stand-in runtime of nr_reset_runtime.cpp, whose
// picture is black: what NR changed is the game's sRGB picture itself, so 0.5 has to end at 0, 4 (above SDR white) at 3
// and -0.25 (a colour outside sRGB) as it was. rgba8 is the control. On a desktop of its own.
// tools\test-dx11-scrgb.cmd builds and runs it.
//
//   dx11_scrgb_smoke.exe half|rgba8
#define NOMINMAX
#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>
#include <DirectXPackedVector.h>
#include <cmath>
#include <cstdio>
#include <string>

using Microsoft::WRL::ComPtr;

int wmain(int argc, wchar_t** argv)
{
    const bool half = argc > 1 && std::wstring(argv[1]) == L"half";
    SetThreadDesktop(CreateDesktopW(L"OptiScalerScRgbTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr));
    constexpr UINT W = 1280, H = 720;
    const HWND window =
        CreateWindowW(L"STATIC", L"", WS_POPUP | WS_VISIBLE, 0, 0, W, H, nullptr, nullptr, nullptr, nullptr);
    DXGI_SWAP_CHAIN_DESC sd {};
    sd.BufferDesc = { W, H, {}, half ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM };
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.OutputWindow = window;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; // buffer 0 still holds what was shown two frames ago
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11DeviceContext1> context1;
    ComPtr<IDXGISwapChain> swap;
    ComPtr<ID3D11Texture2D> back, copy;
    ComPtr<ID3D11RenderTargetView> target;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
                                             D3D11_SDK_VERSION, &sd, &swap, &device, nullptr, &context)) ||
        FAILED(context.As(&context1)) || FAILED(swap->GetBuffer(0, IID_PPV_ARGS(&back))) ||
        FAILED(device->CreateRenderTargetView(back.Get(), nullptr, &target)))
        return 2;
    D3D11_TEXTURE2D_DESC desc {};
    back->GetDesc(&desc);
    desc.BindFlags = desc.MiscFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &copy)))
        return 2;
    const float drawn[] { 0.5f, 4.f, -0.25f }, expected[] { 0.f, half ? 3.f : 0.f, half ? -0.25f : 0.f };
    float shown[3] {};
    for (int frame = 0; frame < 240; ++frame)
    {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
            DispatchMessageW(&message);
        D3D11_MAPPED_SUBRESOURCE map {};
        context->CopyResource(copy.Get(), back.Get());
        if (frame > 1 && SUCCEEDED(context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &map)))
        {
            for (UINT i = 0; i < 3; ++i)
            {
                const auto texel = static_cast<const BYTE*>(map.pData) + H / 2 * map.RowPitch +
                                   (W * (2 * i + 1) / 6) * (half ? 8 : 4);
                shown[i] = half ? DirectX::PackedVector::XMConvertHalfToFloat(*reinterpret_cast<const uint16_t*>(texel))
                                : *texel / 255.f;
            }
            context->Unmap(copy.Get(), 0);
        }
        for (UINT i = 0; i < 3; ++i)
        {
            const float colour[] { drawn[i], drawn[i], drawn[i], 1 };
            const D3D11_RECT part { LONG(W * i / 3), 0, LONG(W * (i + 1) / 3), LONG(H) };
            context1->ClearView(target.Get(), colour, &part, 1);
        }
        if (FAILED(swap->Present(0, 0)))
            return 2;
        Sleep(8);
    }
    int failures = 0;
    for (int i = 0; i < 3; ++i)
    {
        const bool ok = std::abs(shown[i] - expected[i]) < 0.005f;
        failures += !ok;
        std::printf("%s %s: %g drawn, %g shown, %g expected\n", ok ? "PASS" : "FAIL", half ? "half floats" : "RGBA8",
                    drawn[i], shown[i], expected[i]);
    }
    std::fflush(stdout);
    swap.Reset();
    return failures;
}
