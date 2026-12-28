#pragma once

// OpenFG (OpenFgRuntime.dll, GPL-3.0-or-later, our DLSS-FG reimplementation) as a frame generator, two ways:
// - FGOutput=OpenFG with a game DLSS-FG input: Nvngx_OpenFG serves the game's Streamline DLSS-FG calls (the game's
//   own switch and multiplier, Streamline's pacing, up to 6X).
// - FGOutput=OpenFG with any other input: FSRFG_Dx12 runs (the FFX swapchain presents and paces, one generated frame
//   per real one) and its frame generation callback calls the runtime instead of the FFX dispatch.
// The runtime is loaded once from OptiScaler's folder (shaders in openfg\ beside it); its context is built in the
// background when the frame size is known and rebuilt on a size, format or preset change. Any failure: no generated
// frames (the game keeps running without FG).
// - Vulkan ([FrameGen] OpenFGVulkan, off by default): FSRFG_Vk, 2X on the FSR FG swapchain of a Vulkan game (DLSS-FG
//   has no Vulkan path on AMD). The runtime's kernels run on the game's VkDevice (made with the runtime's extension
//   and features at vkCreateDevice) and record into the FG's command buffers; a frame OpenFG does not make is left
//   to the FFX interpolation, and a failure turns OpenFG off for that setup (FSR FG goes on).

#include <State.h>
#include "OpenFG_Pacer.h"

#include <d3d12.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <filesystem>
#include <string>

