#pragma once
// RenoDX-style processing ([RenoDX] in dlssnr-amd.ini): the frame is encoded for the network and the
// network's answer is put back onto the frame the way the RenoDX DLSS5 add-on (v8.5.0-rc10, MIT,
// renodx/LICENSE) does it on its D3D12 path, with its own shaders, unmodified. The network itself runs
// in between exactly as on every other route: the stage hands the runtime a proxy image and gets the
// network's answer back in an image of its own.
//
//   frame -> original (copy) -> [HDR: linearize, autoscale] then, per pass of the stack (1 unless the route
//   runs several model passes), the running image -> [HDR: v6 encode | SDR: legacy encode] -> proxy ->
//   network -> neural -> [look: Adjust NR's look, Detail stability, edge-aware upsampling] -> [HDR: v6
//   resolve | SDR: legacy decode, black-level restore] -> the next pass's running image; then [HDR: pedestal,
//   commit] -> the frame's output. A chain whose every pass is at zero strength leaves the frame as it is.
//
// Off by default; a runtime without a stage records exactly what it recorded before.
#include "nr_fast_passes.hpp"
#include "nr_runtime.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace nr::renodx {

// RenoDX's own settings, under its own ini names (NR...), with its defaults (dlssnr.hpp namespace
// defaults). With the option on they are all of NR's settings: the route's own (OptiScaler's NR page,
// [DlssNr]) stop applying. Not here: what has no counterpart in this network (preset, UI correction), frame
// generation, and RenoDX's own diagnostics.
// The passes a frame runs: NRPasses, at most 4 as RenoDX's own, at most 30 with NRUnlockPasses (OptiScaler's ceiling).
inline constexpr uint32_t kMaxUnlockedPasses = 30;

struct Settings {
    bool nr_enabled = true;             // NeuralUplift: NR runs (off: the frame as it came)
    // The network's controls (DLSSNR.Intensity ...), pass 1's.
    float intensity = 1.0f;             // NRIntensity 0..2
    uint32_t style = 0;                 // NRStyle 0..2
    float local_tone = 1.0f;            // NRLocalTone 0..2
    float local_structure = 1.0f;       // NRLocalStructure 0..2
    float skin_structure = -1.0f;       // NRSkinStructure -1 (stock) .. 1
    bool auto_mask = false;             // NRAutoMask
    // The stack: passes 2..4 with their own controls once "Same as pass 1" is off (NRPass2FollowPass1 ...).
    uint32_t passes = 1;                // NRPasses 1..4 (1..30 with NRUnlockPasses)
    uint32_t passes_mode = 0;           // NRPassesMode: 0 legacy, 1 fast
    uint32_t fast_method = fast::kDefaultMethod;   // NRFastMethod: 0 Interleaved, 1 Extrapolation, 2 Feedback, 3 Hybrid, 4 Edit strength (the route's default)
    // Each method's own settings, [0] Extrapolation, [1] Feedback, [2] Hybrid (NRFast<Method>Passes / HaloLimit / Fine)
    float fast_passes[3] = {3.0f, 3.0f, 3.0f};       // 1..8, referred to legacy pass counts
    bool fast_halo_limit[3] = {false, false, false};
    float fast_fine[3] = {0.0f, 1.0f, 1.0f};         // 0..2: the strengthening's fine-detail part, x (1: as made)
    float fast_edit_strength = 2.0f;    // NRFastEditStrength 0..4: Edit strength's stops x (the look's Edit strength)
    // Interleaved: legacy passes 2..8, one of them a frame in turn, each with its own history (needs motion vectors:
    // without them it does not run - one network pass)
    uint32_t fast_interleaved_passes = 3;   // NRFastInterleavedPasses 2..8
    // NRFastInterleavedPreset: Interleaved's variant - 1 = the method of 0.0.8.4 , 2 = a later method (the default: nr_fast_passes.hpp)
    uint32_t fast_interleaved_preset = fast::kDefaultInterleavedPreset;
    // NRFastInterleavedDepthDisocclusion: Interleaved's depth disocclusion check (with the game's depth; on, as 0.0.9). Off: only
    // the vector dilation reads depth - for games where the test turns into a grid of light squares (upscaling with
    // sub-pixel jitter, e.g. Ray Reconstruction): the render-size depth taken nearest at work size false-triggers in blocks.
    bool fast_interleaved_depth_disocclusion = true;
    bool unlock_passes = false;         // NRUnlockPasses: ours, as OptiScaler's UnlockPasses (passes 5.. take pass 4's)
    float pass_intensity[3] = {1.0f, 1.0f, 1.0f};
    bool pass_follow[3] = {true, true, true};
    uint32_t pass_style[3] = {0, 0, 0};
    float pass_local_tone[3] = {1.0f, 1.0f, 1.0f};
    float pass_local_structure[3] = {1.0f, 1.0f, 1.0f};
    float pass_skin_structure[3] = {-1.0f, -1.0f, -1.0f};
    bool pass_auto_mask[3] = {false, false, false};
    // Where NR runs on the OptiScaler route (NRHookPoint): 0 after the upscaler, 1 before it (not with Ray
    // Reconstruction), 2 at the game's Present (the default).
    // The ReShade routes are RenoDX's Present hook point.
    uint32_t hook_point = 2;
    uint32_t present_guides = 0;        // NRPresentGuides: 0 optional, 1 required, 2 never (neutral guides)
    // The .asi's Present layers under frame generation (RenoDX's NRPresentFrames / NRPresentFgSource): 0 NR on every
    // present, the motion scaled by 1 / the presents a game frame; 1 on the first present after each game frame only.
    // How that multiplier is found: 0 DLSSG.MultiFrameCount, else stable timing; 1 stable timing; 2 the old timing rule.
    uint32_t present_frames = 0;
    uint32_t present_fg_source = 0;
    uint32_t depth_mode = 0;            // NRDepthMode: 0 the game's flag, 1 normal, 2 inverted
    float mvec_scale_x = 1.0f, mvec_scale_y = 1.0f;   // NRMVecScaleX / Y: the motion vectors scaled

