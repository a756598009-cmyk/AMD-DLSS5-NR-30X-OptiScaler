#include "pch.h"
#include "OpenFG_Pacer.h"

#ifndef OPENFG_PACER_STANDALONE
#include <State.h>
#include <hooks/Amdxc64_Hooks.h>
#endif
#include "OpenFG_StallWatch.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

namespace OpenFG
{
namespace
{

using Clock = std::chrono::steady_clock;

constexpr uint32_t Sets = 6;     // real frames in flight: generated, waiting for the GPU, being presented, spares
constexpr uint32_t Lists = 16;   // command allocators per ring
constexpr uint32_t MaxGen = 5;
constexpr uint32_t PrepareGen = 3; // generated frames' textures made ahead per set (4X); more only when a count asks
constexpr uint32_t Loose = 4;    // copies of Streamline's own presents that come while the pacer is in charge
constexpr uint32_t LooseSet = ~0u;
constexpr uint64_t MaxCopiesAhead = 4;
constexpr double CopyLeadMs = 4.0;    // the copy's head start on its Present, at most (and 0.9 of a step)

thread_local bool t_presenting = false;
thread_local bool t_ffxCreating = false; // FSRFG_Dx12 is creating the FFX swapchain on this thread
thread_local bool t_anyMultiplier = false;
std::atomic<bool> s_installed { false };
std::atomic<bool> s_fed { false }; // the installed pacer is fed by the FFX frame generation callback
std::atomic<uint32_t> s_gameFrames { 0 };
std::atomic<int64_t> s_lastOwnPresent { 0 }; // steady clock ticks of the pacer's last own present
std::atomic<int64_t> s_lastChange { 0 };     // steady clock ticks of the game's last multiplier change
std::atomic<bool> s_dynamic { false };       // the game's Dynamic MFG: the pacer presents every count (2X..6X)
std::atomic<uint32_t> s_dynMax { 0 };
std::atomic<float> s_dynTarget { 0.0f };

// The frame brake turned itself off for the session (it measured real frames slower with it), and why. A new swapchain
// (resize) keeps it off.
std::atomic<bool> s_brakeOff { false };
std::mutex s_brakeOffMutex;
std::string s_brakeOffWhy;

// The driver's Anti-Lag 2 sleep at 4X+ as ll_antilag2 last set it: -1 never asked, 0 off (OpenFGAntiLagAt4X false),
// 1 on, 2 turned off by its watch (s_al2Why)
std::atomic<int> s_al2State { -1 };
std::mutex s_al2Mutex;
std::string s_al2Why;

double Ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

// The high resolution timer alone, no spin: wakes up to ~1 ms late (the timer's resolution is ~0.5 ms), for waits
// that need no precision (a copy's head start)
void WaitRoughly(Clock::time_point t)
{
    static thread_local HANDLE timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    for (double left = Ms(t - Clock::now()); left > 0.6 && timer != nullptr; left = Ms(t - Clock::now()))
    {
        LARGE_INTEGER due { .QuadPart = -static_cast<LONGLONG>(std::min(left - 0.5, 1.0) * 10000.0) };

        if (!SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0))
            return;

        WaitForSingleObject(timer, 50);
    }
}

// One sleep on the high resolution timer (it wakes ~0.5 ms after the time asked, up to ~1 ms)
void Nap(double ms)
{
    static thread_local HANDLE timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due { .QuadPart = -static_cast<LONGLONG>(std::max(ms, 0.01) * 10000.0) };

    if (timer != nullptr && SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0))
        WaitForSingleObject(timer, 50);
    else
        Sleep(0);
}

// A high resolution timer a millisecond at a time, then a spin
void WaitUntil(Clock::time_point t)
{
    static thread_local HANDLE timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    for (;;)
    {
        const double left = Ms(t - Clock::now());

        if (left <= 0.0)
            return;

        if (left > 0.6 && timer != nullptr)
        {
            LARGE_INTEGER due { .QuadPart = -static_cast<LONGLONG>(std::min(left - 0.5, 1.0) * 10000.0) };

            if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0))
            {
                WaitForSingleObject(timer, 50);
                continue;
            }
        }

        YieldProcessor();
    }
}

// The AMD driver's Anti-Lag interface (Anti-Lag 2 SDK, MIT: ffx_antilag2_dx12.h), only for the frame generation
// declaration below
struct DECLSPEC_UUID("44085fbe-e839-40c5-bf38-0ebc5ab4d0a6") AmdAntiLagApi : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE UpdateAntiLagState(void* data) = 0;
};

struct AmdAntiLagData2 // APIData_v2
{
    uint32_t size;
    uint32_t version;
    uint32_t flags; // bit 2: signalFgFrameType, bit 3: isInterpolatedFrame
    uint64_t frameIndex;
    uint64_t reserved[19];
};
static_assert(sizeof(AmdAntiLagData2) == 176);

// The driver's Anti-Lag (amdxc64, regular or Anti-Lag 2) waits inside Present, up to 200 ms, for the GPU to reach the
// first work of one of the last 6 presents, unless an interpolated frame was declared within the last 4 presents and
// this present is real. With 4+ presents per real frame that wait came every real frame (test 13/14). Before each of
// our presents: "interpolated" (arms the countdown), then "real". No state change otherwise (no enable / disable).
class FrameGenDeclaration
{
  public:
    void Init(ID3D12Device* device)
    {
        HMODULE amd = GetModuleHandleW(L"amdxc64.dll");
        using Create = HRESULT(__cdecl*)(IUnknown*, REFIID, void**);
        auto create = amd ? reinterpret_cast<Create>(GetProcAddress(amd, "AmdExtD3DCreateInterface")) : nullptr;

        if (create == nullptr)
            return;

#ifndef OPENFG_PACER_STANDALONE
        Amdxc64Hooks::giveGameAl2Proxy = false;
#endif
        create(device, __uuidof(AmdAntiLagApi), reinterpret_cast<void**>(&_api));
#ifndef OPENFG_PACER_STANDALONE
        Amdxc64Hooks::giveGameAl2Proxy = true;
#endif
        LOG_INFO("OpenFG pacer: driver Anti-Lag interface {}", _api ? "found, frame generation declared per present"
                                                                   : "not found");
    }

    void BeforePresent()
    {
        if (_api == nullptr)
            return;

        AmdAntiLagData2 d {};
        d.size = sizeof(d);
        d.version = 2;
        d.flags = 4 | 8;
        _api->UpdateAntiLagState(&d);
        d.flags = 4;
        _api->UpdateAntiLagState(&d);
    }

    ~FrameGenDeclaration()
    {
        if (_api)
            _api->Release();
    }

  private:
    AmdAntiLagApi* _api = nullptr;
};

// Plain format of the same layout (the runtime writes typed UAVs; a copy to the swapchain only needs the family)
DXGI_FORMAT PlainFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return f;
    }
}

bool WaitFence(ID3D12Fence* fence, uint64_t value, DWORD ms)
{
    if (fence->GetCompletedValue() >= value)
        return true;

    // One event per thread, never closed: after a wait that gave up, vkd3d-proton still sets the handle when the fence
    // gets there, and a closed one may be another object's by then. That late signal only wakes a later wait early.
    static thread_local HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const auto end = GetTickCount64() + ms;
    fence->SetEventOnCompletion(value, e);

    for (auto now = end - ms; now < end; now = GetTickCount64())
    {
        if (WaitForSingleObject(e, static_cast<DWORD>(end - now)) != WAIT_OBJECT_0 ||
            fence->GetCompletedValue() >= value)
            break;
    }

    return fence->GetCompletedValue() >= value;
}

// Command lists for one queue, with its fence
struct Ring
{
    ID3D12CommandQueue* queue = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t value = 0;
    ID3D12CommandAllocator* allocators[Lists] {};
    uint64_t allocatorValue[Lists] {};
    uint32_t next = 0, current = 0;
    ID3D12GraphicsCommandList* list = nullptr;

    void Init(ID3D12Device* device, ID3D12CommandQueue* q)
    {
        queue = q;
        queue->AddRef();
        const auto type = queue->GetDesc().Type;
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));

        for (auto& a : allocators)
            device->CreateCommandAllocator(type, IID_PPV_ARGS(&a));

        device->CreateCommandList(0, type, allocators[0], nullptr, IID_PPV_ARGS(&list));
        list->Close();
    }

    ID3D12GraphicsCommandList* Begin()
    {
        current = next;
        next = (next + 1) % Lists;

        if (fence->GetCompletedValue() < allocatorValue[current])
            WaitFence(fence, allocatorValue[current], 1000);

        allocators[current]->Reset();
        list->Reset(allocators[current], nullptr);
        return list;
    }

    uint64_t Submit()
    {
        list->Close();
        ID3D12CommandList* l = list;
        queue->ExecuteCommandLists(1, &l);
        queue->Signal(fence, ++value);
        allocatorValue[current] = value;
        return value;
    }

    // A point on the queue: everything submitted to it so far
    uint64_t Signal()
    {
        queue->Signal(fence, ++value);
        return value;
    }

    void WaitIdle()
    {
        if (fence && value > 0)
            WaitFence(fence, value, 2000);
    }

    void Release()
    {
        for (auto& a : allocators)
            if (a)
                a->Release(), a = nullptr;

        if (list)
            list->Release(), list = nullptr;
        if (fence)
            fence->Release(), fence = nullptr;
        if (queue)
            queue->Release(), queue = nullptr;
    }
};

void Copy(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, D3D12_RESOURCE_STATES dstState, ID3D12Resource* src,
          D3D12_RESOURCE_STATES srcState)
{
    D3D12_RESOURCE_BARRIER b[2] {};
    b[0].Transition = { dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, dstState, D3D12_RESOURCE_STATE_COPY_DEST };
    b[1].Transition = { src, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE };
    list->ResourceBarrier(2, b);
    list->CopyResource(dst, src);
    std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
    std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
    list->ResourceBarrier(2, b);
}

struct Job
{
    uint64_t seq = 0;
    uint32_t set = 0;
    uint32_t generated = 0;
    Clock::time_point start {}; // Streamline's generated present of this real frame came
    double interval = 0.0;      // real frame interval then (ms)
    UINT sync = 0;
    UINT flags = 0;
    uint64_t gensReady = 0;     // game queue point after the generation
    uint32_t token = 0;         // written by the generation list when it is done (0: not marked)
    uint64_t realReady = 0;     // game queue point after the real frame's copy
    uint32_t genMarks = 0;      // generated frames marked one by one (bit k: frame k, PacerMarkOne)
    uint32_t loose = 0;         // set == LooseSet: Streamline's own present, in _loose[loose]
    Clock::time_point realArrived {}; // Streamline handed the real frame over
    Clock::time_point evaluated {};   // Evaluate handed the frames over (the game's present)
    Clock::time_point sim {}, submit {}; // the game's simulation start and render submit start of this frame (markers)
    bool hasReal = false;      // the real frame is in the set's copy
    bool noReal = false;        // it will not come (Streamline went straight through)
};

class Pacer;
std::shared_mutex s_pacerMutex;
Pacer* s_pacer = nullptr;

class Pacer final : public IDXGISwapChain4
{
  public:
    bool PresentsOn(const ID3D12CommandQueue* queue) const { return _present.queue == queue; }

