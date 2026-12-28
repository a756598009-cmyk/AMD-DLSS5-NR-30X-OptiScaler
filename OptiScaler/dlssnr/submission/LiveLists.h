#pragma once
#include "SubmissionHooks.h"
#include <array>
#include <shared_mutex>
#include <unordered_map>

// NR switched on during the game. The game keeps the lists it made before, native and unwrapped, so nothing can hand it
// a proxy any more. The entries of the native list's vtable are replaced instead (one pointer each, so a thread that is
// recording sees the old one or the new one), and from its next Reset on a list records through a CommandListProxy of
// its own, reached by the list's address: the game, the layers above it and the queue go on using the same object.
// Until then, and for every other type of list, the entries only pass the call on.
namespace DlssNr::Submission::Live
{
using List = ID3D12GraphicsCommandList10;

inline std::shared_mutex g_mutex;
// Never destroyed: a game releases its lists after this module's own statics are gone.
inline auto& g_adopted = *new std::unordered_map<const void*, CommandListProxy*>;
inline std::atomic<uint64_t> g_epoch { 1 }; // moves with g_adopted, so a thread's last answer goes stale
inline std::atomic<bool> g_armed { false };
inline Hooks::PFN_CreateCommandList g_createCommandList = nullptr;

inline CommandListProxy* Find(const void* list)
{
    thread_local const void* lastList = nullptr;
    thread_local CommandListProxy* lastProxy = nullptr;
    thread_local uint64_t lastEpoch = 0;
    const uint64_t epoch = g_epoch.load(std::memory_order_acquire);
    if (list != lastList || epoch != lastEpoch)
    {
        std::shared_lock lock(g_mutex);
        const auto found = g_adopted.find(list);
        lastProxy = found == g_adopted.end() ? nullptr : found->second;
        lastList = list;
        lastEpoch = epoch;
    }
    return lastProxy;
}

// Kept in the native list as private data: D3D12 releases it while it destroys the list, so the address cannot name
// another list before the recording is forgotten.
class Owner final : public IUnknown
{
    std::atomic<ULONG> refs { 1 };
    const void* list;
    CommandListProxy* proxy;

  public:
    Owner(const void* l, CommandListProxy* p) : list(l), proxy(p)
    {
        std::unique_lock lock(g_mutex);
        g_adopted[list] = proxy;
        g_epoch.fetch_add(1, std::memory_order_release);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv)
            return E_POINTER;
        *ppv = riid == __uuidof(IUnknown) ? this : nullptr;
        if (!*ppv)
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG n = refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (!n)
        {
            {
                std::unique_lock lock(g_mutex);
                g_adopted.erase(list);
                g_epoch.fetch_add(1, std::memory_order_release);
            }
            proxy->Release();
            delete this;
        }
        return n;
    }
};

// A list that was just opened on alloc, with nothing recorded yet. On failure it stays native and NR passes it by.
inline void Adopt(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* alloc, ID3D12PipelineState* initial)
{
    // {5B0C7B0E-0D0B-4F0B-9B6D-2A9E3C1F7D52}
    static constexpr GUID kOwner = { 0x5b0c7b0e, 0x0d0b, 0x4f0b, { 0x9b, 0x6d, 0x2a, 0x9e, 0x3c, 0x1f, 0x7d, 0x52 } };
    ID3D12Device* device = nullptr;
    if (!alloc || FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
        return;
    CommandListProxy* proxy = nullptr;
    if (SUCCEEDED(CommandListProxy::Adopt(device, alloc, list, initial, &proxy)))
    {
        auto* owner = new Owner(list, proxy);
        list->SetPrivateDataInterface(kOwner, owner);
        owner->Release();
    }
    device->Release();
}

// The adopted list under a layer's wrapper, the one Evaluate records on; any other list as it came.
inline ID3D12CommandList* Own(ID3D12CommandList* list)
{
    ILogicalCommandList* logical = nullptr;
    ID3D12CommandList* own = nullptr;
    if (list && !Find(list) &&
        SUCCEEDED(list->QueryInterface(__uuidof(ILogicalCommandList), reinterpret_cast<void**>(&logical))) && logical)
    {
        own = logical->AdoptedList();
        logical->Release();
    }
    return own ? own : list;
}

inline bool Wanted(D3D12_COMMAND_LIST_TYPE type)
{
    return type == D3D12_COMMAND_LIST_TYPE_DIRECT && !g_suppressProxyWrap &&
           g_armed.load(std::memory_order_acquire);
}

inline std::array<void*, 86> g_native {}; // the vtable's own entries, up to DispatchGraph

template <size_t Slot, auto Method> struct Entry;
template <size_t Slot, class I, class R, class... A, R (STDMETHODCALLTYPE I::*Method)(A...)> struct Entry<Slot, Method>
{
    static R STDMETHODCALLTYPE Call(List* self, A... a)
    {
        if (self != g_nativeList)
            if (CommandListProxy* proxy = Find(self))
            {
                NativeScope native(self);
                return (proxy->*Method)(a...);
            }
        return reinterpret_cast<R(STDMETHODCALLTYPE*)(List*, A...)>(g_native[Slot])(self, a...);
    }
};

inline HRESULT STDMETHODCALLTYPE Reset(List* self, ID3D12CommandAllocator* alloc, ID3D12PipelineState* initial)
{
    const HRESULT hr = Entry<10, &List::Reset>::Call(self, alloc, initial);
    if (SUCCEEDED(hr) && !g_nativeList && Wanted(self->GetType()) && !Find(self))
        Adopt(self, alloc, initial);
    return hr;
}

// Lists the game makes from now on: open from the start, so they do not wait for a Reset.
inline HRESULT STDMETHODCALLTYPE CreateCommandList(ID3D12Device* device, UINT node, D3D12_COMMAND_LIST_TYPE type,
                                                   ID3D12CommandAllocator* alloc, ID3D12PipelineState* initial,
                                                   REFIID riid, void** out)
{
    const HRESULT hr = g_createCommandList(device, node, type, alloc, initial, riid, out);
    ID3D12GraphicsCommandList* list = nullptr;
    if (SUCCEEDED(hr) && out && *out && Wanted(type) &&
        SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&list))))
    {
        if (!Find(list))
            Adopt(list, alloc, initial);
        list->Release();
    }
    return hr;
}