    uint32_t codec_mode = 2;            // NRCodecMode: 0 classic, 1 anchored, 2 auto, 3 display
    uint32_t source_encoding = 0;       // NRSourceEncoding: 0 from the format, 1 SDR, 2 linear, 3 PQ
    float linear_unit_nits = 0.0f;      // NRLinearUnitNits: > 0 makes float HDR absolute
    float proxy_anchor_nits = 4.0f;     // NRProxyAnchor
    float paper_white_scale = 2.5375f;  // NRPaperWhiteScale
    float diffuse_white_nits = 203.0f;  // NRDiffuseWhiteNits
    float pq_calibration = 1.0f;        // NRPQCalibration
    float transfer_strength = 1.0f;     // NRTransferStrength
    float color_strength = 1.0f;        // NRColorStrength
    float chroma_clamp_stops = 1.0f;    // NRChromaClamp
    uint32_t transfer_mode = 0;         // NRTransferMode
    float style_highlight_guard = 0.0f; // NRStyleHighlightGuard
    uint32_t display_pedestal = 0;      // NRDisplayPedestal: 0 off (default), 1 always, 2 smooth, 3 auto
    uint32_t sdr_black_restore = 0;     // NRSdrBlackRestore: 0 off (default), 1 every block, 2 smooth, 3 auto
    bool neural_floor_guard = true;     // NRNeuralFloorGuard
    uint32_t feed_mode = 0;             // NRFeedMode: 0 auto, 1 the content meter, 2 the game's exposure
    uint32_t norm_governor = 2;         // NRNormGovernor
    bool norm_cut_aware = true;         // NRNormCutAware
    float norm_attack_stops = 4.0f;     // NRNormAttackStops
    float norm_release_stops = 0.5f;    // NRNormReleaseStops
    float norm_slew_stops = 0.02f;      // NRNormSlewStops
    uint32_t detail_stability = 1;      // NRDetailStability: 0 auto, 1 off (default), 2 always
    float resolution_scale = 1.0f;      // NRResolutionScale: the network at 0.33..1 of the frame
    bool follow_input_res = false;      // NRFollowInputRes: the network at the game's render resolution
    uint32_t look_upsample = 0;         // NRLookUpsample: 0 auto, 1 edge-aware, 2 classic, 3 area input
    // NRSpatialCompression (ours; OptiScaler DLSS-NR's SpatialCompression, as a wilsjo2 layer has it): the network sees
    // the frame packed - a band around the centre (NRSpatialCenterX / Y, percent of the frame) at the working scale
    // (NRResolutionScale / NRFollowInputRes), the rest compressed toward the frame's edges into NRSpatialWorkX / Y
    // percent of it; NRSpatialOffsetX / Y move the band, NRSpatialShiftX / Y share the room between its two sides
    // (spatial_layout). The SDR frame is reduced by area for it (as NRLookUpsample 3); NR's change is carried back by the
    // transport on the packed grid, NRSpatialUpsample's (NRLookUpsample then does not apply).
    bool spatial = false;
    float spatial_centre[2] = {80.0f, 80.0f};   // NRSpatialCenterX / Y
    float spatial_work[2] = {90.0f, 90.0f};     // NRSpatialWorkX / Y
    float spatial_offset[2] = {0.0f, 0.0f};     // NRSpatialOffsetX / Y
    float spatial_shift[2] = {0.0f, 0.0f};      // NRSpatialShiftX / Y
    uint32_t spatial_upsample = 0;              // NRSpatialUpsample: 0 edge-aware (look_upsample's), 1 bilinear (the wilsjo2 style's)
    // Adjust NR's look (look_stage.hpp Settings; every default the identity, NRLookMode off).
    bool look_mode = false;             // NRLookMode
    float look_strength = 1.0f;         // NRLookStrength 0..2
    float look_brighten = 1.0f;         // NRLookBrighten 0..2
    float look_darken = 1.0f;           // NRLookDarken 0..2
    float look_max_brighten = 0.0f;     // NRLookMaxBrighten 0..4 stops, 0 = no limit
    float look_max_darken = 0.0f;       // NRLookMaxDarken 0..4 stops, 0 = no limit
    float look_colour = 1.0f;           // NRLookColour 0..2
    float look_hue = 1.0f;              // NRLookHue 0..2
    float look_max_colour = 0.0f;       // NRLookMaxColour 0..2, 0 = no limit
    float look_shadows = 1.0f;          // NRLookShadows 0..2
    float look_midtones = 1.0f;         // NRLookMidtones 0..2
    float look_highlights = 1.0f;       // NRLookHighlights 0..2
    float look_tone = 1.0f;             // NRLookTone 0..2
    float look_detail = 1.0f;           // NRLookDetail 0..2
    float look_detail_radius = 1.0f;    // NRLookDetailRadius 0.25..4 (percent of the network's height)
    float look_halo = 0.0f;             // NRLookHalo 0..1
    float look_halo_bright = 0.0f;      // NRLookHaloBrightSide 0..1
    uint32_t look_stabilize = 0;        // NRLookStabilize: 0 off, 1 static, 2 along the motion vectors
    float look_stabilize_ms = 60.0f;    // NRLookStabilizeMs 10..250
    bool look_stabilize_detail = false; // NRLookStabilizeDetail
    // A stack of model passes: pass 2, 3, 4 (and later) resolve with their own strengths (NRPass2Transfer ...);
    // pass 1 takes NRTransferStrength / NRColorStrength.
    float pass_transfer[3] = {1.0f, 1.0f, 1.0f};   // NRPass2Transfer .. NRPass4Transfer 0..1
    float pass_color[3] = {1.0f, 1.0f, 1.0f};      // NRPass2Color .. NRPass4Color 0..1
    bool chained_history = true;        // NRChainedHistory: passes 2+ keep their history (off: they restart every frame)
    // Local patch: the halo passes 2+ add beside strong edges, taken back before the last resolve (halo_filter.comp).
    bool halo_filter = false;
    float halo_filter_strength = 0.7f;
    bool noise_every_frame = true;      // NRNoiseEveryFrame (ours): the network's noise seed moves every frame, as the
                                        // DLL's; off: seed 0 every frame (Controls::seed_fixed)
    bool pre_history = true;            // NRPreHistory (ours): the network's pre block reads its history (Controls::pre_history)
    float post_history = 1.0f;          // NRPostHistory (ours) 0..1: the post block's history blend (Controls::history_strength)
    uint32_t debug_view = 0;            // not a key: NR Control's [Inspect] DebugView for the layer it chose
                                        // (renodx_debug.comp: 1 the network's input, 2 its answer, 3 its change x20)
    // NRSkinIndependent: with the Character mask on, Structure is sent at most 1 and a "stock" Skin as 1, so a
    // Structure change no longer moves faces (dlssnr.hpp SentSkinSteering). Applied to the network's controls.
    bool skin_independent = true;
    // RenoDX's Present hook point, which is what the ReShade routes are: the finished frame at Present.
    uint32_t present_encoding = 0;      // NRPresentEncoding: 0 the swapchain's colour space, 1 SDR, 2 HDR10, 3 scRGB
    float present_white_nits = 0.0f;    // NRPresentWhiteNits: 0 automatic
    uint32_t present_white_source = 0;  // NRPresentWhiteSource: 0 auto (a RenoDX mod's, else Windows'), 1 Windows'
    // NRFrameReuse (prototype, Passes (legacy), 8-bit frames with the game's motion vectors and depth): the complete NR
    // runs on every other frame (and on every frame in fast motion); the frames between are rebuilt from its last
    // answer along the game's vectors (nr_frame_reuse.hpp). Not a history setting: the stage keeps its histories.
    bool frame_reuse = false;
    // NRFrameReuseMode: 0 bidirectional (the frames between from the answers before and after them, shown two frames late),
    // 1 unidirectional, split (from the answers before only, no picture delay; the network split over the frames), 2
    // unidirectional, single-frame (the same, the network whole on its frame); NRFrameReuseFrames: the frames reused after
    // each NR frame (unidirectional: 1..7, NR on 1 frame of frames + 1)
    uint32_t frame_reuse_mode = 0;
    uint32_t frame_reuse_frames = 1;
    // NRFrameReusePacing: unidirectional, unsplit (mode 2) only - the presents held so every frame reaches the screen at the
    // same interval (nr_asi_main.cpp namespace pace; Linux)
    bool frame_reuse_pacing = true;
};
inline uint32_t stack_passes(const Settings& s) {
    if (s.passes_mode == 1u) return 1u;
    const uint32_t most = s.unlock_passes ? kMaxUnlockedPasses : 4u;
    return s.passes < 1u ? 1u : s.passes > most ? most : s.passes;
}

