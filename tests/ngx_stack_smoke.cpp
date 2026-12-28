// Naughty Dog's engine calls the upscaler from job fibers of 192 KiB (UNCHARTED: Legacy of Thieves): create, evaluate,
// release and present on a fiber of a chosen size, and how much of it each call takes. The parent process is the
// debugger, so an overflow names the module it happened in. OptiScaler.dll is dxgi.dll beside the test
// (tools\test-ngx-stack.cmd).
//
//   ngx_stack_smoke.exe <sr|rr> <stack KiB> [frames] [output.bin]
//
// STACK_SWITCH=4,0,7: then the menu opens and picks each of these upscalers (OptiTypes.h), through OptiScaler.pdb
// beside it. STACK_PAUSE: ms between frames. STACK_DEBUG=1: D3D12's debug layer. STACK_WARP=1: no GPU.
//
// Exit code: 0, or the exception that ended the child.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <dbghelp.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <intrin.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "dbghelp.lib")

namespace
{
constexpr UINT kInW = 1280, kInH = 720, kOutW = 1920, kOutH = 1080;

void Must(HRESULT hr, const char* what)
{
    if (FAILED(hr))
        throw std::runtime_error(std::string(what) + " failed, HRESULT " + std::to_string(unsigned(hr)));
}
void Must(NVSDK_NGX_Result r, const char* what)
{
    if (NVSDK_NGX_FAILED(r))
        throw std::runtime_error(std::string(what) + " failed, NGX " + std::to_string(unsigned(r)));
}
template <class F> F Export(const char* name)
{
    auto f = reinterpret_cast<F>(GetProcAddress(GetModuleHandleW(L"dxgi.dll"), name));
    if (!f)
        throw std::runtime_error(std::string("OptiScaler lacks ") + name);
    return f;
}

struct Pdb
{
    HANDLE process = GetCurrentProcess();
    DWORD64 base = 0;
    Pdb()
    {
        SymSetOptions(SYMOPT_UNDNAME);
        wchar_t path[MAX_PATH];
        const auto module = GetModuleHandleW(L"dxgi.dll");
        GetModuleFileNameW(module, path, MAX_PATH);
        if (SymInitializeW(process, L".", FALSE))
            base = SymLoadModuleExW(process, nullptr, path, nullptr, DWORD64(module), 0, nullptr, 0);
    }
    void* Find(const wchar_t* name)
    {
        std::vector<BYTE> storage(sizeof(SYMBOL_INFOW) + MAX_SYM_NAME * sizeof(wchar_t));
        auto symbol = (SYMBOL_INFOW*) storage.data();
        symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
        symbol->MaxNameLen = MAX_SYM_NAME;
        if (!base || !SymFromNameW(process, name, symbol))
            throw std::runtime_error("no OptiScaler.pdb beside dxgi.dll, or a symbol it lacks");
        return (void*) symbol->Address;
    }
    DWORD Offset(const wchar_t* of, const wchar_t* field)
    {
        SYMBOL_INFOW type { sizeof(type) };
        SymGetTypeFromNameW(process, base, of, &type);
        DWORD count = 0;
        SymGetTypeInfo(process, base, type.TypeIndex, TI_GET_CHILDRENCOUNT, &count);
        std::vector<BYTE> list(sizeof(TI_FINDCHILDREN_PARAMS) + count * sizeof(ULONG));
        auto children = (TI_FINDCHILDREN_PARAMS*) list.data();
        children->Count = count;
        SymGetTypeInfo(process, base, type.TypeIndex, TI_FINDCHILDREN, children);
        for (DWORD i = 0; i < count; ++i)
        {
            WCHAR* name = nullptr;
            DWORD offset = 0;
            if (!SymGetTypeInfo(process, base, children->ChildId[i], TI_GET_SYMNAME, &name))
                continue;
            const bool found =
                !wcscmp(name, field) && SymGetTypeInfo(process, base, children->ChildId[i], TI_GET_OFFSET, &offset);
            LocalFree(name);
            if (found)
                return offset;
        }
        throw std::runtime_error("a field the PDB lacks");
    }
};

// The game's job fiber: `work` runs on it with 18 KiB already taken, as in the player's dump
struct JobFiber
{
    static constexpr size_t kUsed = 18 * 1024;
    size_t size = 0, peak = 0;
    void* main = nullptr;
    void* fiber = nullptr;
    std::function<void()> work;
    std::string error;