namespace OpenFG
{

struct FrameInputs
{
    ID3D12Resource* depth = nullptr;
    D3D12_RESOURCE_STATES depthState = D3D12_RESOURCE_STATE_COMMON;
    ID3D12Resource* motionVectors = nullptr;
    D3D12_RESOURCE_STATES motionVectorsState = D3D12_RESOURCE_STATE_COMMON;
    ID3D12Resource* hudless = nullptr;
    D3D12_RESOURCE_STATES hudlessState = D3D12_RESOURCE_STATE_COMMON;
    ID3D12Resource* ui = nullptr;
    D3D12_RESOURCE_STATES uiState = D3D12_RESOURCE_STATE_COMMON;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    float mvScale[2] {}; // MV texel * mvScale = UV offset
    const float* clipToPrevClip = nullptr;
    const float* prevClipToClip = nullptr;
    bool invertedDepth = true;
    bool reset = false;
    bool keep = false; // the frames are made next, on the same list, the textures untouched until then: read in place
};

// Generated frames per real one the runtime can make (6X)
constexpr uint32_t MaxGenerated = 5;

// OpenFG generates this session (either way)
bool Active();

// While an "openfg-dump\go" recording runs: the folder of the real frame being made now (empty otherwise), for the
// final image path to put its own guides beside the runtime's buffers
std::filesystem::path DumpFolder();

// FGOutput=OpenFG with this input runs under the game's DLSS-FG (Streamline) as its provider
inline bool OnGameDlssg(FGInput input) { return input == FGInput::DLSSG || input == FGInput::NvngxFG; }

// On a list that runs while the game still owns the inputs: makes sure a context for this frame size exists (built
// in the background), then copies this frame's inputs into slot `slot`. False while not ready or after a failure.
bool RecordInputs(ID3D12Device* device, ID3D12GraphicsCommandList* list, uint32_t slot, uint32_t width, uint32_t height,
                  DXGI_FORMAT format, const FrameInputs& in);

// Writes `count` generated frames between the previous real frame and this one. False: nothing written.
bool Generate(ID3D12GraphicsCommandList* list, uint32_t slot, ID3D12Resource* backbuffer,
              D3D12_RESOURCE_STATES backbufferState, ID3D12Resource* const* outputs,
              const D3D12_RESOURCE_STATES* outputStates, uint32_t count);

// One generated frame per call, as the game's DLSS-FG calls Evaluate: index 1 (after RecordInputs for `slot`) makes the
// real-frame half and frame 1, index k frame k of that real frame. True: the output was written (generated, or the
// backbuffer when the runtime has no real frame for it). False: nothing written.
bool GenerateIndexed(ID3D12GraphicsCommandList* list, uint32_t slot, uint32_t index, uint32_t count,
                     ID3D12Resource* backbuffer, D3D12_RESOURCE_STATES backbufferState, ID3D12Resource* output,
                     D3D12_RESOURCE_STATES outputState);

// The pacer's frames of this real frame into frame.outputs (D3D12_RESOURCE_STATE_COMMON). With [FrameGen]
// OpenFGEarlyStart (and a runtime with OfgRecordGenerateEach) the pacer's mark after each generated frame, so it presents
// the first one when that one is done on the GPU; else Generate. The caller adds the real frame's copy and the set's mark.
bool GenerateForPacer(ID3D12GraphicsCommandList* list, uint32_t slot, ID3D12Resource* backbuffer,
                      D3D12_RESOURCE_STATES backbufferState, const PacerFrame& frame, uint32_t count);

// Whether the runtime's files are in OptiScaler's folder: the installer leaves them out when OpenFG is not ticked.
bool Installed();
inline constexpr char kNotInstalled[] = "OpenFG is not installed in this game: tick OpenFG in the OpenNR installer";

// One line for the menu / log: "running ...", "building ...", "off: <why>"
std::string Status();
// GPU time of the last frames (ms), zero when unknown; count = generated frames of the last real one
void Timings(float& realMs, float& generatedMs, uint32_t& count);
// The runtime recomposed the HUD of the last generated frame (HUD recompose on, or auto with the inputs it takes)
bool UiRecomposeActive();

void Shutdown();

// ---- Vulkan ----

struct VkImageIn
{
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED; // left so
    uint32_t width = 0, height = 0;                   // the whole image
};

struct VkFrameInputs
{
    VkImageIn depth, motionVectors, hudless, ui;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    float mvScale[2] {}; // MV texel * mvScale = UV offset
    const float* clipToPrevClip = nullptr;
    const float* prevClipToClip = nullptr;
    bool invertedDepth = true;
    bool reset = false;
};

// [FrameGen] OpenFGVulkan or OpenFGVulkanNative with OpenFG as the FG output (FSR FG swapchain): the game's device gets
// the runtime's additions
bool VkWanted();
// [FrameGen] OpenFGVulkanNative: the FSR FG swapchain without an upscaler, fed at the present (OpenFG_VkNative)
bool VkNative();
// The native route could not get FSR FG's swapchain: off for this run, as if the key were false
void VkNativeFallback(const std::string& reason);
// At the game's vkCreateDevice: true = create it with *out, then FinishVkDevice (always); false = left as it was
bool PrepareVkDevice(VkPhysicalDevice physicalDevice, uint32_t instanceApiVersion, const VkDeviceCreateInfo* in,
                     VkDeviceCreateInfo* out, void** setup);
void FinishVkDevice(void* setup, VkDevice device);
// VkWanted and `device` was made with the runtime's additions
bool VkEnabled(VkDevice device);
// On the command buffer of the FG prepare (the game's queue), while the inputs are valid: a context for this frame size
// (built in the background), then this frame's inputs into slot `slot`
bool RecordInputsVk(VkPhysicalDevice physicalDevice, VkDevice device, PFN_vkGetDeviceProcAddr getDeviceProcAddr,
                    VkCommandBuffer cmd, uint32_t slot, uint32_t width, uint32_t height, VkFormat format, bool hdr10,
                    const VkFrameInputs& in);
// `count` generated frames between the previous real frame and this one into outputs[0..count-1] (outputs[0]: the FFX
// interpolation output; 3X+: images of OpenFG_VkMulti), on the game's queue. Returns count, or 0: nothing generated,
// the FFX interpolation makes frame 1.
uint32_t GenerateVk(VkCommandBuffer cmd, uint32_t slot, const VkImageIn& backbuffer, const VkImageIn* outputs,
                    uint32_t count);
// After the FG swapchain is gone (FFX waited for its queues): the context is released now
void ShutdownVk();
// Before vkDestroyDevice
void ForgetVkDevice(VkDevice device);

} // namespace OpenFG