// Unidirectional, split frame reuse with a stack (Passes legacy above 1; nr_pe_session.cpp, the D3D12 Direct backend): pass 1
// reused - its network in parts over the reused frames in an activation arena of its own, its change carried - and passes 2..
// whole on every shown frame. (Unsplit carries the whole stack, as Bidirectional: every pass whole on its frame inside the
// frame reuse stage.) The stage run as pass 1 alone, and as passes 2.. alone: their pass k is the stack's pass
// k + 1 (its controls - "Same as pass 1" still naming pass 1 -, its strengths); the debug view on the stack's last pass only.
inline bool uni_stacked(const Settings& s) { return s.frame_reuse && s.frame_reuse_mode == 1u && stack_passes(s) > 1u; }
inline Settings first_pass_settings(Settings s) {
    s.passes = 1;
    s.debug_view = 0;
    return s;
}
inline Settings rest_pass_settings(const Settings& s) {
    Settings r = s;
    r.passes = stack_passes(s) - 1u;
    // pass 2's controls as its pass 1's (its Intensity always its own; the rest pass 1's while it follows pass 1)
    r.intensity = s.pass_intensity[0];
    if (!s.pass_follow[0]) {
        r.style = s.pass_style[0]; r.local_tone = s.pass_local_tone[0]; r.local_structure = s.pass_local_structure[0];
        r.skin_structure = s.pass_skin_structure[0]; r.auto_mask = s.pass_auto_mask[0];
    }
    r.transfer_strength = s.pass_transfer[0]; r.color_strength = s.pass_color[0];
    // its passes 2, 3, 4.. = the stack's 3, 4, 5.. (index 2: the stack's 4 and later), pass 1's controls named outright
    for (uint32_t i = 0; i < 3; ++i) {
        const uint32_t o = i + 1 < 2 ? i + 1 : 2;
        const bool own = !s.pass_follow[o];
        r.pass_follow[i] = false;
        r.pass_intensity[i] = s.pass_intensity[o];
        r.pass_style[i] = own ? s.pass_style[o] : s.style;
        r.pass_local_tone[i] = own ? s.pass_local_tone[o] : s.local_tone;
        r.pass_local_structure[i] = own ? s.pass_local_structure[o] : s.local_structure;
        r.pass_skin_structure[i] = own ? s.pass_skin_structure[o] : s.skin_structure;
        r.pass_auto_mask[i] = own ? s.pass_auto_mask[o] : s.auto_mask;
        r.pass_transfer[i] = s.pass_transfer[o]; r.pass_color[i] = s.pass_color[o];
    }
    return r;
}