inline HRESULT STDMETHODCALLTYPE QueryInterface(List* self, REFIID riid, void** out)
{
    if (self != g_nativeList && out)
        if (CommandListProxy* proxy = Find(self))
            return proxy->QueryInterface(riid, out);
    return reinterpret_cast<decltype(&QueryInterface)>(g_native[0])(self, riid, out);
}

template <auto... Methods> std::array<void*, sizeof...(Methods)> EntriesFromClose()
{
    return []<size_t... I>(std::index_sequence<I...>) -> std::array<void*, sizeof...(Methods)>
    { return { reinterpret_cast<void*>(&Entry<9 + I, Methods>::Call)... }; }(
        std::make_index_sequence<sizeof...(Methods)> {});
}

// Every entry that records, in vtable order from Close (slot 9)
inline auto Entries()
{
    return EntriesFromClose<
        &List::Close, &List::Reset, &List::ClearState, &List::DrawInstanced, &List::DrawIndexedInstanced,
        &List::Dispatch, &List::CopyBufferRegion, &List::CopyTextureRegion, &List::CopyResource, &List::CopyTiles,
        &List::ResolveSubresource, &List::IASetPrimitiveTopology, &List::RSSetViewports, &List::RSSetScissorRects,
        &List::OMSetBlendFactor, &List::OMSetStencilRef, &List::SetPipelineState, &List::ResourceBarrier,
        &List::ExecuteBundle, &List::SetDescriptorHeaps, &List::SetComputeRootSignature,
        &List::SetGraphicsRootSignature, &List::SetComputeRootDescriptorTable, &List::SetGraphicsRootDescriptorTable,
        &List::SetComputeRoot32BitConstant, &List::SetGraphicsRoot32BitConstant, &List::SetComputeRoot32BitConstants,
        &List::SetGraphicsRoot32BitConstants, &List::SetComputeRootConstantBufferView,
        &List::SetGraphicsRootConstantBufferView, &List::SetComputeRootShaderResourceView,
        &List::SetGraphicsRootShaderResourceView, &List::SetComputeRootUnorderedAccessView,
        &List::SetGraphicsRootUnorderedAccessView, &List::IASetIndexBuffer, &List::IASetVertexBuffers,
        &List::SOSetTargets, &List::OMSetRenderTargets, &List::ClearDepthStencilView, &List::ClearRenderTargetView,
        &List::ClearUnorderedAccessViewUint, &List::ClearUnorderedAccessViewFloat, &List::DiscardResource,
        &List::BeginQuery, &List::EndQuery, &List::ResolveQueryData, &List::SetPredication, &List::SetMarker,
        &List::BeginEvent, &List::EndEvent, &List::ExecuteIndirect, &List::AtomicCopyBufferUINT,
        &List::AtomicCopyBufferUINT64, &List::OMSetDepthBounds, &List::SetSamplePositions,
        &List::ResolveSubresourceRegion, &List::SetViewInstanceMask, &List::WriteBufferImmediate,
        &List::SetProtectedResourceSession, &List::BeginRenderPass, &List::EndRenderPass,
        &List::InitializeMetaCommand, &List::ExecuteMetaCommand, &List::BuildRaytracingAccelerationStructure,
        &List::EmitRaytracingAccelerationStructurePostbuildInfo, &List::CopyRaytracingAccelerationStructure,
        &List::SetPipelineState1, &List::DispatchRays, &List::RSSetShadingRate, &List::RSSetShadingRateImage,
        &List::DispatchMesh, &List::Barrier, &List::OMSetFrontAndBackStencilRef, &List::RSSetDepthBias,
        &List::IASetIndexBufferStripCutValue, &List::SetProgram, &List::DispatchGraph>();
}

