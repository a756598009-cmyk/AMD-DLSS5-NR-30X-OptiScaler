// NR switched on during the game (OptiScaler/dlssnr/submission/LiveLists.h): lists the game made before that, native,
// record in two halves from their next Reset on, while other threads go on recording. Run it with
// "debug" for the debug layer (Graphics Tools), "warp" for Windows' software adapter.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#define LOG_WARN(...) ((void) 0)
#include "../OptiScaler/dlssnr/submission/LiveLists.h"
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

using namespace DlssNr::Submission;

static std::atomic<int> failures { 0 };

static void Check(bool ok, const char* what)
{
    if (!ok)
        ++failures;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    std::fflush(stdout);
}

static void Must(HRESULT hr, const char* what)
{
    if (SUCCEEDED(hr))
        return;
    std::printf("FAIL %s hr=%08lx\n", what, static_cast<unsigned long>(hr));
    std::exit(1);
}

static ID3D12Device* device = nullptr;
static Hooks::PFN_ExecuteCommandLists rawExecute = nullptr;
static std::atomic<int> betweens { 0 };

static void Between(ID3D12CommandQueue*, ID3D12CommandList*, void*) { ++betweens; }

static void WINAPI Execute(ID3D12CommandQueue* queue, UINT n, ID3D12CommandList* const* lists)
{
    Hooks::ExecuteExpanded(queue, n, lists, &Between, nullptr, rawExecute);
}

constexpr UINT64 kBytes = 256;

static ID3D12Resource* Buffer(D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state)
{
    const D3D12_HEAP_PROPERTIES hp { heap };
    const D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_BUFFER, 0, kBytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
    ID3D12Resource* r = nullptr;
    Must(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r)), "buffer");
    return r;
}

static ILogicalCommandList* Logical(IUnknown* list)
{
    ILogicalCommandList* logical = nullptr;
    list->QueryInterface(__uuidof(ILogicalCommandList), reinterpret_cast<void**>(&logical));
    if (logical)
        logical->Release(); // lives as long as the list
    return logical;
}

// One of the game's threads: a list it keeps, half of a pattern copied before the cut and half after it.
struct Recorder
{
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    ID3D12Resource *upload = nullptr, *back = nullptr;
    uint8_t* source = nullptr;
    const uint8_t* result = nullptr;
    UINT64 value = 0;
    int wrong = 0, splits = 0;

    explicit Recorder(ID3D12CommandQueue* q, bool open = true) : queue(q)
    {
        Must(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "allocator");
        if (open)
            Must(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list)),
                 "list");
        else
        {
            ID3D12Device4* device4 = nullptr;
            Must(device->QueryInterface(IID_PPV_ARGS(&device4)), "ID3D12Device4");
            Must(device4->CreateCommandList1(0, D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_FLAG_NONE,
                                             IID_PPV_ARGS(&list)),
                 "list1");
            device4->Release();
            Must(list->Reset(alloc, nullptr), "Reset");
        }
        Must(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        upload = Buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        back = Buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        Must(upload->Map(0, nullptr, reinterpret_cast<void**>(&source)), "map");
        Must(back->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&result))), "map");
    }
    ~Recorder()
    {
        list->Close();
        for (IUnknown* p : { (IUnknown*) list, (IUnknown*) alloc, (IUnknown*) fence, (IUnknown*) upload,
                             (IUnknown*) back })
            p->Release();
    }
    void Frame(bool cut)
    {
        ++value;
        for (UINT64 i = 0; i < kBytes; ++i)
            source[i] = static_cast<uint8_t>(value * 31 + i);
        list->CopyBufferRegion(back, 0, upload, 0, kBytes / 2);
        if (cut)
            if (auto* logical = Logical(list); logical && !logical->IsSplitIneligible())
                splits += logical->SplitSegments() == S_OK;
        list->CopyBufferRegion(back, kBytes / 2, upload, kBytes / 2, kBytes / 2);
        Must(list->Close(), "Close");
        ID3D12CommandList* l = list;
        queue->ExecuteCommandLists(1, &l);
        Must(queue->Signal(fence, value), "Signal");
        Must(fence->SetEventOnCompletion(value, nullptr), "wait");
        wrong += std::memcmp(source, result, kBytes) != 0;
        Must(alloc->Reset(), "allocator Reset");
        Must(list->Reset(alloc, nullptr), "Reset");
    }
};

