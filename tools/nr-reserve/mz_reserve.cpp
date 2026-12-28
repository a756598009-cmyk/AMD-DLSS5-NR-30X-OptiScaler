// mz_reserve <MochizukiNrRuntime.dll> <dlssnr-amd dir> <match|refuse|mismatch>
// LMXXF_NR_FRAME_FLAG_RESERVE against the runtime, as OptiScaler's [DlssNr] ReserveAtStart sends it, without a game.
//   match:    reserve 1920x1080 RGBA16F, wait for the build, then 10 frames of that size, a pause (NR off), 10 more.
//             Every frame must run at its first PrepareFrame and the process must not grow by another network.
//   refuse:   run with MZ_TEST_VRAM_BUDGET_MB small: the reservation is refused, and the first frame is checked
//             again at once (not held by the reservation's refusal), refused as before.
//   mismatch: reserve 1920x1080 RGBA16F, then frames at 1280x720 R11G11B10: the network is rebuilt for them (with
//             MZ_TEST_VRAM_BUDGET_MB tight, only after the reserved one is freed).
// Prints PASS or FAIL lines; exit code 0 when all pass.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "LmxxfNrApi.h"
#include "MochizukiNrControls.h"

static int g_failed = 0;
static void Expect(bool ok, const char* what)
{
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    g_failed += !ok;
}
static void Check(HRESULT hr, const char* what)
{
    if (FAILED(hr))
    {
        std::printf("FAIL: %s hr=%08lx\n", what, (unsigned long) hr);
        std::exit(1);
    }
}
static std::wstring W(const char* s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring r(n ? n - 1 : 0, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, r.data(), n);
    return r;
}

struct Harness
{
    LmxxfNrApi api {};
    PFN_MochizukiNrGetInfo getInfo = nullptr;
    IDXGIAdapter3* adapter = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 fenceValue = 0;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    void* ctx = nullptr;
    uint64_t frameId = 0;
    char err[1024] {};