    Pacer(IDXGISwapChain1* inner, ID3D12CommandQueue* gameQueue, ID3D12CommandQueue* presentQueue, bool fed)
        : _inner(inner), _fed(fed)
    {
        _inner->AddRef();
        _inner->QueryInterface(IID_PPV_ARGS(&_inner3));
        _inner->QueryInterface(IID_PPV_ARGS(&_inner4));
        presentQueue->GetDevice(IID_PPV_ARGS(&_device));

        _game.Init(_device, gameQueue);
        _present.Init(_device, presentQueue);
        _declare.Init(_device);
        _stats.since = Clock::now(); // the first report's window starts here (straight-through presents count in it)

        // the generation lists' tokens, one per set, readable on the CPU
        D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0 };
        D3D12_RESOURCE_DESC bd {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 256;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc = { 1, 0 };
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        if (SUCCEEDED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(&_marks))))
        {
            D3D12_RANGE none {};
            if (FAILED(_marks->Map(0, &none, &_marksMapped)))
                _marksMapped = nullptr;
            else
                memset(_marksMapped, 0, 256);
        }

        // the tokens the generation lists copy from (a slot per token, reused after TokenSlots frames)
        {
            D3D12_HEAP_PROPERTIES up { D3D12_HEAP_TYPE_UPLOAD };
            D3D12_RESOURCE_DESC td = bd;
            td.Width = TokenSlots * 4;

            if (SUCCEEDED(_device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &td,
                                                           D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                           IID_PPV_ARGS(&_tokens))))
            {
                D3D12_RANGE none {};
                if (FAILED(_tokens->Map(0, &none, &_tokensMapped)))
                    _tokensMapped = nullptr;
            }
        }

        // GPU timestamps after each copy into the swapchain (when a frame can really reach the screen)
        {
            D3D12_QUERY_HEAP_DESC qh { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, TsSlots, 0 };
            D3D12_HEAP_PROPERTIES rb { D3D12_HEAP_TYPE_READBACK };
            D3D12_RESOURCE_DESC rd = bd;
            rd.Width = TsSlots * 8;

            if (SUCCEEDED(_device->CreateQueryHeap(&qh, IID_PPV_ARGS(&_tsHeap))) &&
                SUCCEEDED(_device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &rd,
                                                           D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                           IID_PPV_ARGS(&_tsReadback))) &&
                SUCCEEDED(_tsReadback->Map(0, nullptr, &_tsMapped)) &&
                SUCCEEDED(_present.queue->GetTimestampFrequency(&_tsFreq)))
            {
                LARGE_INTEGER f;
                QueryPerformanceFrequency(&f);
                _qpcFreq = (double) f.QuadPart;
                _present.queue->GetClockCalibration(&_calGpu, &_calCpu);
            }
            else
            {
                _tsMapped = nullptr;
            }
        }

        CreateBuffers();
        RefreshCache();
        Prepare();
        _waitable = _inner3 ? _inner3->GetFrameLatencyWaitableObject() : nullptr;
        // the first presents too (see Resize): test 25 22:06:39, 66 / 37 / 30 / 124 ms in the driver's wait
        _declareUntil = Clock::now() + std::chrono::seconds(2);
        _fedFlags = (_desc1.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) ? DXGI_PRESENT_ALLOW_TEARING : 0;
        _thread = std::thread([this] { Run(); });

        LOG_INFO("OpenFG pacer: on the swapchain ({} buffers {}x{} format {}), {} presents to it, the real "
                 "swapchain presents on {} queue",
                 (UINT) _buffers.size(), _desc1.Width, _desc1.Height, (UINT) _desc1.Format,
                 _fed ? "the FFX swapchain (fed by its frame generation callback)" : "Streamline",
                 gameQueue == presentQueue ? "the game's" : "the pacer's own");
    }

    ~Pacer()
    {
        {
            std::unique_lock lock(_jobMutex);
            _stop = true;
        }

        _jobCv.notify_all();

        if (_thread.joinable())
            _thread.join();

        _present.WaitIdle();
        _game.WaitIdle();
        ReleaseBuffers();

        for (auto& s : _staging)
            if (s)
                s->Release();

        for (auto& s : _loose)
            if (s)
                s->Release();

        for (auto& set : _gens)
            for (auto& g : set)
                if (g)
                    g->Release();

        if (_fsOutput)
            _fsOutput->Release();

        _present.Release();

        for (auto& g : _graveyard)
            g.resource->Release();

        if (_marks)
            _marks->Release();

        if (_tokens)
            _tokens->Release();
        if (_tsReadback)
            _tsReadback->Release();
        if (_tsHeap)
            _tsHeap->Release();
        _game.Release();

        if (_device)
            _device->Release();
        if (_inner3)
            _inner3->Release();
        if (_inner4)
            _inner4->Release();

        _inner->Release();
    }

    // ---- Evaluate side ----------------------------------------------------------------------------------------

    bool Begin(ID3D12Device* device, const D3D12_RESOURCE_DESC& bb, uint32_t count, PacerFrame& frame)
    {
        std::unique_lock lock(_jobMutex);
        const uint32_t s = _nextSet;

        // the set's last real frame still being presented: only when presenting fell far behind
        // (only waits when presenting fell several real frames behind; this is Streamline's thread)
        if (!_jobCv.wait_for(lock, std::chrono::milliseconds(30), [&] { return !_setBusy[s] || _stop; }) || _stop)
        {
            ++_stats.busy;
            return false;
        }

        const DXGI_FORMAT format = PlainFormat(bb.Format);

        if (PlainFormat(format) != PlainFormat(_desc1.Format) || bb.Width != _desc1.Width || bb.Height != _desc1.Height)
        {
            if (!_toldMismatch)
            {
                _toldMismatch = true;
                LOG_WARN("OpenFG pacer: backbuffer {}x{} format {} does not copy to the swapchain ({}x{} format {}), "
                         "Streamline presents",
                         bb.Width, bb.Height, (UINT) bb.Format, _desc1.Width, _desc1.Height, (UINT) _desc1.Format);
            }

            return false;
        }

        const bool remake = format != _genFormat || _gensW != _desc1.Width || _gensH != _desc1.Height;

        // out of VRAM: one more try every 2 s, not a texture storm and an error line every frame
        if ((remake || count > _gensN) && _gensFailed && Clock::now() - _gensFailedAt < std::chrono::seconds(2))
            return false;

        if ((remake && !MakeGens(device, format)) || (count > _gensN && !GrowGens(device, count)))
            return false;

        // textures replaced a few seconds ago: nothing can still use them
        while (!_graveyard.empty() && Clock::now() - _graveyard.front().since > std::chrono::seconds(3))
        {
            _graveyard.front().resource->Release();
            _graveyard.pop_front();
        }

        // the copies out of this set done on the GPU before the next real frame writes it
        if (!WaitFence(_present.fence, _setFence[s], 30))
        {
            ++_stats.busy;
            return false;
        }

        _setBusy[s] = true;
        _nextSet = (s + 1) % Sets;
        frame.set = s;
        frame.count = count;
        frame.token = ++_token;
        _setToken[s] = frame.token;
        _setGenMarks[s] = 0;

        for (uint32_t k = 0; k < MaxGen; ++k)
            frame.outputs[k] = k < count ? _gens[s][k] : nullptr;

        return true;
    }

    // The generated frames' textures for the swapchain's size in `format`, for every count up to 6X at once (caller
    // holds _jobMutex). Made with the swapchain (creation, resize) too, so the first 4X frame does not wait for them
    // (test 23: the first Evaluate at 4X took 99 ms on Streamline's thread)
    bool MakeGens(ID3D12Device* device, DXGI_FORMAT format)
    {
        // New textures, for every count up to 6X at once: a count change never reallocates. The old ones may
        // still be written by a generation list Streamline has not run yet (test 15: the device was removed
        // going from 4X to 5X when they were released right away), so they go away seconds later.
        for (uint32_t i = 0; i < Sets; ++i)
            if (_setBusy[i])
            {
                ++_stats.busy;
                return false;
            }

        for (auto& set : _gens)
            for (auto& g : set)
                if (g)
                    _graveyard.push_back({ g, Clock::now() }), g = nullptr;

        D3D12_RESOURCE_DESC d {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = _desc1.Width;
        d.Height = _desc1.Height;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = format;
        d.SampleDesc = { 1, 0 };
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT };

        // as many per set as the counts asked so far (at least PrepareGen); a higher count adds the rest (GrowGens)
        const uint32_t n = std::clamp(std::max({ _gensN, PrepareGen, s_gameFrames.load(), s_dynamic.load() ? s_dynMax.load() : 0u }), 1u, MaxGen);
        _gensN = 0;

        for (uint32_t i = 0; i < Sets; ++i)
            for (uint32_t k = 0; k < n; ++k)
                if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                                                           D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                           IID_PPV_ARGS(&_gens[i][k]))))
                {
                    if (!_gensFailed)
                        LOG_ERROR("OpenFG pacer: can't create the generated frame textures (out of VRAM?), trying again every 2 s");
                    _genFormat = DXGI_FORMAT_UNKNOWN;
                    _gensFailed = true;
                    _gensFailedAt = Clock::now();
                    return false;
                }

        _genFormat = format;
        _gensW = _desc1.Width;
        _gensH = _desc1.Height;
        _gensN = n;
        _gensFailed = false;
        return true;
    }

    // A higher count than the textures made so far: the missing ones for every set, the others untouched (a set in
    // flight keeps writing and presenting its own), so it never waits for the sets (caller holds _jobMutex)
    bool GrowGens(ID3D12Device* device, uint32_t count)
    {
        const auto t0 = Clock::now();
        D3D12_RESOURCE_DESC d {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = _gensW;
        d.Height = _gensH;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = _genFormat;
        d.SampleDesc = { 1, 0 };
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT };
        count = std::min(count, MaxGen);

        for (uint32_t i = 0; i < Sets; ++i)
            for (uint32_t k = _gensN; k < count; ++k)
                if (_gens[i][k] == nullptr &&
                    FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
                                                           nullptr, IID_PPV_ARGS(&_gens[i][k]))))
                {
                    if (!_gensFailed)
                        LOG_ERROR("OpenFG pacer: can't create the generated frame textures for {} frames (out of VRAM?), trying again every 2 s", count);
                    _gensFailed = true;
                    _gensFailedAt = Clock::now();
                    return false;
                }

        LOG_INFO("OpenFG pacer: generated frame textures {} -> {} per set ({:.1f} ms)", _gensN, count, Ms(Clock::now() - t0));
        _gensN = count;
        _gensFailed = false;
        return true;
    }

    // At the end of the generation, on Streamline's list: the set's token, written when the GPU got there. The pacer
    // reads it before copying the set out, whatever queue Streamline runs the list on.
    //
    // A 4-byte copy from an upload buffer holding the token (any command list has CopyBufferRegion). Test 21: the
    // WriteBufferImmediate of before needs ID3D12GraphicsCommandList2, which Streamline's list does not answer in the
    // game, so no frame was ever marked: the pacer waited on the game queue's point instead (all the game's work
    // queued by then, 40-70 ms) and the GPU brake never saw a pending frame.
    void Mark(ID3D12GraphicsCommandList* list, const PacerFrame& frame)
    {
        if (_marks == nullptr || _tokensMapped == nullptr)
        {
            std::unique_lock lock(_jobMutex);
            _setToken[frame.set] = 0; // the game queue point at the generated present then
            return;
        }

        const uint32_t slot = frame.token % TokenSlots;
        static_cast<volatile uint32_t*>(_tokensMapped)[slot] = frame.token;

        // everything the list did before (the generation) done first
        D3D12_RESOURCE_BARRIER b {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.UAV.pResource = nullptr;
        list->ResourceBarrier(1, &b);
        list->CopyBufferRegion(_marks, frame.set * 4u, _tokens, slot * 4u, 4);
        ++_stats.marked;
    }

    // Generated frame k done (same token, its own place in the marks buffer)
    void MarkOne(ID3D12GraphicsCommandList* list, const PacerFrame& frame, uint32_t k)
    {
        if (_marks == nullptr || _tokensMapped == nullptr || k >= MaxGen)
            return;

        const uint32_t slot = frame.token % TokenSlots;
        static_cast<volatile uint32_t*>(_tokensMapped)[slot] = frame.token;

        D3D12_RESOURCE_BARRIER b {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.UAV.pResource = nullptr;
        list->ResourceBarrier(1, &b);
        list->CopyBufferRegion(_marks, GenMark(frame.set, k) * 4u, _tokens, slot * 4u, 4);

        std::unique_lock lock(_jobMutex);
        _setGenMarks[frame.set] |= 1u << k;
    }

    static uint32_t GenMark(uint32_t set, uint32_t k) { return Sets + set * MaxGen + k; }

    bool MarkDone(uint32_t index, uint32_t token)
    {
        return reinterpret_cast<volatile uint32_t*>(_marksMapped)[index] == token;
    }

    // The real frame out of the backbuffer Evaluate got, on Streamline's list before the mark: ready on the GPU with
    // the generated frames. Before (test 22) it was copied at Streamline's real present, half a frame later on the
    // game's queue behind the work the game had queued by then for its next frame; the pacer's thread, one frame at a
    // time, waited for that copy while the next frame's generated ones were already done (generated ready ~40 ms
    // late, ~450 dropped every 5 s at 65-72 real/s).
    void CaptureReal(ID3D12GraphicsCommandList* list, const PacerFrame& frame, ID3D12Resource* backbuffer,
                     D3D12_RESOURCE_STATES state)
    {
        std::unique_lock lock(_jobMutex);
        _setEarlyReal[frame.set] = false;

        if (_staging[frame.set] == nullptr)
        {
            auto d = backbuffer->GetDesc();
            d.Flags = D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT };

            if (FAILED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
                                                        nullptr, IID_PPV_ARGS(&_staging[frame.set]))))
                return; // Streamline's real present then, as before
        }

        Copy(list, _staging[frame.set], D3D12_RESOURCE_STATE_COMMON, backbuffer, state);
        _setEarlyReal[frame.set] = true;
    }

    void End(const PacerFrame& frame, uint32_t generated)
    {
        std::unique_lock lock(_jobMutex);

        if (generated == 0)
        {
            // nothing made: Streamline presents this real frame its own way
            _setBusy[frame.set] = false;
            _jobCv.notify_all();
            return;
        }

        if (_ready)
            _setBusy[_readySet] = false; // a frame handed over whose present never came

        _ready = true;
        _readySet = frame.set;
        _readyGenerated = generated;
        _readyTime = Clock::now();
        _readyThread = GetCurrentThreadId();
        TakeGameFrame(_readyTime, _readySim, _readySubmit);

        // the real frame interval: median of the last 9 Evaluate intervals (Streamline's present calls bunch up)
        if (_lastEvaluate.time_since_epoch().count() != 0)
        {
            const double dt = Ms(_readyTime - _lastEvaluate);

            if (dt > 0.5 && dt < 100.0)
            {
                _evalDt[_evalDtNext++ % 9] = dt;
                double sorted[9];
                const uint32_t n = std::min<uint32_t>(_evalDtNext, 9);
                std::copy(_evalDt, _evalDt + n, sorted);
                std::sort(sorted, sorted + n);
                _frameInterval = sorted[n / 2];
            }

            BrakeCheck(_readyTime, dt);
        }

        // a growth of the brake waiting for this Evaluate (GameFrameSample): it holds only if the game would have
        // finished this frame before the GPU finished the previous one without the brake's sleep (the GPU overloaded)
        if (_proofPending)
        {
            _proofPending = false;

            if (_readyTime <= _proofDeadline)
            {
                ++_stats.proofOk;

                if (BrakeWanted())
                    _brakeMs = std::min(_brakeMs.load() + _proofStep, _proofCap);
            }
            else
            {
                ++_stats.proofFail;
                _brakeMs = std::max(0.0, _brakeMs.load() - 0.5);
            }
        }

        _lastEvaluate = _readyTime;

        if (!_fed)
            return;

        // Fed by the FFX callback: the frame is handed over here with its real one (CaptureReal on the same list); the
        // FFX swapchain was told 0 generated frames and presents only that real frame, dropped when it comes
        _ready = false;
        Job job;
        job.seq = ++_seq;
        job.set = frame.set;
        job.generated = generated;
        job.token = _setToken[frame.set];
        job.genMarks = _setGenMarks[frame.set];
        job.start = job.evaluated = job.realArrived = _readyTime;
        job.sim = _readySim;
        job.submit = _readySubmit;
        job.interval = _frameInterval;
        job.sync = _fedSync;
        job.flags = OwnFlags(_fedFlags);
        job.hasReal = _setEarlyReal[frame.set];
        job.noReal = !job.hasReal; // no copy: its real frame comes as the FFX swapchain's own present instead
        _swallow = std::min(_swallow + (job.hasReal ? 1u : 0u), 4u);
        _jobs.push_back(job);
        ++_stats.real;
        Trace("frame handed over by the FFX callback, set {} ({} frames), thread {}", job.set, job.generated,
              _readyThread);
        lock.unlock();
        _jobCv.notify_all();

        // GPU-bound: the game waits here (its present, inside the FFX swapchain) while more than one real frame's
        // generation is not done on the GPU, as at Streamline's generated present
        ThrottleToGpu();
        PresentBrake();
    }

    double RealInterval()
    {
        std::unique_lock lock(_jobMutex);
        return _frameInterval;
    }

    // ---- IUnknown ---------------------------------------------------------------------------------------------

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (ppv == nullptr)
            return E_POINTER;

        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
            riid == __uuidof(IDXGISwapChain) || riid == __uuidof(IDXGISwapChain1) ||
            (riid == __uuidof(IDXGISwapChain2) && _inner3) || (riid == __uuidof(IDXGISwapChain3) && _inner3) ||
            (riid == __uuidof(IDXGISwapChain4) && _inner4))
        {
            AddRef();
            *ppv = static_cast<IDXGISwapChain4*>(this);
            return S_OK;
        }

        // OptiScaler's wrapper identity and anything else: the swapchain below
        return _inner->QueryInterface(riid, ppv);
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++_refs; }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --_refs;

        if (left == 0)
        {
            {
                std::unique_lock lock(s_pacerMutex);

                if (s_pacer == this)
                {
                    s_pacer = nullptr;
                    s_installed = false;
                    s_fed = false;
                    s_dynamic = false;
                }
            }

            LOG_INFO("OpenFG pacer: swapchain released");
            delete this;
        }

        return left;
    }

    // ---- IDXGIObject / IDXGIDeviceSubObject -------------------------------------------------------------------

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID n, UINT s, const void* d) override { return _inner->SetPrivateData(n, s, d); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID n, const IUnknown* u) override { return _inner->SetPrivateDataInterface(n, u); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID n, UINT* s, void* d) override { return _inner->GetPrivateData(n, s, d); }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID r, void** p) override { return _inner->GetParent(r, p); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID r, void** p) override { return _inner->GetDevice(r, p); }

    // ---- IDXGISwapChain ---------------------------------------------------------------------------------------

    HRESULT STDMETHODCALLTYPE Present(UINT sync, UINT flags) override { return OnPresent(sync, flags, nullptr); }

    HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID riid, void** surface) override
    {
        std::unique_lock lock(_callMutex);

        if (index >= _buffers.size() || _buffers[index] == nullptr)
            return DXGI_ERROR_INVALID_CALL;

        return _buffers[index]->QueryInterface(riid, surface);
    }

    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fs, IDXGIOutput* target) override
    {
        std::unique_lock lock(_callMutex);
        Drain();
        const HRESULT hr = _inner->SetFullscreenState(fs, target);
        RefreshCache();
        return hr;
    }

    // Answered from copies (see the header: DXGI's swapchain lock is held for a whole Present)
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fs, IDXGIOutput** target) override
    {
        std::scoped_lock lock(_cacheMutex);

        if (fs)
            *fs = _fsState;

        if (target)
        {
            *target = _fsOutput;
            if (_fsOutput)
                _fsOutput->AddRef();
        }

        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* d) override
    {
        if (!d)
            return E_INVALIDARG;
        std::scoped_lock lock(_cacheMutex);
        *d = _desc;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT w, UINT h, DXGI_FORMAT f, UINT flags) override
    {
        return Resize([&] { return _inner->ResizeBuffers(count, w, h, f, flags); });
    }

    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* p) override { return _inner->ResizeTarget(p); }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** o) override { return _inner->GetContainingOutput(o); }

    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* s) override
    {
        if (!s)
            return E_INVALIDARG;
        std::scoped_lock lock(_cacheMutex);
        *s = _frameStats;
        return _frameStatsResult;
    }

    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* c) override
    {
        if (!c)
            return E_INVALIDARG;
        *c = _slPresents.load(); // Streamline's own presents (ours are more)
        return S_OK;
    }

    // ---- IDXGISwapChain1 --------------------------------------------------------------------------------------

    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* d) override
    {
        if (!d)
            return E_INVALIDARG;
        std::scoped_lock lock(_cacheMutex);
        *d = _desc1;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* d) override
    {
        if (!d)
            return E_INVALIDARG;
        std::scoped_lock lock(_cacheMutex);
        *d = _fsDesc;
        return _fsDescResult;
    }

    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* h) override
    {
        if (!h)
            return E_INVALIDARG;
        std::scoped_lock lock(_cacheMutex);
        *h = _hwnd;
        return _hwndResult;
    }

    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID r, void** u) override { return _inner->GetCoreWindow(r, u); }

    HRESULT STDMETHODCALLTYPE Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) override
    {
        return OnPresent(sync, flags, p);
    }

    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return _inner->IsTemporaryMonoSupported(); }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** o) override { return _inner->GetRestrictToOutput(o); }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* c) override { return _inner->SetBackgroundColor(c); }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* c) override { return _inner->GetBackgroundColor(c); }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION r) override { return _inner->SetRotation(r); }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* r) override { return _inner->GetRotation(r); }

    // ---- IDXGISwapChain2 / 3 / 4 ------------------------------------------------------------------------------

    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT w, UINT h) override { return _inner3->SetSourceSize(w, h); }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* w, UINT* h) override { return _inner3->GetSourceSize(w, h); }

    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT l) override
    {
        const HRESULT hr = _inner3->SetMaximumFrameLatency(l);
        if (hr == S_OK)
            _maxLatency = l;
        return hr;
    }

    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* l) override
    {
        if (!l)
            return E_INVALIDARG;
        *l = _maxLatency.load();
        return S_OK;
    }

    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return _waitable; }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* m) override { return _inner3->SetMatrixTransform(m); }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* m) override { return _inner3->GetMatrixTransform(m); }

    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return _index; }

    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE c, UINT* s) override
    {
        return _inner3->CheckColorSpaceSupport(c, s);
    }

    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE c) override { return _inner3->SetColorSpace1(c); }

    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT w, UINT h, DXGI_FORMAT f, UINT flags, const UINT* mask,
                                             IUnknown* const* queues) override
    {
        return Resize(
            [&]
            {
                // the presents stay on the pacer's queue (a plain resize keeps it; Streamline's queues would also
                // become OptiScaler's current command queue in its wrapper)
                return _inner->ResizeBuffers(count, w, h, f, flags);
            });
    }

    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE t, UINT s, void* m) override
    {
        return _inner4 ? _inner4->SetHDRMetaData(t, s, m) : E_NOINTERFACE;
    }

  private:
    // ---- Streamline's presents ----------------------------------------------------------------------------------

    Job* FindJob(uint64_t seq)
    {
        for (auto& j : _jobs)
            if (j.seq == seq)
                return &j;

        return nullptr;
    }

    HRESULT OnPresent(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params)
    {
        if (flags & DXGI_PRESENT_TEST)
            return S_OK; // nothing to test against our own buffers; never touches DXGI while we present

        std::unique_lock call(_callMutex);
        const auto now = Clock::now();
        ++_slPresents;
        const uint32_t current = _index;
        _index = (_index + 1) % (uint32_t) _buffers.size();

        std::unique_lock lock(_jobMutex);

        if (_fed)
        {
            _fedSync = sync;
            _fedFlags = flags;

            // the FFX swapchain's present of a real frame already handed over with its generated ones
            if (_swallow > 0)
            {
                --_swallow;
                return OwnStatus();
            }
        }

        if (_ready)
        {
            // Streamline's generated present of a real frame Evaluate made frames for: ours take its place, from now
            _ready = false;

            if (_lastStart.time_since_epoch().count() != 0)
            {
                const double dt = Ms(now - _lastStart);
                _interval = dt > 0.0 && dt < 150.0 ? (_interval > 0.0 ? _interval * 0.9 + dt * 0.1 : dt) : 0.0;
            }

            _lastStart = now;

            Job job;
            job.seq = ++_seq;
            job.set = _readySet;
            job.generated = _readyGenerated;
            job.token = _setToken[_readySet];
            job.genMarks = _setGenMarks[_readySet];
            job.start = now;
            job.evaluated = _readyTime;
            job.sim = _readySim;
            job.submit = _readySubmit;
            job.interval = _frameInterval > 0.0 ? _frameInterval : _interval;
            job.sync = sync;
            job.flags = OwnFlags(flags);
            job.gensReady = _game.Signal(); // the generation is on the game's queue before this present

            // the real frame came with the generated ones (CaptureReal): Streamline's real present is only swallowed
            if (_setEarlyReal[_readySet])
            {
                job.hasReal = true;
                job.realArrived = now;
                job.realReady = 0;
            }

            _jobs.push_back(job);
            _waitingReal = true;
            _waitingEarly = job.hasReal;
            _waitingSeq = job.seq;
            ++_stats.real;
            Trace("generated present of Streamline dropped, set {} ({} frames), {:.2f} ms after Evaluate, thread {} "
                  "(Evaluate on {})",
                  job.set, job.generated, Ms(now - _readyTime), GetCurrentThreadId(), _readyThread);
            lock.unlock();
            _jobCv.notify_all();

            // GPU-bound: the game must not run ahead of the GPU. With the generated presents answered at once
            // nothing held it, the GPU queue grew to 30-110 ms of work (test 20, ~120 real/s asked without path
            // tracing) and everything was dropped. Like a swapchain's frame latency: while more than one real frame's
            // generation is still not done on the GPU (this one included), Streamline's thread waits here on the CPU. No fps target,
            // nothing capped: the real fps becomes what the GPU does with FG.
            ThrottleToGpu();
            return OwnStatus();
        }

        if (_waitingReal && _waitingEarly)
        {
            // the real frame already went with the generated ones: nothing to copy, nothing to wait for
            _waitingReal = _waitingEarly = false;
            return OwnStatus();
        }

        if (_waitingReal)
        {
            // the real frame: copied out of the buffer Streamline wrote (it reuses it) and presented by the thread
            _waitingReal = false;
            const uint64_t seq = _waitingSeq;
            Job* job = FindJob(seq);

            if (job != nullptr && !job->hasReal && !job->noReal)
            {
                const uint32_t set = job->set;
                lock.unlock();
                const uint64_t ready = Capture(_buffers[current], set);
                lock.lock();

                // the thread may have given up on it meanwhile (it is gone then)
                if (Job* j = FindJob(seq))
                {
                    j->realArrived = now;

                    if (ready)
                        j->realReady = ready, j->hasReal = true;
                    else
                        j->noReal = true;
                }
                else
                {
                    ++_stats.lateReal;
                }

                Trace("real present of Streamline taken, set {}, {:.2f} ms after its generated one", set,
                      Ms(now - _lastStart));
                lock.unlock();
                _jobCv.notify_all();
                return OwnStatus();
            }
        }

        // While the pacer is in charge (4X+), a present of Streamline's own (a frame Evaluate did not hand over, or
        // Streamline presenting by itself for a moment) goes on the pacer's thread in order, as it is, instead of
        // waiting here for the pacer (that held Streamline's thread, the game noticed: test 17, on and off at high fps)
        // Leaving 4X+ the same while the pacer still has frames to present: Streamline's thread waiting here for them
        // (up to 250 ms) could not signal the GPU waits it put on the game's queue, and the driver's Anti-Lag wait in
        // our last presents waited for that GPU: ~200 ms on 6X -> 2X (test 24)
        const bool own = OpenFG::PacerOwnFrames() > 0;

        if (own || !_jobs.empty() || _busyPresenting)
        {
            // one of them waiting is enough: the next goes instead (test 19: with OptiScaler's menu open Streamline
            // presented ~5000 times a second, and copying every one starved the generated frames). Leaving 4X+, up
            // to Loose - 1 (each has its own copy until the pacer presents it)
            uint32_t waitingLoose = 0;
            for (const auto& j : _jobs)
                waitingLoose += j.set == LooseSet ? 1u : 0u;

            if (waitingLoose >= (own ? 1u : Loose - 1))
            {
                ++_stats.looseDropped;
                return OwnStatus();
            }

            const uint32_t loose = _nextLoose++ % Loose;
            lock.unlock();

            if (!WaitFence(_present.fence, _looseFence[loose], 30))
                ++_stats.busy;

            const uint64_t ready = CaptureLoose(_buffers[current], loose);
            lock.lock();

            if (ready)
            {
                if (!_jobs.empty() && !_jobs.back().hasReal)
                    _jobs.back().noReal = true;

                Job job;
                job.seq = ++_seq;
                job.set = LooseSet;
                job.loose = loose;
                job.start = now;
                job.realArrived = now;
                job.interval = _frameInterval > 0.0 ? _frameInterval : _interval;
                job.sync = sync;
                job.flags = OwnFlags(flags);
                job.hasReal = true;
                job.realReady = ready;
                _jobs.push_back(job);
                ++_stats.through;
                lock.unlock();
                _jobCv.notify_all();
                return OwnStatus();
            }
        }

        // straight through, on this thread, after whatever the pacer still has to present
        if (!_jobs.empty() && !_jobs.back().hasReal)
            _jobs.back().noReal = true;

        _jobCv.notify_all();
        const bool drained =
            _jobCv.wait_for(lock, std::chrono::milliseconds(250), [&] { return _jobs.empty() && !_busyPresenting; });
        ++_stats.through;
        lock.unlock();

        if (!drained)
            LOG_WARN("OpenFG pacer: own presents still running after 250 ms, presenting Streamline's frame anyway");

        // Streamline wrote the buffer on the game's queue: our queue waits for that point on the GPU, and the game's
        // queue for our copy before Streamline writes the buffer again
        const uint64_t written = _game.Signal();
        const HRESULT hr =
            CopyAndPresent(_buffers[current], D3D12_RESOURCE_STATE_PRESENT, sync, flags, params, written, true);
        Report(); // 2X / 3X windows too: their slow presents no longer land in the first 4X+ report
        return hr;
    }

    // Streamline's present answered with a lost device once the pacer's own present saw one (S_OK hid it). Occluded
    // stays hidden: this Windows never returned it to a flip swapchain, and a stale one could stall a game
    HRESULT OwnStatus() const { return _lost.load(); }

    // ---- the pacer's thread -----------------------------------------------------------------------------------

    void Run()
    {
        SetThreadDescription(GetCurrentThread(), L"OpenFG pacer");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        std::unique_lock lock(_jobMutex);

        while (!_stop)
        {
            {
                const auto idle = Clock::now();
                _jobCv.wait(lock, [&] { return _stop || !_jobs.empty(); });
                _stats.idleMs += Ms(Clock::now() - idle);
            }

            if (_stop)
                break;

            const Job job = _jobs.front();
            _stats.queuedSum += (uint32_t) _jobs.size() - 1;
            _stats.queuedMax = std::max(_stats.queuedMax, (uint32_t) _jobs.size() - 1);
            _busyPresenting = true;
            // real frames waiting behind this one that are ready to show (a frame the GPU is still generating is
            // not a backlog of ours: the game is held for those in ThrottleToGpu)
            size_t waiting = 0;
            for (size_t i = 1; i < _jobs.size(); ++i)
            {
                const Job& w = _jobs[i];
                if (w.set == LooseSet || w.token == 0 || _marksMapped == nullptr ||
                    reinterpret_cast<volatile uint32_t*>(_marksMapped)[w.set] == w.token)
                    ++waiting;
            }
            lock.unlock();

            if (job.set == LooseSet)
            {
                // Streamline's own present, as it came, in order
                if (!WaitGame(job.realReady, "game queue behind Streamline's own present copy"))
                    ++_stats.gameLate;

                CopyAndPresent(_loose[job.loose], D3D12_RESOURCE_STATE_COMMON, job.sync, job.flags, nullptr, 0, false);
                _looseFence[job.loose] = _present.value;
                lock.lock();

                if (!_jobs.empty() && _jobs.front().seq == job.seq)
                    _jobs.pop_front();

                _busyPresenting = false;
                lock.unlock();
                _jobCv.notify_all();
                Report();
                lock.lock();
                continue;
            }

            // the generation done on the GPU (CPU wait here: our queue never waits on the GPU): the token the
            // generation list writes at its end, else the game's queue point taken at Streamline's generated present
            const auto markStart = Clock::now();
            // every generated frame marked on its own (PacerMarkOne): the grid starts when the first one is done
            const uint32_t allGens = (1u << std::min(job.generated, MaxGen)) - 1u;
            const bool perGen = job.token != 0 && _marksMapped != nullptr && job.generated > 1 &&
                                (job.genMarks & allGens) == allGens;
            const uint32_t firstMark = perGen ? GenMark(job.set, 0) : job.set;
            _stats.early += perGen ? 1u : 0u;
            // done on the GPU already at the pick-up: only then is a late pick-up a backlog of ours (else the GPU is)
            const bool readyAtPickup = job.token != 0 && _marksMapped != nullptr
                                           ? MarkDone(firstMark, job.token)
                                           : _game.fence->GetCompletedValue() >= job.gensReady;
            _jobGapMin = 1e9, _jobGapMax = 0.0, _jobGapFirst = -1.0;
            const bool gensDone = job.token != 0 && _marksMapped != nullptr
                                      ? WaitMark(firstMark, job.token, "generated frames not done on the GPU")
                                      : WaitGame(job.gensReady, "game queue behind the generated frames");
            _stats.markMs += Ms(Clock::now() - markStart);
            // picked up late: the thread was still on earlier frames
            _stats.pickSum += Ms(markStart - job.start);
            uint32_t gens = job.generated;

            if (gensDone && job.token != 0 && _marksMapped != nullptr)
                GameFrameSample(job, markStart, Clock::now());

            if (!gensDone)
            {
                gens = 0; // never a set's older frames on screen
                ++_stats.gensStale;
            }

            // The display grid: the generated frames and then the real one evenly over a real frame interval
            // (t = k / (N + 1) on screen as in the image). The first generated frame goes as soon as it is ready on the
            // GPU, only kept one step after our last present (the previous real frame) so the spacing holds; no other
            // delay (test 18: anchoring on a chained grid kept the real frame ~24 ms late at 58 real/s).
            const auto ready = Clock::now();
            const double readyMs = Ms(ready - job.start);
            _stats.readySum += readyMs;
            ++_stats.readyCount;

            // a hair under the measured real frame interval, so a real frame never takes longer than real frames come
            double interval = (job.interval > 0.0 ? job.interval : 1000.0 / 60.0) * 0.98;

            // Falling behind (the GPU or the presents can't keep up): real frames waiting -> fewer generated frames of
            // this one (every other one, then none) over a shorter span. The real frame always goes; the game is never
            // held or capped.
            uint32_t keepEvery = 1;

            // Picked up late (the previous frames still on screen when this one was handed over): the span of this
            // one shrinks by that much, down to half, so the lateness goes away within a frame or two with every
            // generated frame kept. Without it a late frame stayed late (the grid only had 2% of slack): with uneven
            // frame times the thread fell 2-3 frames behind and dropped (pacer_game with jitter).
            // OpenFGEvenSpacing: a frame whose generation the GPU was still doing at the pick-up is not late on our
            // side. GPU-bound the generated frames come ready about a real interval after the hand-over, while the
            // thread is still on the previous frame: counted as lateness that squeezed every frame into about half
            // an interval (5 steps of ~1.5 ms and one of ~9.5 ms at 6X/58, the saw on the frame time graph), a
            // squeeze that feeds itself. The real frame shows that much later instead (5/6 of the squeeze at 6X).
            bool gpuLate = EvenSpacing() != 0 && !readyAtPickup;
#ifdef OPENFG_PACER_STANDALONE
            // OPENFG_EVEN_SPACING=2: only with the GPU proven behind (the next real frame handed over before this one's
            // generated frames were done on the GPU)
            if (gpuLate && EvenSpacing() == 2)
            {
                lock.lock();
                gpuLate = false;
                for (const auto& w : _jobs)
                    if (w.seq > job.seq && w.set != LooseSet)
                        gpuLate = true;
                lock.unlock();
            }
#endif
            const double behind = gpuLate ? 0.0 : Ms(markStart - job.start);

            if (behind > 0.5)
            {
                const double squeezed = std::max(interval * 0.5, interval - behind);
                _stats.squeezeMs += interval - squeezed;
                interval = squeezed;
            }
            else if (gpuLate && gens > 0)
            {
                // OpenFGSpacingRatio R > 1: the gap before the next real frame's first generated frame may be R steps
                // (the span (N + 1) / (N + R) of the interval): the real frame shows N x that much sooner, a small saw
                const double r = SpacingRatio();

                if (r > 1.0)
                    interval *= (gens + 1) / (gens + r);
            }

            if (waiting >= 3)
            {
                // the real frame right away: with a whole interval for it (as before) the thread never caught up and
                // stayed there, every generated frame dropped (6X at 120 real/s with uneven frame times)
                _stats.dropped += gens;
                gens = 0;
                interval = std::min(interval, 1.0);
            }
            else if (waiting >= 2 && gens > 1)
            {
                keepEvery = 2;
                interval *= 0.5;
                _stats.dropped += gens / 2;
            }

            const double step = interval / (gens + 1);
            auto base = ready;

            if (_lastShown.time_since_epoch().count() != 0)
            {
                const auto earliest = _lastShown + std::chrono::duration_cast<Clock::duration>(
                                                       std::chrono::duration<double, std::milli>(step * keepEvery));
                if (earliest > base)
                    base = earliest;
            }

            _stats.baseSum += Ms(base - ready);

            // each copy into the swapchain goes this much before its spot (the GPU may be busy with the game's work):
            // most of a step, so right after the previous Present; only the Present waits for its spot, to the
            // tenth of a millisecond (4X at 60: flips' spacing off by 0.5 ms rms with 0.4 of a step, 0.05 with this)
            const auto lead = std::chrono::duration_cast<Clock::duration>(
                std::chrono::duration<double, std::milli>(std::min(CopyLeadMs, step * 0.9)));

            auto spot = [&](uint32_t k)
            {
                return base + std::chrono::duration_cast<Clock::duration>(
                                  std::chrono::duration<double, std::milli>(step * k));
            };

            auto waitFor = [&](Clock::time_point target)
            {
                if (Ms(Clock::now() - target) > interval)
                    ++_stats.catchUp;
                else
                {
                    const auto g = Clock::now();
                    WaitRoughly(target); // only the copies wait here: no spin
                    _stats.gridMs += Ms(Clock::now() - g);
                }
            };

            for (uint32_t k = 0; k < gens && !_stop; ++k)
            {
                if ((k + 1) % keepEvery != 0)
                    continue; // the ones kept stay at their own spots (t = (k + 1) / (N + 1))

                const auto target = spot(k - (keepEvery - 1));
                waitFor(target - lead);

                // its copy reads it: done on the GPU first (a step after the first one: nearly always already)
                if (perGen && !MarkDone(GenMark(job.set, k), job.token) &&
                    !WaitMark(GenMark(job.set, k), job.token, "generated frame not done on the GPU", false))
                {
                    _stats.dropped += gens - k;
                    break;
                }

                CopyAndPresent(_gens[job.set][k], D3D12_RESOURCE_STATE_COMMON, job.sync, job.flags, nullptr, 0, false,
                               std::max(target, Clock::now()));
                ++_stats.generated;
            }

            lock.lock();

            // the real frame: Streamline hands it over about half a frame after the generated one
            const auto realTarget = spot(gens);
            const auto giveUp = std::max(Clock::now(), realTarget) + std::chrono::milliseconds(100);
            const auto handStart = Clock::now();
            _jobCv.wait_until(lock, giveUp,
                              [&]
                              {
                                  const Job* j = FindJob(job.seq);
                                  return _stop || j == nullptr || j->hasReal || j->noReal;
                              });

            _stats.handMs += Ms(Clock::now() - handStart);
            const Job* now = FindJob(job.seq);

            if (!_stop && now != nullptr && now->hasReal)
            {
                const uint64_t realReady = now->realReady;
                const auto realArrived = now->realArrived;
                lock.unlock();

                const auto copyStart = Clock::now();
                if (!WaitGame(realReady, "game queue behind the real frame copy"))
                    ++_stats.gameLate;
                // the real frame's copy is on the list after the generated frames, before the set's mark
                if (perGen && !MarkDone(job.set, job.token) &&
                    !WaitMark(job.set, job.token, "real frame copy not done on the GPU", false))
                    ++_stats.gameLate;
                _stats.realCopyMs += Ms(Clock::now() - copyStart);

                waitFor(realTarget - lead);
                CopyAndPresent(_staging[job.set], D3D12_RESOURCE_STATE_COMMON, job.sync, job.flags, nullptr, 0, false,
                               std::max(realTarget, Clock::now()));
                ++_stats.shownReal;
#ifdef OPENFG_PACER_STANDALONE
                // after the real frame's P line: hand-over -> generated ready, -> real present, picked up late, ready then
                if (FILE* f = Trace())
                    fprintf(f, "R %.3f %.3f %.3f %d %u\n", readyMs,
                            Ms(Clock::now() - job.start),
                            Ms(markStart - job.start), (int) readyAtPickup, gens);
#endif

                // the spacing of this real frame's presents (the frame time graph): longest, shortest, the first
                if (gens > 0 && _jobGapFirst >= 0.0 && _jobGapMax < 100.0)
                {
                    _stats.gapLongSum += _jobGapMax;
                    _stats.gapShortSum += _jobGapMin;
                    _stats.gapFirstSum += _jobGapFirst;
                    _stats.gapFirstLongest += _jobGapFirst >= _jobGapMax ? 1u : 0u;
                    _stats.readyFirst += readyAtPickup ? 1u : 0u;
                    ++_stats.gapJobs;
                }

                // how long the real frame waited between Streamline handing it over and its present
                if (realArrived.time_since_epoch().count() != 0)
                {
                    const double d = Ms(Clock::now() - realArrived);
                    _stats.delaySum += d;
                    _stats.delayMax = std::max(_stats.delayMax, d);
                    ++_stats.delayCount;
                }

                // the game's present (Evaluate) to the real frame's present: what the player feels
                if (job.evaluated.time_since_epoch().count() != 0)
                {
                    const double d = Ms(Clock::now() - job.evaluated);
                    _stats.e2rSum += d;
                    _stats.e2rMax = std::max(_stats.e2rMax, d);
                    ++_stats.e2rCount;
                }

                // the game's simulation start (its input) to the real frame's present
                if (job.sim.time_since_epoch().count() != 0)
                {
                    const double d = Ms(Clock::now() - job.sim);
                    _stats.s2rSum += d;
                    _stats.s2rMax = std::max(_stats.s2rMax, d);
                    ++_stats.s2rCount;
                }
                lock.lock();
            }
            else if (!_stop)
            {
                ++_stats.lostReal;
            }

            _setFence[job.set] = _present.value;
            _setBusy[job.set] = false;

            if (!_jobs.empty() && _jobs.front().seq == job.seq)
                _jobs.pop_front();

            _busyPresenting = false;
            lock.unlock();
            _jobCv.notify_all();
            Report();
            lock.lock();
        }
    }

    // Real frames handed over whose generation the GPU has not finished
    uint32_t PendingOnGpu()
    {
        if (_marksMapped == nullptr)
            return 0;

        uint32_t n = 0;
        std::unique_lock lock(_jobMutex);

        for (const auto& j : _jobs)
            if (j.set != LooseSet && j.token != 0 &&
                reinterpret_cast<volatile uint32_t*>(_marksMapped)[j.set] != j.token)
                ++n;

        return n;
    }

    // ---- the game's frame against the GPU (frame timing report, frame brake) ---------------------------------

    // [FrameGen] OpenFGEvenSpacing: only a backlog of the pacer's own shortens a real frame's span, not the GPU
    // still generating at the pick-up (off: as before)
    static int EvenSpacing()
    {
#ifndef OPENFG_PACER_STANDALONE
        return Config::Instance()->OpenFGEvenSpacing.value_or_default() ? 1 : 0;
#else
        static const int mode = getenv("OPENFG_EVEN_SPACING") ? atoi(getenv("OPENFG_EVEN_SPACING")) : 0;
        return mode;
#endif
    }

    // [FrameGen] OpenFGSpacingRatio: longest / other gaps allowed GPU-bound with EvenSpacing (1 = even), read live
    static double SpacingRatio()
    {
#ifndef OPENFG_PACER_STANDALONE
        return std::clamp((double) Config::Instance()->OpenFGSpacingRatio.value_or_default(), 1.0, 3.0);
#else
        static const double r = getenv("OPENFG_SPACING_RATIO") ? atof(getenv("OPENFG_SPACING_RATIO")) : 1.0;
        return std::clamp(r, 1.0, 3.0);
#endif
    }

    // [FrameGen] OpenFGBrakeMargin: how long the GPU should still be busy with the previous frame when this one's first
    // work comes (ms), the frame brake's target
    static double BrakeMargin()
    {
#ifndef OPENFG_PACER_STANDALONE
        return std::clamp((double) Config::Instance()->OpenFGBrakeMargin.value_or_default(), 0.5, 5.0);
#else
        static const double m = getenv("OPENFG_BRAKE_MARGIN") ? atof(getenv("OPENFG_BRAKE_MARGIN")) : 2.0;
        return std::clamp(m, 0.5, 5.0);
#endif
    }

