// Drives danielblnc's NR on the host's D3D12 compute runtime (abi 3, 0.9.0) the way AmdPreSr does, without a game:
// SHA identification, the host-module load, the D3D12 runtime opened on our device, the weights built from
// nvngx_dlssnr.dll, then frames through the NR stage into our own command list, each one executed and waited on.
// The inputs are a gradient and still guides: this checks the contract and times the network, not the picture.
//
//   amd_nrdx_smoke.exe <neuralhub_host.dll 0.9.0> <nvngx_dlssnr.dll | -> <work folder> [frames] [width height]
//
// Environment: AMD_TEST_QUALITY=0|1|2 (Reference, Fast, Superfast), AMD_TEST_MODEL=0|1|2 (Auto, HT, CC),
// AMD_TEST_PASSES=1..3. The runtime's own log is <work>\dlssnr_amd_host\dlssnr_on_amd.log.
#include "../OptiScaler/dlssnr/amd/RuntimeHostLoad.h"
#include <bcrypt.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace AmdPreSr;

namespace
{
template <class T> T& At(HMODULE h, std::uint32_t rva)
{
    return *reinterpret_cast<T*>(reinterpret_cast<std::uintptr_t>(h) + rva);
}

void Expect(bool ok, const std::string& what)
{
    if (!ok)
        throw std::runtime_error(what);
}

int EnvInt(const wchar_t* name, int fallback)
{
    wchar_t value[16] {};
    return GetEnvironmentVariableW(name, value, 16) ? _wtoi(value) : fallback;
}

const AmdLayout* Identify(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    std::vector<unsigned char> data((std::istreambuf_iterator<char>(in)), {});
    BCRYPT_ALG_HANDLE alg {};
    unsigned char digest[32] {};
    Expect(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0, "BCrypt SHA256");
    const auto hashed = BCryptHash(alg, nullptr, 0, data.data(), static_cast<ULONG>(data.size()), digest, 32);
    BCryptCloseAlgorithmProvider(alg, 0);
    Expect(hashed >= 0, "BCryptHash");
    for (auto layout : kAmdLayouts)
        if (data.size() == layout->size && std::memcmp(digest, layout->sha256.bytes, 32) == 0)
            return layout;
    return nullptr;
}

ComPtr<ID3D12Resource> Texture(ID3D12Device* device, UINT w, UINT h, DXGI_FORMAT format, D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC rd {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = format;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> texture;
    Expect(SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                     IID_PPV_ARGS(&texture))),
           "CreateCommittedResource");
    return texture;
}

// Mirrors AmdPreSr.cpp's ResourceV2, BundleV3 and StageContext.
struct ResourceV2
{
    ID3D12Resource* resource;
    UINT api, format, dxgi, state, width, height;
    UINT64 reserved;
};
static_assert(sizeof(ResourceV2) == 0x28);
} // namespace