    UINT64 UsageMb()
    {
        DXGI_QUERY_VIDEO_MEMORY_INFO i {};
        adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &i);
        return i.CurrentUsage >> 20;
    }
    void Wait()
    {
        Check(queue->Signal(fence, ++fenceValue), "signal");
        Check(fence->SetEventOnCompletion(fenceValue, event), "event");
        WaitForSingleObject(event, 60000);
    }
    ID3D12Resource* Texture(UINT w, UINT h, DXGI_FORMAT f)
    {
        D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.Format = f;
        rd.SampleDesc.Count = 1;
        ID3D12Resource* r = nullptr;
        Check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&r)),
              "texture");
        return r;
    }
    LmxxfNrFrameInfo Info(ID3D12Resource* colour, ID3D12Resource* motion, UINT w, UINT h)
    {
        LmxxfNrFrameInfo fi {};
        fi.struct_size = sizeof(fi);
        fi.color_width = w;
        fi.color_height = h;
        fi.color = colour;
        fi.color_state = D3D12_RESOURCE_STATE_COMMON;
        fi.flags = LMXXF_NR_FRAME_FLAG_STRENGTH | LMXXF_NR_FRAME_FLAG_TEMPORAL;
        fi.transfer_strength = fi.color_strength = fi.model_scale = 1.f;
        fi.passes = 1;
        fi.motion = motion;
        fi.motion_state = D3D12_RESOURCE_STATE_COMMON;
        fi.motion_scale_x = fi.motion_scale_y = 1.f;
        return fi;
    }
    // What OptiScaler's LmxxfBackend::Reserve sends: fresh stand-ins of the size and format, released after.
    int32_t Reserve(UINT w, UINT h, DXGI_FORMAT f)
    {
        ID3D12Resource* colour = Texture(w, h, f);
        ID3D12Resource* motion = Texture(w, h, DXGI_FORMAT_R16G16_FLOAT);
        LmxxfNrFrameInfo fi = Info(colour, motion, w, h);
        fi.flags |= LMXXF_NR_FRAME_FLAG_RESERVE;
        LmxxfNrJob job {};
        job.struct_size = uint32_t(offsetof(LmxxfNrJob, first_pass_output));
        const int32_t rc = api.PrepareFrame(ctx, &fi, &job);
        err[0] = 0;
        if (rc != LMXXF_NR_OK)
            api.GetLastError(err, sizeof err);
        std::printf("reserve %ux%u DXGI %u: rc %d %s (job %p)\n", w, h, unsigned(f), rc, err, job.handle);
        colour->Release();
        motion->Release();
        return rc;
    }
    MochizukiNrInfo Info()
    {
        MochizukiNrInfo mi {};
        mi.struct_size = sizeof mi;
        getInfo(ctx, &mi);
        return mi;
    }
    // Until the build the reservation started has finished: its last line in mochizuki_nr.log (beside the runtime) is
    // the frame's buffers made beside the network, or a failure; at most `seconds`.
    std::wstring log;
    std::string Log()
    {
        std::string text;
        if (FILE* f = _wfopen(log.c_str(), L"rb"))
        {
            char buf[65536];
            for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;)
                text.append(buf, n);
            std::fclose(f);
        }
        return text;
    }
    bool WaitBuilt(int seconds)
    {
        for (int i = 0; i < seconds * 10; ++i)
        {
            if (FILE* f = _wfopen(log.c_str(), L"rb"))
            {
                std::string text;
                char buf[65536];
                for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;)
                    text.append(buf, n);
                std::fclose(f);
                if (text.find("VRAM for the frame's buffers") != std::string::npos ||
                    text.find("build failed") != std::string::npos)
                {
                    Sleep(1000); // the builder's last steps after the line
                    return true;
                }
            }
            Sleep(100);
        }
        return false;
    }
    // One whole frame; `tries` gets how many PrepareFrame calls it took (0 when it never ran within `maxTries`).
    int32_t Frame(ID3D12Resource* colour, ID3D12Resource* motion, UINT w, UINT h, int maxTries, int& tries)
    {
        LmxxfNrFrameInfo fi = Info(colour, motion, w, h);
        LmxxfNrJob job {};
        job.struct_size = sizeof(job);
        int32_t rc = 0;
        tries = 0;
        Check(alloc->Reset(), "alloc reset");
        Check(list->Reset(alloc, nullptr), "list reset");
        fi.command_list = list;
        for (;;)
        {
            fi.frame_id = ++frameId;
            rc = api.PrepareFrame(ctx, &fi, &job);
            ++tries;
            if (rc == LMXXF_NR_OK)
                break;
            api.GetLastError(err, sizeof err);
            if (tries >= maxTries)
            {
                list->Close();
                return rc;
            }
            Sleep(100);
        }
        Check(api.RecordInputs(ctx, job.handle, list) == LMXXF_NR_OK ? S_OK : E_FAIL, "RecordInputs");
        Check(list->Close(), "close in");
        ID3D12CommandList* l[] = { list };
        queue->ExecuteCommandLists(1, l);
        Check(api.EnqueueHip(ctx, job.handle, queue) == LMXXF_NR_OK ? S_OK : E_FAIL, "EnqueueHip");
        Wait();
        Check(alloc->Reset(), "alloc reset 2");
        Check(list->Reset(alloc, nullptr), "list reset 2");
        Check(api.RecordOutputs(ctx, job.handle, list) == LMXXF_NR_OK ? S_OK : E_FAIL, "RecordOutputs");
        Check(list->Close(), "close out");
        queue->ExecuteCommandLists(1, l);
        Wait();
        Check(api.Retire(ctx, job.handle) == LMXXF_NR_OK ? S_OK : E_FAIL, "Retire");
        return rc;
    }
};