#ifdef OPENFG_PACER_STANDALONE
    // OPENFG_PRESENT_TRACE=<file>: each own present's time, and after a real frame's present its delays (pacer tools)
    static FILE* Trace()
    {
        static FILE* f = getenv("OPENFG_PRESENT_TRACE") ? fopen(getenv("OPENFG_PRESENT_TRACE"), "w") : nullptr;
        return f;
    }
#endif

    static int BrakeMode()
    {
#ifndef OPENFG_PACER_STANDALONE
        return Config::Instance()->OpenFGFrameBrake.value_or_default();
#else
        static const int mode = getenv("OPENFG_FRAME_BRAKE") ? atoi(getenv("OPENFG_FRAME_BRAKE")) : 0;
        return mode;
#endif
    }


    void GameMarker(uint32_t type, uint64_t id, bool ours = false)
    {
        const auto now = Clock::now();
        std::scoped_lock lock(_gfMutex);

        // Anti-Lag 2 from the game (FSR 3 games) sends its simulation start without an id: one of ours
        if (id == 0)
        {
            if (type != 0)
                return;

            id = (1ull << 63) | ++_simNoId;
        }

        if (type == 0 && !ours)
            _realSimAt = now;

        auto& f = _gf[id % 16];

        if (f.id != id)
            f = { id };

        if (type == 0)
            f.sim = now, _lastSimId = id;
        else if (f.submit.time_since_epoch().count() == 0)
            f.submit = now, _lastSubmitId = id;
    }

    // At Evaluate: the game frame whose render submit started last (the one Evaluate ends), each frame once
    void TakeGameFrame(Clock::time_point now, Clock::time_point& sim, Clock::time_point& submit)
    {
        std::scoped_lock lock(_gfMutex);
        sim = submit = {};
        const auto& f = _gf[_lastSubmitId % 16];

        // no render submit markers (Anti-Lag 2 from the game, or the frame start the present brake inferred): the
        // newest simulation start before Evaluate, each once
        if (_lastSubmitId == ~0ull)
        {
            const auto& g = _gf[_lastSimId % 16];

            if (_lastSimId != ~0ull && _lastSimId != _takenId && g.id == _lastSimId && g.sim <= now &&
                Ms(now - g.sim) < 100.0)
            {
                _takenId = _lastSimId;
                sim = g.sim;
                _stats.s2eSum += Ms(now - sim), ++_stats.s2eCount;
            }

            return;
        }

        if (_lastSubmitId == _takenId || f.id != _lastSubmitId || f.submit > now || Ms(now - f.submit) > 100.0)
            return;

        _takenId = _lastSubmitId;
        submit = f.submit;
        sim = f.sim.time_since_epoch().count() != 0 && f.sim <= f.submit ? f.sim : Clock::time_point {};

        if (sim.time_since_epoch().count() != 0)
            _stats.s2eSum += Ms(now - sim), ++_stats.s2eCount;

        _stats.f2eSum += Ms(now - submit), ++_stats.f2eCount;
    }

    // The pacer thread saw `job`'s generation done at `done`. GPU-bound, the GPU then starts the next real frame:
    // how long before that the next frame's Evaluate (1) or its render submit start (2) came is the time its work sat
    // queued. Exact only when this thread was already waiting for the token. The brake keeps that at BrakeMargin:
    // grows by a quarter of the excess, halves at once when the GPU was (nearly) free before the frame's work came.
    void GameFrameSample(const Job& job, Clock::time_point markStart, Clock::time_point done)
    {
        Clock::time_point e {}, f {};
        {
            std::unique_lock lock(_jobMutex);

            for (const auto& w : _jobs)
                if (w.seq > job.seq && w.set != LooseSet)
                {
                    e = w.evaluated;
                    break;
                }

            if (e.time_since_epoch().count() == 0 && _ready)
                e = _readyTime;
        }

        // the next frame's render submit start: the first one after this frame's
        if (job.submit.time_since_epoch().count() != 0)
        {
            std::scoped_lock lock(_gfMutex);

            for (const auto& g : _gf)
                if (g.submit > job.submit && g.submit <= done && (f.time_since_epoch().count() == 0 || g.submit < f))
                    f = g.submit;
        }

        const int mode = BrakeMode();
        const bool hasE = e.time_since_epoch().count() != 0 && e <= done;
        const bool hasF = f.time_since_epoch().count() != 0;
        const double interval = job.interval > 0.0 ? job.interval : 1000.0 / 60.0;
        double d = _brakeMs.load();

        // the brake's sleep at the start of the next frame (after this one's Evaluate), 0 if it did not sleep
        const int64_t sleptEnd = _sleptEnd.load();
        const double sleptNext =
            job.evaluated.time_since_epoch().count() != 0 && sleptEnd > job.evaluated.time_since_epoch().count()
                ? _sleptMs.load()
                : 0.0;

        if (Ms(done - markStart) < 0.3)
        {
            ++_stats.inexact; // done before this thread looked: not GPU-bound, or the thread was behind
            _brakeMs = std::max(0.0, d - 0.25);
            return;
        }

        if (hasE)
        {
            const double qe = Ms(done - e);
            _stats.qeSum += qe, _stats.qeMax = std::max(_stats.qeMax, qe), ++_stats.qeCount;
        }
        else
        {
            ++_stats.freeBefore;
        }

        if (hasF)
        {
            const double qf = Ms(done - f);
            _stats.qfSum += qf, _stats.qfMax = std::max(_stats.qfMax, qf), ++_stats.qfCount;
        }

        const bool fromSubmit = mode == 2 && job.submit.time_since_epoch().count() != 0;
        const bool use = fromSubmit ? hasF : hasE;
        const double q = !use ? -1.0 : Ms(done - (fromSubmit ? f : e));

        if (!BrakeWanted())
        {
            _brakeMs = 0.0;
            return;
        }

        // the brake's own check (a second without it) and a moment after it: the value stays as it was
        if (_checking.load() || done < _checkSettle)
            return;

        // The GPU (nearly) waited for the game: half the sleep and no growth for half a second. Growth at most 0.5 ms
        // a frame: steps of a quarter of the excess (6 ms at once) overshot, the GPU waited, and pacer_lat fell to
        // 25-40 real/s in 2 of 6 runs.
        const double cap = std::min(0.5 * interval, 20.0);
        const double margin = BrakeMargin();

        if (q < 0.5)
        {
            if (sleptNext > 0.5)
                ++_stats.waitedAfterSleep;

            d *= 0.5;
            _brakePauseUntil = done + std::chrono::milliseconds(500);
        }
        else if (q < margin)
        {
            d = std::clamp(d + 0.25 * (q - margin), 0.0, cap);
        }
        else if (done >= _brakePauseUntil)
        {
            const double step = std::min(0.5, 0.25 * (q - margin));

            // Measured from the render submit start (mode 2) the queue looks long also when the game is CPU-bound and
            // the GPU only has the end of the frame left (upscaler, post, the generation): a sleep there costs real
            // frames (pacer_lat3: 75 -> 62 real/s with 6 ms of work after Evaluate). The growth holds only if the game,
            // without the sleep, would have handed over its next frame before the GPU was done with this one: known
            // here when that Evaluate already came (hasE), else at that Evaluate (End).
#ifdef OPENFG_PACER_STANDALONE
            // pacer_lat3 only: the gate off, to prove the brake's own check catches a sleep that costs real frames
            static const bool noGate = getenv("OPENFG_BRAKE_NO_GATE") != nullptr;
#else
            constexpr bool noGate = false;
#endif
            if (!fromSubmit || hasE || noGate)
            {
                d = std::min(d + step, cap);

                if (fromSubmit)
                    ++_stats.proofOk;
            }
            else if (sleptNext < 0.05)
            {
                ++_stats.proofFail; // no sleep in the next frame and its Evaluate still after the GPU was done
                d = std::max(0.0, d - 0.5);
            }
            else
            {
                std::unique_lock lock(_jobMutex);
                _proofPending = true;
                _proofDeadline = done + std::chrono::microseconds((int64_t) (sleptNext * 1000.0));
                _proofStep = step;
                _proofCap = cap;
            }
        }

        _brakeMs = d;
    }

    // The brake sleeps only with OpenFGFrameBrake 1/2, the pacer in charge at 4X+ / Dynamic (a value grown at 2X/3X
    // would land at once on the next 4X), and not after it turned itself off for this session
    static bool BrakeWanted()
    {
        const int mode = BrakeMode();
        return (mode == 1 || mode == 2) && !s_brakeOff.load() && (OpenFG::PacerOwnFrames() >= 3 || OpenFG::PacerDynamic());
    }

    static double Median(double* v, uint32_t n)
    {
        std::sort(v, v + n);
        return n == 0 ? 0.0 : (n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]));
    }

    // The brake's own check, at every Evaluate (under _jobMutex). While it sleeps, now and then one second without it
    // (as OpenFGFrameBrake 0: the game runs ahead again) and the real frame intervals of that second against the
    // second before (with it). GPU-bound they are the same; slower with the sleep means it took real frames: the
    // sleep halves, and the second such check out of three turns the brake off for this session (in the log).
    void BrakeCheck(Clock::time_point now, double dt)
    {
        const bool slept = _sleptEnd.load() > _lastEvaluate.time_since_epoch().count() && _sleptMs.load() >= 0.05;
        _iv[_ivNext % IvRing] = { now, dt, slept };
        ++_ivNext;

        if (!_checking.load())
        {
            // the first check 5 s after the brake starts sleeping; its schedule kept while the sleep dips (a reset
            // there left a sleep around 0.3 ms that cost 19% of the real frames unchecked, pacer_lat3)
            if (!BrakeWanted() || _brakeMs.load() < 0.3)
                return;

            if (_checkNext.time_since_epoch().count() == 0)
                _checkNext = now + std::chrono::seconds(5);

            if (now < _checkNext)
                return;

            // the last second with the sleep
            double v[IvRing];
            uint32_t n = 0;
            double sleptSum = 0.0;

            for (uint32_t i = 0; i < IvRing && i < _ivNext; ++i)
            {
                const auto& x = _iv[(_ivNext - 1 - i) % IvRing];

                if (Ms(now - x.at) > 1000.0)
                    break;

                if (x.slept)
                    v[n++] = x.dt;
            }

            if (n < 20)
            {
                _checkNext = now + std::chrono::seconds(1);
                return;
            }

            _checkWith = Median(v, n);
            _checkSleep = _brakeMs.load();
            _checkFrom = now + std::chrono::milliseconds(250); // the game fills its queue again first
            _checkUntil = now + std::chrono::milliseconds(1250);
            _checking = true;
            return;
        }

        if (now < _checkUntil)
            return;

        // the second without the sleep (after its first quarter)
        double v[IvRing];
        uint32_t n = 0;

        for (uint32_t i = 0; i < IvRing && i < _ivNext; ++i)
        {
            const auto& x = _iv[(_ivNext - 1 - i) % IvRing];

            if (x.at < _checkFrom)
                break;

            v[n++] = x.dt;
        }

        _checking = false;
        _checkSettle = now + std::chrono::milliseconds(300);
        _checkNext = now + std::chrono::seconds(_checks < 2 ? 10 : 30);

        if (n < 15)
            return;

        ++_checks;
        _checkWithout = Median(v, n);
        _checkAt = now;
        const double slower = _checkWith - _checkWithout;
        _checkLoss = slower > std::max(0.02 * _checkWithout, 0.3 * _checkSleep);
        _checkHistory = ((_checkHistory << 1) | (_checkLoss ? 1u : 0u)) & 7u;

        if (!_checkLoss)
            return;

        _brakeMs = 0.5 * _brakeMs.load();

        if (std::popcount(_checkHistory) >= 2)
        {
            std::scoped_lock off(s_brakeOffMutex);
            s_brakeOffWhy = std::format("real frames came {:.1f}% slower with its sleep ({:.2f} ms per real frame with "
                                        "it, {:.2f} without, sleep {:.1f} ms) in 2 of the last 3 checks",
                                        100.0 * slower / _checkWithout, _checkWith, _checkWithout, _checkSleep);
            s_brakeOff = true;
            _brakeMs = 0.0;
            LOG_WARN("OpenFG pacer: frame brake off for this session: {}", s_brakeOffWhy);
        }
    }

  public:
    // The frame brake's sleep now, from the game's frame start (Anti-Lag 2's place); the caller sleeps it without
    // holding the pacer's lock and calls FrameStarted
    double BrakeFor()
    {
        _frameStartAt = Clock::now().time_since_epoch().count();
        const double d = _checking.load() || s_brakeOff.load() ? 0.0 : _brakeMs.load();
        return d < 0.05 ? 0.0 : d;
    }

    // No frame start from the game (no Anti-Lag 2 / Reflex sleep, or it is off in the game) on the FFX-fed route: the
    // game's present returning after ThrottleToGpu starts its next frame, the brake sleeps there instead. Its end
    // counts as the simulation start when the game sends no markers (the report's simulation start -> real shown).
    void PresentBrake()
    {
        if (BrakeMode() == 0 || (OpenFG::PacerOwnFrames() < 3 && !OpenFG::PacerDynamic()))
            return;

        const auto now = Clock::now();

        if (now.time_since_epoch().count() - _frameStartAt.load() <
            std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(500)).count())
            return;

        const double d = _checking.load() || s_brakeOff.load() ? 0.0 : _brakeMs.load();
        auto end = now;

        if (d >= 0.05)
        {
            WaitUntil(now + std::chrono::microseconds((int64_t) (d * 1000.0)));
            end = Clock::now();
            const double ms = Ms(end - now);
            _sleptMs = ms;
            _sleptEnd = end.time_since_epoch().count();
            std::unique_lock lock(_jobMutex);
            _stats.brakeMs += ms, ++_stats.brakeCount, ++_stats.brakeAtPresent;
            _stats.brakeMax = std::max(_stats.brakeMax, ms);
        }

        bool markers;
        {
            std::scoped_lock lock(_gfMutex);
            markers = _realSimAt.time_since_epoch().count() != 0 && Ms(end - _realSimAt) < 500.0;
        }

        if (!markers)
            GameMarker(0, 0, true);
    }

    void FrameStarted(Clock::time_point t, Clock::time_point end)
    {
        const double ms = Ms(end - t);
        _sleptMs = ms;
        _sleptEnd = end.time_since_epoch().count();

        // Anti-Lag 2 at the simulation start marker: the marker came just before this sleep, the input is read after
        {
            std::scoped_lock g(_gfMutex);
            auto& f = _gf[_lastSimId % 16];

            if (_lastSimId != ~0ull && f.id == _lastSimId && f.sim <= t && Ms(t - f.sim) < 1.0)
                f.sim = end;
        }

        std::unique_lock lock(_jobMutex);
        _stats.brakeMs += ms, ++_stats.brakeCount;
        _stats.brakeMax = std::max(_stats.brakeMax, ms);
    }

    void BrakeOff() { _brakeMs = 0.0; }
    void Marker(uint32_t type, uint64_t id) { GameMarker(type, id); }

  private:
    void ThrottleToGpu()
    {
        const auto start = Clock::now();

        while (PendingOnGpu() > 1)
        {
            // safety only (a token that never comes): far above any real frame
            if (Ms(Clock::now() - start) > 250.0)
                break;

            WaitUntil(Clock::now() + std::chrono::microseconds(200));
        }

        const double ms = Ms(Clock::now() - start);

        if (ms > 0.05)
        {
            std::unique_lock lock(_jobMutex);
            _stats.throttleMs += ms;
        }
    }

    // CPU waits of the pacer thread; one that runs long logs where the other threads are (what holds the game)
    bool WaitGame(uint64_t value, const char* what)
    {
        if (WaitFence(_game.fence, value, 60))
            return true;

        const auto t = Clock::now();
        OpenFG::StallWatch::Snapshot(what);
        const bool done = WaitFence(_game.fence, value, 140);
        LOG_WARN("OpenFG pacer: {}: {} after {:.0f} ms", what, done ? "done" : "gave up", Ms(Clock::now() - t) + 60.0);
        return done;
    }

    // `index`: a set's mark, or a generated frame's (GenMark). `learn`: the wait at the pick-up, whose usual length
    // sets how long the next one sleeps before spinning
    bool WaitMark(uint32_t index, uint32_t token, const char* what, bool learn = true)
    {
        auto done = [&] { return MarkDone(index, token); };
        const auto start = Clock::now();
        bool told = false;

        while (!done())
        {
            if (_lost.load() != S_OK)
                return false; // a lost device never writes it

            const double ms = Ms(Clock::now() - start);

            if (ms > 60.0 && !told)
            {
                told = true;
                OpenFG::StallWatch::Snapshot(what);
            }

            if (ms > 200.0)
            {
                LOG_WARN("OpenFG pacer: {}: gave up after {:.0f} ms", what, ms);
                return false;
            }

            // Asleep until shortly before the generation usually ends, then fine-grained (a spin): the whole wait
            // spun before (~1 s of CPU every 5 s at 6X/90). Running long past it: polled on the timer.
            if (ms < _markExpect - 1.0)
                Nap(std::min(_markExpect - 1.0 - ms, 1.0));
            else if (ms > _markExpect + 1.0)
                Nap(0.1);
            else
                YieldProcessor();
        }

        // how long the generation usually takes after the pick-up (slow average, a long one counts little)
        if (learn)
            _markExpect = _markExpect * 0.9 + std::min(Ms(Clock::now() - start), _markExpect + 2.0) * 0.1;

        if (told)
            LOG_WARN("OpenFG pacer: {}: done after {:.0f} ms", what, Ms(Clock::now() - start));

        return true;
    }

    // how late a present went out against its spot (the HUD's frame time evenness)
    void Track(Clock::time_point target)
    {
        const double late = Ms(Clock::now() - target);
        _stats.lateSum += std::max(late, 0.0);
        _stats.lateMax = std::max(_stats.lateMax, late);
        ++_stats.lateCount;
    }

    // ---- GPU work -------------------------------------------------------------------------------------------

    uint64_t CaptureLoose(ID3D12Resource* buffer, uint32_t loose)
    {
        std::unique_lock gpu(_gameMutex);

        if (_loose[loose] == nullptr)
        {
            auto d = buffer->GetDesc();
            d.Flags = D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT };

            if (FAILED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
                                                        nullptr, IID_PPV_ARGS(&_loose[loose]))))
                return 0;
        }

        Copy(_game.Begin(), _loose[loose], D3D12_RESOURCE_STATE_COMMON, buffer, D3D12_RESOURCE_STATE_PRESENT);
        return _game.Submit();
    }

    // Flags of our own presents: tearing off when asked ([FrameGen] OpenFGAllowTearing=false: above the refresh the
    // display shows whole frames, the newest at each refresh; nothing is held or capped)
    static UINT OwnFlags(UINT flags)
    {
        flags &= ~DXGI_PRESENT_DO_NOT_WAIT;
#ifndef OPENFG_PACER_STANDALONE
        if (!Config::Instance()->OpenFGAllowTearing.value_or_default())
            flags &= ~DXGI_PRESENT_ALLOW_TEARING;
#endif
        return flags;
    }

    // Streamline's real frame out of the buffer it wrote, on the game's queue right after it handed it over; the
    // returned point on that queue is when the copy is done (0: no copy)
    uint64_t Capture(ID3D12Resource* buffer, uint32_t set)
    {
        std::unique_lock gpu(_gameMutex);

        if (_staging[set] == nullptr)
        {
            auto d = buffer->GetDesc();
            d.Flags = D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT };

            if (FAILED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
                                                        nullptr, IID_PPV_ARGS(&_staging[set]))))
            {
                LOG_ERROR("OpenFG pacer: can't create the real frame copy");
                return 0;
            }
        }

        Copy(_game.Begin(), _staging[set], D3D12_RESOURCE_STATE_COMMON, buffer, D3D12_RESOURCE_STATE_PRESENT);
        return _game.Submit();
    }

    // Copies into the swapchain done on the GPU: how long after their Present call (the frame's time on screen slips
    // by that much; the CPU grid alone can't see it) and how even the spacing between them is
    void HarvestTimestamps()
    {
        const uint64_t completed = _present.fence->GetCompletedValue();

        while (_tsDone < _tsNext && _tsFence[_tsDone % TsSlots] <= completed)
        {
            const uint32_t slot = _tsDone % TsSlots;
            ++_tsDone;
            const uint64_t gpu = static_cast<const volatile uint64_t*>(_tsMapped)[slot];

            if (gpu == 0 || _tsCall[slot] == 0)
                continue;

            // The calibrated GPU clock came out a constant ~35 ms off the CPU's on this driver: the offset is taken as
            // the smallest (copy done - submitted) seen, as a copy can't end before it was submitted
            double cpu = (double) _calCpu + ((double) gpu - (double) _calGpu) * _qpcFreq / (double) _tsFreq;
            _tsOffset = std::min(_tsOffset, cpu - (double) _tsSubmit[slot]);
            cpu -= _tsOffset;

            // the flip can't happen before the Present call nor before the copy is done
            const double call = (double) _tsCall[slot];
            const double flip = std::max(cpu, call);
            const double held = (flip - call) * 1000.0 / _qpcFreq;
            _stats.copyLagSum += held;
            _stats.copyLagMax = std::max(_stats.copyLagMax, held);
            _stats.copyLagOver1 += held > 1.0 ? 1u : 0u;
            ++_stats.copyLagCount;

            if (_tsLastDone != 0.0)
            {
                const double gap = (flip - _tsLastDone) * 1000.0 / _qpcFreq;
                const double callGap = (call - _tsLastCall) * 1000.0 / _qpcFreq;
                const double d = gap - callGap; // how much the flips' spacing differs from the spacing we asked for
                _stats.gapDevSum += d * d;
                ++_stats.gapCount;
            }

            _tsLastDone = flip;
            _tsLastCall = call;
        }

        // the clocks drift apart slowly: recalibrate every few hundred presents
        if ((_tsDone & 255) == 0 && _tsDone != _tsCalibratedAt)
        {
            _tsCalibratedAt = _tsDone;
            _present.queue->GetClockCalibration(&_calGpu, &_calCpu);
            _tsOffset = 1e300;
        }
    }

    // One present: the frame copied into the swapchain's current buffer on the pacer's queue, then OptiScaler's
    // wrapper presents it (its overlay, Anti-Lag 2 markers, the real Present). `afterGame`: our queue first waits on
    // the GPU for that point of the game's queue (straight-through presents; the pacer's thread waits on the CPU
    // instead). `protect`: the game's queue waits for our copy before it goes on (Streamline reuses the buffer).
    // `presentAt`: the copy goes now, the Present at that time (the copy has a head start on the game's work queued on
    // the GPU, so the flip is not held behind it)
    HRESULT CopyAndPresent(ID3D12Resource* src, D3D12_RESOURCE_STATES srcState, UINT sync, UINT flags,
                           const DXGI_PRESENT_PARAMETERS* params, uint64_t afterGame, bool protect,
                           Clock::time_point presentAt = {})
    {
        const auto callStart = Clock::now();
        uint32_t tsSlot = ~0u;
        {
            std::unique_lock gpu(_presentMutex);

            if (_present.value > MaxCopiesAhead && _present.fence->GetCompletedValue() < _present.value - MaxCopiesAhead)
            {
                const auto t = Clock::now();
                WaitFence(_present.fence, _present.value - MaxCopiesAhead, 100);
                _stats.gpuWaitMs += Ms(Clock::now() - t);
            }

            if (afterGame)
                _present.queue->Wait(_game.fence, afterGame);

            const UINT index = _inner3 ? _inner3->GetCurrentBackBufferIndex() : 0;

            if (index < _real.size() && _real[index] != nullptr && src != nullptr)
            {
                // (on the present queue: a copy queue writing the swapchain's buffer removed the device, pacer_test)
                auto* list = _present.Begin();
                Copy(list, _real[index], D3D12_RESOURCE_STATE_PRESENT, src, srcState);

                if (!protect && _tsMapped != nullptr)
                {
                    HarvestTimestamps();
                    tsSlot = _tsNext % TsSlots;
                    _tsCall[tsSlot] = 0;

                    if (_tsNext - _tsDone < TsSlots)
                    {
                        list->EndQuery(_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, tsSlot);
                        list->ResolveQueryData(_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, tsSlot, 1, _tsReadback, tsSlot * 8ull);
                    }
                    else
                    {
                        tsSlot = ~0u;
                    }
                }

                const uint64_t copied = _present.Submit();

                if (tsSlot != ~0u)
                {
                    LARGE_INTEGER q;
                    QueryPerformanceCounter(&q);
                    _tsSubmit[tsSlot] = q.QuadPart;
                    _tsFence[tsSlot] = copied;
                    ++_tsNext;
                }

                if (protect)
                    _game.queue->Wait(_present.fence, copied);
            }
        }

        // our own presents (4X+): frame generation declared to the driver's Anti-Lag; straight-through ones as before
        // and for 2 s after the last of them, so leaving 4X+ for 2X/3X is not met by the driver's wait (test 18:
        // three ~200 ms presents right after the switch)
        if (presentAt.time_since_epoch().count() != 0)
        {
            WaitUntil(presentAt);
            Track(presentAt);
        }

        if (!protect || Clock::now() < _declareUntil)
            _declare.BeforePresent();

        const auto t = Clock::now();

        if (tsSlot != ~0u)
        {
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            _tsCall[tsSlot] = q.QuadPart;
        }

        t_presenting = true;
        const HRESULT hr = params ? _inner->Present1(sync, flags, params) : _inner->Present(sync, flags);
        t_presenting = false;
        const double ms = Ms(Clock::now() - t);
        _stats.presentMax = std::max(_stats.presentMax, ms);

        if (!protect)
        {
            if (_lastShown.time_since_epoch().count() != 0)
            {
                const double gap = Ms(t - _lastShown);
                _jobGapMin = std::min(_jobGapMin, gap), _jobGapMax = std::max(_jobGapMax, gap);
                if (_jobGapFirst < 0.0)
                    _jobGapFirst = gap;
            }
            _lastShown = t, _declareUntil = t + std::chrono::seconds(2);
            s_lastOwnPresent = t.time_since_epoch().count();
#ifdef OPENFG_PACER_STANDALONE
            if (FILE* f = Trace())
                fprintf(f, "P %.4f\n", Ms(t.time_since_epoch()));
#endif
        }
        ++_stats.presents;
        ++_presentCount;

        // the copies Streamline reads, refreshed by whoever just presented (nobody else touches DXGI meanwhile)
        {
            DXGI_FRAME_STATISTICS fs {};
            const HRESULT fsr = _inner->GetFrameStatistics(&fs);
            std::scoped_lock lock(_cacheMutex);
            _frameStats = fs;
            _frameStatsResult = fsr;
        }

        if (!protect)
            _stats.presentMs += Ms(Clock::now() - callStart);

        if (ms > 30.0 && _slowLogged++ < 8)
            LOG_WARN("OpenFG pacer: Present took {:.1f} ms (flags {:X}, {}, game asks {} generated, thread {})", ms, flags,
                     !protect ? "own" : "straight through", s_gameFrames.load(), GetCurrentThreadId());

        if (!protect)
        {
            // a lost device stays lost and goes back on Streamline's next present; occluded only counted
            if (hr == DXGI_STATUS_OCCLUDED)
                ++_stats.occluded;
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG)
                _lost = hr;
        }

        if (hr != S_OK && hr != DXGI_STATUS_OCCLUDED && _errorsLogged++ < 10)
            LOG_WARN("OpenFG pacer: Present returned {:X}", (UINT) hr);

        return hr;
    }

    // Waits for the pacer's thread to present what it has (Streamline's frame going straight through next, a resize)
    void Drain()
    {
        std::unique_lock lock(_jobMutex);

        if (!_jobs.empty() && !_jobs.back().hasReal)
            _jobs.back().noReal = true;

        _jobCv.notify_all();
        _jobCv.wait_for(lock, std::chrono::milliseconds(500), [&] { return _jobs.empty() && !_busyPresenting; });
    }

    template <typename F> HRESULT Resize(F&& resize)
    {
        std::unique_lock call(_callMutex);
        Drain();
        _present.WaitIdle();
        _game.WaitIdle();
        ReleaseBuffers();

        {
            std::unique_lock lock(_jobMutex);

            for (auto& s : _staging)
                if (s)
                    s->Release(), s = nullptr;

            for (auto& s : _loose)
                if (s)
                    s->Release(), s = nullptr;

            if (_ready)
                _setBusy[_readySet] = false;

            _ready = _waitingReal = _waitingEarly = false;
            _swallow = 0;
        }

        const HRESULT hr = resize();
        CreateBuffers();
        RefreshCache();
        Prepare();
        // The first presents after a resize waited 41-45 ms each (the game's pause menu closing, FG still off: tests
        // 24 / 25). Straight-through presents declare frame generation for a moment, so the driver's Anti-Lag wait
        // (waiting for the GPU to reach work of the last 6 presents, which a resize just flushed) is skipped
        _declareUntil = Clock::now() + std::chrono::seconds(2);
        LOG_INFO("OpenFG pacer: swapchain resized ({:X}), {} buffers {}x{} format {}", (UINT) hr,
                 (UINT) _buffers.size(), _desc1.Width, _desc1.Height, (UINT) _desc1.Format);
        return hr;
    }

    // The generated frames' textures ready before the first 4X frame
    void Prepare()
    {
        std::unique_lock lock(_jobMutex);
        const DXGI_FORMAT format = PlainFormat(_desc1.Format);

        if (format != _genFormat || _gensW != _desc1.Width || _gensH != _desc1.Height)
            MakeGens(_device, format);
    }

    // Only where no present is running (creation, resize, fullscreen change)
    void RefreshCache()
    {
        DXGI_SWAP_CHAIN_DESC desc {};
        DXGI_SWAP_CHAIN_DESC1 desc1 {};
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsDesc {};
        HWND hwnd = nullptr;
        BOOL fs = FALSE;
        IDXGIOutput* output = nullptr;
        _inner->GetDesc(&desc);
        _inner->GetDesc1(&desc1);
        const HRESULT fsDescResult = _inner->GetFullscreenDesc(&fsDesc);
        const HRESULT hwndResult = _inner->GetHwnd(&hwnd);
        _inner->GetFullscreenState(&fs, &output);
        UINT latency = 3;

        if (_inner3)
            _inner3->GetMaximumFrameLatency(&latency);

        std::scoped_lock lock(_cacheMutex);
        _desc = desc;
        _desc1 = desc1;
        _fsDesc = fsDesc;
        _fsDescResult = fsDescResult;
        _hwnd = hwnd;
        _hwndResult = hwndResult;
        _fsState = fs;

        if (_fsOutput)
            _fsOutput->Release();

        _fsOutput = output;
        _maxLatency = latency;
    }

    // The buffers Streamline writes (ours, same description as the real ones) and the real ones the copies go to
    void CreateBuffers()
    {
        DXGI_SWAP_CHAIN_DESC1 d1 {};
        _inner->GetDesc1(&d1);
        _index = 0;

        for (UINT i = 0; i < d1.BufferCount; ++i)
        {
            ID3D12Resource* real = nullptr;
            _inner->GetBuffer(i, IID_PPV_ARGS(&real));
            _real.push_back(real);

            ID3D12Resource* mine = nullptr;

            if (real != nullptr)
            {
                auto d = real->GetDesc();
                d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT };

                if (FAILED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                                                            D3D12_RESOURCE_STATE_PRESENT, nullptr,
                                                            IID_PPV_ARGS(&mine))))
                    LOG_ERROR("OpenFG pacer: can't create buffer {}", i);
                else
                    mine->SetName(std::format(L"OpenFG pacer buffer {}", i).c_str());
            }

            _buffers.push_back(mine);
        }

        if (_buffers.empty())
            _buffers.push_back(nullptr);
    }

    void ReleaseBuffers()
    {
        for (auto* b : _buffers)
            if (b)
                b->Release();

        for (auto* b : _real)
            if (b)
                b->Release();

        _buffers.clear();
        _real.clear();
    }

    template <typename... Args> void Trace(std::format_string<Args...> fmt, Args&&... args)
    {
        if (_traced < 24)
        {
            ++_traced;
            LOG_INFO("OpenFG pacer: {}", std::format(fmt, std::forward<Args>(args)...));
        }
    }

    // The frame brake and the driver's Anti-Lag 2 sleep at 4X+ over the report's window, in plain words: whether it
    // slept and how much, why (the GPU overloaded or not), real frames and presents per second, the last check of real
    // frames with and without it, and whether something turned it or Anti-Lag 2 off. Also turns the brake off for the
    // session when the GPU waited for the game right after its sleep in 1 of 4 frames, two reports in a row.
    std::string BrakeSummary(Clock::time_point now, double secs)
    {
        const int mode = BrakeMode();
        const auto& s = _stats;
        const uint32_t samples = s.qeCount + s.freeBefore + s.inexact;
        const uint32_t notBound = s.freeBefore + s.inexact;
        std::string out;

        if (mode == 1 || mode == 2)
        {
            if (s.brakeCount >= 50 && s.waitedAfterSleep * 4 > s.brakeCount)
                ++_waitedWindows;
            else
                _waitedWindows = 0;

            if (_waitedWindows >= 2 && !s_brakeOff.load())
            {
                std::scoped_lock off(s_brakeOffMutex);
                s_brakeOffWhy = std::format("the GPU waited for the game right after its sleep in {} of {} frames, two "
                                            "reports in a row",
                                            s.waitedAfterSleep, s.brakeCount);
                s_brakeOff = true;
                _brakeMs = 0.0;
                LOG_WARN("OpenFG pacer: frame brake off for this session: {}", s_brakeOffWhy);
            }
        }

        if (mode != 1 && mode != 2)
        {
            out = std::format("off (OpenFGFrameBrake {})", mode);
        }
        else if (s_brakeOff.load())
        {
            std::scoped_lock off(s_brakeOffMutex);
            out = std::format("mode {}, OFF for this session: {}", mode, s_brakeOffWhy);
        }
        else if (s.brakeCount > 0)
        {
            out = std::format("mode {}, ACTING: slept in {} of {} real frames, avg {:.2f} ms max {:.1f} (now {:.2f})",
                              mode, s.brakeCount, s.real, s.brakeMs / s.brakeCount, s.brakeMax, _brakeMs.load());

            if (s.brakeAtPresent > 0)
                out += std::format(", {} of them at the end of the game's present (no frame start call)",
                                   s.brakeAtPresent);
        }
        else if (s_al2State.load() == 1)
        {
            out = std::format("mode {}, not sleeping: the driver's Anti-Lag 2 sleeps at the frame start at 4X+ instead",
                              mode);
        }
        else if (!BrakeWanted())
        {
            out = std::format("mode {}, not sleeping: only at 4X and up (or Dynamic MFG)", mode);
        }
        else
        {
            out = std::format("mode {}, not sleeping", mode);
        }

        // why: the GPU overloaded (the game's next frame queued before the GPU was free) or not
        const double qf = s.qfCount ? s.qfSum / s.qfCount : 0.0;
        const double qe = s.qeCount ? s.qeSum / s.qeCount : 0.0;

        // with the brake's proof (mode 2) that decides; else the GPU done before the game's next Evaluate in most frames
        const bool overloaded = s.proofOk + s.proofFail > 0 ? s.proofOk >= s.proofFail : notBound * 2 <= samples;

        if (samples == 0)
            out += "; why: no game frame measured";
        else if (!overloaded)
            out += std::format("; why: GPU NOT overloaded (GPU done before the game's next frame in {} of {} frames)",
                               notBound, samples);
        else
            out += std::format("; why: GPU overloaded, the game's next frame queued before the GPU was done: avg "
                               "{:.1f} ms at render submit start, {:.1f} ms at Evaluate (target {:.1f} ms); GPU done "
                               "before the game's next frame in {} of {} frames",
                               qf, qe, BrakeMargin(), notBound, samples);

        if (s.proofOk + s.proofFail > 0)
            out += std::format("; growth proven GPU-bound {}, refused (the game would have been late anyway) {}",
                               s.proofOk, s.proofFail);

        if (s.waitedAfterSleep > 0)
            out += std::format("; the GPU waited for the game after a sleep {} times", s.waitedAfterSleep);

        out += std::format("; {:.1f} real/s, {:.0f} presents/s", s.real / secs, s.presents / secs);

        if (_checking.load())
            out += "; checking a second without the brake now";

        if (_checks > 0)
            out += std::format("; last check {:.0f} s ago: {:.1f} real/s with the brake, {:.1f} without -> {}",
                               std::chrono::duration<double>(now - _checkAt).count(), 1000.0 / _checkWith,
                               1000.0 / _checkWithout, _checkLoss ? "SLOWER WITH IT (sleep halved)" : "no loss");
        else if (mode == 1 || mode == 2)
            out += "; no check yet (5 s after it starts sleeping)";

        switch (s_al2State.load())
        {
        case -1:
            out += "; driver Anti-Lag 2 sleep: not called by the game";
            break;
        case 0:
            out += "; driver Anti-Lag 2 sleep at 4X+: off (OpenFGAntiLagAt4X false)";
            break;
        case 1:
            out += "; driver Anti-Lag 2 sleep at 4X+: on";
            break;
        default:
        {
            std::scoped_lock al2(s_al2Mutex);
            out += std::format("; driver Anti-Lag 2 sleep at 4X+: OFF for this session, its watch turned it off: {}",
                               s_al2Why);
        }
        }

        return out;
    }

    void Report()
    {
        std::unique_lock once(_reportMutex, std::try_to_lock);

        if (!once.owns_lock())
            return;

        const auto now = Clock::now();

        if (_stats.since.time_since_epoch().count() == 0)
            _stats.since = now;

        const double secs = std::chrono::duration<double>(now - _stats.since).count();

        if (secs < 5.0)
            return;

        // the pacer thread's CPU time over the window (its waits spin at the end)
        FILETIME c, e, k, u;
        GetThreadTimes(_thread.native_handle(), &c, &e, &k, &u); // the pacer thread's, whoever reports
        const double cpuNow = ((double) (((uint64_t) k.dwHighDateTime << 32) | k.dwLowDateTime) +
                               (double) (((uint64_t) u.dwHighDateTime << 32) | u.dwLowDateTime)) / 1e4;
        const double cpuMs = _cpuLast > 0.0 ? cpuNow - _cpuLast : 0.0;
        _cpuLast = cpuNow;

        if (_stats.presents > 0 || _stats.through > 0)
            LOG_INFO("OpenFG pacer: last {:.1f} s: {:.0f} presents/s ({:.0f} real/s, {} generated, {} real shown, {} real "
                     "lost, {} late), {} straight through, {} catch-up, late avg {:.2f} ms max {:.1f}, Present max "
                     "{:.1f} ms, GPU wait {:.1f} ms, game queue late {}, generated not ready {}, set busy {}, interval {:.2f} ms, "
                     "real frame delay avg {:.1f} ms max {:.1f}, generated ready {:.1f} ms after hand-over, grid start "
                     "+{:.1f} ms, dropped {}, Streamline's own presents skipped {}, game held for the GPU {:.0f} ms, marked {}; "
                     "game present -> real shown avg {:.1f} ms max {:.1f}; pacer thread ms: idle {:.0f}, picked up late "
                     "avg {:.1f}, generated wait {:.0f}, real hand-over wait {:.0f}, real copy wait {:.0f}, grid wait {:.0f}, "
                     "presenting {:.0f}; frames queued avg {:.2f} max {}; copy to the swapchain done on the GPU after the "
                     "Present call (the flip held by it) avg {:.2f} ms max {:.1f}, over 1 ms {}, flips' spacing off by {:.2f} ms (rms); "
                     "spans shortened to catch up {:.0f} ms; pacer thread CPU {:.0f} ms/s; own presents occluded {}; "
                     "own presents' spacing per real frame: longest avg {:.2f} ms, shortest avg {:.2f}, before the first "
                     "generated avg {:.2f} (the longest in {} of {}), generated already done at the pick-up {}, even "
                     "spacing {}, longest gap {:.1f}, early start in {} of {} real frames",
                     secs, _stats.presents / secs, _stats.real / secs, _stats.generated, _stats.shownReal,
                     _stats.lostReal, _stats.lateReal, _stats.through, _stats.catchUp,
                     _stats.lateCount ? _stats.lateSum / _stats.lateCount : 0.0, _stats.lateMax, _stats.presentMax,
                     _stats.gpuWaitMs, _stats.gameLate, _stats.gensStale, _stats.busy, _frameInterval,
                     _stats.delayCount ? _stats.delaySum / _stats.delayCount : 0.0, _stats.delayMax,
                     _stats.readyCount ? _stats.readySum / _stats.readyCount : 0.0,
                     _stats.readyCount ? _stats.baseSum / _stats.readyCount : 0.0, _stats.dropped, _stats.looseDropped,
                     _stats.throttleMs, _stats.marked, _stats.e2rCount ? _stats.e2rSum / _stats.e2rCount : 0.0,
                     _stats.e2rMax, _stats.idleMs, _stats.readyCount ? _stats.pickSum / _stats.readyCount : 0.0,
                     _stats.markMs, _stats.handMs, _stats.realCopyMs, _stats.gridMs, _stats.presentMs,
                     _stats.readyCount ? (double) _stats.queuedSum / _stats.readyCount : 0.0, _stats.queuedMax,
                     _stats.copyLagCount ? _stats.copyLagSum / _stats.copyLagCount : 0.0,
                     _stats.copyLagCount ? _stats.copyLagMax : 0.0, _stats.copyLagOver1, _stats.gapCount ? std::sqrt(_stats.gapDevSum / _stats.gapCount) : 0.0, _stats.squeezeMs, cpuMs / secs, _stats.occluded,
                     _stats.gapJobs ? _stats.gapLongSum / _stats.gapJobs : 0.0,
                     _stats.gapJobs ? _stats.gapShortSum / _stats.gapJobs : 0.0,
                     _stats.gapJobs ? _stats.gapFirstSum / _stats.gapJobs : 0.0, _stats.gapFirstLongest, _stats.gapJobs,
                     _stats.readyFirst, EvenSpacing() != 0, SpacingRatio(), _stats.early, _stats.readyCount);

        // the game's frame against the GPU (latency markers): how far it runs ahead, what the frame brake takes off
        if (_stats.qeCount + _stats.freeBefore + _stats.inexact > 0)
            LOG_INFO("OpenFG pacer: game frame: simulation start -> Evaluate avg {:.1f} ms ({}, render submit start -> "
                     "Evaluate {:.1f}), simulation start -> real shown avg {:.1f} ms max {:.1f} ({}); GPU still on the previous frame at Evaluate avg {:.1f} ms max "
                     "{:.1f} ({}), at render submit start avg {:.1f} ms max {:.1f} ({}); GPU done before the next "
                     "Evaluate {}, not GPU-bound {}; frame brake {} slept avg {:.2f} ms ({}, at the "
                     "game's present {}), now {:.2f} ms",
                     _stats.s2eCount ? _stats.s2eSum / _stats.s2eCount : 0.0, _stats.s2eCount,
                     _stats.f2eCount ? _stats.f2eSum / _stats.f2eCount : 0.0,
                     _stats.s2rCount ? _stats.s2rSum / _stats.s2rCount : 0.0, _stats.s2rMax, _stats.s2rCount,
                     _stats.qeCount ? _stats.qeSum / _stats.qeCount : 0.0, _stats.qeMax, _stats.qeCount,
                     _stats.qfCount ? _stats.qfSum / _stats.qfCount : 0.0, _stats.qfMax, _stats.qfCount,
                     _stats.freeBefore, _stats.inexact, BrakeMode(),
                     _stats.brakeCount ? _stats.brakeMs / _stats.brakeCount : 0.0, _stats.brakeCount,
                     _stats.brakeAtPresent, _brakeMs.load());

        if (_stats.qeCount + _stats.freeBefore + _stats.inexact > 0)
            LOG_INFO("OpenFG pacer: frame brake: {}", BrakeSummary(now, secs));

        _stats = {};
        _stats.since = now;
        _slowLogged = 0;
    }

    IDXGISwapChain1* _inner = nullptr;
    IDXGISwapChain3* _inner3 = nullptr;
    IDXGISwapChain4* _inner4 = nullptr;
    ID3D12Device* _device = nullptr;
    std::atomic<ULONG> _refs { 1 };

    Ring _game;    // the queue Streamline and the game use (where it writes our buffers)
    Ring _present; // the real swapchain's queue
    Clock::time_point _lastShown {};    // our last present
    double _jobGapMin = 1e9, _jobGapMax = 0.0, _jobGapFirst = -1.0; // the current real frame's present spacing
    Clock::time_point _declareUntil {}; // frame generation declared to the driver until then
    FrameGenDeclaration _declare;

    // copies of what Streamline asks the swapchain for
    std::mutex _cacheMutex;
    DXGI_SWAP_CHAIN_DESC _desc {};
    DXGI_SWAP_CHAIN_DESC1 _desc1 {};
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC _fsDesc {};
    HRESULT _fsDescResult = S_OK;
    HWND _hwnd = nullptr;
    HRESULT _hwndResult = S_OK;
    BOOL _fsState = FALSE;
    IDXGIOutput* _fsOutput = nullptr;
    DXGI_FRAME_STATISTICS _frameStats {};
    HRESULT _frameStatsResult = DXGI_ERROR_FRAME_STATISTICS_DISJOINT;
    std::atomic<UINT> _presentCount { 0 };
    std::atomic<UINT> _maxLatency { 3 };
    HANDLE _waitable = nullptr;

    std::vector<ID3D12Resource*> _buffers; // Streamline writes these
    std::vector<ID3D12Resource*> _real;    // the swapchain's own
    uint32_t _index = 0;

    ID3D12Resource* _gens[Sets][MaxGen] {};
    ID3D12Resource* _staging[Sets] {};
    DXGI_FORMAT _genFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t _gensN = 0; // _gens[set][0 .. _gensN - 1] made
    UINT64 _gensW = 0;
    UINT _gensH = 0;
    struct Dead
    {
        ID3D12Resource* resource;
        Clock::time_point since;
    };
    std::deque<Dead> _graveyard;
    ID3D12Resource* _marks = nullptr;
    void* _marksMapped = nullptr;
    static constexpr uint32_t TokenSlots = 1024;
    ID3D12Resource* _tokens = nullptr;
    void* _tokensMapped = nullptr;
    uint32_t _token = 0;
    static constexpr uint32_t TsSlots = 256;
    ID3D12QueryHeap* _tsHeap = nullptr;
    ID3D12Resource* _tsReadback = nullptr;
    void* _tsMapped = nullptr;
    uint64_t _tsFreq = 0, _calGpu = 0, _calCpu = 0;
    double _qpcFreq = 1.0;
    uint64_t _tsFence[TsSlots] {};
    int64_t _tsCall[TsSlots] {};
    int64_t _tsSubmit[TsSlots] {};
    double _tsOffset = 1e300;
    uint64_t _tsNext = 0, _tsDone = 0, _tsCalibratedAt = 0;
    double _tsLastDone = 0.0, _tsLastCall = 0.0;
    uint32_t _setToken[Sets] {};
    uint32_t _setGenMarks[Sets] {};
    ID3D12Resource* _loose[Loose] {};
    uint64_t _looseFence[Loose] {};
    uint32_t _nextLoose = 0;
    Clock::time_point _lastEvaluate {};
    double _evalDt[9] {};
    uint32_t _evalDtNext = 0;
    double _frameInterval = 0.0;
    std::atomic<UINT> _slPresents { 0 };
    uint64_t _setFence[Sets] {};
    bool _setBusy[Sets] {};
    uint32_t _nextSet = 0;
    bool _toldMismatch = false;
    bool _gensFailed = false;
    Clock::time_point _gensFailedAt {};

    // fed by the FFX callback: its presents of real frames already handed over (dropped), its last present's flags
    const bool _fed = false;
    uint32_t _swallow = 0;
    UINT _fedSync = 0;
    UINT _fedFlags = 0;

    // Evaluate -> the next present
    bool _ready = false;
    uint32_t _readySet = 0;
    uint32_t _readyGenerated = 0;
    Clock::time_point _readyTime {};
    DWORD _readyThread = 0;
    Clock::time_point _readySim {}, _readySubmit {};

    // the game's frames from its markers (by frame id), the frame brake's sleep
    struct GameFrame
    {
        uint64_t id = ~0ull;
        Clock::time_point sim {}, submit {};
    };
    std::mutex _gfMutex;
    GameFrame _gf[16];
    uint64_t _lastSubmitId = ~0ull, _takenId = ~0ull, _lastSimId = ~0ull, _simNoId = 0;
    Clock::time_point _realSimAt {};          // the game's last simulation start marker
    std::atomic<int64_t> _frameStartAt { 0 }; // the game's last frame start sleep call (Anti-Lag 2's place)
    std::atomic<double> _brakeMs { 0.0 };
    Clock::time_point _brakePauseUntil {};
    std::atomic<double> _sleptMs { 0.0 };    // the brake's last sleep
    std::atomic<int64_t> _sleptEnd { 0 };    // and when it ended (steady clock ticks)
    // a growth of the brake waiting for the next Evaluate's proof that the GPU is overloaded (under _jobMutex)
    bool _proofPending = false;
    Clock::time_point _proofDeadline {};
    double _proofStep = 0.0, _proofCap = 0.0;
    // the brake's own check: real frame intervals (Evaluate to Evaluate) with and without its sleep (under _jobMutex)
    static constexpr uint32_t IvRing = 256;
    struct Iv
    {
        Clock::time_point at {};
        double dt = 0.0;
        bool slept = false;
    } _iv[IvRing];
    uint32_t _ivNext = 0;
    std::atomic<bool> _checking { false };
    Clock::time_point _checkNext {}, _checkFrom {}, _checkUntil {}, _checkSettle {}, _checkAt {};
    double _checkWith = 0.0, _checkWithout = 0.0, _checkSleep = 0.0;
    bool _checkLoss = false;
    uint32_t _checkHistory = 0, _checks = 0;
    uint32_t _waitedWindows = 0; // reports in a row where the GPU waited for the game after a sleep in 1 of 4 frames
    bool _waitingReal = false;
    bool _waitingEarly = false; // that real frame was captured at Evaluate
    bool _setEarlyReal[Sets] {};
    uint64_t _waitingSeq = 0;
    uint64_t _seq = 0;
    Clock::time_point _lastStart {};
    double _interval = 0.0;

    std::mutex _callMutex;    // Streamline's calls
    std::mutex _gameMutex;    // the game queue's ring
    std::mutex _presentMutex; // our queue's ring
    std::mutex _jobMutex;     // jobs, sets, Evaluate handover
    std::condition_variable _jobCv;
    std::deque<Job> _jobs;
    bool _busyPresenting = false;
    bool _stop = false;
    std::thread _thread;

    struct Stats
    {
        Clock::time_point since {};
        uint32_t presents = 0, generated = 0, real = 0, shownReal = 0, lostReal = 0, lateReal = 0, through = 0,
                 catchUp = 0, busy = 0, gameLate = 0, gensStale = 0, dropped = 0, delayCount = 0, readyCount = 0,
                 looseDropped = 0, marked = 0;
        double delaySum = 0.0, delayMax = 0.0, readySum = 0.0, baseSum = 0.0, throttleMs = 0.0;
        uint32_t lateCount = 0;
        double lateSum = 0.0, lateMax = 0.0, presentMax = 0.0, gpuWaitMs = 0.0;
        // where the pacer thread's time goes, and the game's present to the real frame on screen
        double idleMs = 0.0, markMs = 0.0, handMs = 0.0, realCopyMs = 0.0, gridMs = 0.0, presentMs = 0.0, pickSum = 0.0;
        double e2rSum = 0.0, e2rMax = 0.0, squeezeMs = 0.0;
        double gapLongSum = 0.0, gapShortSum = 0.0, gapFirstSum = 0.0;
        uint32_t gapJobs = 0, gapFirstLongest = 0, readyFirst = 0;
        uint32_t e2rCount = 0, queuedSum = 0, queuedMax = 0;
        double copyLagSum = 0.0, copyLagMax = 0.0, gapDevSum = 0.0;
        uint32_t copyLagCount = 0, copyLagOver1 = 0, gapCount = 0, occluded = 0;
        // the game's frame (markers) against the GPU: frame timing report and frame brake
        double s2eSum = 0.0, f2eSum = 0.0, s2rSum = 0.0, s2rMax = 0.0, qeSum = 0.0, qeMax = 0.0, qfSum = 0.0, qfMax = 0.0, brakeMs = 0.0;
        uint32_t early = 0;
        uint32_t s2eCount = 0, f2eCount = 0, s2rCount = 0, qeCount = 0, qfCount = 0, freeBefore = 0, inexact = 0, brakeCount = 0,
                 brakeAtPresent = 0;
        double brakeMax = 0.0;
        uint32_t proofOk = 0, proofFail = 0, waitedAfterSleep = 0;
    } _stats;

    double _cpuLast = 0.0;
    double _markExpect = 0.0; // ms the pacer thread usually waits for a set's generation
    uint32_t _traced = 0;
    std::atomic<uint32_t> _slowLogged { 0 };
    std::mutex _reportMutex;
    uint32_t _errorsLogged = 0;
    std::atomic<HRESULT> _lost { S_OK };
};

