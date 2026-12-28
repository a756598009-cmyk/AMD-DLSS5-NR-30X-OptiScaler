// D3D10 with OptiScaler's menu open and NR switched off in it: the menu must stay there to switch NR back on or to be
// closed. Loads OptiScaler as dxgi.dll from its own folder, with an OptiScaler.ini it writes; no NR runtime is needed.
// Runs itself again on a desktop of its own, so no window shows; the keys are messages to its own window.
// tools\test-dx10-menu.cmd builds and runs it.
#include <windows.h>
#include <d3d10.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

using Microsoft::WRL::ComPtr;

static int failures = 0;
static void expect(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    std::fflush(stdout);
    failures += ok ? 0 : 1;
}

int wmain(int argc, wchar_t**)
{
    wchar_t self[MAX_PATH] {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const auto dir = std::filesystem::path(self).parent_path();
    if (argc < 2)
    {
        // d3d10.dll takes OptiScaler in before main: the child finds the file.
        std::ofstream(dir / L"OptiScaler.ini") << "[Menu]\nOverlayMenu=true\n[Log]\nLogToFile=true\nLogToConsole=false\n"
                                                  "[DlssNr]\nEnabled=true\nPresentWithoutUpscaler=true\n";
        wchar_t desktop[] = L"OptiScalerDx10Menu";
        const HDESK own = CreateDesktopW(desktop, nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        STARTUPINFOW start { sizeof(start) };
        start.lpDesktop = desktop;
        start.dwFlags = STARTF_USESTDHANDLES;
        start.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        start.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        PROCESS_INFORMATION process {};
        std::wstring command = L"\"" + std::wstring(self) + L"\" child";
        if (!own || !CreateProcessW(self, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &start, &process))
            return 2;
        DWORD code = 3;
        if (WaitForSingleObject(process.hProcess, 60000) == WAIT_OBJECT_0)
            GetExitCodeProcess(process.hProcess, &code);
        else
            TerminateProcess(process.hProcess, 3);
        return static_cast<int>(code);
    }
    const HMODULE opti = LoadLibraryW((dir / L"dxgi.dll").c_str());
    const auto state = reinterpret_cast<uint32_t (*)()>(GetProcAddress(opti, "OptiScalerOverlayState"));
    if (!state)
        return 2;
    WNDCLASSW type {};
    type.lpfnWndProc = DefWindowProcW;
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = L"Dx10MenuSmoke";
    RegisterClassW(&type);
    DXGI_SWAP_CHAIN_DESC desc {};
    desc.BufferDesc = { 640, 360, {}, DXGI_FORMAT_R8G8B8A8_UNORM };
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 1;
    desc.OutputWindow = CreateWindowW(type.lpszClassName, L"", WS_POPUP | WS_VISIBLE, 0, 0, 640, 360, nullptr, nullptr,
                                      type.hInstance, nullptr);
    desc.Windowed = TRUE;
    ComPtr<ID3D10Device> device;
    ComPtr<IDXGISwapChain> swap;
    if (FAILED(D3D10CreateDeviceAndSwapChain(nullptr, D3D10_DRIVER_TYPE_HARDWARE, nullptr, 0, D3D10_SDK_VERSION, &desc,
                                             &swap, &device)))
        return 2;
    const auto play = [&](DWORD ms)
    {
        for (const DWORD start = GetTickCount(); GetTickCount() - start < ms; Sleep(15))
        {
            for (MSG message; PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE);)
                DispatchMessageW(&message);
            swap->Present(0, 0);
        }
    };
    const auto press = [&](WPARAM key)
    {
        const LPARAM scan = static_cast<LPARAM>(MapVirtualKeyW(static_cast<UINT>(key), MAPVK_VK_TO_VSC)) << 16 | 1;
        PostMessageW(desc.OutputWindow, WM_KEYDOWN, key, scan | (key == VK_INSERT ? 1 << 24 : 0));
        play(200);
        PostMessageW(desc.OutputWindow, WM_KEYUP, key, scan | (key == VK_INSERT ? 1 << 24 : 0) | 3u << 30);
        play(1500);
    };
    play(4000);
    press(VK_INSERT);
    expect(state() & 1, "the menu opens over a D3D10 game");
    press(VK_NUMPAD5);
    expect(state() & 1, "it stays open when NR is switched off");
    press(VK_INSERT);
    expect(!(state() & 1), "and its key still closes it, so the game gets its input back");
    press(VK_INSERT);
    expect(state() & 1, "it opens again with NR off");
    press(VK_INSERT);
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), failures ? 1 : 0);
}
