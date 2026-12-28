/* SPDX-License-Identifier: GPL-3.0-or-later
 * OpenFG runtime: frame generation (DLSS-FG reimplementation, preset C / FG Lite or preset A) recorded into the host's
 * D3D12 command lists (or Vulkan). RX 9000 (RDNA4), and RX 7000 / RDNA 3.5 (gfx11) with the net-gfx11 kernels.
 * docs/FASE8-RUNTIME.md, docs/FASE9-*.md.
 *
 * Per real frame, two recordings with the same slot (0..OFG_SLOTS-1, e.g. frame id % 4):
 *   1. OfgRecordFrameInputs: depth, motion vectors, HUD-less and UI are copied into the slot (on a list that runs
 *      while the game still owns them, e.g. where an FG prepare pass runs).
 *   2. OfgRecordGenerate: the backbuffer of the same frame, then the real-frame half of the algorithm and `count`
 *      generated frames between the previous real frame and this one, written to outputs[0..count-1].
 * Texture states are given by the host and left as given. Buffers of the runtime are released late (the runtime
 * does not wait for the host's queues): keep a context alive while its lists may still run.
 *
 * Vulkan host (a Vulkan game, FG Input Upscaler / FSR FG; entry points found by name, OFG_ABI_VERSION unchanged):
 *   at the game's vkCreateDevice: OfgPrepareVkDevice(physical, instance API version, &info, &out, &setup) adds the
 *   extension and features the kernels need (structures of the game's chain may be switched on in place until
 *   OfgFinishVkDevice puts them back); create the device with `out`, then OfgFinishVkDevice(setup, device or null),
 *   always. OfgCreateVk instead of OfgCreate: OfgCreateInfo.device is not read and .format is a VkFormat. The same
 *   record calls then take a VkCommandBuffer (recording, outside a render pass, its compute state left changed) as
 *   `command_list`, OfgTexture.resource is an OfgVkImage* and OfgTexture.state its VkImageLayout (left as given;
 *   images copied from need TRANSFER_SRC usage, outputs TRANSFER_DST). No queue of the runtime's own: the weights
 *   upload and the zero fill of new buffers go into the next recording, so the first recorded command buffer must
 *   be submitted. OfgDestroyNow when the host knows those recordings are done (before the game's vkDestroyDevice).
 */
#ifndef OPENFG_API_H
#define OPENFG_API_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(OPENFG_STATIC)   /* the runtime built into another module (OpenFG.asi) */
#define OFG_API
#elif defined(OPENFG_BUILD)
#define OFG_API __declspec(dllexport)
#else
#define OFG_API __declspec(dllimport)
#endif

#define OFG_ABI_VERSION 2u
#define OFG_RUNTIME_VERSION "0.1.5"
#define OFG_SLOTS 4u
#define OFG_MAX_GENERATED 5u   /* up to 6X */

typedef enum OfgResult {
    OFG_OK = 0,
    OFG_ERROR = 1,        /* see OfgGetLastError; the context should be dropped */
    OFG_UNSUPPORTED = 2,  /* size, format or GPU not supported */
    OFG_BAD_ARGS = 3
} OfgResult;

typedef enum OfgPreset {
    OFG_PRESET_C = 0,     /* FG Lite: DL1Net only (default, cheapest) */
    OFG_PRESET_A = 1      /* DL1Net + DL2Net, better quality, ~4x the cost per generated frame */
} OfgPreset;

typedef struct OfgContext OfgContext;

typedef struct OfgTexture {
    void* resource;   /* ID3D12Resource* (2D, one mip) */
    uint32_t state;   /* D3D12_RESOURCE_STATES it is in, left so */
} OfgTexture;