// RenoDX's ComputeNrWorkingResolution: the network's extent for a frame of `reference` size whose guides
// (depth, motion vectors) are `guide` size.
void working_resolution(const Settings& s, uint32_t reference_width, uint32_t reference_height, uint32_t guide_width,
                        uint32_t guide_height, uint32_t* nr_width, uint32_t* nr_height);
// NRSpatialCompression's layout of a frame W x H whose network would otherwise run at ow x oh (working_resolution):
// the packed network extent and the mapping the _fov programs read (linux/shaders/renodx/fov_map.hlsli: FovA..FovF).
// Inactive: compression off, or nothing to compress (both work extents 100 %). Values outside their ranges are brought
// into them (the band inside the frame and its work area, the shift within what the sides leave, every side with
// periphery at least one network pixel of it).
struct SpatialLayout {
    bool active = false;
    uint32_t model_w = 0, model_h = 0;
    float fov[24] = {};
    std::string signature;   // settings, frame and ordinary extent (a change makes a new stage)
};
SpatialLayout spatial_layout(const Settings& s, uint32_t W, uint32_t H, uint32_t ow, uint32_t oh);

// RenoDX's kContractDebounceFrames: a working resolution the game's guides change to is taken once it has held
// this many frames (a settings change is taken at once).
inline constexpr uint32_t kContractDebounceFrames = 30;

