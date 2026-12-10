// SPDX-License-Identifier: GPL-3.0-or-later
// OpenSR runtime C API (docs/FASE4-K-RUNTIME.md, docs/FASE8-KLM-RUNTIME.md). Implemented: presets K, L, M, D3D12 backend
// (OpenSrRuntime.dll).
// Shape copied from the OpenRR API (OpenNR-Denoiser runtime/include/opennr_rr_api.h, ours, commit 3d36ea5):
// one export returning a table of functions, versioned structs with a size field, D3D12 recording into the game's
// command list, Vulkan into the game's command buffer. Differences: SR inputs (colour, depth, motion, exposure) and
// one Evaluate per frame (the pre pass, the network and the post pass all go into the same list; no separate queue).
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OSR_ABI_VERSION 1
#define OSR_RUNTIME_VERSION "0.1.2"

enum OsrResult {
    OSR_OK = 0,
    OSR_INVALID_ARGUMENT = -1,
    OSR_UNSUPPORTED = -2,      // GPU without cooperative matrices, or nvngx_dlss.dll not the expected build
    OSR_FAILED = -3,
    OSR_DEVICE_LOST = -4,
};

enum OsrPreset {
    OSR_PRESET_K = 0,          // PaddedWindow (garrulous_pillbug_424)
    OSR_PRESET_L = 1,          // RRLite ("rrlite")
    OSR_PRESET_M = 2,          // RRLite folded ("rrlite_folded")
};

enum OsrState {
    OSR_STATE_BUILDING = 0,    // reserved: Create builds everything before returning (call it from a worker thread)
    OSR_STATE_READY = 1,
    OSR_STATE_FAILED = 2,      // a frame failed (device lost, bad input); message says why
};

enum OsrBackend {
    OSR_BACKEND_D3D12 = 0,     // the game's ID3D12Device, recorded into the game's list
    OSR_BACKEND_VULKAN_HOST = 1, // reserved (not in this build)
};

// Create flags: the NGX DLSS feature flags the kernels depend on (they pick the hiluma variant).
enum OsrCreateFlags {
    OSR_CREATE_HDR = 1u << 0,             // colour is linear HDR (not tone-mapped); required in this build
    OSR_CREATE_MV_LOW_RES = 1u << 1,      // motion vectors at render resolution; required in this build
    OSR_CREATE_DEPTH_INVERTED = 1u << 2,  // reversed Z (both depth conventions are supported)
    OSR_CREATE_MV_JITTERED = 1u << 3,     // motion vectors include the jitter (not used by preset K's kernels)
    OSR_CREATE_AUTO_EXPOSURE = 1u << 4,   // no exposure texture: exposure 1 for K (its auto exposure chain is not ported);
                                          // L and M always compute their own exposure (the DLL does the same)
};

// Create options (OsrCreateInfo.options). A host built before the field passes the shorter struct; the runtime then
// reads OSR_RRL_FAST / OSR_RRL_FILTER from the process environment, as it always did.
enum OsrCreateOptions {
    OSR_OPTION_GIVEN = 1u << 0,         // the bits below are the host's choice (else the environment decides)
    OSR_OPTION_FAST = 1u << 1,          // L / M fast profile (OSR_RRL_FAST=1)
    OSR_OPTION_FILTER_FAST = 1u << 2,   // L / M history filter: the earlier bilinear guess (OSR_RRL_FILTER=0)
};

enum OsrFrameFlags {
    OSR_FRAME_RESET = 1u << 0,            // drop the history (camera cut)
};

// D3D12: resource = ID3D12Resource*, state = its D3D12_RESOURCE_STATES while recorded (left as is; the runtime moves
// it to COPY_SOURCE / COPY_DEST and back). Formats read: colour RGBA16F, R11G11B10F, RGBA32F, RGBA8, BGRA8, RGB10A2;
// depth R32F / D32 / D24S8 / R16; motion RG16F / RG32F; exposure R32F / R16F 1x1. Output: RGBA16F, R11G11B10F,
// RGBA32F, RGBA8, BGRA8, RGB10A2.
// Vulkan: resource = const OsrVkImage*, state = its VkImageLayout.
typedef struct OsrTexture {
    void* resource;
    uint32_t state;
    uint32_t x, y;             // top-left of the subrect used
} OsrTexture;

