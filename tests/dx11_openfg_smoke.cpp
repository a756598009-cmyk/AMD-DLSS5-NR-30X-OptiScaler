#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

// OpenFG in a D3D11 game that has an upscaler and no frame generation of its own (God of War 2018's case): FG Input
// upscaler, FG Output OpenFG on OptiScaler's D3D11 -> D3D12 bridge (the FSR FG swapchain on the D3D12 device made
// beside the game's). Run in a folder holding OptiScaler.dll as dxgi.dll, OptiScaler.ini, OpenFgRuntime.dll with its
// openfg\ folder, the FidelityFX D3D12 DLLs and nvngx_dlssg.dll (tools\test-dx11-openfg.cmd prepares it).
// The game: a D3D11 device and swapchain through the dxgi.dll beside it, an upscaler evaluate every frame through
// OptiScaler's NGX D3D11 exports with depth and motion vectors of a moving picture, the upscaled frame copied to the
// back buffer and presented; then a resize and more frames. Checks: the bridge made, OpenFG running and generating
// (its timing line) with the multiplier asked (OpenFGMultiplier in the ini, 3 and up through OpenFG's pacer under the
// FFX swapchain), no OpenFG failure, the device alive.
//   dx11_openfg_smoke [multiplier 2..6] [seconds per phase]
// Exit code: the number of failed checks.

