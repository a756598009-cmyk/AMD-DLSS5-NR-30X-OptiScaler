// AMD's frame generation swapchain on WARP: its presenter thread reads the Anti-Lag 2 private data before each present
// and calls through it. OptiScaler's wrapper sits under that swapchain, so what it does per present runs inside the
// real Present: on AMD's presenter thread, on the game's (FG off) or on OpenFG's pacer (3X and up).
//   ffx_antilag2_data_race.exe <amd_fidelityfx_framegeneration_dx12.dll> <rewrite|once> <seconds> [pacer] [toggle]
//   [game]
// rewrite: written on every present, as OptiScaler did; under a pacer it crashes inside the DLL.
// once: written after the creation only, and the call ignored while FG is off, as InputAntiLag2 does now.
// toggle: FG off and on every 40 frames. game: the game writes its own, which the wrapper drops.
// Exit code: 0 ok, 1 no call through the data, 2 setup, 3 crash, 4 nothing presented for 8 s.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "ffx_api.h"
#include "dx12/ffx_api_dx12.h"
#include "ffx_framegeneration.h"
#include "dx12/ffx_api_framegeneration_dx12.h"

static const GUID IID_AntiLag2Data = { 0x5083ae5b, 0x8070, 0x4fca, { 0x8e, 0xe5, 0x35, 0x82, 0xdd, 0x36, 0x7d, 0x13 } };
static std::atomic<uint64_t> frame = 0, writes = 0, calls = 0, generated = 0;

struct Api
{
    virtual HRESULT __stdcall QueryInterface(REFIID, void**) { return E_NOINTERFACE; }
    virtual ULONG __stdcall AddRef() { return 1; }
    virtual ULONG __stdcall Release() { return 1; }
    std::atomic<bool> active = true;
    virtual HRESULT __stdcall UpdateAntiLagState(void*)
    {
        calls += active;
        return S_OK;
    }
};
struct Context
{
    Api* api;
    bool enabled;
    unsigned maxFps;
};
struct Data
{
    Context* context;
    bool enabled;
};
static LONG CALLBACK Crash(EXCEPTION_POINTERS* e)
{
    const auto record = e->ExceptionRecord;
    if (record->ExceptionCode != 0xC0000005 && record->ExceptionCode != 0xC0000374)
        return EXCEPTION_CONTINUE_SEARCH;

    HMODULE module = nullptr;
    char name[MAX_PATH] = "?";
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR) record->ExceptionAddress, &module);
    if (module)
        GetModuleFileNameA(module, name, MAX_PATH);
    const char* slash = strrchr(name, '\\');
    printf("CRASH %08lX %s+0x%llx: frame %llu, %llu writes, %llu calls through the data\n", record->ExceptionCode,
           slash ? slash + 1 : name, (char*) record->ExceptionAddress - (char*) module, frame.load(), writes.load(),
           calls.load());
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 3);
    return 0;
}

static bool once = false, pacer = false;
static std::atomic<bool> fgActive = false;
static std::atomic<uint64_t> realPresents = 0;
static Api api;
static Context context { &api, true, 0 };
static Data value { &context, true };

// What OptiScaler does under AMD's swapchain, per present
static void PerPresent(IDXGISwapChain* sc)
{
    if (once)
    {
        api.active = fgActive.load();
        return;
    }
    ++writes;
    sc->SetPrivateData(IID_AntiLag2Data, fgActive ? sizeof(value) : 0, fgActive ? &value : nullptr);
}

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
static PresentFn oPresent;
static std::atomic<IDXGISwapChain*> realChain = nullptr;
using SetPrivateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, REFGUID, UINT, const void*);
static SetPrivateFn oSetPrivate;
static Data gameValue { &context, true };
static HRESULT STDMETHODCALLTYPE hkSetPrivate(IDXGISwapChain* sc, REFGUID name, UINT size, const void* data)
{
    return once && data == &gameValue ? S_OK : oSetPrivate(sc, name, size, data);
}
static HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    ++realPresents;
    realChain = sc;
    if (!pacer)
        PerPresent(sc);
    return oPresent(sc, sync, flags);
}
// Other work of the process taking the blocks DXGI has just freed
static void Churn()
{
    void* blocks[4];
    for (auto& block : blocks)
        block = memset(malloc(16), 0x11, 16);
    for (auto block : blocks)
        free(block);
}
static DWORD WINAPI PacerThread(void*)
{
    for (;; Sleep(0))
        if (auto sc = realChain.load())
            for (int i = 0; i < 50; ++i, Churn())
                PerPresent(sc);
}
static DWORD WINAPI Watchdog(void*)
{
    uint64_t last = ~0ull;
    for (int still = 0; still < 16; Sleep(500))
    {
        const uint64_t now = realPresents;
        still = now == last ? still + 1 : 0;
        last = now;
    }
    printf("HANG: nothing presented for 8 s, frame %llu, %llu presents\n", frame.load(), realPresents.load());
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 4);
    return 0;
}

static ffxReturnCode_t Generate(ffxDispatchDescFrameGeneration*, void*)
{
    ++generated;
    return FFX_API_RETURN_OK;
}
static ffxReturnCode_t Compose(ffxCallbackDescFrameGenerationPresent*, void*) { return FFX_API_RETURN_OK; }