// Generated frames per real one from which the pacer presents under the game's DLSS-FG: 3 (4X), or 1 with ReShade
// loaded by OptiScaler (Cyberpunk, SL 2.14.1: Streamline's 2X / 3X generated presents never reached the screen)
uint32_t SlOwnFrom()
{
#ifndef OPENFG_PACER_STANDALONE
    return reshadeModule != nullptr && Config::Instance()->OpenFGPacerWithReShade.value_or_default() ? 1u : 3u;
#else
    return 3u;
#endif
}

bool Wanted()
{
#ifndef OPENFG_PACER_STANDALONE
    const auto& state = State::Instance();
    auto* config = Config::Instance();

    // the FFX swapchain's real swapchain (FG Input Upscaler / FSR FG, FG Output OpenFG): 3X and up asked, or the final
    // image at any multiplier (2X paced as well, and the multiplier changes live)
    if (t_ffxCreating)
        return state.openFgActive && state.activeFgOutput == FGOutput::FSRFG &&
               config->OpenFGOwnPacing.value_or_default() &&
               (t_anyMultiplier || config->OpenFGMultiplier.value_or_default() >= 3 ||
                (config->OpenFGFinalImage.value_or_default() && config->DlssNrPresent.value_or_default()));

    return state.activeFgNvngx == FGNvngxReplacement::OpenFG && config->OpenFGOwnPacing.value_or_default() &&
           config->OpenFGMaxGenerated.value_or_default() >= (int) SlOwnFrom();
#else
    return true;
#endif
}

} // namespace