/* Vulkan host: the game's device (made with OfgPrepareVkDevice's additions) */
typedef struct OfgVkDevice {
    uint32_t size;               /* sizeof(OfgVkDevice) */
    void* physical_device;       /* VkPhysicalDevice */
    void* device;                /* VkDevice */
    void* get_device_proc_addr;  /* PFN_vkGetDeviceProcAddr for the device's functions; null: the Vulkan loader's */
    /* optional (in `size`, added 2026-12): a Vulkan layer's chain. The instance-level functions (physical device
       properties, features, extensions, vkGetDeviceProcAddr) come from get_instance_proc_addr(instance, ...) instead of
       the loader's exports, which do not take the physical device a layer sees. Null: the loader's. */
    void* get_instance_proc_addr;   /* PFN_vkGetInstanceProcAddr */
    void* instance;                 /* VkInstance */
    /* optional (in `size`, added 2026-12): 1 = the runtime may open a Vulkan instance and device of its own inside
       OfgCreateVk, on the calling thread, to compile its kernels apart from the driver's profile for the game (the host's
       Vulkan hooks let that thread's creates and destroys through); gone when it returns */
    uint32_t own_instance;
} OfgVkDevice;

/* Vulkan host: OfgTexture.resource (2D, mip 0 of layer 0) */
typedef struct OfgVkImage {
    uint64_t image;              /* VkImage */
    uint32_t format;             /* VkFormat (depth / stencil formats: the depth plane is read) */
    uint32_t width, height;      /* the image's size */
} OfgVkImage;

typedef void (*OfgLogFn)(int level /* 0 info, 1 warn, 2 error */, const char* message);

typedef struct OfgCreateInfo {
    uint32_t size;               /* sizeof(OfgCreateInfo) */
    void* device;                /* ID3D12Device* of the host */
    uint32_t width, height;      /* backbuffer / generated frame size */
    uint32_t format;             /* DXGI_FORMAT of backbuffer and outputs: RGBA8 / BGRA8 (SDR), RGB10A2 (SDR or HDR10
                                    PQ, kept as given), RGBA16F (scRGB, linear: worked on in PQ inside) */
    const wchar_t* dlssg_dll;    /* nvngx_dlssg.dll the weights are read from */
    const wchar_t* shader_dir;   /* folder of the .spv files; null: "openfg" beside OpenFgRuntime.dll */
    const wchar_t* cache_dir;    /* pipeline cache; null: %LOCALAPPDATA%\OpenFG */
    OfgLogFn log;                /* optional */
    uint32_t preset;             /* OfgPreset */
    float sharp_warp;            /* optional (preset C): 0 = off, the DLSS-FG blend as is; > 0 = where the game's MVs
                                    warp f-1 and f onto the same colour (mean |difference| below this, e.g. 0.04) the
                                    output is that warp; sharper text / highlights, ~+0.15 ms per generated frame at 1080p */
    uint32_t hdr_space;          /* RGBA16F (scRGB) only: 0 = SDR-like working space (paper white 200 nits, highlights
                                    compressed above it; default), 1 = PQ BT.2020 as before */
    uint32_t ui_recompose;       /* optional (preset C, frames with a HUD-less): 0 = off, UI blended as the DLSS-FG does;
                                    1 = the generated frame made from the HUD-less of both frames, the UI of the nearer
                                    real frame over it (no HUD moving with the scene, no ghosted counters / minimap);
                                    3 = auto: 1 on frames with both a HUD-less and a UI texture (`ui`), else 0 */
    float candidate_blend;       /* optional (preset C): 0 = off; > 0 = where the two moved frames agree (mean |difference|
                                    below this, e.g. 0.1) the generated pixel is them blended by t, without the DLSS-FG
                                    weights that mix the unmoved frames back in; sharper, no extra cost */
    uint32_t color_space;        /* RGB10A2 only: 0 = taken as given (SDR 10-bit, or HDR10 worked on in its PQ codes),
                                    1 = HDR10 (PQ BT.2020, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020): worked on in the
                                    SDR-like space of RGBA16F (hdr_space 0) */
    uint32_t estimate_camera;    /* 1 = when OfgFrameInputs has no clip_to_prev_clip (all zero) it is fitted to depth + MVs
                                    on the GPU instead of taken as identity (FG inputs without camera matrices) */
    float hdr_paper_white;       /* scRGB / HDR10 (SDR-like space) only: the game's paper white in nits, the level that is
                                    worked on as SDR white; 0 (or < 40) = 200 */
    uint32_t cubic_warp;         /* optional (preset C, with candidate_blend > 0): 1 = where the moved frames agree, the nearer
                                    one re-sampled by Catmull-Rom adds its detail; sharper, ~+0.02 ms per generated frame */
    float candidate_gate;        /* optional (preset C, with candidate_blend > 0): 0 = off; > 0 = candidate_blend only where
                                    the DLSS-FG weights take both moved frames (both >= this, e.g. 0.02) at the pixel or
                                    in the 5x5 around at half size: reflections and other content the MVs do not move
                                    are left to the weights (no double image there) */
    float candidate_pick;        /* optional (preset C): 0 = off; > 0 = where the DLSS-FG weights take both moved frames and
                                    these still differ (mean |difference| above this, full at twice it, e.g. 0.2), the
                                    nearer real frame's side instead of their blend by t: a mirror shows once, at the
                                    real frames' pace, instead of twice */
    /* optional (in `size`, added 2026-12): depth, motion vectors, HUD-less and UI as OfgRecordFrameInputs will give
       them (format: DXGI_FORMAT, VkFormat for OfgCreateVk; 0 = none), and its render_width / render_height. The
       buffers those inputs need are then made here instead of while the host's list records the first frames; inputs
       that come different later still work (their buffers are made then, as without this). */
    struct { uint32_t format, width, height; } inputs[4];
    uint32_t render_width, render_height;
    uint32_t inputs_keep;        /* 1: OfgFrameInputs.keep will be 1 (no copies of those inputs made here that it saves) */
} OfgCreateInfo;

