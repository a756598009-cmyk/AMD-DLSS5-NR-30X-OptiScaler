// A stand-in for MochizukiNrRuntime.dll for tests\nr_reset_smoke.cpp: no network, only the runtime's rules about the
// history (MochizukiNrRuntime.cpp, PrepareFrame): a frame runs without it on a reset asked for or pending, on a frame id
// that does not follow the last one's and 250 ms after it. The test reads what each frame ran on through NrStubFrame.
// The game's frame number comes in as motion_scale_x = 1 + n / 1024.
#define LMXXF_NR_RUNTIME_EXPORTS
#include <windows.h>
#include <d3d12.h>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "../OptiScaler/dlssnr/backend/lmxxf_runtime/LmxxfNrApi.h"

namespace
{
constexpr int kFrames = 1 << 14;
struct Frame
{
    int state = 0; // 0 not run, 1 without history, 2 with it
    int history = -1;
};
Frame frames[kFrames];
std::atomic<int> framesRun { 0 }, framesAfterUpscale { 0 };
std::atomic<int> refuseFrom { 0 }, refuseTo { 0 };

struct Job
{
    int game = 0;
    bool reset = false, ran = false, afterUpscale = false;
};
struct Session
{
    ID3D12Device* device = nullptr;
    ID3D12Resource* output = nullptr;
    UINT64 width = 0;
    UINT height = 0;
    std::atomic<bool> resetPending { true };
    uint64_t lastId = 0;
    ULONGLONG lastTick = 0;
    int historyOf = -1;
    Job job;
    uintptr_t generation = 0;
};

int32_t Query(LmxxfNrCapabilities* c)
{
    c->abi_version = LMXXF_NR_ABI_VERSION;
    c->hip_ready = c->gfx1201_target = c->history_supported = 1;
    return LMXXF_NR_OK;
}
int32_t Create(const LmxxfNrCreateInfo* info, void** context)
{
    auto* s = new Session;
    s->device = static_cast<ID3D12Device*>(info->device);
    *context = s;
    return LMXXF_NR_OK;
}
int32_t Destroy(void* c)
{
    delete static_cast<Session*>(c);
    return LMXXF_NR_OK;
}
int32_t Ok(void*) { return LMXXF_NR_OK; }
int32_t PrepareFrame(void* c, const LmxxfNrFrameInfo* info, LmxxfNrJob* job)
{
    auto* s = static_cast<Session*>(c);
    if (info->flags & LMXXF_NR_FRAME_FLAG_RESERVE)
        return LMXXF_NR_OK;
    const int game = int((info->motion_scale_x - 1.f) * 1024.f + .5f);
    if (game >= refuseFrom && game < refuseTo)
        return LMXXF_NR_UNAVAILABLE;
    if (!s->output || s->width != info->color_width || s->height != info->color_height)
    {
        if (s->output)
            s->output->Release();
        D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, info->color_width, info->color_height, 1, 1,
                                 DXGI_FORMAT_R16G16B16A16_FLOAT, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_NONE };
        if (FAILED(s->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                      IID_PPV_ARGS(&s->output))))
            return LMXXF_NR_FAILED;
        s->width = info->color_width;
        s->height = info->color_height;
        s->resetPending = true;
    }
    const ULONGLONG now = GetTickCount64();
    const bool continuous = info->frame_id == s->lastId + 1 && now - s->lastTick < 250;
    s->lastId = info->frame_id;
    s->lastTick = now;
    if (!info->motion)
        s->resetPending = true;
    s->job = { game, s->resetPending.exchange(false) || info->reset || !continuous, false,
               (info->flags & LMXXF_NR_FRAME_FLAG_AFTER_UPSCALE) != 0 };
    job->handle = reinterpret_cast<void*>(++s->generation);
    job->private_output = s->output;
    return LMXXF_NR_OK;
}
int32_t Record(void*, void*, void*) { return LMXXF_NR_OK; }
int32_t Enqueue(void* c, void* job, void*)
{
    auto* s = static_cast<Session*>(c);
    if (reinterpret_cast<uintptr_t>(job) != s->generation || s->job.ran)
        return LMXXF_NR_OK;
    s->job.ran = true;
    ++framesRun;
    framesAfterUpscale += s->job.afterUpscale;
    if (s->job.game >= 0 && s->job.game < kFrames)
        frames[s->job.game] = { s->job.reset ? 1 : 2, s->job.reset ? -1 : s->historyOf };
    s->historyOf = s->job.game;
    return LMXXF_NR_OK;
}
int32_t Cancel(void* c, void* job)
{
    auto* s = static_cast<Session*>(c);
    if (reinterpret_cast<uintptr_t>(job) == s->generation)
        s->resetPending = true;
    return LMXXF_NR_OK;
}
int32_t Poll(void*, void*, uint32_t* state)
{
    *state = LMXXF_NR_JOB_RETIRED;
    return LMXXF_NR_OK;
}
int32_t Retire(void*, void*) { return LMXXF_NR_OK; }
int32_t ResetHistory(void* c)
{
    static_cast<Session*>(c)->resetPending = true;
    return LMXXF_NR_OK;
}
int32_t Status(void*, char* text, uint32_t n)
{
    std::snprintf(text, n, "stub");
    return LMXXF_NR_OK;
}
int32_t LastError(char* text, uint32_t n)
{
    std::snprintf(text, n, "refused by the test");
    return LMXXF_NR_OK;
}
} // namespace

extern "C" int32_t LmxxfNrGetApi(uint32_t, LmxxfNrApi* out)
{
    *out = { sizeof(LmxxfNrApi), LMXXF_NR_ABI_VERSION, Query, Create, Destroy, Ok, PrepareFrame, Record, Enqueue,
             Record, Record, Cancel, Poll, Retire, ResetHistory, Ok, Status, LastError };
    return LMXXF_NR_OK;
}
// 0 the network did not run on the game's frame, 1 it ran without a history, 2 with the one of frame *history.
extern "C" __declspec(dllexport) int NrStubFrame(int game, int* history)
{
    *history = frames[game].history;
    return frames[game].state;
}
// How many frames the network ran on, whatever their numbers (foveated NR gives the vectors a scale of its own).
extern "C" __declspec(dllexport) int NrStubFrames() { return framesRun; }
// How many of them came marked as the upscaler's output (RenoDX's Detail stability on Auto runs on those only).
extern "C" __declspec(dllexport) int NrStubFramesAfterUpscale() { return framesAfterUpscale; }
// The frames [from, to) are refused (LMXXF_NR_UNAVAILABLE), as while the network is being built.
extern "C" __declspec(dllexport) void NrStubRefuse(int from, int to)
{
    refuseFrom = from;
    refuseTo = to;
}