IUnknown* PacerPresentQueue(IUnknown* gameQueue)
{
    if (gameQueue == nullptr || !Wanted())
        return nullptr;

    ID3D12CommandQueue* queue = nullptr;

    if (gameQueue->QueryInterface(IID_PPV_ARGS(&queue)) != S_OK)
        return nullptr;

    const auto desc = queue->GetDesc();
    ID3D12Device* device = nullptr;
    queue->GetDevice(IID_PPV_ARGS(&device));
    queue->Release();

    if (device == nullptr || desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
    {
        if (device)
            device->Release();
        return nullptr;
    }

    D3D12_COMMAND_QUEUE_DESC mine {};
    mine.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    mine.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    mine.NodeMask = desc.NodeMask;
    ID3D12CommandQueue* own = nullptr;
    const HRESULT hr = device->CreateCommandQueue(&mine, IID_PPV_ARGS(&own));
    device->Release();

    if (FAILED(hr))
    {
        LOG_WARN("OpenFG pacer: no queue of its own ({:X}), the swapchain stays on the game's", (UINT) hr);
        return nullptr;
    }

    own->SetName(L"OpenFG pacer present queue");
    return own;
}

IDXGISwapChain1* WrapWithPacer(IDXGISwapChain1* inner, IUnknown* gameQueueUnknown, IUnknown* presentQueueUnknown)
{
    if (inner == nullptr || gameQueueUnknown == nullptr || presentQueueUnknown == nullptr || !Wanted())
        return inner;

    ID3D12CommandQueue* gameQueue = nullptr;
    ID3D12CommandQueue* presentQueue = nullptr;
    IDXGISwapChain3* inner3 = nullptr;

    if (gameQueueUnknown->QueryInterface(IID_PPV_ARGS(&gameQueue)) != S_OK ||
        presentQueueUnknown->QueryInterface(IID_PPV_ARGS(&presentQueue)) != S_OK ||
        inner->QueryInterface(IID_PPV_ARGS(&inner3)) != S_OK)
    {
        if (gameQueue)
            gameQueue->Release();
        if (presentQueue)
            presentQueue->Release();
        return inner;
    }

    inner3->Release();
    const bool fed = t_ffxCreating;
    auto* pacer = new Pacer(inner, gameQueue, presentQueue, fed);
    gameQueue->Release();
    presentQueue->Release();

    // the caller's reference moves to the pacer (it holds its own on `inner`)
    inner->Release();

    {
        std::unique_lock lock(s_pacerMutex);
        s_pacer = pacer;
        s_installed = true;
        s_fed = fed;
    }

    if (!fed && SlOwnFrom() == 1)
        LOG_INFO("OpenFG pacer: ReShade loaded by OptiScaler, the pacer presents 2X and 3X too (Streamline is told 1)");

    return pacer;
}

bool PacerInstalled() { return s_installed.load(); }

uint32_t PacerForwardFrames(uint32_t frames)
{
    if (!s_installed.load())
        return frames;

    const uint32_t before = s_gameFrames.exchange(frames);
    const bool fed = s_fed.load();
    const uint32_t from = SlOwnFrom();

    if (before != frames)
    {
        s_lastChange = Clock::now().time_since_epoch().count();
        LOG_INFO("OpenFG pacer: {} generated frames per real one, {}", frames,
                 fed              ? "the pacer presents them (FFX swapchain)"
                 : frames >= from ? "OptiScaler presents them (Streamline is told 1)"
                                  : "Streamline presents");
    }

    return fed || frames < from ? frames : 1;
}

uint32_t PacerOwnFrames()
{
    const uint32_t frames = s_gameFrames.load();
    return s_installed.load() && frames >= (s_fed.load() || s_dynamic.load() ? 1u : SlOwnFrom())
               ? std::min(frames, MaxGen)
               : 0;
}

void PacerSetDynamic(bool on, uint32_t maxFrames, float targetFps)
{
    if (!s_installed.load())
        on = false;

    s_dynMax = std::clamp<uint32_t>(maxFrames, 1, MaxGen);
    s_dynTarget = targetFps;

    if (s_dynamic.exchange(on) != on)
    {
        s_lastChange = Clock::now().time_since_epoch().count();
        LOG_INFO("OpenFG pacer: Dynamic MFG {} (up to {} generated frames, target {:.0f} fps)",
                 on ? "on, the pacer presents every count and picks it per real frame, Streamline is told 1" : "off",
                 s_dynMax.load(), targetFps);

        if (on && s_gameFrames.load() == 0)
            s_gameFrames = 1;
    }
}

bool PacerDynamic() { return s_dynamic.load() && s_installed.load(); }
uint32_t PacerDynamicMax() { return s_dynMax.load(); }
float PacerDynamicTarget() { return s_dynTarget.load(); }

void PacerSetFrames(uint32_t frames)
{
    if (s_gameFrames.exchange(frames) != frames)
        s_lastChange = Clock::now().time_since_epoch().count();
}

double PacerRealInterval()
{
    std::shared_lock lock(s_pacerMutex);
    return s_pacer != nullptr ? s_pacer->RealInterval() : 0.0;
}

bool PacerPresentsOn(IUnknown* queue)
{
    ID3D12CommandQueue* q = nullptr;

    if (queue == nullptr || queue->QueryInterface(IID_PPV_ARGS(&q)) != S_OK)
        return false;

    q->Release();
    std::shared_lock lock(s_pacerMutex);
    return s_pacer != nullptr && s_pacer->PresentsOn(q);
}

FfxSwapchainScope::FfxSwapchainScope(bool anyMultiplier)
{
    t_ffxCreating = true;
    t_anyMultiplier = anyMultiplier;
}
FfxSwapchainScope::~FfxSwapchainScope() { t_ffxCreating = t_anyMultiplier = false; }
bool FfxCreating() { return t_ffxCreating; }
bool PacerFed() { return s_installed.load() && s_fed.load(); }

bool PacerBeginFrame(ID3D12Device* device, const D3D12_RESOURCE_DESC& bb, uint32_t count, PacerFrame& frame)
{
    std::shared_lock lock(s_pacerMutex);

    if (s_pacer == nullptr || count == 0 || count > MaxGen)
        return false;

    return s_pacer->Begin(device, bb, count, frame);
}

void PacerMarkGenerated(ID3D12GraphicsCommandList* list, const PacerFrame& frame)
{
    std::shared_lock lock(s_pacerMutex);

    if (s_pacer != nullptr && list != nullptr)
        s_pacer->Mark(list, frame);
}

void PacerMarkOne(ID3D12GraphicsCommandList* list, const PacerFrame& frame, uint32_t k)
{
    std::shared_lock lock(s_pacerMutex);

    if (s_pacer != nullptr && list != nullptr)
        s_pacer->MarkOne(list, frame, k);
}

void PacerCaptureReal(ID3D12GraphicsCommandList* list, const PacerFrame& frame, ID3D12Resource* backbuffer,
                      D3D12_RESOURCE_STATES state)
{
    std::shared_lock lock(s_pacerMutex);

    if (s_pacer != nullptr && list != nullptr && backbuffer != nullptr)
        s_pacer->CaptureReal(list, frame, backbuffer, state);
}

void PacerEndFrame(const PacerFrame& frame, uint32_t generated)
{
    std::shared_lock lock(s_pacerMutex);

    if (s_pacer != nullptr)
        s_pacer->End(frame, generated);
}

void PacerGameMarker(uint32_t type, uint64_t frameId)
{
    std::shared_lock lock(s_pacerMutex);

    // frame id 0: Anti-Lag 2 from the game, its simulation start only (the pacer numbers it)
    if (s_pacer != nullptr && (frameId != 0 || type == 0))
        s_pacer->Marker(type, frameId);
}

double PacerFrameStart(bool sleep)
{
    double d = 0.0;
    {
        std::shared_lock lock(s_pacerMutex);

        if (s_pacer == nullptr)
            return 0.0;

        // only while the pacer presents (4X+, Dynamic, FFX-fed): below that the frame goes Streamline's way
        if (PacerOwnFrames() == 0 || !sleep)
        {
            if (!sleep)
                s_pacer->BrakeFor();

            s_pacer->BrakeOff();
            return 0.0;
        }

        d = s_pacer->BrakeFor();
    }

    if (d == 0.0)
        return 0.0;

    // asleep without the pacer's lock: a swapchain released meanwhile waits for nothing
    const auto t = Clock::now();
    WaitUntil(t + std::chrono::microseconds((int64_t) (d * 1000.0)));
    const auto end = Clock::now();
    std::shared_lock lock(s_pacerMutex);

    if (s_pacer != nullptr)
        s_pacer->FrameStarted(t, end);

    return Ms(end - t);
}

void PacerAntiLagAt4X(int state, const char* why)
{
    if (why != nullptr)
    {
        std::scoped_lock lock(s_al2Mutex);
        s_al2Why = why;
    }

    s_al2State = state;
}

bool PacerPresenting() { return t_presenting; }

bool MultiplierChangedRecently()
{
    const int64_t last = s_lastChange.load();
    return last != 0 && Clock::now().time_since_epoch().count() - last <
                            std::chrono::duration_cast<Clock::duration>(std::chrono::seconds(3)).count();
}

bool PacerOwnRecently()
{
    const int64_t last = s_lastOwnPresent.load();
    return last != 0 && Clock::now().time_since_epoch().count() - last <
                            std::chrono::duration_cast<Clock::duration>(std::chrono::seconds(3)).count();
}

} // namespace OpenFG