// How many entries this runtime's list has: each interface that answers for the object itself adds its own.
inline size_t EntryCount(ID3D12GraphicsCommandList* list)
{
    size_t count = 60;
    const auto has = [&]<class T>(size_t end, T*)
    {
        T* face = nullptr;
        if (FAILED(list->QueryInterface(IID_PPV_ARGS(&face))))
            return false;
        const bool same = static_cast<void*>(face) == static_cast<void*>(list);
        face->Release();
        if (same)
            count = end;
        return same;
    };
    (void) (has(66, (ID3D12GraphicsCommandList1*) nullptr) && has(67, (ID3D12GraphicsCommandList2*) nullptr) &&
            has(68, (ID3D12GraphicsCommandList3*) nullptr) && has(77, (ID3D12GraphicsCommandList4*) nullptr) &&
            has(79, (ID3D12GraphicsCommandList5*) nullptr) && has(80, (ID3D12GraphicsCommandList6*) nullptr) &&
            has(81, (ID3D12GraphicsCommandList7*) nullptr) && has(82, (ID3D12GraphicsCommandList8*) nullptr) &&
            has(84, (ID3D12GraphicsCommandList9*) nullptr) && has(86, (ID3D12GraphicsCommandList10*) nullptr));
    return count;
}

inline bool Replace(void** table, size_t slot, void* with)
{
    DWORD old = 0;
    if (!VirtualProtect(table + slot, sizeof(void*), PAGE_READWRITE, &old))
        return false;
    InterlockedExchangePointer(table + slot, with);
    VirtualProtect(table + slot, sizeof(void*), old, &old);
    return true;
}

// D3D12's own lists only: under a wrapper this does not know, the queue would get a list whose recording it never sees.
inline bool IsRuntimeTable(void* table)
{
    wchar_t path[MAX_PATH] {};
    const HMODULE module = Hooks::ModuleOf(table);
    if (!module || !GetModuleFileNameW(module, path, MAX_PATH))
        return false;
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    return _wcsicmp(name, L"D3D12Core.dll") == 0 || _wcsicmp(name, L"d3d12.dll") == 0 ||
           _wcsicmp(name, L"d3d12SDKLayers.dll") == 0;
}

// list: a native list of the game's, the one it hands the upscaler. nullptr when armed, else why not.
inline const char* Arm(ID3D12GraphicsCommandList* list)
{
    std::lock_guard lock(Hooks::g_mu);
    if (g_armed.load(std::memory_order_acquire))
        return nullptr;
    if (Hooks::IsArmed())
        return "the lists are wrapped as they are made";
    void** table = *reinterpret_cast<void***>(list);
    ID3D12Device* device = nullptr;
    if (!IsRuntimeTable(table) || FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
        return "the list is not one of D3D12's own";
    void** deviceTable = *reinterpret_cast<void***>(device);
    device->Release();
    const auto entries = Entries();
    const size_t count = EntryCount(list);
    std::copy_n(table, count, g_native.begin());
    g_createCommandList = reinterpret_cast<Hooks::PFN_CreateCommandList>(deviceTable[12]);
    bool ok = Replace(table, 0, reinterpret_cast<void*>(&QueryInterface));
    for (size_t slot = 9; ok && slot < count; ++slot)
        ok = Replace(table, slot, slot == 10 ? reinterpret_cast<void*>(&Reset) : entries[slot - 9]);
    if (!ok)
    {
        // Nothing is adopted yet, so the entries replaced so far only pass the calls on
        for (size_t slot = 0; slot < count; ++slot)
            if (table[slot] != g_native[slot])
                Replace(table, slot, g_native[slot]);
        return "the list's method table is write-protected";
    }
    // Without it, only a list made and executed without a Reset stays native
    if (IsRuntimeTable(deviceTable))
        Replace(deviceTable, 12, reinterpret_cast<void*>(&CreateCommandList));
    g_armed.store(true, std::memory_order_release);
    Hooks::g_armed.store(true, std::memory_order_release);
    Hooks::g_proxyWrap.store(true, std::memory_order_release);
    Hooks::g_expandEnabled.store(true, std::memory_order_release);
    return nullptr;
}
} // namespace DlssNr::Submission::Live
