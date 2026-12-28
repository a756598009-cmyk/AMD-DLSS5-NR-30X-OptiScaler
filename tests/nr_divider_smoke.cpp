// The NR's before/after divider against the same frames without NR and with NR everywhere: replays a captured or
// generated sequence (color / depth / motion_vectors .raw as OpenSR's tools write them) through OptiScaler's NGX
// exports on D3D12 and writes the outputs, which tests\nr_divider_check.py compares.
//
//   nr_divider_smoke.exe <sequence dir> <out dir> <rw> <rh> <ow> <oh> <frames> [--warm <seconds>] [--still]
//                        [--hdr10 | --rgba8 | --bgra8] [--live] [--resize] [--present [d3d11] [menu [click <x> <y>]...]]
//
// OptiScaler.dll, OptiScaler.ini and MochizukiNrRuntime.dll (tests\nr_divider_runtime.cpp, or the real one) are beside
// the test. --warm: the first frame over and over until the real runtime's network runs. --still: the first frame
// only, without jitter. --live: the divider goes on, moves, swaps sides and goes off in the middle, through
// OptiScaler.pdb. --resize: a second feature at half the size runs in the middle. --rgba8 and --hdr10: an 8-bit and a
// 10-bit output. --present: no upscaler, the colour goes on the back buffer (rw x rh, 8-bit unless --hdr10, which is
// 10-bit sRGB there) of a window that is never shown, and what is written is that buffer after Present, overlay
// included. OptiScaler is dxgi.dll then. menu: its menu is open, the given points are clicked and then the line is dragged
// to seven eighths. Exit code 0 when every frame ran.
#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <dbghelp.h>

#define IMGUI_DEFINE_MATH_OPERATORS
#include <imgui/imgui.h>
#include <imgui/imgui_internal.h>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>

#include <algorithm>
#include <cmath>
#include <functional>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dbghelp.lib")

static void Must(HRESULT hr, const char* what)
{
    if (FAILED(hr))
        throw std::runtime_error(std::string(what) + " failed, HRESULT " + std::to_string(unsigned(hr)));
}
static void Must(NVSDK_NGX_Result r, const char* what)
{
    if (NVSDK_NGX_FAILED(r))
        throw std::runtime_error(std::string(what) + " failed, NGX " + std::to_string(unsigned(r)));
}

// A setting of OptiScaler's Config written as the menu writes it (dx12_final_image_smoke.cpp, SetConfigInt).
static DWORD64 Symbols(HMODULE module)
{
    const HANDLE process = GetCurrentProcess();
    static DWORD64 base = 0;
    if (!base)
    {
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(module, path, MAX_PATH);
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitializeW(process, std::filesystem::path(path).parent_path().c_str(), FALSE);
        base = SymLoadModuleExW(process, nullptr, path, nullptr, (DWORD64) module, 0, nullptr, 0);
    }
    return base;
}
static void* Symbol(HMODULE module, const wchar_t* name)
{
    std::vector<BYTE> storage(sizeof(SYMBOL_INFOW) + MAX_SYM_NAME * sizeof(wchar_t));
    auto symbol = (SYMBOL_INFOW*) storage.data();
    symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
    symbol->MaxNameLen = MAX_SYM_NAME;
    if (!Symbols(module) || !SymFromNameW(GetCurrentProcess(), name, symbol))
        throw std::runtime_error("no such symbol in OptiScaler.pdb");
    return (void*) symbol->Address;
}
static void SetConfig(HMODULE module, const wchar_t* field, const void* value, size_t size)
{
    const HANDLE process = GetCurrentProcess();
    const DWORD64 base = Symbols(module);
    std::vector<BYTE> storage(sizeof(SYMBOL_INFOW) + MAX_SYM_NAME * sizeof(wchar_t));
    auto symbol = (SYMBOL_INFOW*) storage.data();
    symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
    symbol->MaxNameLen = MAX_SYM_NAME;
    SYMBOL_INFOW type {};
    type.SizeOfStruct = sizeof(type);
    if (!base || !SymFromNameW(process, L"Config::_config", symbol) ||
        !SymGetTypeFromNameW(process, base, L"Config", &type))
        throw std::runtime_error("OptiScaler.pdb is not beside the DLL");
    BYTE* config = *(BYTE**) symbol->Address;
    DWORD count = 0;
    SymGetTypeInfo(process, base, type.TypeIndex, TI_GET_CHILDRENCOUNT, &count);
    std::vector<BYTE> list(sizeof(TI_FINDCHILDREN_PARAMS) + count * sizeof(ULONG));
    auto children = (TI_FINDCHILDREN_PARAMS*) list.data();
    children->Count = count;
    SymGetTypeInfo(process, base, type.TypeIndex, TI_FINDCHILDREN, children);
    for (DWORD i = 0; i < count; ++i)
    {
        WCHAR* name = nullptr;
        if (!SymGetTypeInfo(process, base, children->ChildId[i], TI_GET_SYMNAME, &name))
            continue;
        const bool match = wcscmp(name, field) == 0;
        LocalFree(name);
        DWORD offset = 0;
        if (match && SymGetTypeInfo(process, base, children->ChildId[i], TI_GET_OFFSET, &offset))
        {
            memcpy(config + offset, value, size);
            config[offset + size] = 1;
            return;
        }
    }
    throw std::runtime_error("no such Config field");
}