struct StageConfig {
    std::string shaders;              // the directory holding renodx_*.spv
    uint32_t width{}, height{};       // the frame
    uint32_t nr_width{}, nr_height{}; // the network's extent (the proxy and its answer)
    // The most the frame and the network's extent may be (a dynamic resolution's range; 0: width / height ...): the stage's
    // images are made at these, and resize() moves the extents inside them without a new stage
    uint32_t cap_width{}, cap_height{}, cap_nr_width{}, cap_nr_height{};
    // NRSpatialCompression: the packed grid (nr_width x nr_height = its model extent); inactive: the ordinary one
    SpatialLayout spatial{};
    VkFormat frame_format = VK_FORMAT_UNDEFINED;
    // The game marked its colour as HDR (DLSS IsHDR). Decides R10G10B10A2 (PQ or SDR) and promotes an
    // 8-bit frame, as RenoDX's FrameHdrMode does; a float frame is linear light either way.
    bool hdr_flag = false;
    // The Present hook point (the ReShade routes): the frame's encoding as RenoDX's Present path decides it -
    // 1 SDR (legacy codec), 2 HDR10 (PQ over BT.2020, absolute), 3 scRGB (linear, 80 nits = 1.0, absolute). 0: the
    // DLSS output path, decided by the format and hdr_flag.
    uint32_t present = 0;
    // The settings at creation: NRSourceEncoding / NRLinearUnitNits decide relative or absolute units, which a stage
    // keeps for its life (a change between them takes a new stage, made with the new settings).
    Settings settings{};
    // Local patch (OptiScaler's person protection): the format of StageFrame::first, the image that takes pass 1's
    // result; UNDEFINED makes no room for it. Stage::exports_first says whether this GPU can write it.
    VkFormat first_format = VK_FORMAT_UNDEFINED;
};

