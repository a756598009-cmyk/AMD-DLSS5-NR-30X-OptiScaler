// A 32-bit game with a second window that has its own OpenGL context or D3D11 device, both presenting every frame: the
// bridge serves the first and must not make its copy of the first's back buffer again each time the second presents.
// Runs in the proxy's folder (exports\gl-x86 or exports\dxgi-x86) with OptiScaler64\ beside it; any 64-bit DLL does as
// OptiScaler.dll there. Runs itself again on a desktop of its own, so no window shows. Needs a GPU.
// tools\test-x86-two-windows.cmd builds and runs it.
//
// half: the first window presents half floats, which the host encodes (not on an HDR display).
//
//   x86_two_windows_smoke.exe gl|dxgi|half [seconds]
#define NOMINMAX
#include <windows.h>
#include <GL/gl.h>
#include <d3d11.h>
#include <wrl/client.h>
#include "x86_look.h"

using Microsoft::WRL::ComPtr;
using namespace x86look;

struct Drawn
{
    HWND window = nullptr;
    HDC dc = nullptr;
    HGLRC gl = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> swap;
    ComPtr<ID3D11RenderTargetView> target;
};
bool Make(Drawn& d, bool gl, int x, DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM)
{
    WNDCLASSW type {};
    type.style = CS_OWNDC;
    type.lpfnWndProc = DefWindowProcW;
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = L"X86TwoWindows";
    RegisterClassW(&type);
    d.window = CreateWindowW(type.lpszClassName, L"", WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN, x, 0, 640, 360, nullptr,
                             nullptr, type.hInstance, nullptr);
    if (gl)
    {
        PIXELFORMATDESCRIPTOR pfd { sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
                                    PFD_TYPE_RGBA, 32 };
        d.dc = GetDC(d.window);
        return SetPixelFormat(d.dc, ChoosePixelFormat(d.dc, &pfd), &pfd) && (d.gl = wglCreateContext(d.dc));
    }
    DXGI_SWAP_CHAIN_DESC desc {};
    desc.BufferDesc = { 640, 360, {}, format };
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 1;
    desc.OutputWindow = d.window;
    desc.Windowed = TRUE;
    ComPtr<ID3D11Texture2D> back;
    return SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                                   D3D11_SDK_VERSION, &desc, &d.swap, &d.device, nullptr, &d.context)) &&
           SUCCEEDED(d.swap->GetBuffer(0, IID_PPV_ARGS(&back))) &&
           SUCCEEDED(d.device->CreateRenderTargetView(back.Get(), nullptr, &d.target));
}
void Present(Drawn& d, float level)
{
    const float colour[] { level, 0.3f, 0.6f, 1.f };
    if (d.gl)
    {
        wglMakeCurrent(d.dc, d.gl);
        glClearColor(level, 0.3f, 0.6f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        SwapBuffers(d.dc);
        return;
    }
    d.context->ClearRenderTargetView(d.target.Get(), colour);
    d.swap->Present(0, 0);
}

int wmain(int argc, wchar_t** argv)
{
    const std::wstring mode = argc > 1 ? argv[1] : L"dxgi";
    const bool gl = mode == L"gl";
    const int seconds = argc > 2 ? _wtoi(argv[2]) : 8;
    wchar_t self[MAX_PATH] {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    if (argc < 4)
    {
        wchar_t desktop[] = L"OptiScalerX86TwoWindows";
        CreateDesktopW(desktop, nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        std::wstring command = L"\"" + std::wstring(self) + L"\" " + mode + L" " + std::to_wstring(seconds) + L" run";
        STARTUPINFOW startup { sizeof(startup) };
        startup.lpDesktop = desktop;
        PROCESS_INFORMATION info {};
        if (!CreateProcessW(self, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &info))
            return 2;
        DWORD code = 3;
        if (WaitForSingleObject(info.hProcess, (seconds + 30) * 1000) != WAIT_OBJECT_0)
            TerminateProcess(info.hProcess, 3);
        else
            GetExitCodeProcess(info.hProcess, &code);
        return int(code);
    }
    const auto log = std::filesystem::path(self).parent_path() / L"OptiScaler64" /
                     (gl ? L"opengl32-x86.log" : L"dxgi-x86.log");
    DeleteFileW(log.c_str());
    Drawn first, second;
    const DXGI_FORMAT format = mode == L"half" ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    if (!Make(first, gl, 0, format) || !Make(second, gl, 640))
    {
        std::printf("FAIL the windows and their devices\n");
        return 2;
    }
    const HMODULE proxy = GetModuleHandleW(gl ? L"opengl32.dll" : L"dxgi.dll");
    const ULONGLONG start = GetTickCount64();
    unsigned frames = 0;
    for (; GetTickCount64() - start < seconds * 1000ull; ++frames)
    {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            DispatchMessageW(&msg);
        Present(first, (frames % 60) / 60.f);
        Present(second, 0.5f);
        Sleep(5);
    }
    const auto status = Status(proxy);
    const std::string text = Read(log);
    unsigned stages = 0;
    for (size_t at = 0; (at = text.find(" stage ", at)) != std::string::npos; ++at)
        ++stages;
    std::printf("%u frames, %u presented by the host, %u stages, %u hosts, %u faults\n", frames,
                status.bridged, stages, status.hostStarts, status.faults);
    Expect(status.bridged > 60, "the host presents the first window");
    Expect(stages == 1, "the first window's back buffer copy is made once");
    return failures ? 1 : 0;
}