static void Check(long long result, const char* what)
{
    if (result == 0)
        return;
    printf("%s: %llx\n", what, result);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 2);
}
#define CHECK(x) Check((x), #x)

int main(int argc, char** argv)
{
    if (argc < 4)
        return 2;
    AddVectoredExceptionHandler(1, Crash);
    const HMODULE amd = LoadLibraryA(argv[1]);
    CHECK(amd == nullptr);
    once = !strcmp(argv[2], "once");
    const int seconds = atoi(argv[3]);
    bool toggle = false, gameWrites = false;
    for (int i = 4; i < argc; ++i)
    {
        pacer |= !strcmp(argv[i], "pacer");
        toggle |= !strcmp(argv[i], "toggle");
        gameWrites |= !strcmp(argv[i], "game");
    }
    const auto create = (PfnFfxCreateContext) GetProcAddress(amd, "ffxCreateContext");
    const auto configure = (PfnFfxConfigure) GetProcAddress(amd, "ffxConfigure");

    WNDCLASSW wc {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.lpszClassName = L"ffx_antilag2";
    RegisterClassW(&wc);
    const HWND window = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 320, 240, nullptr, nullptr,
                                      nullptr, nullptr); // never shown

    IDXGIFactory4* factory;
    IDXGIAdapter* warp;
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    ID3D12Fence* fence;
    D3D12_COMMAND_QUEUE_DESC queueDesc {};
    CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
    CHECK(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)));
    CHECK(D3D12CreateDevice(warp, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));
    CHECK(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)));
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));

    DXGI_SWAP_CHAIN_DESC1 desc {};
    desc.Width = desc.Height = 128;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 3;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

    // The class of DXGI's swapchains, from a throwaway one: its Present is where OptiScaler's wrapper sits
    {
        const HWND other = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 320, 240, nullptr, nullptr,
                                         nullptr, nullptr);
        IDXGISwapChain1* probe;
        CHECK(factory->CreateSwapChainForHwnd(queue, other, &desc, nullptr, nullptr, &probe));
        void** table = *(void***) probe;
        DWORD old;
        VirtualProtect(table, 9 * sizeof(void*), PAGE_READWRITE, &old);
        oSetPrivate = (SetPrivateFn) table[3];
        oPresent = (PresentFn) table[8];
        table[3] = (void*) hkSetPrivate;
        table[8] = (void*) hkPresent;
        VirtualProtect(table, 9 * sizeof(void*), old, &old);
        probe->Release();
    }

    IDXGISwapChain4* swapChain = nullptr;
    ffxContext swapContext = nullptr, fgContext = nullptr;
    ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 swapDesc {};
    swapDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
    swapDesc.swapchain = &swapChain;
    swapDesc.hwnd = window;
    swapDesc.desc = &desc;
    swapDesc.dxgiFactory = factory;
    swapDesc.gameQueue = queue;
    CHECK(create(&swapContext, &swapDesc.header, nullptr));

    ffxCreateBackendDX12Desc backend {};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = device;
    ffxCreateContextDescFrameGeneration fgDesc {};
    fgDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    fgDesc.header.pNext = &backend.header;
    fgDesc.displaySize = fgDesc.maxRenderSize = { 128, 128 };
    fgDesc.backBufferFormat = ffxApiGetSurfaceFormatDX12(desc.Format);
    CHECK(create(&fgContext, &fgDesc.header, nullptr));

    // The DLL makes the game's back buffers here, without them it presents nothing
    ID3D12Resource* buffer;
    CHECK(swapChain->GetBuffer(0, IID_PPV_ARGS(&buffer)));

    if (once)
        swapChain->SetPrivateData(IID_AntiLag2Data, sizeof(value), &value);
    CreateThread(nullptr, 0, Watchdog, nullptr, 0, nullptr);
    if (pacer)
        CreateThread(nullptr, 0, PacerThread, nullptr, 0, nullptr);
    const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const auto end = GetTickCount64() + seconds * 1000ull;

    while (GetTickCount64() < end)
    {
        ffxConfigureDescFrameGeneration config {};
        config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        config.swapChain = swapChain;
        config.frameGenerationCallback = Generate;
        config.presentCallback = Compose;
        const bool on = !toggle || (frame / 40) % 2 == 0;
        config.frameGenerationEnabled = on;
        config.generationRect = { 0, 0, 128, 128 };
        config.frameID = ++frame;
        CHECK(configure(&fgContext, &config.header));
        fgActive = on;

        if (gameWrites)
            for (int i = 0; i < 200; ++i)
                swapChain->SetPrivateData(IID_AntiLag2Data, sizeof(gameValue), &gameValue), Churn();

        swapChain->Present(0, 0);

        queue->Signal(fence, frame);
        if (frame > 2 && fence->GetCompletedValue() < frame - 2)
        {
            fence->SetEventOnCompletion(frame - 2, done);
            CHECK(WaitForSingleObject(done, 5000));
        }
    }

    CHECK(device->GetDeviceRemovedReason());
    printf("ok: %llu frames in %d s, %llu presents, %llu generated, %llu writes, %llu calls through the data\n",
           frame.load(), seconds, realPresents.load(), generated.load(), writes.load(), calls.load());
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), calls == 0);
}