namespace
{
constexpr UINT kRenderW = 960, kRenderH = 540, kOutW = 1280, kOutH = 720;
int failures = 0;

void Print(const char* format, ...)
{
    char text[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    std::printf("%s\n", text);
    std::fflush(stdout);
}

void Check(bool ok, const std::string& what)
{
    Print("%s %s", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok)
        ++failures;
}

std::string ReadLog()
{
    std::ifstream file("OptiScaler.log", std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

size_t Count(const std::string& text, const char* needle)
{
    size_t n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1))
        ++n;
    return n;
}

LRESULT CALLBACK Proc(HWND hwnd, UINT message, WPARAM w, LPARAM l)
{
    if (message == WM_CLOSE)
        return 0;
    return DefWindowProcW(hwnd, message, w, l);
}

using PFN_Init = NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D11Device*, NVSDK_NGX_Version);
using PFN_Params = decltype(&NVSDK_NGX_D3D11_GetCapabilityParameters);
using PFN_Create = decltype(&NVSDK_NGX_D3D11_CreateFeature);
using PFN_Evaluate = decltype(&NVSDK_NGX_D3D11_EvaluateFeature);

struct Game
{
    HWND window = nullptr;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain* swapchain = nullptr;
    ID3D11Texture2D *colour = nullptr, *depth = nullptr, *motion = nullptr, *output = nullptr;
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* feature = nullptr;
    PFN_Evaluate evaluate = nullptr;
    std::vector<uint32_t> picture; // twice the render width, scrolled through
    uint64_t frame = 0;
    bool lost = false;
} game;

ID3D11Texture2D* Texture(UINT w, UINT h, DXGI_FORMAT format, UINT bind)
{
    D3D11_TEXTURE2D_DESC d {};
    d.Width = w, d.Height = h, d.MipLevels = 1, d.ArraySize = 1, d.Format = format, d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT, d.BindFlags = bind;
    ID3D11Texture2D* t = nullptr;
    game.device->CreateTexture2D(&d, nullptr, &t);
    return t;
}

bool Setup()
{
    WNDCLASSW wc {};
    wc.lpfnWndProc = Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"dx11_openfg_smoke";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    RECT rc { 0, 0, LONG(kOutW), LONG(kOutH) };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    game.window = CreateWindowW(wc.lpszClassName, L"dx11_openfg_smoke", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40,
                                rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, nullptr);

    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION,
                                 &game.device, nullptr, &game.context)))
        return false;
    IDXGIDevice* dxgiDevice = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory* factory = nullptr;
    game.device->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
    dxgiDevice->GetAdapter(&adapter);
    adapter->GetParent(IID_PPV_ARGS(&factory));
    // as games do: the factory from CreateDXGIFactory1 (OptiScaler's dxgi.dll) makes the swapchain
    IDXGIFactory1* gameFactory = nullptr;
    CreateDXGIFactory1(IID_PPV_ARGS(&gameFactory));
    DXGI_SWAP_CHAIN_DESC sd {};
    sd.BufferDesc = { kOutW, kOutH, { 0, 1 }, DXGI_FORMAT_R8G8B8A8_UNORM };
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.OutputWindow = game.window;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    const HRESULT made = gameFactory->CreateSwapChain(game.device, &sd, &game.swapchain);
    Print("CreateSwapChain: %08X", (unsigned) made);
    gameFactory->Release(), factory->Release(), adapter->Release(), dxgiDevice->Release();
    if (FAILED(made))
        return false;

    game.colour = Texture(kRenderW, kRenderH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
    game.depth = Texture(kRenderW, kRenderH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE);
    game.motion = Texture(kRenderW, kRenderH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE);
    game.output = Texture(kOutW, kOutH, DXGI_FORMAT_R8G8B8A8_UNORM,
                          D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    if (!game.colour || !game.depth || !game.motion || !game.output)
        return false;
    std::vector<float> d(size_t(kRenderW) * kRenderH, 0.25f);
    game.context->UpdateSubresource(game.depth, 0, nullptr, d.data(), kRenderW * 4, 0);
    // the picture moves left by 4 render pixels a frame: current -> previous is +4 (half floats: 4.0 = 0x4400)
    std::vector<uint16_t> mv(size_t(kRenderW) * kRenderH * 2, 0);
    for (size_t i = 0; i < mv.size(); i += 2)
        mv[i] = 0x4400;
    game.context->UpdateSubresource(game.motion, 0, nullptr, mv.data(), kRenderW * 4, 0);
    game.picture.resize(size_t(kRenderW) * 2 * kRenderH);
    for (UINT y = 0; y < kRenderH; ++y)
        for (UINT x = 0; x < 2 * kRenderW; ++x)
        {
            const UINT u = x % kRenderW;
            const uint32_t r = ((u / 40 + y / 40) & 1) ? 220 : 40, g = (u * 255) / kRenderW, b = (y * 255) / kRenderH;
            game.picture[size_t(y) * 2 * kRenderW + x] = 0xff000000u | (b << 16) | (g << 8) | r;
        }

    const HMODULE opti = GetModuleHandleW(L"dxgi.dll");
    auto init = (PFN_Init) GetProcAddress(opti, "NVSDK_NGX_D3D11_Init");
    auto params = (PFN_Params) GetProcAddress(opti, "NVSDK_NGX_D3D11_GetCapabilityParameters");
    auto create = (PFN_Create) GetProcAddress(opti, "NVSDK_NGX_D3D11_CreateFeature");
    game.evaluate = (PFN_Evaluate) GetProcAddress(opti, "NVSDK_NGX_D3D11_EvaluateFeature");
    if (!init || !params || !create || !game.evaluate)
    {
        Print("dxgi.dll beside the test is not OptiScaler (no NGX D3D11 exports)");
        return false;
    }
    wchar_t here[MAX_PATH];
    GetCurrentDirectoryW(MAX_PATH, here);
    if (init(0x5eed, here, game.device, NVSDK_NGX_Version_API) != NVSDK_NGX_Result_Success ||
        params(&game.params) != NVSDK_NGX_Result_Success || !game.params)
        return false;
    auto* p = game.params;
    p->Set(NVSDK_NGX_Parameter_Width, kRenderW);
    p->Set(NVSDK_NGX_Parameter_Height, kRenderH);
    p->Set(NVSDK_NGX_Parameter_OutWidth, kOutW);
    p->Set(NVSDK_NGX_Parameter_OutHeight, kOutH);
    p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) NVSDK_NGX_PerfQuality_Value_Balanced);
    p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, (int) NVSDK_NGX_DLSS_Feature_Flags_MVLowRes);
    const auto created = create(game.context, NVSDK_NGX_Feature_SuperSampling, p, &game.feature);
    Print("CreateFeature: %X", (unsigned) created);
    return created == NVSDK_NGX_Result_Success;
}

