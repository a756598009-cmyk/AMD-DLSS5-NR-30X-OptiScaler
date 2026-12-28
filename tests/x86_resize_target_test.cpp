// A 32-bit D3D10/11 game leaving fullscreen: IDXGISwapChain::ResizeTarget comes before the window's thread gives its
// frame back, and the client area still ends at the size asked. Built for x86 with the DXGI proxy inside, on WARP; the
// windows are on a desktop of their own, so nothing shows. tools\test-x86-bridge.cmd runs it.
#include "../tools/dx9-x86/proxy_dxgi.cpp"

namespace
{
void Pump()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        DispatchMessageW(&msg);
}
enum class Sized
{
    AtOnce,
    AfterMessage,
    ByTheGame,
};
int Leave(IDXGIFactory4* factory, ID3D11Device* device, Sized sized, UINT width, UINT height, const char* what)
{
    const HWND window = CreateWindowW(L"STATIC", L"", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, 800, 600, nullptr,
                                      nullptr, nullptr, nullptr);
    DXGI_SWAP_CHAIN_DESC desc {};
    desc.BufferDesc = { width, height, {}, DXGI_FORMAT_R8G8B8A8_UNORM };
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 1;
    desc.OutputWindow = window;
    desc.Windowed = TRUE;
    ComPtr<IDXGISwapChain> swap;
    if (FAILED(factory->CreateSwapChain(device, &desc, &swap)))
    {
        std::printf("FAIL no swap chain\n");
        return 1;
    }
    resizeTarget = reinterpret_cast<ResizeTarget>((*reinterpret_cast<void***>(swap.Get()))[14]);
    HookSetFullscreen(swap.Get(), TRUE, nullptr);
    Pump();
    HookSetFullscreen(swap.Get(), FALSE, nullptr);
    if (sized == Sized::AfterMessage)
        Pump();
    if (sized == Sized::ByTheGame)
    {
        RECT rect { 0, 0, LONG(width), LONG(height) };
        AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
        SetWindowPos(window, nullptr, 50, 50, rect.right - rect.left, rect.bottom - rect.top, SWP_NOZORDER);
    }
    else
        HookResizeTarget(swap.Get(), &desc.BufferDesc);
    Pump();
    RECT client {};
    GetClientRect(window, &client);
    const bool ok = client.right == LONG(width) && client.bottom == LONG(height) &&
                    (GetWindowLongPtrW(window, GWL_STYLE) & WS_CAPTION) == WS_CAPTION;
    std::printf("%s %s: client %ldx%ld of %ux%u\n", ok ? "PASS" : "FAIL", what, client.right, client.bottom, width,
                height);
    DestroyWindow(window);
    return !ok;
}
} // namespace

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetThreadDesktop(CreateDesktopW(L"OptiScalerX86ResizeTarget", nullptr, nullptr, 0, GENERIC_ALL, nullptr));
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D11Device> device;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D11CreateDevice(warp.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 &device, nullptr, nullptr)))
        return 100;
    return Leave(factory.Get(), device.Get(), Sized::AtOnce, 960, 540, "ResizeTarget at once") +
           Leave(factory.Get(), device.Get(), Sized::AfterMessage, 960, 540, "ResizeTarget after the frame is back") +
           Leave(factory.Get(), device.Get(), Sized::ByTheGame, 960, 540, "the game's own SetWindowPos");
}