int main(int argc, char** argv)
{
    bool debug = false, warp = false;
    for (int i = 1; i < argc; ++i)
    {
        debug |= !std::strcmp(argv[i], "debug");
        warp |= !std::strcmp(argv[i], "warp");
    }
    ID3D12InfoQueue* messages = nullptr;
    if (debug)
    {
        ID3D12Debug* layer = nullptr;
        Must(D3D12GetDebugInterface(IID_PPV_ARGS(&layer)), "debug layer");
        layer->EnableDebugLayer();
        layer->Release();
    }
    IDXGIFactory6* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    Must(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "factory");
    Must(warp ? factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))
              : factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)),
         "adapter");
    Must(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "device");
    device->QueryInterface(IID_PPV_ARGS(&messages));
    const D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
    ID3D12CommandQueue* queue = nullptr;
    Must(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
    rawExecute = reinterpret_cast<Hooks::PFN_ExecuteCommandLists>((*reinterpret_cast<void***>(queue))[10]);
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&rawExecute), Execute);
    Must(HRESULT_FROM_WIN32(DetourTransactionCommit()), "ExecuteCommandLists hook");
    NoteRawExecuteCommandLists(rawExecute);

    device->AddRef();
    const ULONG deviceRefs = device->Release();
    {
        // The game, with NR off
        Recorder open(queue), made1(queue, false), idle(queue);
        open.Frame(true);
        made1.Frame(true);
        Check(!Logical(open.list) && !open.wrong && !made1.wrong, "NR off: the lists are native");

        {
            CommandListProxy* wrapper = nullptr;
            Must(CommandListProxy::Create(device, idle.alloc, idle.list, &wrapper), "wrapper");
            Check(Live::Arm(wrapper) != nullptr && !Live::g_armed, "a list under a wrapper it does not know is refused");
            wrapper->Release();
        }

        // Switched on while eight threads record
        std::atomic<bool> stop { false };
        std::vector<std::unique_ptr<Recorder>> games;
        for (int i = 0; i < 8; ++i)
            games.push_back(std::make_unique<Recorder>(queue, i % 2 == 0));
        std::vector<std::thread> threads;
        for (auto& g : games)
            threads.emplace_back(
                [&stop, r = g.get()]
                {
                    while (!stop)
                        r->Frame(true);
                });
        Sleep(300);
        open.list->CopyBufferRegion(open.back, 0, open.upload, 0, 16); // this one is in the middle of a frame
        const char* why = Live::Arm(open.list);
        Check(!why, why ? why : "switched on with a list open and eight threads recording");
        Check(!Logical(open.list), "the list being recorded stays native until its Reset");
        open.Frame(true);
        Check(!open.wrong && open.splits == 0, "its frame is whole");
        Sleep(700);
        stop = true;
        for (auto& t : threads)
            t.join();
        int wrong = 0, idleThreads = 0;
        UINT64 frames = 0, splits = 0;
        for (auto& g : games)
            wrong += g->wrong, frames += g->value, splits += g->splits, idleThreads += g->splits == 0;
        std::printf("%llu frames on eight threads, %llu of them in two halves, %d wrong\n", frames, splits, wrong);
        Check(!wrong && !idleThreads && splits > 100, "every thread's lists split, and every frame is whole");

        betweens = 0;
        const int before = open.splits;
        for (int i = 0; i < 50; ++i)
            open.Frame(i % 2 == 0);
        Check(!open.wrong && open.splits - before == 25 && betweens == 25, "split on every other frame, once each");
        made1.Frame(true);
        Check(!made1.wrong && made1.splits == 0, "an idle list is native for the frame it was opened for");
        made1.Frame(true);
        Check(!made1.wrong && made1.splits == 1, "and splits after its Reset (CreateCommandList1)");

        // The object is still the game's own
        IUnknown *face = nullptr, *own = nullptr;
        ID3D12GraphicsCommandList* again = nullptr;
        Must(Logical(open.list)->QueryInterface(IID_PPV_ARGS(&again)), "QueryInterface");
        Must(open.list->QueryInterface(IID_PPV_ARGS(&face)), "QueryInterface");
        {
            NativeScope native(open.list);
            Must(open.list->QueryInterface(IID_PPV_ARGS(&own)), "QueryInterface");
        }
        Check(again == open.list && face == own, "its interfaces are the native list's");
        again->Release();
        own->Release();
        face->Release();

        // Closed by a hook of ours inside a call on another list, as HUDFix does with the frame generation's list
        {
            ID3D12CommandAllocator* alloc = nullptr;
            ID3D12GraphicsCommandList* inner = nullptr;
            Must(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "allocator");
            Must(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&inner)),
                 "list");
            bool closed = Logical(inner);
            for (int i = 0; i < 3; ++i)
            {
                {
                    NativeScope outer(open.list);
                    closed = SUCCEEDED(inner->Close()) && closed;
                }
                closed = SUCCEEDED(alloc->Reset()) && SUCCEEDED(inner->Reset(alloc, nullptr)) && closed;
            }
            closed = SUCCEEDED(inner->Close()) && closed;
            Check(closed, "a list closed inside a call on another one is reset again");
            inner->Release();
            alloc->Release();
        }

        // State set before the cut reaches the second half; ClearState and a refused split
        const D3D12_VIEWPORT viewport { 0, 0, 64, 64, 0, 1 };
        open.list->RSSetViewports(1, &viewport);
        Check(Logical(open.list)->CapturedViewportCount() == 1, "the state is recorded for the second half");
        ID3D12GraphicsCommandList4* list4 = nullptr;
        if (SUCCEEDED(open.list->QueryInterface(IID_PPV_ARGS(&list4))) && !debug)
        {
            list4->BeginRenderPass(0, nullptr, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
            list4->EndRenderPass();
            Check(Logical(open.list)->IsSplitIneligible(), "a render pass (List4) refuses the cut");
        }
        if (list4)
            list4->Release();
        open.Frame(false);
        Check(!open.wrong && !Logical(open.list)->IsSplitIneligible(), "and its next Reset allows it again");

        // Lists of other types, and OptiScaler's own
        for (const auto type : { D3D12_COMMAND_LIST_TYPE_BUNDLE, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                 D3D12_COMMAND_LIST_TYPE_COPY })
        {
            ID3D12CommandAllocator* alloc = nullptr;
            ID3D12GraphicsCommandList* list = nullptr;
            Must(device->CreateCommandAllocator(type, IID_PPV_ARGS(&alloc)), "allocator");
            Must(device->CreateCommandList(0, type, alloc, nullptr, IID_PPV_ARGS(&list)), "list");
            Must(list->Close(), "Close");
            Must(alloc->Reset(), "allocator Reset");
            Must(list->Reset(alloc, nullptr), "Reset");
            const bool native = !Logical(list);
            Must(list->Close(), "Close");
            Check(native && list->Release() == 0, "bundle, compute and copy lists are left alone");
            alloc->Release();
        }
        {
            ID3D12CommandAllocator* alloc = nullptr;
            ID3D12GraphicsCommandList* list = nullptr;
            Must(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "allocator");
            Must(Hooks::CreateProxiedCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                                 IID_PPV_ARGS(&list)),
                 "proxied list");
            Must(list->Close(), "Close");
            Must(alloc->Reset(), "allocator Reset");
            Must(list->Reset(alloc, nullptr), "Reset");
            auto* logical = Logical(list);
            const size_t adopted = Live::g_adopted.size();
            Check(logical && !Live::Find(logical->CurrentNativeList()) && logical->SplitSegments() == S_OK &&
                      Live::g_adopted.size() == adopted,
                  "a list made as a proxy has one recording, not two");
            Must(list->Close(), "Close");
            ID3D12CommandList* l = list;
            queue->ExecuteCommandLists(1, &l);
            list->Release();
            alloc->Release();
        }

        // Lists made and thrown away every frame: open from the start, and the addresses come back
        int whole = 0;
        for (int i = 0; i < 200; ++i)
        {
            Recorder brief(queue);
            const bool split = Logical(brief.list) != nullptr;
            brief.Frame(true);
            whole += split && brief.splits == 1 && !brief.wrong;
        }
        Check(whole == 200, "a list made for one frame splits in that frame, 200 times");
        std::printf("%zu lists adopted now\n", Live::g_adopted.size());
    }
    Check(Live::g_adopted.empty(), "no recording outlives its list");
    device->AddRef();
    const ULONG refs = device->Release();
    std::printf("device references %lu before, %lu after\n", deviceRefs, refs);
    Check(refs == deviceRefs, "nothing keeps the device");
    Check(SUCCEEDED(device->GetDeviceRemovedReason()), "the device is alive");
    if (messages)
    {
        const UINT64 n = messages->GetNumStoredMessages();
        int errors = 0;
        for (UINT64 i = 0; i < n; ++i)
        {
            SIZE_T size = 0;
            messages->GetMessage(i, nullptr, &size);
            std::vector<char> room(size);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(room.data());
            messages->GetMessage(i, m, &size);
            if (m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR && ++errors <= 5)
                std::printf("debug layer: %s\n", m->pDescription);
        }
        Check(!errors, "the debug layer has no errors");
    }
    std::printf("%s\n", failures ? "SOME FAILED" : "ALL PASSED");
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(failures));
}