typedef struct OfgFrameInputs {
    uint32_t size;               /* sizeof(OfgFrameInputs) */
    OfgTexture depth;            /* required: R32 / D32 / D32S8 / R16 / D16 */
    OfgTexture motion_vectors;   /* required: RG16F / RG32F / RGBA16F (xy), current -> previous */
    OfgTexture hudless;          /* optional: the frame without UI; null = the backbuffer */
    OfgTexture ui;               /* optional: UI color + alpha (premultiplied); null = from HUD-less as the DLL's path C (max |bb - hl| > 0.07) */
    uint32_t render_width, render_height;   /* used area of depth (and MVs) from (0, 0); 0 = texture size */
    float mv_scale[2];           /* MV texel * mv_scale = offset in UV (0..1) units (Streamline mvecScale) */
    float clip_to_prev_clip[16]; /* row-major, row vector (Streamline); all zero = identity */
    float prev_clip_to_clip[16]; /* its inverse as the game gives it (Streamline); all zero = inverted here */
    uint32_t depth_inverted;     /* 1: near = 1 (reverse Z) */
    uint32_t reset;              /* 1: camera cut, no history */
    uint32_t keep;               /* optional (in `size`, added 2026-12): 1 = OfgRecordGenerate / Indexed index 1 of this slot
                                    comes next on the same recording of command_list and nothing before it writes these
                                    textures or changes their states: they are read there, in place where their format
                                    and flags allow it, and nothing is recorded here. 0 = copied here */
} OfgFrameInputs;

typedef struct OfgGenerateDesc {
    uint32_t size;               /* sizeof(OfgGenerateDesc) */
    OfgTexture backbuffer;       /* the real frame with UI, `format` */
    OfgTexture outputs[OFG_MAX_GENERATED];
    uint32_t count;              /* generated frames (1..OFG_MAX_GENERATED): output k at t = (k + 1) / (count + 1) */
} OfgGenerateDesc;

typedef struct OfgInfo {
    uint32_t size;               /* sizeof(OfgInfo) */
    uint32_t frames;             /* OfgRecordGenerate calls */
    uint32_t interpolated;       /* of them with history (the others copied the backbuffer) */
    float gpu_ms_real;           /* last measured GPU time of the real-frame part (incl. copies) */
    float gpu_ms_generated;      /* ... per generated frame */
    char gpu_name[64];
    uint32_t preset;             /* OfgPreset in use */
    uint32_t last_count;         /* generated frames of the last OfgRecordGenerate */
    uint32_t ui_recompose_active;   /* 1: the last generated frame had its UI recomposed (ui_recompose 1, or 3 = auto
                                       with the inputs it takes); OfgGetInfo fills hosts' older, shorter OfgInfo too */
} OfgInfo;