    explicit JobFiber(size_t bytes) : size(bytes)
    {
        main = ConvertThreadToFiber(nullptr);
        fiber = CreateFiberEx(4096, size, 0, &Entry, this);
        if (!main || !fiber)
            throw std::runtime_error("CreateFiberEx failed");
        Run(
            [this]
            {
                ULONG_PTR low, high;
                GetCurrentThreadStackLimits(&low, &high);
                size = high - low;
            });
        std::printf("ok   fiber of %zu KiB\n", size / 1024);
    }
    __declspec(noinline) void Call()
    {
        auto taken = (volatile char*) _alloca(kUsed);
        taken[0] = 0;
        ULONG_PTR low, high;
        GetCurrentThreadStackLimits(&low, &high);
        // Downwards, for the guard page to commit the rest; the last pages are the overflow's own
        const auto first = (BYTE*) low + 0x5000, now = (BYTE*) _AddressOfReturnAddress();
        for (auto at = (BYTE*) (((ULONG_PTR) taken - 4096) & ~7ull); at >= first; at -= 8)
            *(volatile UINT64*) at = 0xA5A5A5A5A5A5A5A5ull;
        work();
        auto at = first;
        while (at < (BYTE*) taken - 4096 - 8 && *(UINT64*) at == 0xA5A5A5A5A5A5A5A5ull)
            at += 8;
        peak = now - at - kUsed;
    }
    static void CALLBACK Entry(void* self)
    {
        for (auto& f = *(JobFiber*) self;; SwitchToFiber(f.main))
            try
            {
                f.error.clear();
                f.Call();
            }
            catch (const std::exception& e)
            {
                f.error = e.what();
            }
    }
    size_t Run(std::function<void()> what)
    {
        work = std::move(what);
        SwitchToFiber(fiber);
        if (!error.empty())
            throw std::runtime_error(error);
        return peak;
    }
};

struct Texture
{
    const char* key;
    UINT w, h, texel;
    DXGI_FORMAT format;
    ID3D12Resource* resource = nullptr;
};

struct Game
{
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    IDXGISwapChain1* swapchain = nullptr;
    UINT64 value = 0;
    std::vector<Texture> textures {
        { NVSDK_NGX_Parameter_Color, kInW, kInH, 8, DXGI_FORMAT_R16G16B16A16_FLOAT },
        { NVSDK_NGX_Parameter_Depth, kInW, kInH, 4, DXGI_FORMAT_R32_FLOAT },
        { NVSDK_NGX_Parameter_MotionVectors, kInW, kInH, 4, DXGI_FORMAT_R16G16_FLOAT },
        { NVSDK_NGX_Parameter_GBuffer_Normals, kInW, kInH, 8, DXGI_FORMAT_R16G16B16A16_FLOAT },
        { NVSDK_NGX_Parameter_GBuffer_Roughness, kInW, kInH, 2, DXGI_FORMAT_R16_FLOAT },
        { "DLSS.Input.DiffuseAlbedo", kInW, kInH, 4, DXGI_FORMAT_R8G8B8A8_UNORM },
        { "DLSS.Input.SpecularAlbedo", kInW, kInH, 4, DXGI_FORMAT_R8G8B8A8_UNORM },
        { NVSDK_NGX_Parameter_Output, kOutW, kOutH, 8, DXGI_FORMAT_R16G16B16A16_FLOAT },
    };

