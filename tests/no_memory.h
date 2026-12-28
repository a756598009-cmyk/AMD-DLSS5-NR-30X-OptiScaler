// Allocations refused as when the memory ran out, none made: vkAllocateMemory answers VK_ERROR_OUT_OF_DEVICE_MEMORY and,
// with a D3D12 device, CreateCommittedResource E_OUTOFMEMORY for the default heap. After <windows.h>.
#pragma once
#include <cstring>

namespace NoMemory
{
inline int left = 0;    // allocations still to refuse
inline int refused = 0; // refused so far

inline void Write(void* to, const void* from, size_t size)
{
    DWORD old = 0;
    VirtualProtect(to, size, PAGE_EXECUTE_READWRITE, &old);
    memcpy(to, from, size);
    VirtualProtect(to, size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), to, size);
}

using PFN_Allocate = int (*)(void*, const void*, const void*, void*);
inline void* vk = nullptr;
inline unsigned char vkCode[12], vkJump[12] = { 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0 }; // mov rax, f; jmp rax

inline int Allocate(void* device, const void* info, const void* callbacks, void* memory)
{
    if (left > 0)
        return --left, ++refused, -2;
    Write(vk, vkCode, sizeof vkCode);
    return ((PFN_Allocate) vk)(device, info, callbacks, memory);
}

#ifdef __d3d12_h__
using PFN_Committed = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                                  D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
inline PFN_Committed committed = nullptr;

inline HRESULT STDMETHODCALLTYPE Committed(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS f, const D3D12_RESOURCE_DESC* rd,
                                           D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* c, REFIID id, void** out)
{
    if (left > 0 && hp && hp->Type == D3D12_HEAP_TYPE_DEFAULT)
        return --left, ++refused, E_OUTOFMEMORY;
    return committed(d, hp, f, rd, s, c, id, out);
}

inline void Device(ID3D12Device* d)
{
    void** slot = *(void***) d + 27;
    void* mine = (void*) &Committed;
    committed = (PFN_Committed) *slot;
    Write(slot, &mine, sizeof mine);
}
#endif

// The next count allocations refused (0: none any more)
inline void Refuse(int count)
{
    const HMODULE m = LoadLibraryW(L"vulkan-1.dll");
    if (vk == nullptr && m != nullptr && (vk = (void*) GetProcAddress(m, "vkAllocateMemory")) != nullptr)
    {
        void* mine = (void*) &Allocate;
        memcpy(vkCode, vk, sizeof vkCode);
        memcpy(vkJump + 2, &mine, sizeof mine);
    }
    left = count;
    if (vk != nullptr)
        Write(vk, count > 0 ? vkJump : vkCode, sizeof vkCode);
}
} // namespace NoMemory
