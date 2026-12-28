// Command lists through the submission proxy ([OpenNR-RR] Enabled=true arms it), the way a game makes them: one list
// before the swapchain, then CreateCommandList and CreateCommandList1 after it, all executed together every frame.
// Run with OptiScaler.dll as dxgi.dll beside it. For vkd3d-proton on Windows, put its d3d12.dll + d3d12core.dll
// beside it and DXVK's dxgi.dll as dxgi-original.dll (OptiScaler loads that one before system32's).
// --reentrant: vkd3d-proton's CreateCommandList calls its CreateCommandList1 (libs/vkd3d/device.c). The 3.2 release
// build inlines that call; Proton's own build (Cyberpunk's crash, 2026-12-07) makes it through the method's entry,
// which the proxy hooks too. This puts a CreateCommandList that does the same into vkd3d-proton 3.2's device vtable
// before OptiScaler sees the device (release build only: the slots are checked).
// Prints PASS and exits 0, or prints the faulting module + offset and exits 3.
//   cl /std:c++20 /EHsc /O2 tests\dx12_proxy_lists_smoke.cpp /link user32.lib
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <cstdio>
#include <cstring>
#include <utility>

static const GUID kLogicalList = { 0xb3c0e9a1, 0x4d2f, 0x4c77, { 0x9a, 0x18, 0x6f, 0x2d, 0x8e, 0x1b, 0x4c, 0x01 } };

static LONG WINAPI Crash(EXCEPTION_POINTERS* e)
{
    const auto* r = e->ExceptionRecord;
    HMODULE m = nullptr;
    wchar_t name[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR) r->ExceptionAddress, &m))
        GetModuleFileNameW(m, name, MAX_PATH);
    std::printf("CRASH %08lX at %ls+0x%llx", r->ExceptionCode, name,
                (unsigned long long) ((char*) r->ExceptionAddress - (char*) m));
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION)
        std::printf(" (%s 0x%llx)", r->ExceptionInformation[0] ? "write" : "read",
                    (unsigned long long) r->ExceptionInformation[1]);
    std::printf("\n");
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_EXECUTE_HANDLER;
}