    ID3D12Resource* Buffer(D3D12_HEAP_TYPE type, UINT64 bytes)
    {
        D3D12_HEAP_PROPERTIES hp { type };
        D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
        ID3D12Resource* r = nullptr;
        Must(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                             type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ
                                                                            : D3D12_RESOURCE_STATE_COPY_DEST,
                                             nullptr, IID_PPV_ARGS(&r)),
             "buffer");
        return r;
    }
    void Copy(Texture& t, ID3D12Resource* buffer, bool back)
    {
        const UINT pitch = (t.w * t.texel + 255) & ~255u;
        D3D12_TEXTURE_COPY_LOCATION a { t.resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX },
            b { buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
        b.PlacedFootprint = { 0, { t.format, t.w, t.h, 1, pitch } };
        const auto rest = back ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto copy = back ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
        D3D12_RESOURCE_BARRIER to {}, from {};
        to.Transition = { t.resource, 0, rest, copy };
        from.Transition = { t.resource, 0, copy, rest };
        list->ResourceBarrier(1, &to);
        list->CopyTextureRegion(back ? &b : &a, 0, 0, 0, back ? &a : &b, nullptr);
        list->ResourceBarrier(1, &from);
    }

    Game()
    {
        if (getenv("STACK_DEBUG"))
        {
            ID3D12Debug* layer = nullptr;
            Must(D3D12GetDebugInterface(IID_PPV_ARGS(&layer)), "the D3D12 debug layer");
            layer->EnableDebugLayer();
        }
        IDXGIFactory6* f = nullptr;
        Must(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        IDXGIAdapter1* a = nullptr;
        Must(f->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)), "adapter");
        if (getenv("STACK_WARP"))
            Must(f->EnumWarpAdapter(IID_PPV_ARGS(&a)), "WARP");
        Must(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
        Must(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
        WNDCLASSW wc {};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"ngx_stack_smoke";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, wc.lpszClassName, WS_OVERLAPPEDWINDOW, 0, 0, kOutW, kOutH,
                                    nullptr, nullptr, wc.hInstance, nullptr);
        DXGI_SWAP_CHAIN_DESC1 sd {};
        sd.Width = kOutW, sd.Height = kOutH, sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.SampleDesc = { 1, 0 };
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        Must(f->CreateSwapChainForHwnd(queue, hwnd, &sd, nullptr, nullptr, &swapchain), "CreateSwapChainForHwnd");
        // FSR FG's swapchain makes its buffers here
        for (UINT i = 0; i < 2; ++i)
        {
            ID3D12Resource* back = nullptr;
            Must(swapchain->GetBuffer(i, IID_PPV_ARGS(&back)), "GetBuffer");
            back->Release();
        }
        Must(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator)), "allocator");
        Must(device->CreateCommandList(0, qd.Type, allocator, nullptr, IID_PPV_ARGS(&list)), "list");
        Must(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        for (auto& t : textures)
        {
            D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                     0,
                                     t.w,
                                     t.h,
                                     1,
                                     1,
                                     t.format,
                                     { 1, 0 },
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
            const bool output = !strcmp(t.key, NVSDK_NGX_Parameter_Output);
            Must(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                 output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                                                        : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                 nullptr, IID_PPV_ARGS(&t.resource)),
                 t.key);
            if (!output)
                Fill(t);
        }
        Submit();
    }
    void Fill(Texture& t)
    {
        const UINT pitch = (t.w * t.texel + 255) & ~255u;
        auto buffer = Buffer(D3D12_HEAP_TYPE_UPLOAD, UINT64(pitch) * t.h);
        BYTE* bytes = nullptr;
        Must(buffer->Map(0, nullptr, (void**) &bytes), "Map");
        const bool colour = !strcmp(t.key, NVSDK_NGX_Parameter_Color);
        for (UINT y = 0; y < t.h; ++y)
            for (UINT x = 0; x < t.w; ++x)
            {
                auto p = bytes + size_t(y) * pitch + size_t(x) * t.texel;
                const UINT16 half = UINT16(0x3000 + ((x / 7 ^ y / 5) & 31) * 80 + (x * 13 + y * 7) % 64);
                if (colour)
                {
                    const UINT16 c[4] { half, UINT16(half - 0x300), UINT16(half + 0x100), 0x3C00 };
                    memcpy(p, c, 8);
                }
                else if (t.format == DXGI_FORMAT_R32_FLOAT)
                    *(float*) p = .2f + .6f * y / t.h;
                else if (t.format == DXGI_FORMAT_R16G16_FLOAT)
                    memset(p, 0, 4);
                else if (t.texel == 8)
                {
                    const UINT16 n[4] { 0, 0, 0x3C00, 0x3800 };
                    memcpy(p, n, 8);
                }
                else if (t.texel == 2)
                    *(UINT16*) p = 0x3800;
                else
                    *(UINT*) p = 0xFF808080u;
            }
        buffer->Unmap(0, nullptr);
        Copy(t, buffer, false);
    }
    void Submit()
    {
        Must(list->Close(), "Close");
        ID3D12CommandList* l = list;
        queue->ExecuteCommandLists(1, &l);
        Must(queue->Signal(fence, ++value), "Signal");
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(value, done);
        if (WaitForSingleObject(done, 20000) != WAIT_OBJECT_0)
            throw std::runtime_error("GPU wait timed out");
        CloseHandle(done);
        Must(device->GetDeviceRemovedReason(), "the device");
        Must(allocator->Reset(), "allocator Reset");
        Must(list->Reset(allocator, nullptr), "list Reset");
    }
    UINT64 Output(const char* path)
    {
        auto& t = textures.back();
        const UINT pitch = (t.w * t.texel + 255) & ~255u;
        auto buffer = Buffer(D3D12_HEAP_TYPE_READBACK, UINT64(pitch) * t.h);
        Copy(t, buffer, true);
        Submit();
        BYTE* bytes = nullptr;
        Must(buffer->Map(0, nullptr, (void**) &bytes), "Map");
        UINT64 hash = 0xcbf29ce484222325ull, lit = 0;
        FILE* file = path ? fopen(path, "wb") : nullptr;
        for (UINT y = 0; y < t.h; ++y)
        {
            auto row = bytes + size_t(y) * pitch;
            for (UINT i = 0; i < t.w * t.texel; ++i)
                hash = (hash ^ row[i]) * 0x100000001b3ull, lit += row[i] != 0;
            if (file)
                fwrite(row, 1, t.w * t.texel, file);
        }
        if (file)
            fclose(file);
        if (!lit)
            throw std::runtime_error("the output is black");
        buffer->Release();
        return hash;
    }
};