struct StageFrame {
    bool fast_motion_available = true;   // A bound neutral texture is not a provider for temporal fast passes.
    ColourFrame colour;     // read
    ColourFrame output;     // written; may be the same image as `colour`
    bool reset = false;     // DLSSNR.Reset
    bool after_upscale = true;
    // The game's motion vectors, for Detail stability: the region (x, y, motion.width/height) of the
    // texture and the scale that turns a texel into normalised screen units (EngineFrame's convention).
    ColourFrame motion;
    uint32_t motion_x = 0, motion_y = 0;
    float motion_scale_x = 0.0f, motion_scale_y = 0.0f;
    // The game's depth (Passes (fast) Interleaved's disocclusion test and vector dilation, research): its region (x, y,
    // depth.width/height) and whether nearer is larger (inverted). No image: none.
    ColourFrame depth;
    uint32_t depth_x = 0, depth_y = 0;
    bool depth_inverted = false;
    // The runtime grades Natural / Cinematic after its post block (Runtime::style_grade_active): Interleaved then grades
    // its own composition the same way.
    bool style_grade = false;
    // and in closed form (Runtime::style_grade_accelerated, [Network] Style Grade Acceleration)
    bool style_grade_accel = false;
    // The game's exposure as DLSS was given it (RenoDX's feed v2): the exposure texture (texel 0,0 is read),
    // DLSS.Pre.Exposure and DLSS.Exposure.Scale, and whether the game created its DLSS with AutoExposure
    // (then the texture is not used). No image: there is none.
    ColourFrame exposure;
    float pre_exposure = 1.0f, exposure_scale = 1.0f;
    bool auto_exposure = false;
    // Whether the game's create flags were seen (auto_exposure means something). Unseen is no evidence for the
    // texture, and Auto keeps the content meter (RenoDX's "any absent or ambiguous signal keeps v1").
    bool create_flags_known = true;
    // [Preprocess] with this mode (docs: the RenoDX-style option and Preprocess): on HDR its forward half runs before
    // RenoDX's encode and RenoDX's N/P resolve takes it out again; on SDR, whose answer RenoDX takes whole, its own
    // undo runs on the answer. Its exposure, when on, replaces RenoDX's divisor (1); its curve, when set, RenoDX's.
    Preprocess preprocess{};
    // The Present hook point: the HDR diffuse white in nits (RenoDX's: NRPresentWhiteNits, a RenoDX mod's Game
    // Brightness, the Windows SDR content level, NRDiffuseWhiteNits).
    float present_white_nits = 203.0f;
    // Local patch: with StageConfig::first_format, an image of it at the frame's extent (GENERAL, TRANSFER_DST) that
    // takes pass 1's result in the frame's own encoding, as the output would be with one pass; with NR off, the
    // frame as it goes out. Read back with Stage::first_written.
    VkImage first = VK_NULL_HANDLE;
};

class Stage {
public:
    Stage(const HostDevice&, const StageConfig&);
    ~Stage();
    bool recordings_done() const;
    Stage(const Stage&) = delete;
    Stage& operator=(const Stage&) = delete;

    // The settings for the next frame (read once per frame).
    void set(const Settings&);
    // A dynamic resolution: the frame's and the network's extents for the next frames, inside the capacity the stage was made
    // for (StageConfig::cap_*) - its images and histories stay (the look's history read through the size it was written at).
    // False: outside it, or the packed grid (NRSpatialCompression) - a new stage.
    bool resize(uint32_t width, uint32_t height, uint32_t nr_width, uint32_t nr_height);
    // 0 SDR (legacy codec), 1 linear HDR, 2 PQ: what this frame format and flag resolve to.
    uint8_t hdr_mode() const;

