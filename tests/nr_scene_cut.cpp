// [DlssNr] MochizukiSceneCut's detector (OptiScaler\dlssnr\amd\SceneCut.h) over frame sequences from disk.
//   nr_scene_cut <list.txt> <W> <H> [--gpu]
// Each line of the list: <colour, RGBA16F> <motion, RG16F in pixels, previous = this + motion> <1: starts a sequence>
// <label>. Prints the tiles that changed, stayed and did not vote, and the verdict; --gpu runs on the AMD adapter and
// adds the pass's GPU time, otherwise the software adapter does.
#define NOMINMAX
#include <windows.h>
#include <dxgi1_6.h>
#include "../OptiScaler/dlssnr/amd/SceneCut.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
using Microsoft::WRL::ComPtr;
static void Must(HRESULT hr)
{
    if (FAILED(hr))
    {
        std::printf("HRESULT %08lx\n", hr);
        std::exit(1);
    }
}
int main(int argc, char** argv)
{
    if (argc < 4)
        return 2;
    const UINT W = atoi(argv[2]), H = atoi(argv[3]);
    const bool gpu = argc > 4 && !strcmp(argv[4], "--gpu");
    ComPtr<IDXGIFactory6> factory;
    Must(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
    ComPtr<IDXGIAdapter1> adapter;
    if (gpu)
        Must(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)));
    else
        Must(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)));
    ComPtr<ID3D12Device> dev;
    Must(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
    D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
    ComPtr<ID3D12CommandQueue> queue;
    Must(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    Must(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
    Must(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list)));
    ComPtr<ID3D12Fence> fence;
    Must(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    D3D12_QUERY_HEAP_DESC qh { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0 };
    ComPtr<ID3D12QueryHeap> stamps;
    Must(dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&stamps)));
    const auto make = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_DESC rd, D3D12_RESOURCE_STATES state)
    {
        D3D12_HEAP_PROPERTIES hp { type };
        ComPtr<ID3D12Resource> r;
        Must(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r)));
        return r;
    };
    const auto buffer = [&](UINT64 n)
    { return D3D12_RESOURCE_DESC { D3D12_RESOURCE_DIMENSION_BUFFER, 0, n, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR }; };
    const auto srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    struct Input
    {
        DXGI_FORMAT format;
        UINT bpp;
        ComPtr<ID3D12Resource> texture, upload;
        std::string held;
    } in[2] { { DXGI_FORMAT_R16G16B16A16_FLOAT, 8 }, { DXGI_FORMAT_R16G16_FLOAT, 4 } };
    for (auto& i : in)
    {
        i.texture = make(D3D12_HEAP_TYPE_DEFAULT,
                         { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, i.format, { 1, 0 } }, srv);
        i.upload = make(D3D12_HEAP_TYPE_UPLOAD, buffer(UINT64((W * i.bpp + 255) & ~255u) * H),
                        D3D12_RESOURCE_STATE_GENERIC_READ);
    }
    auto times = make(D3D12_HEAP_TYPE_READBACK, buffer(16), D3D12_RESOURCE_STATE_COPY_DEST);
    UINT64 frequency = 1, value = 0;
    queue->GetTimestampFrequency(&frequency);
    AmdPreSr::SceneCut detector(dev.Get());
    std::ifstream lines(argv[1]);
    std::string line;
    std::vector<double> ms;
    while (std::getline(lines, line))
    {
        std::istringstream words(line);
        std::string path[2], label;
        int start = 0;
        words >> path[0] >> path[1] >> start >> label;
        for (int k = 0; k < 2; ++k)
        {
            auto& i = in[k];
            if (i.held == path[k])
                continue;
            i.held = path[k];
            std::vector<char> bytes(size_t(W) * H * i.bpp);
            std::ifstream f(path[k], std::ios::binary);
            f.read(bytes.data(), std::streamsize(bytes.size()));
            if (size_t(f.gcount()) != bytes.size())
            {
                std::printf("%s is short\n", path[k].c_str());
                return 1;
            }
            const UINT pitch = (W * i.bpp + 255) & ~255u;
            char* m = nullptr;
            Must(i.upload->Map(0, nullptr, reinterpret_cast<void**>(&m)));
            for (UINT y = 0; y < H; ++y)
                memcpy(m + size_t(y) * pitch, bytes.data() + size_t(y) * W * i.bpp, size_t(W) * i.bpp);
            i.upload->Unmap(0, nullptr);
            D3D12_RESOURCE_BARRIER b { D3D12_RESOURCE_BARRIER_TYPE_TRANSITION };
            b.Transition = { i.texture.Get(), 0, srv, D3D12_RESOURCE_STATE_COPY_DEST };
            list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION from { i.upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }, to {
                i.texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX
            };
            from.PlacedFootprint = { 0, { i.format, W, H, 1, pitch } };
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            list->ResourceBarrier(1, &b);
        }
        AmdPreSr::Frame f {};
        f.colour = in[0].texture.Get();
        f.motion = in[1].texture.Get();
        f.width = W;
        f.height = H;
        list->EndQuery(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        detector.Record(list.Get(), f, !start);
        list->EndQuery(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        list->ResolveQueryData(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, times.Get(), 0);
        Must(list->Close());
        ID3D12CommandList* l = list.Get();
        queue->ExecuteCommandLists(1, &l);
        Must(queue->Signal(fence.Get(), ++value));
        while (fence->GetCompletedValue() < value)
            Sleep(0);
        Must(alloc->Reset());
        Must(list->Reset(alloc.Get(), nullptr));
        UINT64* t = nullptr;
        Must(times->Map(0, nullptr, reinterpret_cast<void**>(&t)));
        ms.push_back(double(t[1] - t[0]) * 1000 / double(frequency));
        times->Unmap(0, nullptr);
        AmdPreSr::SceneCut::Votes v;
        UINT of = 0;
        if (!detector.Read(v, of))
        {
            std::printf("no counts for %s\n", label.c_str());
            return 1;
        }
        std::printf("%s %u %u %u %d\n", label.c_str(), v.changed, v.same, v.silent, !start && v.Cut());
    }
    std::sort(ms.begin(), ms.end());
    if (gpu && !ms.empty())
        std::printf("# GPU %.4f ms median, %.4f p95 at %ux%u over %zu frames\n", ms[ms.size() / 2],
                    ms[ms.size() * 95 / 100], W, H, ms.size());
    return 0;
}