int Run(int argc, char** argv)
{
    const bool rr = !strcmp(argv[1], "rr");
    const int frames = argc > 3 ? atoi(argv[3]) : 20;
    Game g;
    JobFiber job(size_t(atoi(argv[2])) * 1024);
    auto stage = [&](const char* what, std::function<void()> work)
    {
        const auto start = GetTickCount64();
        const size_t peak = job.Run(std::move(work));
        std::printf("ok   %-22s %5.1f KiB of the caller's stack, %llu ms\n", what, peak / 1024.,
                    GetTickCount64() - start);
    };

    using Init = NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version);
    NVSDK_NGX_Parameter* p = nullptr;
    NVSDK_NGX_Handle* handle = nullptr;
    auto create = Export<decltype(&NVSDK_NGX_D3D12_CreateFeature)>("NVSDK_NGX_D3D12_CreateFeature");
    auto evaluate = Export<decltype(&NVSDK_NGX_D3D12_EvaluateFeature)>("NVSDK_NGX_D3D12_EvaluateFeature");
    auto release = Export<decltype(&NVSDK_NGX_D3D12_ReleaseFeature)>("NVSDK_NGX_D3D12_ReleaseFeature");

    stage("Init",
          [&]
          {
              Must(Export<Init>("NVSDK_NGX_D3D12_Init")(0x5e5e, L".", g.device, NVSDK_NGX_Version_API), "Init");
              Must(Export<decltype(&NVSDK_NGX_D3D12_AllocateParameters)>("NVSDK_NGX_D3D12_AllocateParameters")(&p),
                   "parameters");
          });
    auto make = [&]
    {
        p->Set(NVSDK_NGX_Parameter_Width, kInW);
        p->Set(NVSDK_NGX_Parameter_Height, kInH);
        p->Set(NVSDK_NGX_Parameter_OutWidth, kOutW);
        p->Set(NVSDK_NGX_Parameter_OutHeight, kOutH);
        p->Set(NVSDK_NGX_Parameter_PerfQualityValue, int(NVSDK_NGX_PerfQuality_Value_MaxQuality));
        p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
               int(NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                   NVSDK_NGX_DLSS_Feature_Flags_AutoExposure));
        p->Set(NVSDK_NGX_Parameter_DLSS_Denoise_Mode, int(NVSDK_NGX_DLSS_Denoise_Mode_DLUnified));
        p->Set(NVSDK_NGX_Parameter_DLSS_Roughness_Mode, int(NVSDK_NGX_DLSS_Roughness_Mode_Unpacked));
        p->Set(NVSDK_NGX_Parameter_Use_HW_Depth, int(NVSDK_NGX_DLSS_Depth_Type_HW));
        Must(create(g.list, rr ? NVSDK_NGX_Feature_RayReconstruction : NVSDK_NGX_Feature_SuperSampling, p, &handle),
             "CreateFeature");
    };
    int frame = 0;
    auto draw = [&]
    {
        for (auto& t : g.textures)
            p->Set(t.key, t.resource);
        p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, (frame % 8) / 8.f - .4375f);
        p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, (frame * 3 % 8) / 8.f - .4375f);
        p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.f);
        p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.f);
        p->Set(NVSDK_NGX_Parameter_Reset, frame == 0 ? 1 : 0);
        p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, kInW);
        p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, kInH);
        p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.f);
        p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.f);
        p->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, 16.f);
        Must(evaluate(g.list, handle, p, nullptr), "EvaluateFeature");
        ++frame;
    };
    auto present = [&]
    {
        g.swapchain->Present(0, 0);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            DispatchMessageW(&msg);
    };
    const DWORD pause = getenv("STACK_PAUSE") ? atoi(getenv("STACK_PAUSE")) : 0;
    for (int round = 0; round < 2; ++round)
    {
        frame = 0;
        stage("CreateFeature", make);
        stage("lists", [&] { g.Submit(); });
        stage("first EvaluateFeature", draw);
        size_t most = 0, submit = 0, shown = 0;
        LARGE_INTEGER t0, t1, hz;
        QueryPerformanceFrequency(&hz);
        std::vector<double> us;
        for (int i = 1; i < frames; ++i)
        {
            submit = std::max(submit, job.Run([&] { g.Submit(); }));
            shown = std::max(shown, job.Run(present));
            QueryPerformanceCounter(&t0);
            most = std::max(most, job.Run(draw));
            QueryPerformanceCounter(&t1);
            us.push_back(1e6 * (t1.QuadPart - t0.QuadPart) / hz.QuadPart);
            Sleep(pause);
        }
        std::sort(us.begin(), us.end());
        g.Submit();
        std::printf(
            "ok   %d frames: EvaluateFeature %.1f KiB, lists %.1f KiB, Present %.1f KiB; median %.0f us with the "
            "painting; image %016llx\n",
            frames, most / 1024., submit / 1024., shown / 1024., us.empty() ? 0. : us[us.size() / 2],
            g.Output(argc > 4 ? argv[4] : nullptr));
        for (const char* to = round ? getenv("STACK_SWITCH") : nullptr; to;
             to = strchr(to, ',') ? strchr(to, ',') + 1 : nullptr)
        {
            static Pdb pdb;
            *(bool*) pdb.Find(L"MenuCommon::_isVisible") = true;
            auto state = *(BYTE**) pdb.Find(L"State::_instance");
            *(int*) (state + pdb.Offset(L"State", L"newBackend")) = atoi(to);
            job.Run([&] { ((void (*)(bool)) pdb.Find(L"MenuCommon::RequestBackends"))(false); });
            most = shown = 0;
            for (int i = 0; i < frames; ++i)
            {
                most = std::max(most, job.Run(draw));
                g.Submit();
                shown = std::max(shown, job.Run(present));
                Sleep(pause);
            }
            const auto imgui = *(BYTE**) pdb.Find(L"GImGui");
            const int vertices =
                *(int*) (imgui + pdb.Offset(L"ImGuiContext", L"IO") + pdb.Offset(L"ImGuiIO", L"MetricsRenderVertices"));
            std::printf("ok   to upscaler %d with the menu open (%d vertices): EvaluateFeature %.1f KiB, Present %.1f "
                        "KiB; image %016llx\n",
                        atoi(to), vertices, most / 1024., shown / 1024., g.Output(nullptr));
        }
        stage("ReleaseFeature", [&] { Must(release(handle), "ReleaseFeature"); });
    }
    return 0;
}