void Frame()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        TranslateMessage(&msg), DispatchMessageW(&msg);
    const UINT shift = UINT(game.frame * 4 % kRenderW);
    game.context->UpdateSubresource(game.colour, 0, nullptr, game.picture.data() + shift, kRenderW * 2 * 4, 0);
    auto* p = game.params;
    p->Set(NVSDK_NGX_Parameter_Color, (ID3D11Resource*) game.colour);
    p->Set(NVSDK_NGX_Parameter_Depth, (ID3D11Resource*) game.depth);
    p->Set(NVSDK_NGX_Parameter_MotionVectors, (ID3D11Resource*) game.motion);
    p->Set(NVSDK_NGX_Parameter_Output, (ID3D11Resource*) game.output);
    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, 0.f);
    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.f);
    p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.f);
    p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.f);
    p->Set(NVSDK_NGX_Parameter_Reset, game.frame == 0 ? 1 : 0);
    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, kRenderW);
    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, kRenderH);
    p->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, 16.6f);
    if (game.evaluate(game.context, game.feature, p, nullptr) != NVSDK_NGX_Result_Success && game.frame < 3)
        Print("EvaluateFeature failed at frame %llu", (unsigned long long) game.frame);

    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(game.swapchain->GetBuffer(0, IID_PPV_ARGS(&back))))
    {
        D3D11_TEXTURE2D_DESC d {};
        back->GetDesc(&d);
        const D3D11_BOX box { 0, 0, 0, std::min(d.Width, kOutW), std::min(d.Height, kOutH), 1 };
        game.context->CopySubresourceRegion(back, 0, 0, 0, 0, game.output, 0, &box);
        back->Release();
    }
    const HRESULT r = game.swapchain->Present(0, 0);
    if (r == DXGI_ERROR_DEVICE_REMOVED || r == DXGI_ERROR_DEVICE_RESET || FAILED(game.device->GetDeviceRemovedReason()))
        game.lost = true;
    ++game.frame;
}

void Run(double seconds)
{
    const auto start = std::chrono::steady_clock::now();
    const uint64_t first = game.frame;
    while (!game.lost && std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() < seconds)
    {
        Frame();
        Sleep(4); // ~150 real frames a second at most: the FSR FG swapchain paces at least as many presents
    }
    Print("%llu frames in %.0f s", (unsigned long long) (game.frame - first), seconds);
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    const int multiplier = argc > 1 ? _wtoi(argv[1]) : 2;
    const double seconds = argc > 2 ? _wtof(argv[2]) : 10.0;
    // OptiScaler as dxgi.dll from this folder before d3d11.dll (delay-loaded) looks for it
    if (!LoadLibraryW(L"dxgi.dll"))
        return Print("no dxgi.dll"), 100;
    if (!Setup())
        return Print("FAIL setup"), 100;
    Run(seconds);
    std::string log = ReadLog();
    Check(!game.lost, "device alive at 1280x720");
    Check(log.find("Created Dx11wDx12SC") != std::string::npos, "the D3D11 -> D3D12 bridge made the swapchain");
    Check(log.find("OpenFG: running") != std::string::npos, "OpenFG running");
    Check(log.find("OpenFG timing:") != std::string::npos, "OpenFG generated frames (its timing line)");

    const size_t running = Count(log, "OpenFG: running"), timing = Count(log, "OpenFG timing:");
    SetWindowPos(game.window, nullptr, 0, 0, 1640, 980, SWP_NOMOVE | SWP_NOZORDER);
    RECT rc {};
    GetClientRect(game.window, &rc);
    game.context->ClearState();
    const HRESULT resized = game.swapchain->ResizeBuffers(0, UINT(rc.right), UINT(rc.bottom), DXGI_FORMAT_UNKNOWN, 0);
    Print("ResizeBuffers %ldx%ld: %08X", rc.right, rc.bottom, (unsigned) resized);
    Run(seconds);
    log = ReadLog();
    Check(!game.lost, "device alive after the resize");
    Check(Count(log, "OpenFG: running") > running, "OpenFG running again after the resize");
    Check(Count(log, "OpenFG timing:") > timing, "OpenFG generated frames after the resize");
    const std::string count = "count " + std::to_string(multiplier - 1) + ",";
    const size_t last = log.rfind("OpenFG timing:");
    Check(last != std::string::npos && log.find(count, last) < log.find(char(10), last),
          "the last timing line has " + std::to_string(multiplier - 1) + " generated per real frame");
    Check(log.find("OpenFG: generation failed") == std::string::npos &&
              log.find("OpenFG: inputs failed") == std::string::npos &&
              log.find("OpenFG: not running") == std::string::npos,
          "no OpenFG failure in the log");
    Print(failures ? "FAILED %d" : "ALL PASSED", failures);
    return failures;
}