int wmain(int argc, wchar_t** argv)
{
    try
    {
        Expect(argc == 4 || argc == 5 || argc == 7,
               "usage: amd_nrdx_smoke <neuralhub_host.dll> <nvngx_dlssnr.dll> <work folder> [frames] [width height]");
        const int frames = argc >= 5 ? _wtoi(argv[4]) : 60;
        const UINT w = argc == 7 ? _wtoi(argv[5]) : 1920, hgt = argc == 7 ? _wtoi(argv[6]) : 1080;
        const std::filesystem::path work = std::filesystem::absolute(argv[3]);
        const auto folder = work / L"dlssnr_amd_host";
        std::filesystem::create_directories(folder);
        const auto module = folder / L"neuralhub_host.dll";
        std::filesystem::copy_file(argv[1], module, std::filesystem::copy_options::overwrite_existing);
        // "-" for no nvngx_dlssnr.dll: the runtime then has only the weights files already in the folder.
        if (std::wstring(argv[2]) != L"-")
            std::filesystem::copy_file(argv[2], folder / L"nvngx_dlssnr.dll", std::filesystem::copy_options::skip_existing);
        const AmdLayout* L = Identify(module);
        Expect(L != nullptr, "runtime SHA/size is not in kAmdLayouts");
        Expect(L->abi >= 3 && L->nrStage, std::string("runtime ") + L->name + " has no D3D12 NR stage (abi 3)");
        std::printf("runtime %s identified by SHA\n", L->name);
        std::ofstream(folder / L"neuralhub.ini", std::ios::binary | std::ios::trunc)
            << "[Upscaling]\r\nProvider=Passthrough\r\n[RayReconstruction]\r\nProvider=Passthrough\r\n"
               "[Enhancement]\r\nProvider=Off\r\n[FrameGeneration]\r\nProvider=Off\r\n"
               "[Compatibility]\r\nGpuSpoof=Off\r\nIgnoreHagsForFrameGeneration=Off\r\n";

        ComPtr<IDXGIFactory6> factory;
        Expect(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))), "CreateDXGIFactory2");
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                             IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND;
             ++i)
        {
            DXGI_ADAPTER_DESC1 desc {};
            adapter->GetDesc1(&desc);
            if (desc.VendorId == 0x1002 && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            {
                std::wprintf(L"adapter %ls\n", desc.Description);
                break;
            }
            adapter.Reset();
        }
        Expect(adapter != nullptr, "no AMD hardware adapter");
        ComPtr<ID3D12Device> device;
        Expect(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))),
               "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
        ComPtr<ID3D12CommandQueue> queue;
        Expect(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))), "CreateCommandQueue");

        // What the runtime's hooks would change, read again after the load: its log still says "hooked", but with
        // DetourAttachEx neutralised every entry point must stay byte for byte as it was.
        auto kernelBase = GetModuleHandleW(L"kernelbase.dll");
        const void* watched[] { GetProcAddress(kernelBase, "LoadLibraryExW"), GetProcAddress(kernelBase, "GetProcAddress"),
                                GetProcAddress(kernelBase, "GetModuleHandleW"),
                                GetProcAddress(kernelBase, "GetModuleHandleA"),
                                (*reinterpret_cast<void* const* const*>(queue.Get()))[10] /* ExecuteCommandLists */ };
        unsigned char before[std::size(watched)][16];
        for (size_t i = 0; i < std::size(watched); ++i)
            std::memcpy(before[i], watched[i], 16);
        HMODULE h = RuntimeHostLoad::LoadHost(module.c_str(), L);
        int changed = 0;
        for (size_t i = 0; i < std::size(watched); ++i)
            changed += std::memcmp(before[i], watched[i], 16) != 0;
        std::printf("host mode: loaded as neuralhub_host.dll, process init run; %d of %zu watched entry points changed\n",
                    changed, std::size(watched));
        Expect(changed == 0, "the runtime hooked an entry point");
        At<ID3D12Device*>(h, L->device) = device.Get();
        device->AddRef();
        At<ID3D12CommandQueue*>(h, L->queue) = queue.Get();
        queue->AddRef();
        struct HostString
        {
            char buffer[16] {};
            std::size_t size = 0;
            std::size_t capacity = 15;
        } reason;
        auto start = std::chrono::steady_clock::now();
        const bool open = reinterpret_cast<bool (*)(ID3D12Device*, HostString*)>(reinterpret_cast<std::uintptr_t>(h) +
                                                                                  L->computeOpen)(device.Get(), &reason);
        const char* text = reason.capacity >= sizeof(reason.buffer) ? *reinterpret_cast<const char* const*>(reason.buffer)
                                                                    : reason.buffer;
        Expect(open, "D3D12 compute runtime did not open: " + std::string(text, reason.size));
        At<int>(h, L->computeState) = 1;
        std::printf("D3D12 compute runtime open in %lld ms\n",
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                               std::chrono::steady_clock::now() - start)
                                               .count()));

        const int quality = std::clamp(EnvInt(L"AMD_TEST_QUALITY", 1), 0, 2);
        const int passes = std::clamp(EnvInt(L"AMD_TEST_PASSES", 1), 1, 3);
        At<int>(h, L->model) = std::clamp(EnvInt(L"AMD_TEST_MODEL", 0), 0, 2);
        At<uint8_t>(h, L->enabled) = 1;
        At<uint8_t>(h, L->depthPresent) = 1;
        At<uint8_t>(h, L->temporal) = 1;
        At<int>(h, L->tonemap) = -1;
        At<int>(h, L->style) = 0;
        At<int>(h, L->toneCurve) = 0;
        At<float>(h, L->toneLift) = 0.f;
        At<uint8_t>(h, L->useGameExposure) = 1;
        At<int>(h, L->quality) = quality;
        At<float>(h, L->tone) = 0;
        At<float>(h, L->structure) = 1;
        At<float>(h, L->skin) = 1;
        At<float>(h, L->scale) = 4.f / 128.f;
        At<UINT>(h, L->toneChannels) = 0;
        At<UINT>(h, L->charMask) = 1;
        At<int>(h, L->passCount) = passes;
        for (UINT k = 0; k < 3; ++k)
        {
            At<int>(h, L->passStyle + 4 * k) = 0;
            At<float>(h, L->passStructure + 4 * k) = 1;
            At<float>(h, L->passSkin + 4 * k) = 1;
            At<float>(h, L->passTone + 4 * k) = 0;
        }
        At<UINT>(h, L->depthInverted) = 0;
        At<uint8_t>(h, L->explicitDepth) = 1;
        start = std::chrono::steady_clock::now();
        At<uint8_t>(h, L->weightsOnce) = 1;
        reinterpret_cast<void (*)(bool)>(reinterpret_cast<std::uintptr_t>(h) + L->modelResolve)(true);
        reinterpret_cast<void (*)()>(reinterpret_cast<std::uintptr_t>(h) + L->prepareWeights)();
        std::printf("weights prepared in %lld ms (model setting %d, quality %d, passes %d)\n",
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                               std::chrono::steady_clock::now() - start)
                                               .count()),
                    At<int>(h, L->model), quality, passes);
        for (const auto& name : { L"dlssnr_on_amd_weights.bin", L"dlssnr_on_amd_weights_cc.bin" })
            if (std::filesystem::exists(folder / name))
                std::wprintf(L"  %ls: %llu bytes\n", name,
                             static_cast<unsigned long long>(std::filesystem::file_size(folder / name)));

        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        auto colour = Texture(device.Get(), w, hgt, DXGI_FORMAT_R16G16B16A16_FLOAT, read);
        auto motion = Texture(device.Get(), w, hgt, DXGI_FORMAT_R16G16_FLOAT, read);
        auto depth = Texture(device.Get(), w, hgt, DXGI_FORMAT_R32_FLOAT, read);
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        Expect(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))),
               "CreateCommandAllocator");
        Expect(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                                   IID_PPV_ARGS(&list))),
               "CreateCommandList");
        list->Close();
        ComPtr<ID3D12Fence> fence;
        Expect(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "CreateFence");
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        UINT64 fenceValue = 0;
        // GPU timestamps around what the stage records: the network's own GPU time.
        D3D12_QUERY_HEAP_DESC qh { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0 };
        ComPtr<ID3D12QueryHeap> queries;
        Expect(SUCCEEDED(device->CreateQueryHeap(&qh, IID_PPV_ARGS(&queries))), "CreateQueryHeap");
        D3D12_HEAP_PROPERTIES rh { D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC bd { D3D12_RESOURCE_DIMENSION_BUFFER, 0, 16, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
        ComPtr<ID3D12Resource> stamps;
        Expect(SUCCEEDED(device->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                         nullptr, IID_PPV_ARGS(&stamps))),
               "timestamp buffer");
        UINT64 frequency = 1;
        queue->GetTimestampFrequency(&frequency);
        double gpuTotal = 0;
        const auto base = reinterpret_cast<std::uintptr_t>(h);
        const auto format = reinterpret_cast<UINT(__fastcall*)(DXGI_FORMAT)>(base + L->formatEnum);
        auto describe = [&](ID3D12Resource* r) -> ResourceV2
        {
            const auto d = r->GetDesc();
            return { r, 1, format(d.Format), UINT(d.Format), UINT(read), UINT(d.Width), d.Height, 0 };
        };
        int substituted = 0, measured = 0;
        double totalMs = 0;
        ID3D12Resource* result = nullptr;
        for (int frame = 0; frame < frames; ++frame)
        {
            Expect(SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr)), "list reset");
            alignas(16) unsigned char bundle[0x648] {};
            alignas(16) unsigned char ctx[0x70] {};
            auto put = [](unsigned char* p, std::size_t off, auto value) { std::memcpy(p + off, &value, sizeof(value)); };
            put(bundle, 0x00, UINT64(0x100000648));
            put(bundle, 0x08, UINT64(frame + 1));
            put(bundle, 0x10, UINT64(1 | 4 | 8 | 0x10));
            put(bundle, 0x20, UINT64(0x100000058));
            put(bundle, 0x28, UINT(2));
            put(bundle, 0x2c, UINT(1));
            put(bundle, 0x70, UINT(1));
            put(bundle, 0x78, list.Get());
            put(bundle, 0x80, UINT64(0x300000001));
            put(bundle, 0x98, describe(colour.Get()));
            put(bundle, 0xc0, describe(depth.Get()));
            put(bundle, 0xe8, describe(motion.Get()));
            put(bundle, 0x1b0, 1.f);
            put(bundle, 0x1b4, 1.f);
            put(bundle, 0x1c0, w);
            put(bundle, 0x1c4, hgt);
            put(bundle, 0x1c8, w);
            put(bundle, 0x1cc, hgt);
            put(bundle, 0x1d0, 1.f);
            put(bundle, 0x1d4, UINT(frame == 0));
            put(ctx, 0x00, UINT64(0x100000070));
            put(ctx, 0x08, UINT(1));
            put(ctx, 0x0c, UINT(1));
            put(ctx, 0x18, static_cast<void*>(bundle));
            put(ctx, 0x20, UINT64(~0ull));
            put(ctx, 0x28, UINT64(~0ull));
            const auto call = std::chrono::steady_clock::now();
            list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
            reinterpret_cast<int (*)(int, void*)>(base + L->nrStage)(1, ctx);
            list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
            list->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, stamps.Get(), 0);
            const double callMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - call).count();
            UINT done = 0;
            std::memcpy(&done, ctx + 0x58, 4);
            ResourceV2 out {};
            std::memcpy(&out, ctx + 0x30, sizeof(out));
            Expect(SUCCEEDED(list->Close()), "list close");
            ID3D12CommandList* lists[] { list.Get() };
            const auto submitted = std::chrono::steady_clock::now();
            queue->ExecuteCommandLists(1, lists);
            queue->Signal(fence.Get(), ++fenceValue);
            fence->SetEventOnCompletion(fenceValue, event);
            Expect(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0, "GPU did not finish within 10 s");
            Expect(SUCCEEDED(device->GetDeviceRemovedReason()), "device removed");
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - submitted).count();
            UINT64* t = nullptr;
            D3D12_RANGE range { 0, 16 };
            Expect(SUCCEEDED(stamps->Map(0, &range, reinterpret_cast<void**>(&t))), "timestamp map");
            const double gpuMs = double(t[1] - t[0]) * 1000.0 / double(frequency);
            stamps->Unmap(0, nullptr);
            if (done)
            {
                ++substituted;
                Expect(out.resource && out.width == w && out.height == hgt, "substitute colour has another size");
                Expect(!result || result == out.resource, "substitute colour changed between frames");
                result = out.resource;
                if (frame >= frames / 2)
                {
                    totalMs += ms;
                    gpuTotal += gpuMs;
                    ++measured;
                }
            }
            if (frame < 4 || !done || frame % 20 == 0)
                std::printf("  frame %d: substituted=%u state=0x%x fmt=%u record %.2f ms, NR GPU %.2f ms, submit to "
                            "fence %.2f ms\n",
                            frame, done, out.state, out.dxgi, callMs, gpuMs, ms);
            Expect(At<uint8_t>(h, L->nativeFailure) == 0, "runtime reports a native failure");
        }
        CloseHandle(event);
        std::printf("%d/%d frames substituted; NR GPU %.2f ms per frame (timestamps), %.2f ms submit to fence "
                    "(last %d)\n",
                    substituted, frames, measured ? gpuTotal / measured : 0.0, measured ? totalMs / measured : 0.0,
                    measured);
        Expect(substituted >= frames - 10, "NR did not run on most frames");
        std::printf("PASS: runtime %s runs its NR on D3D12 in our list\n", L->name);
        std::fflush(stdout);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