std::string Where(HANDLE process, void* address)
{
    HMODULE modules[1024];
    DWORD bytes = 0;
    EnumProcessModules(process, modules, sizeof(modules), &bytes);
    for (DWORD i = 0; i < bytes / sizeof(HMODULE); ++i)
    {
        MODULEINFO info {};
        GetModuleInformation(process, modules[i], &info, sizeof(info));
        if (address < info.lpBaseOfDll || address >= (BYTE*) info.lpBaseOfDll + info.SizeOfImage)
            continue;
        char name[MAX_PATH] {}, text[MAX_PATH + 32];
        GetModuleBaseNameA(process, modules[i], name, MAX_PATH);
        sprintf_s(text, "%s+0x%llx", name, (BYTE*) address - (BYTE*) info.lpBaseOfDll);
        return text;
    }
    return "?";
}

int Debug()
{
    std::wstring command = GetCommandLineW();
    SetEnvironmentVariableW(L"NGX_STACK_CHILD", L"1");
    STARTUPINFOW si { sizeof(si) };
    PROCESS_INFORMATION pi {};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, DEBUG_ONLY_THIS_PROCESS, nullptr, nullptr, &si,
                        &pi))
        return 101;
    DEBUG_EVENT e {};
    while (WaitForDebugEvent(&e, 180000))
    {
        DWORD go = DBG_CONTINUE;
        if (e.dwDebugEventCode == EXCEPTION_DEBUG_EVENT)
        {
            const auto& r = e.u.Exception.ExceptionRecord;
            if (r.ExceptionCode != EXCEPTION_BREAKPOINT)
                go = DBG_EXCEPTION_NOT_HANDLED;
            if (r.ExceptionCode == EXCEPTION_STACK_OVERFLOW || !e.u.Exception.dwFirstChance)
            {
                std::printf("FAIL exception %08lx at %s\n", r.ExceptionCode,
                            Where(pi.hProcess, r.ExceptionAddress).c_str());
                HANDLE thread = OpenThread(THREAD_GET_CONTEXT, FALSE, e.dwThreadId);
                CONTEXT c {};
                c.ContextFlags = CONTEXT_FULL;
                GetThreadContext(thread, &c);
                std::vector<UINT64> stack(8192);
                SIZE_T got = 0;
                ReadProcessMemory(pi.hProcess, (void*) c.Rsp, stack.data(), stack.size() * 8, &got);
                if (!got)
                    ReadProcessMemory(pi.hProcess, (void*) c.Rsp, stack.data(), 4096 - (c.Rsp & 4095), &got);
                int shown = 0;
                for (size_t i = 0; i < got / 8 && shown < 16; ++i)
                    if (const auto at = Where(pi.hProcess, (void*) stack[i]);
                        at.starts_with("dxgi") || at.starts_with("ngx") || at.starts_with("amdxc"))
                        std::printf("     rsp+%-6zx %s\n", i * 8, at.c_str()), ++shown;
                TerminateProcess(pi.hProcess, r.ExceptionCode);
            }
        }
        if (e.dwDebugEventCode == OUTPUT_DEBUG_STRING_EVENT && getenv("STACK_DEBUG"))
        {
            std::string text(e.u.DebugString.nDebugStringLength, 0);
            ReadProcessMemory(pi.hProcess, e.u.DebugString.lpDebugStringData, text.data(), text.size(), nullptr);
            if (text.starts_with("D3D12"))
                std::printf("%s\n", text.c_str());
        }
        const bool over = e.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT;
        if (e.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT)
            CloseHandle(e.u.CreateProcessInfo.hFile);
        if (e.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT)
            CloseHandle(e.u.LoadDll.hFile);
        ContinueDebugEvent(e.dwProcessId, e.dwThreadId, go);
        if (over)
            return int(e.u.ExitProcess.dwExitCode);
    }
    std::printf("FAIL the child hung\n");
    TerminateProcess(pi.hProcess, 124);
    return 124;
}
} // namespace

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3)
        return 100;
    if (!getenv("NGX_STACK_CHILD"))
        return Debug();
    try
    {
        const int result = Run(argc, argv);
        TerminateProcess(GetCurrentProcess(), result);
    }
    catch (const std::exception& e)
    {
        std::printf("FAIL %s\n", e.what());
    }
    TerminateProcess(GetCurrentProcess(), 100);
}