typedef struct OsrVkImage {
    uint64_t image;            // VkImage
    uint64_t view;             // VkImageView, may be 0 (then the runtime makes one)
    uint32_t format;           // VkFormat
    uint32_t width, height;
    uint32_t usage;            // VkImageUsageFlags known to the host (0: unknown)
} OsrVkImage;

typedef struct OsrVkDevice {
    uint32_t size;
    uint32_t api_version;      // >= 1.3
    void* instance;
    void* physical_device;
    void* device;
} OsrVkDevice;

typedef struct OsrCreateInfo {
    uint32_t size;                 // sizeof(OsrCreateInfo)
    uint32_t preset;               // OsrPreset
    uint32_t flags;                // OsrCreateFlags
    uint32_t backend;              // OsrBackend
    void* d3d12_device;            // ID3D12Device* (D3D12)
    const OsrVkDevice* vk_device;  // (Vulkan host)
    uint32_t max_render_width, max_render_height;
    uint32_t output_width, output_height;   // fixes the network size: max(align64(output / 2), 512) / 2 per axis.
                                            // render <= output per axis (all upscaling modes and DLAA)
    const wchar_t* dlss_path;      // nvngx_dlss.dll the weights are read from (never loaded)
    const wchar_t* cache_dir;      // built weights and pipeline cache; null: %LOCALAPPDATA%\OpenNR\sr
    const wchar_t* data_dir;       // folder holding shaders\; null: <runtime DLL folder>\opensr
    const wchar_t* log_path;       // null: <runtime DLL folder>\opensr.log
    uint32_t options;              // OsrCreateOptions (read only when size covers it)
} OsrCreateInfo;

typedef struct OsrFrame {
    uint32_t size;                 // sizeof(OsrFrame)
    uint32_t flags;                // OsrFrameFlags
    uint32_t render_width, render_height;
    float jitter_x, jitter_y;      // render pixels, as NGX takes them
    float mv_scale_x, mv_scale_y;  // multiplies the motion vectors into render pixels
    float pre_exposure;            // 0 = 1; the colour is divided by it (suposto: the DLL's wiring is not read)
    float exposure_scale;          // 0 = 1; multiplies the exposure texture
    OsrTexture color;              // render extent
    OsrTexture depth;
    OsrTexture motion;             // current -> previous
    OsrTexture exposure;           // 1x1, may be absent (OSR_CREATE_AUTO_EXPOSURE or exposure 1)
    OsrTexture output;             // output extent, rgba16f / r11g11b10 / rgb10a2, UAV / STORAGE usage
} OsrFrame;

typedef struct OsrInfo {
    uint32_t size;
    uint32_t state;                // OsrState
    uint32_t preset;
    uint32_t backend;
    uint32_t frames;
    float gpu_ms_last;             // copies + input + network + output, timestamps in the list
    float gpu_ms_average;
    float gpu_ms_parts[4];         // average of: input copies, hiluma input, network, hiluma output + output copy
    uint32_t network_width, network_height;
    char message[256];             // UTF-8
} OsrInfo;

typedef struct OsrApi {
    uint32_t abi_version;
    // Without a context: whether this adapter (LUID) and nvngx_dlss.dll can run OpenSR (the one mapped DLL carries K, L
    // and M; the preset is checked by Create). dlss_path may be null.
    int32_t (*Check)(const void* adapter_luid, const wchar_t* dlss_path);
    int32_t (*Create)(const OsrCreateInfo* info, void** context);
    int32_t (*Destroy)(void* context);   // the device must be idle for this context's work
    // Records the whole frame (hiluma input, the 11 layers, hiluma output) into command_list
    // (ID3D12GraphicsCommandList* or VkCommandBuffer). The temporal state lives in the context.
    int32_t (*Evaluate)(void* context, const OsrFrame* frame, void* command_list);
    int32_t (*GetInfo)(void* context, OsrInfo* info);
    int32_t (*GetLastError)(char* buffer, uint32_t chars);
} OsrApi;

typedef int32_t (*PFN_OsrGetApi)(uint32_t abi_version, OsrApi* api);
#if defined(OPENSR_BUILD)
#define OSR_EXPORT __declspec(dllexport)
#else
#define OSR_EXPORT __declspec(dllimport)
#endif
OSR_EXPORT int32_t OsrGetApi(uint32_t abi_version, OsrApi* api);

#ifdef __cplusplus
}
#endif