#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        const HRESULT hr_ = (x);                                                                                       \
        if (FAILED(hr_))                                                                                               \
        {                                                                                                              \
            std::printf("FAIL %s: %08lX\n", #x, (unsigned long) hr_);                                                  \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

using PFN_CreateCommandList = HRESULT(WINAPI*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*,
                                               ID3D12PipelineState*, REFIID, void**);
using PFN_CreateCommandList1 = HRESULT(WINAPI*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, D3D12_COMMAND_LIST_FLAGS,
                                                REFIID, void**);
static PFN_CreateCommandList s_createList;
static PFN_CreateCommandList1 s_createList1;
static bool s_reenter;

// vkd3d-proton's d3d12_device_CreateCommandList, with its call to d3d12_device_CreateCommandList1 not inlined
static HRESULT WINAPI ReentrantCreateCommandList(ID3D12Device* device, UINT node, D3D12_COMMAND_LIST_TYPE type,
                                                 ID3D12CommandAllocator* alloc, ID3D12PipelineState* initial,
                                                 REFIID riid, void** out)
{
    if (!s_reenter)
        return s_createList(device, node, type, alloc, initial, riid, out);
    ID3D12GraphicsCommandList* list = nullptr;
    HRESULT hr = s_createList1(device, node, type, D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(&list));
    if (FAILED(hr))
        return hr;
    hr = list->Reset(alloc, initial);
    if (SUCCEEDED(hr))
        hr = list->QueryInterface(riid, out);
    list->Release();
    return hr;
}

static bool InstallReentrant()
{
    // vkd3d-proton 3.2 release, x64: CreateCommandList / CreateCommandList1, and where its device vtables are (one per
    // descriptor layout, all with both)
    constexpr size_t kCreateList = 0x98b0, kCreateList1 = 0x5410, kData = 0x56a000, kDataEnd = 0x572000;
    auto* core = reinterpret_cast<char*>(LoadLibraryW(L"d3d12core.dll"));
    if (!core)
        return false;
    s_createList = reinterpret_cast<PFN_CreateCommandList>(core + kCreateList);
    s_createList1 = reinterpret_cast<PFN_CreateCommandList1>(core + kCreateList1);
    int patched = 0;
    for (auto** slot = reinterpret_cast<void**>(core + kData); slot + 39 < reinterpret_cast<void**>(core + kDataEnd);
         ++slot)
    {
        if (*slot != core + kCreateList || slot[39] != core + kCreateList1)
            continue;
        DWORD old = 0;
        VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
        *slot = reinterpret_cast<void*>(&ReentrantCreateCommandList);
        VirtualProtect(slot, sizeof(void*), old, &old);
        ++patched;
    }
    std::printf("reentrant CreateCommandList in %d device vtables\n", patched);
    return patched > 0;
}

static bool IsProxy(IUnknown* list)
{
    IUnknown* logical = nullptr;
    if (FAILED(list->QueryInterface(kLogicalList, (void**) &logical)))
        return false;
    logical->Release();
    return true;
}

int main(int argc, char** argv)
{
    const bool reentrant = argc > 1 && std::strcmp(argv[1], "--reentrant") == 0;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SetUnhandledExceptionFilter(Crash);
    // First chance, but only inside d3d12core: the game's crash was there, and a handler up the stack must not hide it
    AddVectoredExceptionHandler(0, [](EXCEPTION_POINTERS* e) -> LONG
    {
        HMODULE m = nullptr;
        const bool core =
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR) e->ExceptionRecord->ExceptionAddress, &m) &&
            m == GetModuleHandleW(L"d3d12core.dll");
        return core && e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ? Crash(e)
                                                                                       : EXCEPTION_CONTINUE_SEARCH;
    });

    if (reentrant && !InstallReentrant())
        return std::printf("FAIL --reentrant needs vkd3d-proton 3.2's release d3d12core.dll beside the exe\n"), 1;
    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    HMODULE d3d12 = LoadLibraryW(L"d3d12.dll");
    if (!dxgi || !d3d12)
        return std::printf("FAIL load dxgi/d3d12\n"), 1;
    wchar_t d3dPath[MAX_PATH] {};
    GetModuleFileNameW(d3d12, d3dPath, MAX_PATH);
    std::printf("d3d12: %ls\n", d3dPath);
    auto createFactory = (decltype(&CreateDXGIFactory2)) GetProcAddress(dxgi, "CreateDXGIFactory2");
    auto createDevice = (PFN_D3D12_CREATE_DEVICE) GetProcAddress(d3d12, "D3D12CreateDevice");

    IDXGIFactory4* factory = nullptr;
    CHECK(createFactory(0, IID_PPV_ARGS(&factory)));
    IDXGIAdapter1* adapter = nullptr;
    CHECK(factory->EnumAdapters1(0, &adapter));
    ID3D12Device* device = nullptr;
    CHECK(createDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));
    ID3D12Device4* device4 = nullptr;
    CHECK(device->QueryInterface(IID_PPV_ARGS(&device4)));

    D3D12_COMMAND_QUEUE_DESC qd {};
    ID3D12CommandQueue* queue = nullptr;
    CHECK(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
    ID3D12CommandAllocator* alloc[3] {};
    for (auto*& a : alloc)
        CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)));

    // Before the swapchain: the early wrap (lists from the exe)
    ID3D12GraphicsCommandList* early = nullptr;
    CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[0], nullptr, IID_PPV_ARGS(&early)));
    CHECK(early->Close());
    s_reenter = reentrant;

    WNDCLASSW wc {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"proxy_lists_smoke";
    RegisterClassW(&wc);
    HWND window = CreateWindowW(wc.lpszClassName, L"proxy lists smoke", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, 656,
                                399, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC1 sd {};
    sd.Width = 640;
    sd.Height = 360;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* swap1 = nullptr;
    CHECK(factory->CreateSwapChainForHwnd(queue, window, &sd, nullptr, nullptr, &swap1));
    IDXGISwapChain3* swap = nullptr;
    CHECK(swap1->QueryInterface(IID_PPV_ARGS(&swap)));

    // After the swapchain: what a game's worker threads make while it loads
    ID3D12GraphicsCommandList* list = nullptr;
    CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[1], nullptr, IID_PPV_ARGS(&list)));
    CHECK(list->Close());
    ID3D12GraphicsCommandList* list1 = nullptr;
    CHECK(device4->CreateCommandList1(0, D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_FLAG_NONE,
                                      IID_PPV_ARGS(&list1)));
    std::printf("proxies: early %d, CreateCommandList %d, CreateCommandList1 %d\n", IsProxy(early), IsProxy(list),
                IsProxy(list1));

    D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2 };
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    CHECK(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)));
    const UINT rtvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    ID3D12Resource* buffers[2] {};
    for (UINT i = 0; i < 2; ++i)
    {
        CHECK(swap->GetBuffer(i, IID_PPV_ARGS(&buffers[i])));
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += i * rtvStep;
        device->CreateRenderTargetView(buffers[i], nullptr, h);
    }
    ID3D12Fence* fence = nullptr;
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    for (UINT64 frame = 1; frame <= 60; ++frame)
    {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            DispatchMessageW(&msg);
        for (auto* a : alloc)
            CHECK(a->Reset());
        CHECK(early->Reset(alloc[0], nullptr));
        CHECK(early->Close());
        const UINT index = swap->GetCurrentBackBufferIndex();
        D3D12_RESOURCE_BARRIER b {};
        b.Transition.pResource = buffers[index];
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        CHECK(list->Reset(alloc[1], nullptr));
        list->ResourceBarrier(1, &b);
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += index * rtvStep;
        const float colour[4] { 0.1f, 0.3f * (frame % 2), 0.6f, 1 };
        list->ClearRenderTargetView(h, colour, 0, nullptr);
        CHECK(list->Close());
        CHECK(list1->Reset(alloc[2], nullptr));
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list1->ResourceBarrier(1, &b);
        CHECK(list1->Close());
        ID3D12CommandList* lists[] { early, list, list1 };
        queue->ExecuteCommandLists(3, lists);
        CHECK(swap->Present(0, 0));
        CHECK(queue->Signal(fence, frame));
        CHECK(fence->SetEventOnCompletion(frame, event));
        if (WaitForSingleObject(event, 5000) != WAIT_OBJECT_0)
            return std::printf("FAIL GPU wait, frame %llu\n", frame), 1;
    }
    std::printf("PASS 60 frames, removed reason %08lX\n", (unsigned long) device->GetDeviceRemovedReason());
    std::fflush(stdout);
    // Teardown is not under test; skip it (OptiScaler's exit hooks run as for a game).
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
