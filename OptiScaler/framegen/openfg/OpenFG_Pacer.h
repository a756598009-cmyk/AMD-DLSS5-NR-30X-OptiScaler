#pragma once

// OpenFG at 4X and up under the game's DLSS-FG: OptiScaler presents and paces the generated frames itself.
//
// Streamline's DLSS-FG (sl.dlss_g) presents 2X and 3X fine on this route, but from 4 presents per real frame its
// present thread waits ~200 ms inside Present every real frame (FASE9, FASE10-PACING). With the pacer the game still
// asks Streamline for N (its menu), Streamline is told 1 (2X: one Evaluate per real frame with all the inputs, the
// path that works) and:
// - Evaluate generates all N frames at once into textures of the pacer (a set per real frame, three sets);
// - the swapchain Streamline presents to is the pacer (installed under Streamline at swapchain creation): it hands
//   out buffers of its own, drops Streamline's generated present, keeps a copy of the real one and returns at once;
// - a thread of the pacer presents the N generated frames and then the real one to OptiScaler's own swapchain wrapper,
//   one present at a time, spaced on the CPU over the real frame interval, no GPU waits ahead of a present.
// - the real swapchain presents on a queue of the pacer (as the FFX swapchain does): the game's queue, where Streamline
//   paces with GPU waits, never holds our presents, and the AMD driver's Anti-Lag wait inside Present (it waits for the
//   GPU to reach work of the last 6 presents, up to 200 ms) sees only our copies there, which never wait on the GPU.
// - Streamline's calls that would reach DXGI while we present (GetFullscreenState, GetDesc, frame statistics) are
//   answered from copies: DXGI holds a swapchain lock for the whole Present, and Streamline's pacer thread blocked on
//   it could not signal the GPU waits the driver's Anti-Lag wait was waiting for (test 13: 200 ms each time).
// The real frame is never held: Streamline's calls return at once, and when frames come faster than they are
// shown the waits are skipped (catch-up) instead of dropping or slowing anything. Below 4X (or with the game's
// DLSS-FG off) every present goes straight through, as before, with one copy from the pacer's buffer.
// Installed only with OpenFGMaxGenerated >= 3 and OpenFGOwnPacing on: by default nothing changes.
// With ReShade loaded by OptiScaler it presents 2X and 3X as well (installed from OpenFGMaxGenerated >= 1): there
// Streamline's own generated presents never reached the screen (Cyberpunk, SL 2.14.1).

#include <d3d12.h>
#include <dxgi1_6.h>

#include <cstdint>