    // The network for one pass of the stack: reads `proxy`, writes its answer into `neural` (both
    // StageConfig::nr_width x nr_height, RGBA16F); `reset` restarts that pass's history.
    using Network = std::function<void(uint32_t pass, const ColourFrame& proxy, const ColourFrame& neural, bool reset)>;
    // The frame through every pass of the stack (Settings::passes) into StageFrame::output. Returns how many passes
    // ran the network (0: NR off, or every pass at zero strength - the frame copied through as it is).
    uint32_t record(VkCommandBuffer, const StageFrame&, const Network&);
    // Local patch: whether StageFrame::first can be written (blits from the stage's result format and the frame's into
    // StageConfig::first_format), and whether the last record wrote it.
    bool exports_first() const;
    bool first_written() const;
    // record() with the stage going on in another recording after a network call: the callback is handed the recording
    // in use and returns the one to go on in (NRFrameReuse's even frames: the network split over two recordings).
    using Continuation = std::function<VkCommandBuffer(VkCommandBuffer)>;
    uint32_t record_split(VkCommandBuffer, const StageFrame&, const Network&, const Continuation&);
    // What this stage's recording uses lives (gpu::Uses) with the recording made now as well.
    void touch_submission();
    // Inside a Network call: the motion vectors that pass's history needs, when they are not the frame's own
    // (Interleaved: a slot's history is several frames old) - `use` false: the frame's own. Normalised backward
    // vectors at the network's size, scale 1, region at the origin.
    // `history` (when its image is set): the history that pass is to read (EngineFrame::history), with the frame's
    // own vectors.
    // raw: run this pass's network without its Intensity compose and Style grade (Intensity 1, the grade off; the Style
    // stays - it is also the network's own input) - the stage applies the pass's Intensity and grade itself
    // depth (when its image is set): the depth to use (NRSpatialCompression: the game's on the packed grid, region at
    // the origin) - the network's grid is packed, and its motion (`use`) is too
    struct NetworkMotion { bool use = false; ColourFrame motion; ColourFrame history; bool raw = false; ColourFrame depth; };
    NetworkMotion network_motion() const;

    // What the last record() decided about the frame, for the menus' engine-data panel.
    struct Facts {
        float fast_passes = 0.f;
        bool motion = false, fast_fallback = false;
        bool interleaved = false;   // Passes (fast) Interleaved ran
        uint8_t il_missing = 0;     // Interleaved chosen but cannot run: 1 no motion vectors
        uint8_t hdr_mode = 0;        // 0 SDR, 1 linear HDR, 2 PQ
        bool absolute = false;       // absolute units: the frame's own nits, no divisor
        bool prep_exposure = false;  // [Preprocess]'s exposure replaced the divisor
        int feed = -1;               // the divisor's feed: -1 none (SDR, absolute, Preprocess), 0 the content meter,
                                     // 1 the game's exposure texture, 2 fixed 1
        int exposure_texture = -1;   // -1 not looked at, 0 none, 1 readable, 2 not a format the feed reads
        // The divisor the encode applied to the linear frame (the scale texel's .r, read back every 32nd frame a few
        // frames late); 0 not known (SDR, absolute units, not read yet).
        float divisor = 0.f;
        bool spatial = false;        // NRSpatialCompression: the network ran on the packed grid (its extent: nr_*)
        uint32_t nr_width = 0, nr_height = 0;
    };
    Facts facts() const;

private:
    struct Impl;
    uint32_t record_impl(VkCommandBuffer, const StageFrame&, const Network&, const Continuation&);
    std::unique_ptr<Impl> impl_;
};

// How a frame's values read, as the stage reads them (NRSourceEncoding, else the format and the game's HDR flag): for an
// NR screenshot of a frame that is not the presented one. mode 0 display codes, 1 linear light, 2 PQ; unit_nits = the
// nits of 1.0 for absolute linear units (NRLinearUnitNits), 0 for relative ones (no nits known).
struct FrameUnits {
    uint8_t mode = 0;
    float unit_nits = 0.f;
};
FrameUnits frame_units(const Settings& s, VkFormat format, bool hdr_flag);

}  // namespace nr::renodx