static bool NetworkRuns()
{
    std::ifstream file("OptiScaler.log", std::ios::binary);
    const std::string log { std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
    return log.find("Record ok") != std::string::npos;
}

// The menu's mouse. OptiInput feeds it only while the game's window is the active one, which this one never is, so its
// FeedImGui is replaced with this in the test's own process. The user's mouse is neither read nor moved.
static struct
{
    ImGuiContext** context;
    void (*move)(ImGuiIO*, float, float);
    void (*button)(ImGuiIO*, int, bool);
    float x = -1, y = -1;
    bool down = false;
} mouse;
static void FeedMouse(bool)
{
    mouse.move(&(*mouse.context)->IO, mouse.x, mouse.y);
    mouse.button(&(*mouse.context)->IO, 0, mouse.down);
}
static void ReplaceMouse(HMODULE opti)
{
    mouse.context = (ImGuiContext**) Symbol(opti, L"GImGui");
    mouse.move = (decltype(mouse.move)) Symbol(opti, L"ImGuiIO::AddMousePosEvent");
    mouse.button = (decltype(mouse.button)) Symbol(opti, L"ImGuiIO::AddMouseButtonEvent");
    void* feed = Symbol(opti, L"OptiInput::FeedImGui");
    void* to = (void*) &FeedMouse;
    BYTE jump[12] { 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0 }; // mov rax, to; jmp rax
    memcpy(jump + 2, &to, 8);
    DWORD old = 0;
    if (!VirtualProtect(feed, sizeof jump, PAGE_EXECUTE_READWRITE, &old))
        throw std::runtime_error("VirtualProtect");
    memcpy(feed, jump, sizeof jump);
    VirtualProtect(feed, sizeof jump, old, &old);
    FlushInstructionCache(GetCurrentProcess(), feed, sizeof jump);
}

static float Half(uint16_t h)
{
    const int e = h >> 10 & 31, m = h & 1023;
    return e ? std::ldexp(float(m | 1024), e - 25) : std::ldexp(float(m), -24);
}

// The final image: no upscaler, frames on a back buffer. frameOf writes frame n's settings.
static int PresentMode(const std::filesystem::path& in, const std::filesystem::path& outDir, UINT w, UINT h, UINT frames,
                       DXGI_FORMAT format, bool d3d11, bool menu, const std::vector<std::pair<UINT, UINT>>& clicks, bool still, bool resize, int warm,
                       const std::function<void(HMODULE, UINT)>& settings)
{
    IDXGIFactory6* factory = nullptr;
    Must(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
    const HMODULE opti = GetModuleHandleW(L"dxgi.dll");
    if (!opti || !GetProcAddress(opti, "NVSDK_NGX_D3D12_Init"))
        throw std::runtime_error("dxgi.dll beside the test is not OptiScaler");
    IDXGIAdapter1* adapter = nullptr;
    Must(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)), "adapter");
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D11Device* device11 = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IUnknown* presenter = nullptr;
    if (d3d11)
    {
        Must(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                               D3D11_SDK_VERSION, &device11, nullptr, &context),
             "D3D11CreateDevice");
        presenter = device11;
    }
    else
    {
        Must(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
        Must(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
        presenter = queue;
    }
    WNDCLASSW wc {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"nr_divider_smoke";
    RegisterClassW(&wc);
    RECT area { 0, 0, LONG(w), LONG(h) };
    AdjustWindowRect(&area, WS_POPUP, FALSE);
    HWND window = CreateWindowExW(0, wc.lpszClassName, wc.lpszClassName, WS_POPUP, 0, 0, LONG(w), LONG(h), nullptr, nullptr,
                                  wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC1 sd {};
    sd.Width = w, sd.Height = h, sd.Format = format, sd.SampleDesc = { 1, 0 };
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = 2, sd.SwapEffect = d3d11 ? DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL : DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* swapchain1 = nullptr;
    Must(factory->CreateSwapChainForHwnd(presenter, window, &sd, nullptr, nullptr, &swapchain1), "CreateSwapChainForHwnd");
    IDXGISwapChain3* swapchain = nullptr;
    Must(swapchain1->QueryInterface(IID_PPV_ARGS(&swapchain)), "IDXGISwapChain3");

    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    ID3D12Resource *upload = nullptr, *readback = nullptr;
    UINT64 value = 0;
    const UINT pitch = (w * 4 + 255) & ~255u;
    if (device)
    {
        Must(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "allocator");
        Must(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list)), "list");
        Must(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        for (auto* b : { &upload, &readback })
        {
            D3D12_HEAP_PROPERTIES hp { b == &upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK };
            D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_BUFFER, 0, UINT64(pitch) * h, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
                                     { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
            Must(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                 b == &upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(b)),
                 "buffer");
        }
    }
    const auto submit = [&]
    {
        Must(list->Close(), "Close");
        ID3D12CommandList* l = list;
        queue->ExecuteCommandLists(1, &l);
        Must(queue->Signal(fence, ++value), "Signal");
        while (fence->GetCompletedValue() < value)
            Sleep(0);
        Must(device->GetDeviceRemovedReason(), "device");
        Must(allocator->Reset(), "allocator Reset");
        Must(list->Reset(allocator, nullptr), "list Reset");
    };
    std::vector<UINT> picture(size_t(w) * h);
    const auto load = [&](UINT n)
    {
        char name[32];
        snprintf(name, sizeof name, "%04u.raw", n);
        std::vector<uint16_t> raw(size_t(w) * h * 4);
        std::ifstream file(in / "color" / name, std::ios::binary);
        if (!file.read((char*) raw.data(), raw.size() * 2))
            throw std::runtime_error("no colour");
        const bool ten = format == DXGI_FORMAT_R10G10B10A2_UNORM, bgr = format == DXGI_FORMAT_B8G8R8A8_UNORM;
        const float top = ten ? 1023.f : 255.f;
        for (size_t i = 0; i < picture.size(); ++i)
        {
            UINT c[3];
            for (int k = 0; k < 3; ++k)
            {
                const float v = std::max(0.f, Half(raw[i * 4 + k]));
                c[k] = UINT(std::pow(v / (1 + v), 1 / 2.2f) * top + .5f);
            }
            picture[i] = ten ? c[0] | c[1] << 10 | c[2] << 20 | 3u << 30
                             : c[bgr ? 2 : 0] | c[1] << 8 | c[bgr ? 0 : 2] << 16 | 255u << 24;
        }
    };
    const auto copy = [&](ID3D12Resource* back, ID3D12Resource* memory, bool in)
    {
        const auto state = in ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE;
        D3D12_RESOURCE_BARRIER b { D3D12_RESOURCE_BARRIER_TYPE_TRANSITION };
        b.Transition = { back, 0, D3D12_RESOURCE_STATE_PRESENT, state };
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION picture { back, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX },
            rows { memory, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
        rows.PlacedFootprint = { 0, { format, w, h, 1, pitch } };
        list->CopyTextureRegion(in ? &picture : &rows, 0, 0, 0, in ? &rows : &picture, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list->ResourceBarrier(1, &b);
    };
    const auto frame = [&](const char* save)
    {
        std::vector<char> shown;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            DispatchMessageW(&msg);
        if (device11)
        {
            // Buffer 0 is always the one drawn next; with FLIP_SEQUENTIAL the one just presented can be read as buffer 1.
            ID3D11Texture2D *back = nullptr, *staging = nullptr;
            Must(swapchain->GetBuffer(0, IID_PPV_ARGS(&back)), "GetBuffer");
            context->UpdateSubresource(back, 0, nullptr, picture.data(), w * 4, 0);
            Must(swapchain->Present(0, 0), "Present");
            if (save)
            {
                ID3D11Texture2D* presented = nullptr;
                Must(swapchain->GetBuffer(1, IID_PPV_ARGS(&presented)), "GetBuffer 1");
                D3D11_TEXTURE2D_DESC d;
                presented->GetDesc(&d);
                d.Usage = D3D11_USAGE_STAGING, d.BindFlags = 0, d.MiscFlags = 0, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                Must(device11->CreateTexture2D(&d, nullptr, &staging), "staging");
                context->CopyResource(staging, presented);
                D3D11_MAPPED_SUBRESOURCE m {};
                Must(context->Map(staging, 0, D3D11_MAP_READ, 0, &m), "Map");
                for (UINT y = 0; y < h; ++y)
                    shown.insert(shown.end(), (char*) m.pData + size_t(y) * m.RowPitch, (char*) m.pData + size_t(y) * m.RowPitch + w * 4);
                context->Unmap(staging, 0);
                presented->Release();
                staging->Release();
            }
            back->Release();
        }
        else
        {
            ID3D12Resource* back = nullptr;
            Must(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)), "GetBuffer");
            char* m = nullptr;
            Must(upload->Map(0, nullptr, (void**) &m), "Map");
            for (UINT y = 0; y < h; ++y)
                memcpy(m + size_t(y) * pitch, picture.data() + size_t(y) * w, size_t(w) * 4);
            upload->Unmap(0, nullptr);
            copy(back, upload, true);
            submit();
            Must(swapchain->Present(0, 0), "Present");
            if (save)
            {
                copy(back, readback, false);
                submit();
                Must(readback->Map(0, nullptr, (void**) &m), "Map");
                for (UINT y = 0; y < h; ++y)
                    shown.insert(shown.end(), m + size_t(y) * pitch, m + size_t(y) * pitch + w * 4);
                readback->Unmap(0, nullptr);
            }
            back->Release();
        }
        if (save)
            std::ofstream(outDir / save, std::ios::binary).write(shown.data(), shown.size());
    };
    load(0);
    for (const ULONGLONG end = GetTickCount64() + warm * 1000ull; GetTickCount64() < end; Sleep(5))
        frame(nullptr);
    if (menu)
    {
        PostMessageW(window, WM_KEYDOWN, VK_INSERT, 0x01520001);
        PostMessageW(window, WM_KEYUP, VK_INSERT, 0xC1520001);
        for (int i = 0; i < 60; ++i)
            frame(nullptr), Sleep(10);
        ReplaceMouse(opti);
        const auto at = [&](UINT x, UINT y, bool down)
        {
            mouse.x = float(x), mouse.y = float(y), mouse.down = down;
            for (int i = 0; i < 4; ++i)
                frame(nullptr);
        };
        for (const auto& [x, y] : clicks)
        {
            at(x, y, false);
            at(x, y, true);
            at(x, y, false);
        }
        // The line dragged from the middle to seven eighths, over the bottom edge where no window of the menu is.
        const UINT y = h - 8, to = w * 7 / 8;
        at(w / 2, y, false);
        at(w / 2, y, true);
        for (UINT x = w / 2; x <= to; x += w / 16)
            at(x, y, true);
        at(to, y, false);
        at(to + 60, y, false);
    }
    for (UINT n = 0; n < frames; ++n)
    {
        if (!still && n)
            load(n);
        settings(opti, n);
        if (resize && n == frames / 2)
        {
            Must(swapchain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0), "ResizeBuffers");
            for (int i = 0; i < 40; ++i)
                frame(nullptr), Sleep(5);
        }
        char name[32];
        snprintf(name, sizeof name, "%04u.raw", n);
        frame(name);
    }
    printf("%u presents, network %s\n", frames, NetworkRuns() ? "ran" : "did not run");
    fflush(nullptr);
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 8)
        return 2;
    try
    {
        const std::filesystem::path in = argv[1], outDir = argv[2];
        const UINT rw = atoi(argv[3]), rh = atoi(argv[4]), ow = atoi(argv[5]), oh = atoi(argv[6]), frames = atoi(argv[7]);
        bool still = false, live = false, resize = false, present = false, d3d11 = false, menu = false;
        std::vector<std::pair<UINT, UINT>> clicks;
        int warm = 0;
        DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        for (int i = 8; i < argc; ++i)
        {
            const std::string a = argv[i];
            if (a == "--still")
                still = true;
            else if (a == "--live")
                live = true;
            else if (a == "--resize")
                resize = true;
            else if (a == "--present")
                present = true;
            else if (a == "d3d11")
                d3d11 = true;
            else if (a == "menu")
                menu = true;
            else if (a == "click" && i + 2 < argc)
                clicks.push_back({ atoi(argv[i + 1]), atoi(argv[i + 2]) }), i += 2;
            else if (a == "--bgra8")
                format = DXGI_FORMAT_B8G8R8A8_UNORM;
            else if (a == "--rgba8")
                format = DXGI_FORMAT_R8G8B8A8_UNORM;
            else if (a == "--hdr10")
                format = DXGI_FORMAT_R10G10B10A2_UNORM;
            else if (a == "--warm" && i + 1 < argc)
                warm = atoi(argv[++i]);
            else
                return 2;
        }
        const UINT outTexel = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;

        const auto settings = [&](HMODULE module, UINT n)
        {
            if (!live)
                return;
            // Off for the first quarter, then on, moved every frame, swapped and off again.
            const UINT q = n * 8 / frames;
            const uint32_t mode = q >= 2 && q < 6 ? 2 : 0;
            const float split = q < 4 ? .25f + .5f * n / frames : .5f;
            const bool swap = q == 5;
            SetConfig(module, L"DlssNrCompare", &mode, 4);
            SetConfig(module, L"DlssNrCompareSplit", &split, 4);
            SetConfig(module, L"DlssNrCompareSwap", &swap, 1);
        };
        std::remove("OptiScaler.log");
        if (present)
            return PresentMode(in, outDir, rw, rh, frames, format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_FORMAT_R8G8B8A8_UNORM : format,
                               d3d11, menu, clicks, still, resize, warm, settings);
        HMODULE opti = LoadLibraryW(L"OptiScaler.dll");
        if (!opti)
            throw std::runtime_error("OptiScaler.dll did not load");
        const auto get = [&](auto*& f, const char* name)
        {
            f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(GetProcAddress(opti, name));
            if (!f)
                throw std::runtime_error(std::string("OptiScaler lacks ") + name);
        };
        NVSDK_NGX_Result (*init)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version);
        decltype(&NVSDK_NGX_D3D12_AllocateParameters) allocate;
        decltype(&NVSDK_NGX_D3D12_CreateFeature) create;
        decltype(&NVSDK_NGX_D3D12_EvaluateFeature) evaluate;
        decltype(&NVSDK_NGX_D3D12_ReleaseFeature) release;
        get(init, "NVSDK_NGX_D3D12_Init");
        get(allocate, "NVSDK_NGX_D3D12_AllocateParameters");
        get(create, "NVSDK_NGX_D3D12_CreateFeature");
        get(evaluate, "NVSDK_NGX_D3D12_EvaluateFeature");
        get(release, "NVSDK_NGX_D3D12_ReleaseFeature");

        IDXGIFactory6* factory = nullptr;
        Must(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
        IDXGIAdapter1* adapter = nullptr;
        for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                             IID_PPV_ARGS(&adapter)) == S_OK;
             ++i)
        {
            DXGI_ADAPTER_DESC1 d;
            adapter->GetDesc1(&d);
            if (d.VendorId == 0x1002)
                break;
            adapter->Release();
            adapter = nullptr;
        }
        if (!adapter)
            throw std::runtime_error("no AMD adapter");
        ID3D12Device* device = nullptr;
        Must(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
        ID3D12CommandQueue* queue = nullptr;
        Must(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
        ID3D12CommandAllocator* allocator = nullptr;
        Must(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "allocator");
        ID3D12GraphicsCommandList* list = nullptr;
        Must(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list)), "list");
        ID3D12Fence* fence = nullptr;
        Must(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        ID3D12QueryHeap* stamps = nullptr;
        D3D12_QUERY_HEAP_DESC qh { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 };
        Must(device->CreateQueryHeap(&qh, IID_PPV_ARGS(&stamps)), "timestamps");
        UINT64 value = 0, hz = 1;
        queue->GetTimestampFrequency(&hz);
        const auto submit = [&]
        {
            Must(list->Close(), "Close");
            ID3D12CommandList* l = list;
            queue->ExecuteCommandLists(1, &l);
            Must(queue->Signal(fence, ++value), "Signal");
            HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(value, done);
            if (WaitForSingleObject(done, 30000) != WAIT_OBJECT_0)
                throw std::runtime_error("GPU wait timed out");
            CloseHandle(done);
            Must(device->GetDeviceRemovedReason(), "device");
            Must(allocator->Reset(), "allocator Reset");
            Must(list->Reset(allocator, nullptr), "list Reset");
        };
        const auto texture = [&](UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_STATES state)
        {
            D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, f, { 1, 0 },
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
            ID3D12Resource* r = nullptr;
            Must(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r)), "texture");
            return r;
        };
        const auto buffer = [&](UINT64 size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state)
        {
            D3D12_HEAP_PROPERTIES hp { type };
            D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
            ID3D12Resource* r = nullptr;
            Must(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r)), "buffer");
            return r;
        };
        const auto turn = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
        {
            D3D12_RESOURCE_BARRIER v { D3D12_RESOURCE_BARRIER_TYPE_TRANSITION };
            v.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
            list->ResourceBarrier(1, &v);
        };
        const auto SRV = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        struct Guide
        {
            const char* name;
            DXGI_FORMAT format;
            UINT texel;
            ID3D12Resource *texture, *upload;
        } guides[3] = { { "color", DXGI_FORMAT_R16G16B16A16_FLOAT, 8 },
                        { "depth", DXGI_FORMAT_R32_FLOAT, 4 },
                        { "motion_vectors", DXGI_FORMAT_R16G16_FLOAT, 4 } };
        for (auto& g : guides)
        {
            g.texture = texture(rw, rh, g.format, SRV);
            g.upload = buffer(UINT64((rw * g.texel + 255) & ~255u) * rh, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        }
        ID3D12Resource* output = texture(ow, oh, format, UAV);
        const UINT outPitch = (ow * outTexel + 255) & ~255u;
        ID3D12Resource* readback = buffer(UINT64(outPitch) * oh + 256, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

        std::vector<float> jitter;
        {
            std::ifstream seq(in / "sequence.json");
            const std::string text { std::istreambuf_iterator<char>(seq), std::istreambuf_iterator<char>() };
            for (size_t at = 0; (at = text.find("\"jitter\": [", at)) != std::string::npos;)
            {
                at += 11;
                char* end = nullptr;
                jitter.push_back(strtof(text.c_str() + at, &end));
                jitter.push_back(strtof(strchr(end, ',') + 1, nullptr));
            }
        }
        const auto load = [&](UINT n)
        {
            char name[32];
            snprintf(name, sizeof name, "%04u.raw", n);
            for (auto& g : guides)
            {
                std::vector<char> raw(size_t(rw) * rh * g.texel);
                std::ifstream file(in / g.name / name, std::ios::binary);
                if (!(still && g.format == DXGI_FORMAT_R16G16_FLOAT) && !file.read(raw.data(), raw.size()))
                    throw std::runtime_error(std::string("no ") + g.name + " " + name);
                const UINT pitch = (rw * g.texel + 255) & ~255u;
                char* m = nullptr;
                Must(g.upload->Map(0, nullptr, (void**) &m), "Map");
                for (UINT y = 0; y < rh; ++y)
                    memcpy(m + size_t(y) * pitch, raw.data() + size_t(y) * rw * g.texel, size_t(rw) * g.texel);
                g.upload->Unmap(0, nullptr);
                turn(g.texture, SRV, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION to { g.texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX },
                    from { g.upload, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
                from.PlacedFootprint = { 0, { g.format, rw, rh, 1, pitch } };
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                turn(g.texture, D3D12_RESOURCE_STATE_COPY_DEST, SRV);
            }
        };

        Must(init(0x5e5e, L".", device, NVSDK_NGX_Version_API), "Init");
        NVSDK_NGX_Parameter* params = nullptr;
        Must(allocate(&params), "AllocateParameters");
        const auto feature = [&](UINT w, UINT h, UINT tw, UINT th)
        {
            params->Set(NVSDK_NGX_Parameter_Width, w);
            params->Set(NVSDK_NGX_Parameter_Height, h);
            params->Set(NVSDK_NGX_Parameter_OutWidth, tw);
            params->Set(NVSDK_NGX_Parameter_OutHeight, th);
            params->Set(NVSDK_NGX_Parameter_PerfQualityValue, int(w == tw ? NVSDK_NGX_PerfQuality_Value_DLAA : NVSDK_NGX_PerfQuality_Value_MaxQuality));
            params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
                        int((format == DXGI_FORMAT_R16G16B16A16_FLOAT ? NVSDK_NGX_DLSS_Feature_Flags_IsHDR : 0) |
                            NVSDK_NGX_DLSS_Feature_Flags_MVLowRes));
            NVSDK_NGX_Handle* handle = nullptr;
            Must(create(list, NVSDK_NGX_Feature_SuperSampling, params, &handle), "CreateFeature");
            submit();
            return handle;
        };
        NVSDK_NGX_Handle* handle = feature(rw, rh, ow, oh);
        double gpuMs = 0;
        const auto frame = [&](NVSDK_NGX_Handle* h, ID3D12Resource* target, UINT w, UINT hgt, UINT n, bool reset, const char* save)
        {
            params->Set(NVSDK_NGX_Parameter_Color, guides[0].texture);
            params->Set(NVSDK_NGX_Parameter_Depth, guides[1].texture);
            params->Set(NVSDK_NGX_Parameter_MotionVectors, guides[2].texture);
            params->Set(NVSDK_NGX_Parameter_Output, target);
            params->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.f);
            params->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.f);
            params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, still ? 0.f : jitter.at(n * 2));
            params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, still ? 0.f : jitter.at(n * 2 + 1));
            params->Set(NVSDK_NGX_Parameter_Reset, reset ? 1 : 0);
            params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, w);
            params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, hgt);
            params->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.f);
            params->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.f);
            params->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, 16.666f);
            list->EndQuery(stamps, D3D12_QUERY_TYPE_TIMESTAMP, 0);
            Must(evaluate(list, h, params, nullptr), "Evaluate");
            list->EndQuery(stamps, D3D12_QUERY_TYPE_TIMESTAMP, 1);
            list->ResolveQueryData(stamps, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, readback, UINT64(outPitch) * oh);
            if (save)
            {
                turn(target, UAV, D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION from { target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX },
                    to { readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
                to.PlacedFootprint = { 0, { format, ow, oh, 1, outPitch } };
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                turn(target, D3D12_RESOURCE_STATE_COPY_SOURCE, UAV);
            }
            submit();
            char* m = nullptr;
            Must(readback->Map(0, nullptr, (void**) &m), "Map");
            UINT64 t[2];
            memcpy(t, m + size_t(outPitch) * oh, sizeof t);
            gpuMs = double(t[1] - t[0]) * 1000 / double(hz);
            if (save)
            {
                std::ofstream file(outDir / save, std::ios::binary);
                for (UINT y = 0; y < oh; ++y)
                    file.write(m + size_t(y) * outPitch, std::streamsize(ow) * outTexel);
            }
            readback->Unmap(0, nullptr);
        };

        load(0);
        submit();
        // The runtime starts on a thread of its own. Always a multiple of 320 frames, so that the upscaler's own frame
        // count is at the same phase in every run.
        const ULONGLONG end = GetTickCount64() + warm * 1000ull;
        do
        {
            if (warm && GetTickCount64() > end)
                throw std::runtime_error("the network did not run (LogToFile off, or a cold cache: raise --warm)");
            for (int i = 0; i < 320; ++i)
                frame(handle, output, rw, rh, 0, false, nullptr), Sleep(1);
        } while (warm && !NetworkRuns());
        NVSDK_NGX_Handle* second = nullptr;
        ID3D12Resource* secondOutput = nullptr;
        std::vector<double> times;
        for (UINT n = 0; n < frames; ++n)
        {
            if (!still && n)
                load(n);
            settings(opti, n);
            if (resize && n == frames / 2)
            {
                second = feature(rw / 2, rh / 2, ow / 2, oh / 2);
                secondOutput = texture(ow / 2, oh / 2, format, UAV);
                for (int i = 0; i < 4; ++i)
                    frame(second, secondOutput, rw / 2, rh / 2, n, i == 0, nullptr);
                release(second);
            }
            char name[32];
            snprintf(name, sizeof name, "%04u.raw", n);
            frame(handle, output, rw, rh, still ? 0 : n, n == 0, name);
            times.push_back(gpuMs);
        }
        std::sort(times.begin(), times.end());
        printf("%u frames, network %s, evaluate %.3f ms (median)\n", frames, NetworkRuns() ? "ran" : "did not run",
               times[times.size() / 2]);
        release(handle);
        fflush(nullptr);
        TerminateProcess(GetCurrentProcess(), 0);
    }
    catch (const std::exception& e)
    {
        fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