int main(int argc, char** argv)
{
    if (argc < 4)
    {
        std::printf("usage: mz_reserve <MochizukiNrRuntime.dll> <dlssnr-amd dir> <match|refuse|mismatch>\n");
        return 2;
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string scenario = argv[3];
    Harness H;
    HMODULE dll = LoadLibraryW(W(argv[1]).c_str());
    if (!dll)
    {
        std::printf("FAIL: load runtime: error %lu\n", GetLastError());
        return 1;
    }
    auto getApi = reinterpret_cast<int32_t (*)(uint32_t, LmxxfNrApi*)>(GetProcAddress(dll, "LmxxfNrGetApi"));
    auto features = reinterpret_cast<PFN_MochizukiNrGetFeatures>(GetProcAddress(dll, "MochizukiNrGetFeatures"));
    H.getInfo = reinterpret_cast<PFN_MochizukiNrGetInfo>(GetProcAddress(dll, "MochizukiNrGetInfo"));
    H.api.struct_size = sizeof(H.api);
    if (!getApi || getApi(LMXXF_NR_ABI_VERSION, &H.api) != LMXXF_NR_OK || !features || !H.getInfo)
    {
        std::printf("FAIL: api\n");
        return 1;
    }
    Expect((features() & MOCHIZUKI_NR_FEATURE_RESERVE) != 0, "the runtime offers MOCHIZUKI_NR_FEATURE_RESERVE");

    IDXGIFactory4* factory = nullptr;
    Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "factory");
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i)
    {
        DXGI_ADAPTER_DESC1 d {};
        a->GetDesc1(&d);
        if (d.VendorId == 0x1002 && d.DedicatedVideoMemory > (1ull << 30) &&
            SUCCEEDED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&H.device))))
            break;
        a->Release();
        a = nullptr;
    }
    if (!H.device)
    {
        std::printf("FAIL: no AMD D3D12 device\n");
        return 1;
    }
    Check(a->QueryInterface(IID_PPV_ARGS(&H.adapter)), "adapter3");
    D3D12_COMMAND_QUEUE_DESC qd {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    Check(H.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&H.queue)), "queue");
    Check(H.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&H.fence)), "fence");
    Check(H.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&H.alloc)), "alloc");
    Check(H.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, H.alloc, nullptr, IID_PPV_ARGS(&H.list)), "list");
    Check(H.list->Close(), "close");

    const std::wstring modules = W(argv[2]);
    LmxxfNrCreateInfo ci {};
    ci.struct_size = sizeof(ci);
    ci.device = H.device;
    ci.queue = H.queue;
    ci.assets_directory = modules.c_str();
    if (H.api.Create(&ci, &H.ctx) != LMXXF_NR_OK || H.api.PrepareSession(H.ctx) != LMXXF_NR_OK)
    {
        H.api.GetLastError(H.err, sizeof H.err);
        std::printf("FAIL: create/prepare: %s\n", H.err);
        return 1;
    }
    {
        wchar_t path[MAX_PATH] {};
        GetModuleFileNameW(dll, path, MAX_PATH);
        H.log = std::wstring(path).substr(0, std::wstring(path).find_last_of(L'\\')) + L"\\mochizuki_nr.log";
        DeleteFileW(H.log.c_str());
    }
    const UINT64 base = H.UsageMb();
    std::printf("process VRAM before the reservation: %llu MB\n", (unsigned long long) base);
    const auto t0 = std::chrono::steady_clock::now();
    const int32_t reserved = H.Reserve(1920, 1080, DXGI_FORMAT_R16G16B16A16_FLOAT);
    int tries = 0;

    if (scenario == "refuse")
    {
        Expect(reserved == LMXXF_NR_UNAVAILABLE && std::strstr(H.err, "insufficient VRAM"),
               "the reservation is refused by the VRAM check");
        Expect(!H.Info().building, "nothing is built");
        ID3D12Resource* colour = H.Texture(1920, 1080, DXGI_FORMAT_R16G16B16A16_FLOAT);
        ID3D12Resource* motion = H.Texture(1920, 1080, DXGI_FORMAT_R16G16_FLOAT);
        const int32_t rc = H.Frame(colour, motion, 1920, 1080, 1, tries);
        std::printf("first frame: rc %d %s\n", rc, H.err);
        Expect(rc == LMXXF_NR_UNAVAILABLE && std::strstr(H.err, "insufficient VRAM"),
               "the first frame is refused by the same check, as without the reservation (count the log's lines)");
        colour->Release();
        motion->Release();
    }
    else
    {
        Expect(reserved == LMXXF_NR_OK, "the reservation starts the network's build");
        Expect(H.WaitBuilt(900), "the build finishes");
        const UINT64 reservedMb = H.UsageMb();
        std::printf("built %.1f s after the reservation; process VRAM %llu MB (+%llu)\n",
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
                    (unsigned long long) reservedMb, (unsigned long long) (reservedMb - base));
        Expect(reservedMb > base + 256, "the reservation holds the network's VRAM before any frame");
        const bool same = scenario == "match";
        const UINT w = same ? 1920 : 1280, h = same ? 1080 : 720;
        ID3D12Resource* colour =
            H.Texture(w, h, same ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R11G11B10_FLOAT);
        ID3D12Resource* motion = H.Texture(w, h, DXGI_FORMAT_R16G16_FLOAT);
        UINT64 peak = 0;
        int firstTries = 0, worst = 0;
        for (int f = 0; f < 20; ++f)
        {
            if (f == 10)
            {
                Sleep(2000); // NR switched off for a while, then on again: no frames reach the runtime
                std::printf("pause of 2 s (NR off), then 10 more frames\n");
            }
            const int32_t rc = H.Frame(colour, motion, w, h, same ? 1 : 9000, tries);
            if (rc != LMXXF_NR_OK)
            {
                std::printf("frame %d: rc %d %s\n", f, rc, H.err);
                Expect(false, "every frame runs");
                break;
            }
            if (f == 0)
                firstTries = tries;
            worst = f ? (std::max)(worst, tries) : worst;
            peak = (std::max)(peak, H.UsageMb());
        }
        const MochizukiNrInfo mi = H.Info();
        std::printf("network %ux%u; first frame after %d PrepareFrame calls; process VRAM peak %llu MB (%+lld against "
                    "the reservation)\n",
                    mi.frame_w, mi.frame_h, firstTries, (unsigned long long) peak,
                    (long long) peak - (long long) reservedMb);
        if (same)
        {
            Expect(firstTries == 1, "the first frame runs at once, on the reserved network");
            Expect(worst <= 1, "the frames after the pause run at once too (nothing rebuilt)");
            // The frames' own resources come on top (the test's textures, the history); a network would be hundreds
            // of MB and a line of its own in the log.
            const std::string log = H.Log();
            size_t builds = 0;
            for (size_t at = 0; (at = log.find("[mochizuki] building ", at)) != std::string::npos; ++at)
                ++builds;
            Expect(builds == 1, "one network build in the session: the reservation's");
            Expect(log.find("VRAM for the frame's buffers") == log.rfind("VRAM for the frame's buffers"),
                   "the frame's buffers made beside the reserved network are the ones the frames use");
            Expect(peak <= reservedMb + 160, "the process grows by no second network (frame resources only)");
        }
        else
            Expect(mi.frame_w == 1280 && mi.frame_h == 720, "the network was rebuilt for the frames' size");
        colour->Release();
        motion->Release();
    }
    H.api.Destroy(H.ctx);
    std::printf("process VRAM after Destroy: %llu MB\n", (unsigned long long) H.UsageMb());
    std::printf(g_failed ? "SOME FAILED\n" : "ALL PASSED\n");
    return g_failed ? 1 : 0;
}