namespace OpenFG
{

// The queue the real swapchain should be created on: a queue of the pacer's (AddRef'd, the caller releases it after
// creation) when the pacer goes on this swapchain, else `gameQueue` itself (AddRef'd too).
IUnknown* PacerPresentQueue(IUnknown* gameQueue);

// Puts the pacer between Streamline and `inner` (OptiScaler's wrapper of the real swapchain, created on
// `presentQueue`). Returns what the caller gets as its swapchain: the pacer, or `inner` unchanged.
IDXGISwapChain1* WrapWithPacer(IDXGISwapChain1* inner, IUnknown* gameQueue, IUnknown* presentQueue);

// A pacer is installed (Evaluate may hand frames to it)
bool PacerInstalled();

// `queue` is the pacer's own present queue, the one the real swapchain was made on
bool PacerPresentsOn(IUnknown* queue);

// The game asked Streamline's DLSS-FG for `frames` generated frames per real one: what goes to Streamline instead
// (1 while the pacer takes over, else `frames`). 0 = FG off.
uint32_t PacerForwardFrames(uint32_t frames);

// Generated frames per real one the pacer is making now (0: not in charge)
uint32_t PacerOwnFrames();

// The game's Dynamic MFG under its DLSS-FG with the pacer installed: Streamline is told 2X (eOn, 1 frame) and never
// runs MFG itself (that held its present thread ~200 ms in the driver's Anti-Lag wait, test 24); the pacer presents
// every count, 2X..6X, with the count picked per real frame (PacerSetFrames). `maxFrames` / `targetFps`: the game's.
#define OPENFG_PACER_DYNAMIC 1
void PacerSetDynamic(bool on, uint32_t maxFrames = 0, float targetFps = 0.0f);
bool PacerDynamic();
uint32_t PacerDynamicMax();
float PacerDynamicTarget();
// The count for the next real frame in Dynamic MFG (no log, it changes often)
void PacerSetFrames(uint32_t frames);
// The real frame interval the pacer measures (median of the last Evaluate intervals, ms; 0: none yet)
double PacerRealInterval();

// Evaluate side. BeginFrame: textures for `count` generated frames of this real frame (backbuffer desc `bb`), in
// D3D12_RESOURCE_STATE_COMMON; false: not now (the frame goes Streamline's way). EndFrame after the
// generation was recorded on the list Streamline runs before its next present (generated = 0: nothing written).
struct PacerFrame
{
    uint32_t set = 0;
    uint32_t count = 0;
    uint32_t token = 0;
    ID3D12Resource* outputs[5] {};
};

bool PacerBeginFrame(ID3D12Device* device, const D3D12_RESOURCE_DESC& bb, uint32_t count, PacerFrame& frame);
void PacerEndFrame(const PacerFrame& frame, uint32_t generated);
// Right after the generation on the same list: marks the set done when the GPU gets there
void PacerMarkGenerated(ID3D12GraphicsCommandList* list, const PacerFrame& frame);
// Before the mark on the same list: the real frame copied out of the game's backbuffer Evaluate got, so the pacer
// never waits for Streamline's own real present (half a frame later, its copy behind the game's next frame on the queue)
#define OPENFG_PACER_CAPTURES_REAL 1
void PacerCaptureReal(ID3D12GraphicsCommandList* list, const PacerFrame& frame, ID3D12Resource* backbuffer,
                      D3D12_RESOURCE_STATES state);
// Right after generated frame k (0-based) on the same list, before PacerMarkGenerated: with every frame of the set
// marked so, the pacer starts presenting when the first one is done on the GPU instead of the last (the real frame,
// N steps later on the grid, comes that much earlier: (N - 1) x the generation of a frame)
#define OPENFG_PACER_GEN_MARKS 1
void PacerMarkOne(ID3D12GraphicsCommandList* list, const PacerFrame& frame, uint32_t k);

// FG Input Upscaler / FSR FG with FG Output OpenFG: the same pacer goes under the FFX swapchain (FSRFG_Dx12) instead
// of Streamline's, fed by the FFX frame generation callback: there all N generated frames and the real one go to the
// pacer at once (PacerBeginFrame .. PacerEndFrame), the FFX swapchain is told 0 generated frames and its present of
// the real frame is dropped. FSRFG_Dx12 holds this scope while the FFX swapchain context is created (it creates the
// real swapchain on that thread, through OptiScaler's factory hook). Installed with [FrameGen] OpenFGMultiplier >= 3, and
// always on the final image (OpenFGFinalImage with PresentWithoutUpscaler).
// anyMultiplier: the Vulkan final image's D3D12 window (no FFX swapchain), the pacer presents 2X too.
struct FfxSwapchainScope
{
    explicit FfxSwapchainScope(bool anyMultiplier = false);
    ~FfxSwapchainScope();
};
bool FfxCreating();

// The installed pacer is fed by the FFX callback (PacerOwnFrames then counts from 1 generated frame: 2X..6X)
bool PacerFed();

// The game's frame from its latency markers (Reflex / Anti-Lag 2, the game's threads): 0 simulation start, 1 render
// submit start. For the pacer's frame timing report and the frame brake.
#define OPENFG_PACER_FRAME_BRAKE 1
void PacerGameMarker(uint32_t type, uint64_t frameId);
// Start of the game's frame, where Anti-Lag 2 would sleep (the game's thread). With [FrameGen] OpenFGFrameBrake 1/2 and
// the pacer in charge, sleeps just long enough that the game's next frame reaches the GPU right before the GPU is done
// with the previous one (it stays queued otherwise: GPU-bound, the game runs a frame ahead). Never a frame rate target:
// the sleep shrinks as soon as the GPU would wait for the game. Returns the ms slept. Fed by the FFX callback with no
// such call from the game for 0.5 s, the pacer sleeps at the end of the game's present instead (after ThrottleToGpu).
// sleep false: the driver's Anti-Lag 2 sleeps there (OpenFGAntiLagAt4X), the pacer only notes the call.
double PacerFrameStart(bool sleep = true);

// The driver's Anti-Lag 2 sleep at 4X+ for the pacer's frame brake report: 0 off (OpenFGAntiLagAt4X false), 1 on,
// 2 turned off by its watch for the session (`why`)
void PacerAntiLagAt4X(int state, const char* why = nullptr);

// True on the pacer's own present thread (LocalPresent leaves the 3X drop-instead-of-wait path to Streamline's presents)
bool PacerPresenting();

// The pacer presented frames of its own within the last 3 s (leaving 4X+: the driver's Anti-Lag stays as it was at
// 4X+ for a moment, its sleep and waits would meet a GPU still full of the 4X+ frames)
bool PacerOwnRecently();

// The game changed the multiplier (any N, FG on / off included) within the last 3 s: Streamline's and our presents
// change rhythm then, and the GPU still holds frames of the old one
bool MultiplierChangedRecently();

} // namespace OpenFG