OFG_API uint32_t OfgGetAbiVersion(void);
/* Builds the pipelines (first run: a few seconds, then cached) and converts the weights. */
OFG_API OfgResult OfgCreate(const OfgCreateInfo* info, OfgContext** out);
OFG_API void OfgDestroy(OfgContext* ctx);
OFG_API OfgResult OfgRecordFrameInputs(OfgContext* ctx, void* command_list, uint32_t slot, const OfgFrameInputs* in);
/* *interpolated = 1 when outputs hold generated frames, 0 when they got the backbuffer (no history yet). */
OFG_API OfgResult OfgRecordGenerate(OfgContext* ctx, void* command_list, uint32_t slot, const OfgGenerateDesc* desc,
                                    uint32_t* interpolated);
/* OfgRecordGenerate that calls `after` right after each generated frame k (0-based) is recorded on the list, for the
 * host to record commands of its own there (D3D12: e.g. a barrier and a copy marking frame k done for a CPU that
 * presents it as soon as it is). The same frames and recordings otherwise; the callback leaves the list's compute
 * state alone. Missing in runtimes before 2026-11-18 (look it up by name). */
typedef void (*OfgAfterFrameFn)(void* user, void* command_list, uint32_t k);
OFG_API OfgResult OfgRecordGenerateEach(OfgContext* ctx, void* command_list, uint32_t slot, const OfgGenerateDesc* desc,
                                        uint32_t* interpolated, OfgAfterFrameFn after, void* user);
/* One generated frame per call, as a DLSS-FG host's Evaluate: index 1 (of count) makes the real-frame half of `slot`
 * (OfgRecordFrameInputs first) and frame 1; index k makes frame k (t = k / (count + 1)) from that real frame; the pair
 * closes at index == count or when the next index 1 comes. Without a matching pair the output gets the backbuffer.
 * Same states rule as OfgRecordGenerate. */
OFG_API OfgResult OfgRecordGenerateIndexed(OfgContext* ctx, void* command_list, uint32_t slot, const OfgTexture* backbuffer,
                                           const OfgTexture* output, uint32_t index, uint32_t count, uint32_t* interpolated);
OFG_API OfgResult OfgGetInfo(OfgContext* ctx, OfgInfo* info);
/* Changes candidate_blend and ui_recompose of OfgCreateInfo on a live context, between recordings; the next
 * OfgRecordGenerate(Indexed) takes them. */
OFG_API OfgResult OfgSetOptions(OfgContext* ctx, float candidate_blend, uint32_t ui_recompose);
/* last error of the context, or of the last OfgCreate when ctx is null */
OFG_API const char* OfgGetLastError(OfgContext* ctx);

/* Vulkan host (see the top). OfgPrepareVkDevice: OFG_OK = create the device with *out; OFG_UNSUPPORTED = not on this
 * device or instance (why: OfgGetLastError(null)), *out untouched. create_info / out: VkDeviceCreateInfo. */
OFG_API OfgResult OfgPrepareVkDevice(void* physical_device, uint32_t instance_api_version, const void* create_info, void* out,
                                     void** setup);
/* after the game's vkCreateDevice with the prepared info (device: the VkDevice, null when the create failed) */
OFG_API OfgResult OfgFinishVkDevice(void* setup, void* device);
OFG_API OfgResult OfgCreateVk(const OfgCreateInfo* info, const OfgVkDevice* vk, OfgContext** out);
/* releases the context now (and Vulkan host contexts of the same device still waiting out OfgDestroy): the host knows
 * the GPU is done with their recordings */
OFG_API void OfgDestroyNow(OfgContext* ctx);

#ifdef __cplusplus
}
#endif
#endif
