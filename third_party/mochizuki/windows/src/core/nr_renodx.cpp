// RenoDX-style processing: see nr_renodx.hpp.
//
// The host logic below follows the RenoDX DLSS5 add-on v8.5.0-rc10 (PEQHUB/RenoDX-DLSS5-Generic,
// MIT, renodx/LICENSE) line for line where it decides what the shaders are given: dlssnr.hpp
// FrameHdrMode, InterpretSourceUnits, V6EncodingConstant, V6DarkGate, FrameDisplayCodec,
// FramePedestalRemoval, FrameCodecDivisor, MakeV6Constants, PlanFrameScale, RunBlackLevelRestore,
// LookSettingsSnapshot, PlanLookHistory and FinishLookPass, look_stage.hpp Settings / Constants /
// MakeConstants / RecordCompose / RecordUpsample, ChainActive, and the dispatch order of its D3D12 after path
// (ProcessInline: the stack loop, RunLookStage, the write-back). codec_gain.hpp is
// included as it is. The shaders are RenoDX's, compiled for Vulkan as RenoDX compiles them.
#include "nr_path_u8.hpp"
#include "nr_renodx.hpp"
#include "nrvk.hpp"   // nrvk::blit
#include "nr_gpu_completion.hpp"
#include "nr_log.hpp"
#include "nr_vram_tag.hpp"
#include "nr_wilsjo2.hpp"   // spatial_detail: the peripheral compression's layout (inline)
#include "renodx/codec_gain.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <map>
#include <set>
#include <stdexcept>
#include <vector>

namespace nr::renodx {
namespace {

namespace codec = ::renodx::dlss5::codec;

void check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) throw std::runtime_error(std::string("RenoDX stage: ") + what + " " + std::to_string(r));
}

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---- RenoDX host logic (dlssnr.hpp), on a Settings value instead of its globals ------------------

// InferHdrMode / FrameHdrMode, on Vulkan formats.
uint8_t infer_hdr_mode(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_R32G32B32A32_SFLOAT:
        case VK_FORMAT_R32G32B32_SFLOAT:
        case VK_FORMAT_R16G16B16_SFLOAT:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
            return 1;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
            return 2;
        default:
            return 0;
    }
}
uint8_t frame_hdr_mode(VkFormat f, bool hdr_flag) {
    if (hdr_flag) return std::max<uint8_t>(infer_hdr_mode(f), 1u);
    if (f == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || f == VK_FORMAT_A2R10G10B10_UNORM_PACK32) return 0;
    return infer_hdr_mode(f);
}

codec::SourceUnits interpret_source_units(const Settings& s, uint8_t hdr_mode) {
    codec::SourceUnits units;
    uint8_t choice = 0;
    if (s.source_encoding != 0u) choice = uint8_t(s.source_encoding);
    else if (hdr_mode == 2u) choice = 3u;
    else if (hdr_mode == 1u) choice = 2u;
    switch (choice) {
        case 1u: units.encoding = codec::Encoding::Sdr; break;
        case 2u: units.encoding = codec::Encoding::Linear; break;
        case 3u: units.encoding = codec::Encoding::Pq; units.absolute = true; units.unit_nits = 10000.f; break;
        default: units.encoding = codec::Encoding::Linear; break;
    }
    if (units.encoding == codec::Encoding::Linear && s.linear_unit_nits > 0.f) {
        units.absolute = true;
        units.unit_nits = s.linear_unit_nits;
    }
    return units;
}

uint32_t v6_encoding_constant(const codec::SourceUnits& u) {
    switch (u.encoding) {
        case codec::Encoding::Pq: return u.bt2020 ? 4u : 2u;
        case codec::Encoding::Sdr: return 3u;
        default: return 1u;
    }
}

float v6_dark_gate(const codec::SourceUnits& u) {
    return u.absolute && u.unit_nits > 0.f ? 1.f / u.unit_nits : 0.005f;
}

bool frame_display_codec(const Settings& s, uint8_t hdr_mode, const codec::SourceUnits& u) {
    if (hdr_mode == 0) return false;
    if (s.codec_mode == 3u) return true;
    if (s.codec_mode == 2u) return !(u.absolute && u.unit_nits > 0.f);
    return false;
}

bool frame_pedestal_removal(const Settings& s, uint8_t hdr_mode, const codec::SourceUnits& u) {
    if (s.display_pedestal == 0u) return false;   // NRDisplayPedestal Off (the default): never, whatever the codec
    if (!frame_display_codec(s, hdr_mode, u)) return true;
    if (s.display_pedestal == 1u) return true;
    return u.absolute && u.unit_nits > 0.f;
}

float frame_codec_divisor(const Settings& s, uint8_t hdr_mode, const codec::SourceUnits& u) {
    if (hdr_mode == 0) return 1.f;
    if (!u.absolute || !(u.unit_nits > 0.f)) return 0.f;
    if (frame_display_codec(s, hdr_mode, u))
        return codec::DisplayAnchorLinear(u, s.proxy_anchor_nits, s.diffuse_white_nits);
    if (s.codec_mode == 1u) return codec::AnchoredDivisor(s.proxy_anchor_nits, u);
    return u.encoding == codec::Encoding::Pq
        ? codec::ClassicPqDivisor(s.diffuse_white_nits, s.paper_white_scale, s.pq_calibration)
        : codec::ClassicLinearDivisor(s.paper_white_scale);
}

// cbuffer CodecConstants of v6_common.hlsli (V6CodecConstants).
struct V6Constants {
    uint32_t width, height, source_width, source_height, source_base_x, source_base_y;
    uint32_t proxy_width, proxy_height, neural_width, neural_height;
    float divisor, pedestal_cap, transfer_strength, color_strength;
    uint32_t encoding;
    float dark_gate;
    uint32_t curve;
    float pedestal_gate, slew_stops, snap_now, chroma_clamp_stops, release_stops;
    uint32_t governor_mode, transfer_mode;
    float highlight_guard_stops;
    uint32_t dark_gate_mode;
    uint32_t padding[2];
};
static_assert(sizeof(V6Constants) == 28 * 4);
// The _prep builds' cbuffer (v6_common.hlsli under NR_PREP_RESOLVE): dwords 26 / 27 (V6Constants::padding) carry
// [Preprocess]'s curve and its input scale, then its contrast and saturation.
struct V6PrepConstants {
    V6Constants v;
    float contrast, saturation;
    float floor;   // prep_floor()
};
static_assert(sizeof(V6PrepConstants) == 31 * 4);

// PrepBackward(float3(1/1024)).y of linux/shaders/renodx-prep/prep_resolve.hlsli (prep_math.glsl's backward()
// without the gain) on the CPU: the resolve's floor behind [Preprocess]'s curve, the same for every pixel.
float prep_floor(uint32_t curve, float k, float contrast, float saturation) {
    const float y = 1.0f / 1024.0f;
    float v[3] = {y, y, y};
    auto each = [&](float (*f)(float)) { for (float& c : v) c = f(c) / k; };
    switch (curve) {
        case 1: {   // neutral: below its start the identity (1/1024 always is)
            for (float& c : v) c /= k;
            break;
        }
        case 2: each([](float c) { c = std::min(c, 0.9999f); return c / (1.0f - c); }); break;
        case 3: each([](float c) {
            const float A = 0.15f, B = 0.50f, C = 0.10f, D = 0.20f, E = 0.02f, F = 0.30f;
            auto h1 = [&](float x) { return ((x * (A * x + C * B) + D * E) / (x * (A * x + B) + D * F)) - E / F; };
            const float t = std::min(c * h1(11.2f) + E / F, 0.999f);
            const float qa = A * (1.0f - t), qb = C * B - B * t, qc = D * E - D * F * t;
            return std::max((-qb + std::sqrt(std::max(qb * qb - 4.0f * qa * qc, 0.0f))) / (2.0f * qa), 0.0f);
        }); break;
        case 4: each([](float c) {   // gt's toe (1/1024 < m): Newton on t = x / m, as gt_inv1
            const float m = 0.22f, cc = 1.33f;
            float t = std::pow(std::max(c, 0.0f) / m, 1.0f / cc);
            for (int i = 0; i < 4; ++i) {
                const float s = t * t * (3.0f - 2.0f * t), ds = 6.0f * t * (1.0f - t), tc = std::pow(t, cc);
                const float g = tc * (1.0f - s) + t * s - c / m;
                const float dg = cc * std::pow(std::max(t, 1e-20f), cc - 1.0f) * (1.0f - s) - tc * ds + s + t * ds;
                t = std::clamp(t - g / std::max(dg, 1e-6f), 0.0f, 1.0f);
            }
            return m * t;
        }); break;
        case 5: each([](float c) {
            c = std::min(c, 0.9999f);
            const float qa = 2.51f - 2.43f * c, qb = 0.03f - 0.59f * c, qc = -0.14f * c;
            return std::max((-qb + std::sqrt(std::max(qb * qb - 4.0f * qa * qc, 0.0f))) / (2.0f * qa), 0.0f);
        }); break;
        case 6: {   // agx: inverse(AGX_OUT) = AGX_IN, the sigmoid's inverse, exp2, inverse(AGX_IN) = AGX_OUT
            static const float in[3][3] = {{0.842479062253094f, 0.0423282422610123f, 0.0423756549057051f},
                                           {0.0784335999999992f, 0.878468636469772f, 0.0784336f},
                                           {0.0792237451477643f, 0.0791661274605434f, 0.879142973793104f}};
            static const float out[3][3] = {{1.19687900512017f, -0.0528968517574562f, -0.0529716355144438f},
                                            {-0.0980208811401368f, 1.15190312990417f, -0.0980434501171241f},
                                            {-0.0990297440797205f, -0.0989611768448433f, 1.15107367264116f}};
            auto sig = [](float x) { const float x2 = x * x, x4 = x2 * x2;
                return 15.5f * x4 * x2 - 40.14f * x4 * x + 31.96f * x4 - 6.868f * x2 * x + 0.4298f * x2 + 0.1191f * x - 0.00232f; };
            auto dsig = [](float x) { const float x2 = x * x, x4 = x2 * x2;
                return 93.0f * x4 * x - 200.7f * x4 + 127.84f * x2 * x - 20.604f * x2 + 0.8596f * x + 0.1191f; };
            const float g = std::pow(y, 1.0f / 2.2f);
            float u[3] = {}, w[3] = {};
            for (int col = 0; col < 3; ++col) for (int r = 0; r < 3; ++r) u[r] += in[col][r] * g;
            for (float& c : u) {
                c = std::clamp(c, sig(0.0f), sig(1.0f));
                float lo = 0.0f, hi = 1.0f;
                for (int i = 0; i < 8; ++i) { const float mid = 0.5f * (lo + hi); if (sig(mid) < c) lo = mid; else hi = mid; }
                float x = 0.5f * (lo + hi);
                for (int i = 0; i < 3; ++i) x = std::clamp(x - (sig(x) - c) / dsig(x), lo, hi);
                c = std::exp2(x * (4.026069f + 12.47393f) - 12.47393f);
            }
            for (int col = 0; col < 3; ++col) for (int r = 0; r < 3; ++r) w[r] += out[col][r] * u[col];
            for (int i = 0; i < 3; ++i) v[i] = w[i] / k;
            break;
        }
        case 7: {   // v6_encode's toe; the floor is below the shoulder.
            const float b = y - 0.014f - 0.001f;
            const float root = std::sqrt(b * b + 4.0f * y * 0.001f);
            for (float& c : v) c = 2.0f * y * 0.001f / (root - b);
            break;
        }
        // 8: the classic codec's shoulder is the identity at the floor.
        default: break;
    }
    if (saturation != 1.0f) {
        const float l = 0.2126f * v[0] + 0.7152f * v[1] + 0.0722f * v[2];
        for (float& c : v) c = l + (c - l) / saturation;
    }
    if (contrast != 1.0f)
        for (float& c : v) c = 0.18f * std::pow(std::max(c, 0.0f) / 0.18f, 1.0f / contrast);
    return std::max(v[1], 1e-8f);
}

struct Frame6 {   // the frame's snapshots (ProcessInline): one divisor, encoding, gate and cap
    uint8_t hdr_mode{};
    codec::SourceUnits units;
    float divisor{}, cap{}, gate{};
    uint32_t encoding{};
};

V6Constants make_v6(const Settings& s, const Frame6& f, uint32_t w, uint32_t h, uint32_t sw, uint32_t sh,
                    uint32_t pw, uint32_t ph, uint32_t nw, uint32_t nh, float transfer, float color, float chroma,
                    bool ratio_resolve = false) {
    V6Constants c{};
    c.width = w; c.height = h; c.source_width = sw; c.source_height = sh;
    c.proxy_width = pw; c.proxy_height = ph; c.neural_width = nw; c.neural_height = nh;
    c.divisor = f.divisor; c.pedestal_cap = f.cap;
    c.transfer_strength = transfer; c.color_strength = color;
    c.encoding = f.encoding; c.dark_gate = f.gate;
    c.curve = ratio_resolve || frame_display_codec(s, f.hdr_mode, f.units) ? 1u : s.neural_floor_guard ? 2u : 0u;
    c.pedestal_gate = frame_pedestal_removal(s, f.hdr_mode, f.units) ? 1.f : 0.f;
    c.chroma_clamp_stops = chroma;
    c.transfer_mode = s.transfer_mode;
    c.highlight_guard_stops = s.style_highlight_guard;
    c.dark_gate_mode = s.display_pedestal == 3u ? 0u : s.display_pedestal;   // the shaders' modes: 0 auto, 1 always, 2 smooth
    return c;
}

// The legacy cbuffer (legacy_common.hlsli, BindCodec's 20 dwords).
struct LegacyConstants {
    uint32_t size[2], source_size[2], source_base[2], proxy_size[2], neural_size[2];
    float paper_white_scale, transfer_strength, color_strength;
    uint32_t hdr;
    float diffuse_white_nits;
    float unread;
    float padding[4];
};
static_assert(sizeof(LegacyConstants) == 80);

// FeedSource (dlssnr.hpp): where a relative-HDR frame's NR input scale comes from.
enum Feed : uint32_t { kFeedV1 = 0, kFeedTexture = 1, kFeedFixed = 2 };

// The governor's per-stream state (NormStream) and PlanFrameScale.
struct NormStream {
    bool primed = false;
    uint32_t feed = kFeedV1;
    int64_t last_ns = 0, last_reset_ns = 0;
};
constexpr int64_t kNormResetQuietNs = 250'000'000;

struct ScalePlan {
    uint32_t governor[5] = {};   // slew_stops .. governor_mode
    bool guarded = false;        // Auto's texture feed, range-guarded against v1
    bool v2_snap = false;        // v6_exposure_scale's SnapNow
};
uint32_t bits(float v) { uint32_t u; std::memcpy(&u, &v, 4); return u; }

// SelectFeed: v2 needs positive evidence (a readable exposure texture on a stream without AutoExposure).
uint32_t select_feed(const Settings& s, uint8_t hdr_mode, const codec::SourceUnits& u, bool readable, bool auto_flag) {
    if (hdr_mode == 0 || u.absolute || u.encoding == codec::Encoding::Sdr || s.feed_mode == 1u) return kFeedV1;
    if (s.feed_mode == 2u) return readable ? kFeedTexture : kFeedFixed;
    return readable && !auto_flag ? kFeedTexture : kFeedV1;
}

ScalePlan plan_frame_scale(const Settings& s, NormStream& stream, bool frame_reset, uint32_t feed, bool epoch) {
    ScalePlan plan;
    const uint32_t mode = s.norm_governor == 2u && s.norm_cut_aware ? 3u : s.norm_governor;
    const bool stable = mode >= 2u, cut_aware = mode >= 3u;
    const int64_t now = now_ns();
    bool reset_snap = !stable && frame_reset;
    if (cut_aware && frame_reset) {
        reset_snap = stream.last_reset_ns == 0 || now - stream.last_reset_ns >= kNormResetQuietNs;
        stream.last_reset_ns = now;
    }
    // The reset-epoch snap of modes 0/1: RenoDX's epoch advances on every history reset it requests - a kHistory
    // setting's change, the area-input crossing, a feature recreate (NR turned on again, a kRecreate setting) -
    // here `epoch` (Impl::recreate or Impl::history_reset).
    const bool prime = !stream.primed, feed_change = stream.primed && stream.feed != feed;
    const bool snap = prime || reset_snap || feed_change || (!stable && epoch);
    stream.primed = true;
    stream.feed = feed;
    const float frame_seconds = stream.last_ns != 0
        ? std::clamp((now - stream.last_ns) / 1e9f, cut_aware ? 0.f : 1.f / 240.f, 0.1f)
        : 1.f / 60.f;
    stream.last_ns = now;
    const float attack = stable ? s.norm_attack_stops * frame_seconds : s.norm_slew_stops;
    const float release = stable ? s.norm_release_stops * frame_seconds : 0.f;
    plan.governor[0] = bits(mode == 0u ? 0.f : attack);
    plan.governor[1] = bits(snap ? 1.f : 0.f);
    plan.governor[3] = bits(release);
    plan.governor[4] = mode;
    plan.guarded = feed == kFeedTexture && s.feed_mode == 0u;
    // v6_exposure_scale's snap leaves out cut-aware's Reset re-prime, which is v1's.
    plan.v2_snap = prime || feed_change || (reset_snap && !cut_aware);
    return plan;
}

// ---- Preprocess on this path (renodx_prep.comp): its push block and the curve anchors of prep_math.glsl ------
struct PrepPush {
    uint32_t w, h, mode, flags, curve;
    float bias, contrast, saturation, k, cap;
    float dt;
    float divisor;   // kPrepNormalise: RenoDX's divisor, 0 = its 1x1 scale texel
};
// renodx_prep_fused.spv's push block (RenoDX's SDR encode and decode folded into Preprocess's passes)
struct PrepFusedPush {
    PrepPush p;
    float color_strength;   // legacy_decode's ColorStrength
};
enum : uint32_t { kPrepAuto = 1, kPrepRestore = 4, kPrepReset = 8, kPrepLinear = 16, kPrepNormalise = 32, kPrepRatio = 64,
                  kPrepApart = 128, kPrepRecompute = 256 };
// nr_runtime.cpp kPrepAnchor: each curve's input scale that leaves mid grey where it was.
constexpr float kPrepAnchor[7] = {1.0f, 1.0f, 1.2195122f, 2.9275228f, 1.0052344f, 0.7231708f, 0.8083602f};

// ---- look_stage.hpp ----------------------------------------------------------------------------------
namespace look {
constexpr uint32_t kFlagBands = 1u << 0, kFlagTemporal = 1u << 1, kFlagMotion = 1u << 2,
                   kFlagTemporalDetail = 1u << 3, kFlagTransport = 1u << 4, kFlagRefLinear = 1u << 5,
                   kFlagHistoryValid = 1u << 6, kFlagRangeConfidence = 1u << 7;
// (ours, the _fov programs' transport: NRLookUpsample Classic on the packed grid - bilinear, no guide)
constexpr uint32_t kFlagFovBilinear = 1u << 16;
constexpr float kHistoryMaxGapSeconds = 0.25f;
constexpr uint32_t kUpsampleAuto = 0, kUpsampleEdgeAware = 1, kUpsampleClassic = 2, kUpsampleAreaInput = 3;
constexpr float kAreaEncode = 1.f;   // legacy_encode's Padding.x: the area footprint instead of a point
constexpr float kDetailStabilityAlpha = 0.15f;   // dlssnr.hpp defaults::kDetailStabilityAlpha

struct Constants {
    uint32_t size[2], nr_size[2], full_size[2], flags, mode;
    float strength, brighten, darken, max_brighten, max_darken, colour, hue, max_colour, shadows, midtones,
        highlights, tone, detail, halo;
    uint32_t radius;
    float alpha, motion_scale[2];
    uint32_t motion_base[2], motion_grid[2];
    float gf_eps, halo_bright;
    uint32_t min_radius, mid_radius, padding;
};
static_assert(sizeof(Constants) == 35 * 4);

struct Settings {
    float strength = 1.f, brighten = 1.f, darken = 1.f, max_brighten = 0.f, max_darken = 0.f, colour = 1.f,
          hue = 1.f, max_colour = 0.f, shadows = 1.f, midtones = 1.f, highlights = 1.f, tone = 1.f, detail = 1.f,
          halo = 0.f, halo_bright = 0.f, detail_radius = 1.f;
    uint32_t stabilize = 0;
    float stabilize_ms = 60.f;
    bool stabilize_detail = false;
    float stabilize_alpha = 0.f;
    uint32_t upsample = 0;
};

bool gains_neutral(const Settings& s) {
    return s.strength == 1.f && s.brighten == 1.f && s.darken == 1.f && s.max_brighten <= 0.f && s.max_darken <= 0.f &&
           s.colour == 1.f && s.hue == 1.f && s.max_colour <= 0.f && s.shadows == 1.f && s.midtones == 1.f &&
           s.highlights == 1.f && s.tone == 1.f && s.detail == 1.f && s.halo <= 0.f && s.halo_bright <= 0.f;
}
bool bands_wanted(const Settings& s) {
    return s.tone != 1.f || s.detail != 1.f || s.halo > 0.f || s.halo_bright > 0.f ||
           (s.stabilize != 0 && s.stabilize_alpha <= 0.f);
}
bool dispatched(const Settings& s, bool transport) { return !gains_neutral(s) || s.stabilize != 0 || transport; }
bool transport_wanted(const Settings& s, uint32_t nw, uint32_t nh, uint32_t fw, uint32_t fh) {
    return s.upsample != kUpsampleClassic && nw <= fw && nh <= fh && (nw != fw || nh != fh);
}

struct Frame {
    uint32_t nr_width = 0, nr_height = 0, full_width = 0, full_height = 0;
    bool reference_linear = false, transport = false;
    float frame_seconds = 1.f / 60.f;
    bool history_valid = false, motion = false;
    float motion_scale[2] = {0.f, 0.f};
    uint32_t motion_base[2] = {0, 0}, motion_grid[2] = {1, 1};
};

uint32_t band_radius(const Settings& s, uint32_t nr_height) {
    const float half_pixels = s.detail_radius * 0.01f * float(nr_height) * 0.5f;
    return std::clamp(uint32_t(std::lround(half_pixels)), 1u, 64u);
}

Constants make_constants(const Settings& s, const Frame& f) {
    Constants c{};
    c.size[0] = f.nr_width; c.size[1] = f.nr_height;
    c.nr_size[0] = f.nr_width; c.nr_size[1] = f.nr_height;
    c.full_size[0] = f.full_width; c.full_size[1] = f.full_height;
    const bool temporal = s.stabilize != 0;
    c.flags = (bands_wanted(s) ? kFlagBands : 0u) | (temporal ? kFlagTemporal : 0u) |
              (temporal && s.stabilize == 2u && f.motion ? kFlagMotion : 0u) |
              (temporal && s.stabilize_detail ? kFlagTemporalDetail : 0u) | (f.transport ? kFlagTransport : 0u) |
              (f.reference_linear ? kFlagRefLinear : 0u) | (temporal && f.history_valid ? kFlagHistoryValid : 0u) |
              (temporal && s.stabilize_alpha > 0.f ? kFlagRangeConfidence : 0u);
    c.strength = s.strength; c.brighten = s.brighten; c.darken = s.darken;
    c.max_brighten = s.max_brighten; c.max_darken = s.max_darken;
    c.colour = s.colour; c.hue = s.hue; c.max_colour = s.max_colour;
    c.shadows = s.shadows; c.midtones = s.midtones; c.highlights = s.highlights;
    c.tone = s.tone; c.detail = s.detail; c.halo = s.halo; c.halo_bright = s.halo_bright;
    c.radius = band_radius(s, f.nr_height);
    c.min_radius = std::min(c.radius * 4u, 48u);
    c.mid_radius = std::min(c.radius * 6u, 64u);
    c.alpha = s.stabilize_alpha > 0.f ? s.stabilize_alpha
                                      : 1.f - std::exp(-f.frame_seconds / std::max(s.stabilize_ms * 1e-3f, 1e-3f));
    c.motion_scale[0] = f.motion_scale[0]; c.motion_scale[1] = f.motion_scale[1];
    c.motion_base[0] = f.motion_base[0]; c.motion_base[1] = f.motion_base[1];
    c.motion_grid[0] = std::max(f.motion_grid[0], 1u); c.motion_grid[1] = std::max(f.motion_grid[1], 1u);
    c.gf_eps = 0.01f;
    return c;
}

// LookSettingsSnapshot: with NRLookMode off every gain is the identity (Upsampling still applies); Detail
// stability rides on top when the player's own Stabilize is off.
Settings snapshot(const nr::renodx::Settings& s, bool auto_engages) {
    Settings out{};
    out.upsample = s.look_upsample;
    if (s.look_mode) {
        out.strength = s.look_strength; out.brighten = s.look_brighten; out.darken = s.look_darken;
        out.max_brighten = s.look_max_brighten; out.max_darken = s.look_max_darken;
        out.colour = s.look_colour; out.hue = s.look_hue; out.max_colour = s.look_max_colour;
        out.shadows = s.look_shadows; out.midtones = s.look_midtones; out.highlights = s.look_highlights;
        out.tone = s.look_tone; out.detail = s.look_detail; out.halo = s.look_halo; out.halo_bright = s.look_halo_bright;
        out.detail_radius = s.look_detail_radius;
        out.stabilize = s.look_stabilize; out.stabilize_ms = s.look_stabilize_ms;
        out.stabilize_detail = s.look_stabilize_detail;
    }
    if (out.stabilize == 0u && (s.detail_stability == 2u || (s.detail_stability == 0u && auto_engages))) {
        out.stabilize = 2u;
        out.stabilize_detail = true;
        out.stabilize_alpha = kDetailStabilityAlpha;
    }
    return out;
}
}  // namespace look

// ---- Vulkan: images and programs ----------------------------------------------------------------

struct Image {
    VkImage handle{};
    VkDeviceMemory memory{};
    VkImageView view{};
    uint32_t w{}, h{};
    VkFormat format{};
};

// A program: one RenoDX shader, its descriptor layout read from the SPIR-V (binding -> sampled or
// storage image), its push range.
struct Program {
    VkPipeline steps[8]{};   // (Interleaved: a pipeline per step, specialization constant 0)
    VkShaderModule module{};
    VkDescriptorSetLayout dsl{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
    std::map<uint32_t, VkDescriptorType> bindings;
    uint32_t push_bytes{};
    std::string name;
    // NRSpatialCompression's build of the program (renodx_<name>_fov.spv): the packed layout's 96 bytes at this offset
    // of its push constants, after the program's own (0: not one)
    uint32_t fov_at{};
};

std::vector<uint32_t> read_spirv(const std::string& path) {
    std::ifstream f(nr::u8::path(path), std::ios::binary | std::ios::ate);
    if (!f) throw std::runtime_error("RenoDX stage: cannot open " + path);
    const std::streamoff n = f.tellg();
    std::vector<uint32_t> code(size_t(n) / 4);
    f.seekg(0);
    f.read(reinterpret_cast<char*>(code.data()), n);
    if (code.empty() || code[0] != 0x07230203u) throw std::runtime_error("RenoDX stage: not SPIR-V: " + path);
    return code;
}

// Every UniformConstant image variable's binding and whether it is sampled (Sampled = 1) or storage (2), and every
// StorageBuffer variable's (Preprocess's state).
std::map<uint32_t, VkDescriptorType> reflect(const std::vector<uint32_t>& code) {
    std::map<uint32_t, uint32_t> binding_of, pointee, image_sampled;
    std::vector<std::pair<uint32_t, uint32_t>> variables;   // (pointer type, id)
    std::vector<uint32_t> buffers;
    std::vector<std::pair<uint32_t, uint32_t>> uniforms;    // (pointer type, id)
    std::set<uint32_t> buffer_blocks;
    for (size_t i = 5; i < code.size();) {
        const uint32_t op = code[i] & 0xffffu, len = code[i] >> 16;
        if (len == 0) break;
        const uint32_t* w = &code[i];
        if (op == 71 && len >= 4 && w[2] == 33) binding_of[w[1]] = w[3];            // OpDecorate Binding
        else if (op == 71 && len >= 3 && w[2] == 3) buffer_blocks.insert(w[1]);      // OpDecorate BufferBlock
        else if (op == 32 && len >= 4) pointee[w[1]] = w[3];                         // OpTypePointer
        else if (op == 25 && len >= 9) image_sampled[w[1]] = w[7];                   // OpTypeImage
        else if (op == 59 && len >= 4 && w[3] == 0) variables.push_back({w[1], w[2]}); // OpVariable UniformConstant
        else if (op == 59 && len >= 4 && w[3] == 12) buffers.push_back(w[2]);           // OpVariable StorageBuffer
        else if (op == 59 && len >= 4 && w[3] == 2) uniforms.push_back({w[1], w[2]});   // OpVariable Uniform
        i += len;
    }
    // Slang's glsl_460 storage buffers: Uniform variables of a BufferBlock struct.
    for (const auto& [ptr, id] : uniforms) {
        const auto t = pointee.find(ptr);
        if (t == pointee.end() || !buffer_blocks.count(t->second))
            throw std::runtime_error("RenoDX stage: a uniform buffer");
        buffers.push_back(id);
    }
    std::map<uint32_t, VkDescriptorType> out;
    for (uint32_t id : buffers) {
        const auto b = binding_of.find(id);
        if (b != binding_of.end()) out[b->second] = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    for (const auto& [ptr, id] : variables) {
        const auto b = binding_of.find(id);
        const auto t = pointee.find(ptr);
        if (b == binding_of.end() || t == pointee.end()) continue;
        const auto s = image_sampled.find(t->second);
        if (s == image_sampled.end()) throw std::runtime_error("RenoDX stage: a non-image resource");
        out[b->second] = s->second == 1 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    }
    return out;
}

}  // namespace

FrameUnits frame_units(const Settings& s, VkFormat format, bool hdr_flag) {
    const uint8_t hdr = frame_hdr_mode(format, hdr_flag);
    if (s.source_encoding == 1u || (s.source_encoding == 0u && hdr == 0u)) return {0, 0.f};
    const codec::SourceUnits u = interpret_source_units(s, hdr);
    if (u.encoding == codec::Encoding::Pq) return {2, 0.f};
    if (u.encoding == codec::Encoding::Sdr) return {0, 0.f};
    return {1, u.absolute ? u.unit_nits : 0.f};
}

struct Stage::Impl {
    VkDevice device{};
    VkPhysicalDevice physical{};
    VkPhysicalDeviceMemoryProperties mem{};
    // The device enabled pipelineRobustness: the programs are compiled without robust buffer and image access,
    // as the network's (nrvk::Kernel::create); DXVK and vkd3d-proton create the game's device robust.
    bool pipeline_robustness{};
    StageConfig cfg;
    Settings settings;
    uint8_t hdr{};
    codec::SourceUnits units;
    VkDescriptorPool pool{};

    enum P { kLinearize, kAutoscale, kExposureScale, kEncode6, kResolve6, kReduce6, kReduce6Unshaped, kCommit6,
             kCommitExposure, kEncodeL, kDecodeL, kReduceL, kReduceLUnshaped, kApplyL, kCompose, kUpsample, kBand,
             kPrep, kPrepEncode, kResolveCommit6, kDebug,
             // the resolve when [Preprocess] made the proxy (NR_PREP_RESOLVE builds, linux/shaders/renodx-prep/prep_resolve.hlsli)
             kResolve6Prep, kResolveCommit6Prep, kReduce6UnshapedPrep,
             kDecodeReduceL,   // legacy_decode + the black-level reduce in one pass (the SDR frame in place)
             kComposeDecode,   // look_compose + legacy_decode + the reduce (SDR, the network at the frame's extent)
             kStFbIn, kStPrep, kStBox, kStApply,
             kDecodeUpL,   // look_upsample + legacy_decode (SDR, the network below the frame's extent)
             kResolveCommit6Up,   // look_upsample + v6_resolve_commit (HDR, the same)
             kPrepFused,   // Preprocess with RenoDX's SDR encode (mode 3) and decode (mode 4) folded in
             kIl, kIlMv,   // Passes (fast) Interleaved: the slots' increments, the vectors for a slot's older history
             kIl0, kIlPp,   // Interleaved preset 1 (0.0.8.4's method): its own program, its fill's pyramid
             kIlGa, kIl0Ga,   // kIl / kIl0 with the Style grade in closed form ([Network] Style Grade Acceleration)
             kFovGuides,   // NRSpatialCompression: the game's motion vectors and depth on the packed grid
             kHaloFilter,   // Local patch: Settings::halo_filter (halo_filter.comp)
             kIlCarry16, kIlCarry32, kIlCarryR32,   // (a dynamic resolution) last frame's state into a new size (il_carry.comp)
             kCount };
    Program programs[kCount];

    // The stack's ping-pong: HDR resolves pass k into work_a / work_b (k even / odd), SDR decodes into
    // decoded / decoded_alt. The second of each is made when a stack first needs it.
    Image original, work0, work_a, work_b, proxy, neural, look_out, decoded, decoded_alt, block_mean, scale, commit;
    Image up_proxy, up_neural;     // look_upsample's P_up and N'_up at the frame's extent (network below it)
    // original, decoded, look_out, work0, work_a and up_proxy / up_neural are made when a frame first needs them
    // (sticky): reading the frame in place, storing into the output, no look shaping and the frame standing in for work0
    // never touch them. Their formats are kept from the start (in_ok / out_ok compare against them). ph16: a 1x1 RGBA16F
    // stand-in for the binding slots of images not made, slots their programs do not read in that configuration.
    VkFormat frame_fmt = VK_FORMAT_UNDEFINED, decoded_fmt = VK_FORMAT_UNDEFINED;
    // (a dynamic resolution) the extents every image of the stage is made at (StageConfig::cap_*); cfg's are this frame's
    uint32_t capW = 0, capH = 0, capNW = 0, capNH = 0;
    Image ph16;
    void ensure(VkCommandBuffer cmd, Image& im, uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags usage) {
        if (im.handle) return;
        im = make_image(w, h, f, usage);
        init_fresh(cmd);
    }
    Image band_a, band_b, band_max_a, band_max_b;   // the look's bands at half the network's extent, when wanted
    // Preprocess: what the network is shown, made from the pass's running image (HDR) or the kept proxy (SDR),
    // and its meter's state.
    Image work_p, prep_keep;
    VkBuffer prep_state{};
    VkDeviceMemory prep_state_memory{};
    // The engine-data panel's divisor: the scale texel copied here every 32nd recording (host-visible, read by facts()
    // a few frames later; a torn or stale value is only a display).
    VkBuffer probe{};
    VkDeviceMemory probe_memory{};
    float* probe_mapped{};
    VkBuffer unread{};             // a buffer for the look programs' trace slot, which the stage never reads
    VkDeviceMemory unread_memory{};
    bool prep_state_fresh = false, prep_was_on = false;
    Preprocess prep_last{};
    int64_t prep_metered_ns = 0;
    bool area_input = false, area_known = false, history_reset = false;
    // NR was off (NeuralUplift, or every pass at zero strength): turning it on again is RenoDX's RecreateFeatures -
    // its RequestHistoryReset (every history from the start) and the reset-epoch snap of the governor.
    bool recreate = false;
    // Each pass of the stack has its own look history (RenoDX's slot.look_history).
    // (w / h: the NR size it was written at - read through it at another, look_compose's Padding)
    struct History { uint32_t written = 0; bool valid = false, whole_edit = false; int64_t last_ns = 0; uint32_t w = 0, h = 0; };
    // The history's three words a texel: RG32_UINT + R32_UINT (look_common.hlsli DLSSNR_HISTORY_SPLIT).
    struct PassLook { Image history[2], history_z[2]; History hist; };
    std::vector<PassLook> looks;
    uint32_t logged_passes = 1;
    Image motion;                  // the game's motion vectors, copied (region at the origin)
    // NRSpatialCompression: the game's motion vectors (normalised units of the packed grid) and depth on the packed grid,
    // made every frame (renodx_fov_guides.comp); the game's depth copied first when it cannot be sampled where it is
    Image fov_motion, fov_depth, fov_depth_src;
    bool fov_said = false;
    Image st_fineh, st_fbadd, st_d0, st_d1, st_t0, st_t1, st_g0, st_g1, st_f0[2], st_f1[2];
    uint32_t st_cur = 0; bool st_valid = false;
    uint32_t st_lw = 0, st_lh = 0;   // (the logical NR size its history holds; another restarts it)
    // Passes (fast) Interleaved: the encoded frame (Base), every slot's increment (ping-pong: moved from one into the
    // other each frame), the last three frames' vectors at the network's size (pixels) and the composed vector for a
    // slot's history; when each slot last ran.
    static constexpr uint32_t kIlSlots = 8;
    // Both presets keep the usable-increment and depth pyramids. Preset2 also
    // owns the low-frequency display state below; switching presets restarts it.
    Image il_pyr[6], il_dpyr[6];
    uint32_t il_pyr_slots = 0, il_preset = 0;
    // the shown picture's low-frequency correction on the 1/8 grid (il.comp): this frame's (step 6 writes it, step 1 adds
    // it to the answer) and last frame's (step 6 reads it, moved along the vectors); il_lf_valid: last frame's holds one
    Image il_lf[2];
    uint32_t il_lfcur = 0;
    bool il_lf_valid = false;
    Image il_depth[2];   // the game's nearness at the network's size, this frame's and last frame's
    uint32_t il_dcur = 0;
    bool il_graded_last = false;
    int il_grade_form = 0;   // the Style grade's form last said in the log (1 step by step, 2 closed form)
    Image il_tdbg;   // (research NR_IL_DEBUG=2: each test's own answer; 1 x 1 unless that view is on)
    Image il_base, il_base2, il_trust, il_inc[2][kIlSlots], il_ring[3], il_comp, il_hist;
    uint32_t il_cur = 0, il_frame = 0, il_ring_cur = 0, il_last[kIlSlots] = {}, il_slots = 0, il_bcur = 0;
    bool il_valid = false;
    uint32_t il_lw = 0, il_lh = 0;   // (the logical NR size its state holds; another: carried - il_carry)
    uint64_t il_carried = 0, st_carried = 0;
    bool il_depth_const = false;   // (il_depth[il_dcur] holds the constant nearness of a frame without the game's depth)
    Stage::NetworkMotion network_motion;   // what Stage::network_motion() reports inside a Network call
    void ensure_il(VkCommandBuffer cmd, uint32_t lnw, uint32_t lnh, uint32_t slots, uint32_t preset) {
        const uint32_t nw = capNW, nh = capNH;   // (made at the capacity; the logical size below)
        if (preset == 1u) { if (!programs[kIl0].pipeline) load(programs[kIl0], "il0", 96, 0x3Bu); }
        else if (!programs[kIl].pipeline) load(programs[kIl], "il", 96, 0x7Bu);
        if (!programs[kIlPp].pipeline) load(programs[kIlPp], "il_pp", 28);
        if (!programs[kIlMv].pipeline) load(programs[kIlMv], "il_mv", 44);
        const VkImageUsageFlags rw = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        if (il_base.w != nw || il_base.h != nh || il_preset != preset) {
            retire_il(); il_preset = preset;
            il_base = make_image(nw, nh, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
            il_base2 = make_image(nw, nh, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
            il_trust = make_image(nw, nh, VK_FORMAT_R16_SFLOAT, rw);
            static const bool dbg2 = [] { const char* e = std::getenv("NR_IL_DEBUG"); return e && e[0] == '2'; }();
            il_tdbg = dbg2 ? make_image(nw, nh, VK_FORMAT_R16G16B16A16_SFLOAT, rw) : make_image(1, 1, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
            for (Image& i : il_ring) i = make_image(nw, nh, VK_FORMAT_R32G32_SFLOAT, rw);
            il_comp = make_image(nw, nh, VK_FORMAT_R16G16_SFLOAT, rw);
            il_hist = make_image(nw, nh, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
            uint32_t pw = nw, ph = nh;
            for (Image& i : il_dpyr) { pw = (pw + 1) / 2; ph = (ph + 1) / 2; i = make_image(pw, ph, VK_FORMAT_R32G32_SFLOAT, rw); }
            if (preset == 2u) for (Image& i : il_lf) i = make_image(2 * ((nw + 7) / 8), (nh + 7) / 8, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
            il_lf_valid = false;
            for (Image& i : il_depth) i = make_image(nw, nh, VK_FORMAT_R32_SFLOAT, rw);
        }
        if (il_slots != slots) {
            for (auto& a : il_inc) for (uint32_t i = 0; i < kIlSlots; ++i) {
                if (i < slots && !a[i].handle) a[i] = make_image(nw, nh, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
                else if (i >= slots && a[i].handle) retire(a[i]);
            }
            if (slots > il_pyr_slots) {
                uint32_t pw = nw, ph = nh;
                for (Image& i : il_pyr) { retire(i); pw = (pw + 1) / 2; ph = (ph + 1) / 2; i = make_image(pw * slots, ph, VK_FORMAT_R16G16B16A16_SFLOAT, rw); }
                il_pyr_slots = slots;
            }
            il_slots = slots; il_valid = false;
        }
        if (il_lw != lnw || il_lh != lnh) {
            if (il_valid && il_lw && il_lh) {   // (a dynamic resolution) last frame's state resampled into this frame's size
                const uint32_t ow = il_lw, oh = il_lh;
                init_fresh(cmd);
                for (uint32_t i = 0; i < il_slots; ++i) il_carry(cmd, kIlCarry16, il_inc[il_cur][i], {ow, oh}, il_inc[il_cur ^ 1u][i], {lnw, lnh});
                il_cur ^= 1u;
                il_carry(cmd, kIlCarry16, il_bcur ? il_base2 : il_base, {ow, oh}, il_bcur ? il_base : il_base2, {lnw, lnh});
                il_bcur ^= 1u;
                if (il_lf_valid && il_lf[0].handle) {   // (the 1/8 grid's two halves side by side; the second an age: nearest)
                    const uint32_t og = (ow + 7) / 8, ogh = (oh + 7) / 8, ng = (lnw + 7) / 8, ngh = (lnh + 7) / 8;
                    il_carry(cmd, kIlCarry16, il_lf[il_lfcur], {og, ogh}, il_lf[il_lfcur ^ 1u], {ng, ngh});
                    il_carry(cmd, kIlCarry16, il_lf[il_lfcur], {og, ogh}, il_lf[il_lfcur ^ 1u], {ng, ngh}, true, og, ng);
                    il_lfcur ^= 1u;
                }
                if (!il_depth_const && il_depth[0].handle) {
                    il_carry(cmd, kIlCarryR32, il_depth[il_dcur], {ow, oh}, il_depth[il_dcur ^ 1u], {lnw, lnh}, true);
                    il_dcur ^= 1u;
                }
                if (!il_carried++) nr::logf("[nr] RenoDX stage: Interleaved's state carried into a new frame size (a dynamic resolution)");
            } else { il_valid = false; il_lf_valid = false; }
            il_depth_const = false;
            il_lw = lnw; il_lh = lnh;
        }
        init_fresh(cmd);
    }
    // Interleaved's program with the Style grade in closed form (renodx_il_ga.spv / renodx_il0_ga.spv), made when a frame
    // first grades with Style Grade Acceleration on
    void ensure_il_ga(P program) {
        if (programs[program].pipeline) return;
        if (program == kIlGa) load(programs[kIlGa], "il_ga", 96, 0x7Bu);
        else load(programs[kIl0Ga], "il0_ga", 96, 0x3Bu);
    }
    void retire_il() {
        retire(il_base); retire(il_base2); retire(il_trust); retire(il_tdbg); retire(il_comp); retire(il_hist);
        for (Image& i : il_lf) retire(i);
        for (Image& i : il_pyr) retire(i);
        for (Image& i : il_dpyr) retire(i);
        for (Image& i : il_depth) retire(i);
        for (auto& a : il_inc) for (Image& i : a) retire(i);
        for (Image& i : il_ring) retire(i);
        il_valid = false; il_slots = 0; il_pyr_slots = 0; il_preset = 0; il_depth_const = false; il_lw = il_lh = 0;
    }
    // Passes (fast)'s images: the fine part (RG16F: the edit's fine part and the answer's lightness) and the guided
    // filter's quarter-size work images; with `feedback` (the method is Feedback / Hybrid) also the feedback's add and
    // its history, which go when the method is Extrapolation.
    void ensure_st(VkCommandBuffer cmd, uint32_t lnw, uint32_t lnh, bool feedback) {
        const uint32_t nw = capNW, nh = capNH;   // (made at the capacity; the logical size below)
        if (!programs[kStFbIn].pipeline) {
            load(programs[kStFbIn], "st_fb_in", 60); load(programs[kStPrep], "st_prep", 20); load(programs[kStBox], "st_box", 20);
            load(programs[kStApply], "st_apply", 84);
        }
        const VkImageUsageFlags rw = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        const uint32_t lw = (nw + 3) / 4, lh = (nh + 3) / 4;
        if (st_fineh.w != nw || st_fineh.h != nh) {
            for (Image* i : {&st_fineh, &st_fbadd, &st_d0, &st_d1, &st_t0, &st_t1, &st_g0, &st_g1, &st_f0[0], &st_f0[1], &st_f1[0], &st_f1[1]})
                retire(*i);
            st_fineh = make_image(nw, nh, VK_FORMAT_R16G16_SFLOAT, rw);
            for (Image* i : {&st_d0, &st_d1, &st_t0, &st_t1, &st_g0, &st_g1}) *i = make_image(lw, lh, VK_FORMAT_R32G32B32A32_SFLOAT, rw);
            st_valid = false;
        }
        if (feedback && !st_fbadd.handle) {
            st_fbadd = make_image(nw, nh, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
            for (Image* i : {&st_f0[0], &st_f0[1], &st_f1[0], &st_f1[1]}) *i = make_image(lw, lh, VK_FORMAT_R32G32B32A32_SFLOAT, rw);
            st_valid = false;
        } else if (!feedback && st_fbadd.handle) {
            for (Image* i : {&st_fbadd, &st_f0[0], &st_f0[1], &st_f1[0], &st_f1[1]}) retire(*i);
            st_valid = false;
        }
        if (st_lw != lnw || st_lh != lnh) {
            if (st_valid && st_lw && st_lh && st_fbadd.handle) {   // (a dynamic resolution) its feedback (quarter grid) resampled
                const uint32_t ow = (st_lw + 3) / 4, oh = (st_lh + 3) / 4, nw4 = (lnw + 3) / 4, nh4 = (lnh + 3) / 4;
                init_fresh(cmd);
                il_carry(cmd, kIlCarry32, st_f0[st_cur], {ow, oh}, st_f0[st_cur ^ 1u], {nw4, nh4});
                il_carry(cmd, kIlCarry32, st_f1[st_cur], {ow, oh}, st_f1[st_cur ^ 1u], {nw4, nh4});
                st_cur ^= 1u;
                if (!st_carried++) nr::logf("[nr] RenoDX stage: Passes (fast)'s feedback carried into a new frame size (a dynamic resolution)");
            } else st_valid = false;
            st_lw = lnw; st_lh = lnh;
        }
        init_fresh(cmd);
    }
    // The guided filter's rest, from its 4 x 4 cell means in (st_d0, st_d1): the box mean, the coefficients, their box
    // mean into (outa, outb)
    void st_gf(VkCommandBuffer cmd, uint32_t nw, uint32_t nh, const Image& outa, const Image& outb, uint32_t radius, float eps) {
        struct { uint32_t low[2], radius, coef; float eps; } g{{(nw + 3) / 4, (nh + 3) / 4}, radius, 1u, eps};
        const uint32_t gx = (g.low[0] + 15) / 16, gy = (g.low[1] + 15) / 16;
        dispatch(cmd, kStBox, S(kStBox, {{0, st_d0.view}, {1, st_d1.view}, {4, st_t0.view}, {5, st_t1.view}}), &g, sizeof g, gx, gy);
        g.coef = 0u;
        dispatch(cmd, kStBox, S(kStBox, {{0, st_t0.view}, {1, st_t1.view}, {4, outa.view}, {5, outb.view}}), &g, sizeof g, gx, gy);
    }
    // Local patch, Settings::halo_filter: the first pass's answer kept through the stack (its frame's luminance in alpha)
    // and the filter's quarter-size work images; the surfaces' reference and the gate, this frame's and the last's.
    Image halo_keep, halo_cell, halo_edge[2], halo_far[2], halo_side[2];
    uint32_t halo_cur = 0, halo_w = 0, halo_h = 0;   // (0: the last frame left no history)
    uint32_t halo_idle = 0;                          // frames since the filter was switched off
    static constexpr uint32_t kHaloIdle = 300;       // then its images go
    bool halo_ready = false;
    // With the stage, not on the frame that switches the filter on (step 0 is the program's own pipeline)
    void load_halo() {
        const auto t0 = now_ns();
        try {
            load(programs[kHaloFilter], "halo_filter", 40, 0xfe);
            halo_ready = true;
            nr::logf("[nr] RenoDX stage: anti-halo filter ready in %.1f ms", double(now_ns() - t0) / 1e6);
        } catch (const std::exception& e) {   // (an older dlssnr-amd folder) NR runs without the filter
            nr::logf("[nr] RenoDX stage: no anti-halo filter (%s)", e.what());
        }
    }
    std::array<Image*, 8> halo_images() {
        return {&halo_keep, &halo_cell, &halo_edge[0], &halo_edge[1], &halo_far[0], &halo_far[1], &halo_side[0], &halo_side[1]};
    }
    // The images are made on a thread of their own (some ms); the filter starts on the first frame that finds them. The
    // stage's first frame waits, so a new network does not show one without the filter.
    std::future<std::array<Image, 8>> halo_new;
    void start_halo() {
        if (!halo_ready || halo_keep.handle || halo_new.valid()) return;
        halo_new = std::async(std::launch::async, [this] {
            std::array<Image, 8> made{};
            try {
                for (size_t i = 0; i < made.size(); ++i)
                    build_image(made[i], i ? (capNW + 3) / 4 : capNW, i ? (capNH + 3) / 4 : capNH, VK_FORMAT_R16G16B16A16_SFLOAT,
                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
            } catch (...) {
                for (Image& im : made) destroy(im);
                throw;
            }
            return made;
        });
        if (recordings == 1) halo_new.wait();
    }
    void adopt_halo(VkCommandBuffer cmd) {
        if (!halo_new.valid() || halo_new.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        try {
            const auto made = halo_new.get();
            for (size_t i = 0; i < made.size(); ++i) { *halo_images()[i] = made[i]; fresh.push_back(made[i].handle); }
            init_fresh(cmd);
        } catch (const std::exception& e) {
            nr::logf("[nr] RenoDX stage: no anti-halo filter (%s)", e.what());
            halo_ready = false;
        }
    }
    void retire_halo() { for (Image* i : halo_images()) retire(*i); }
    struct HaloMotion { VkImageView view{}; VkDescriptorPool pool{}; uint32_t base[2]{}, grid[2]{}; float scale[2]{}; };
    // halo_filter.comp's steps [from, to]; `mv` with a grid: the last frame's reference followed along it
    void halo_steps(VkCommandBuffer cmd, uint32_t nw, uint32_t nh, float strength, const HaloMotion& mv, uint32_t from, uint32_t to) {
        const struct { uint32_t size[2], radius; float strength; uint32_t base[2], grid[2]; float scale[2]; } pc{
            {nw, nh}, std::clamp((nh + 90) / 180, 3u, 12u), strength, {mv.base[0], mv.base[1]}, {mv.grid[0], mv.grid[1]}, {mv.scale[0], mv.scale[1]}};
        const uint32_t c = halo_cur, l = c ^ 1u;
        const std::map<uint32_t, VkImageView> v{{0, proxy.view}, {1, neural.view}, {2, halo_keep.view}, {3, halo_cell.view},
            {4, halo_edge[0].view}, {5, halo_edge[1].view}, {6, halo_far[c].view}, {7, halo_side[c].view},
            {8, halo_far[l].view}, {9, halo_side[l].view}, {10, mv.view ? mv.view : proxy.view}};
        const VkDescriptorSet set = mv.pool ? set_for(programs[kHaloFilter], v, {}, mv.pool) : S(kHaloFilter, v);
        static const bool prof_steps = std::getenv("NR_HALO_PROF") != nullptr;
        for (uint32_t k = from; k <= to; ++k) {
            const uint32_t div = k <= 1u || k == 7u ? 8u : 32u;
            if (prof_steps) mark_name = "halo" + std::to_string(k);
            step_pipeline = programs[kHaloFilter].steps[k];
            dispatch(cmd, kHaloFilter, set, &pc, sizeof pc, (nw + div - 1) / div, (nh + div - 1) / div);
            step_pipeline = VK_NULL_HANDLE;
            mark_name.clear();
        }
    }
    Image exposure;                // texel (0,0) of the game's exposure texture, copied
    bool commit_cleared = false;
    bool decoded_storage = false;  // decoded is the output's own format (else RGBA16F + blit)
    // Local patch, StageFrame::first: pass 1's commit (HDR) in decoded's format, whether the blits into
    // StageConfig::first_format work (from decoded's format; from the frame's, for NR off), and this record's.
    Image first_out;
    bool first_ok = false, first_bypass_ok = false, first_done = false;
    NormStream norm;
    nr::gpu::Uses gpu_uses;
    template<class T> struct Retired { uint64_t first; T second; nr::gpu::Uses uses; };
    std::vector<Retired<Image>> retired;
    std::vector<Retired<VkDescriptorSet>> retired_sets;
    std::vector<VkImage> fresh;    // made, not yet in GENERAL
    std::map<std::string, VkDescriptorSet> sets;
    uint64_t recordings = 0;
    // Per frame.
    Frame6 f6;
    uint32_t feed = kFeedV1;       // this frame's
    uint32_t logged_feed = ~0u;
    Stage::Facts facts;            // the last frame's, for facts()
    PrepPush prep_push{};          // this frame's Preprocess
    bool prep_on = false, ratio_resolve = false;

    Image make_image(uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags usage) {
        Image im;
        build_image(im, w, h, f, usage);
        fresh.push_back(im.handle);
        return im;
    }
    void build_image(Image& im, uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags usage) {
        im.w = w; im.h = h; im.format = f;
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D; ci.format = f; ci.extent = {w, h, 1};
        ci.mipLevels = ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        check(vkCreateImage(device, &ci, nullptr, &im.handle), "image");
        VkMemoryRequirements req{}; vkGetImageMemoryRequirements(device, im.handle, &req);
        im.memory = allocate(req, "an image");
        check(vkBindImageMemory(device, im.handle, im.memory, 0), "bind");
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im.handle; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = f;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(vkCreateImageView(device, &vi, nullptr, &im.view), "view");
    }
    VkDeviceMemory allocate(const VkMemoryRequirements& req, const char* what) {
        uint32_t type = mem.memoryTypeCount;
        for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
            if ((req.memoryTypeBits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                type = i; break;
            }
        if (type == mem.memoryTypeCount) throw std::runtime_error(std::string("RenoDX stage: no device-local memory for ") + what);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size; ai.memoryTypeIndex = type;
        VkDeviceMemory m{};
        nr::vram::Scope kind(nr::vram::kRenoDX, -1);   // the RenoDX processing's, not a network's
        check(vkAllocateMemory(device, &ai, nullptr, &m), "memory");
        return m;
    }
    void make_buffer(VkDeviceSize size, VkBuffer* buffer, VkDeviceMemory* memory) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = size; bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        check(vkCreateBuffer(device, &bi, nullptr, buffer), "buffer");
        VkMemoryRequirements req{}; vkGetBufferMemoryRequirements(device, *buffer, &req);
        *memory = allocate(req, "a buffer");
        check(vkBindBufferMemory(device, *buffer, *memory, 0), "bind");
    }
    void destroy(Image& im) {
        if (im.view) vkDestroyImageView(device, im.view, nullptr);
        if (im.handle) vkDestroyImage(device, im.handle, nullptr);
        if (im.memory) vkFreeMemory(device, im.memory, nullptr);
        im = {};
    }
    // Every image made since the last call into GENERAL, where it stays.
    void init_fresh(VkCommandBuffer cmd) {
        for (VkImage im : fresh)
            image_barrier(cmd, im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        fresh.clear();
    }

    void load(Program& p, const std::string& name, uint32_t push_bytes, uint32_t steps = 0) {
        p.name = name;
        const auto code = read_spirv(cfg.shaders + "/renodx_" + name + ".spv");
        p.bindings = reflect(code);
        p.push_bytes = push_bytes;
        std::vector<VkDescriptorSetLayoutBinding> lb;
        for (const auto& [b, t] : p.bindings) lb.push_back({b, t, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = uint32_t(lb.size()); li.pBindings = lb.data();
        check(vkCreateDescriptorSetLayout(device, &li, nullptr, &p.dsl), "set layout");
        VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1; pli.pSetLayouts = &p.dsl;
        pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pr;
        check(vkCreatePipelineLayout(device, &pli, nullptr, &p.layout), "pipeline layout");
        VkShaderModuleCreateInfo si{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        si.codeSize = code.size() * 4; si.pCode = code.data();
        check(vkCreateShaderModule(device, &si, nullptr, &p.module), "shader module");
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT; ci.stage.module = p.module; ci.stage.pName = "main";
        ci.layout = p.layout;
        VkPipelineRobustnessCreateInfoEXT robustness{VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT};
        robustness.storageBuffers = robustness.uniformBuffers = robustness.vertexInputs =
            VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT;
        robustness.images = VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DISABLED_EXT;
        if (pipeline_robustness) ci.pNext = &robustness;
        check(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &p.pipeline), name.c_str());
        for (uint32_t k = 0; k < 8; ++k) {   // the steps `steps` names (bit k: step k), specialised
            if (!(steps >> k & 1u)) continue;
            const VkSpecializationMapEntry me{0, 0, sizeof(uint32_t)};
            const VkSpecializationInfo sp{1, &me, sizeof(uint32_t), &k};
            ci.stage.pSpecializationInfo = &sp;
            check(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &p.steps[k]), name.c_str());
        }
    }

    // A program that maps between the frame and the network's grid: with NRSpatialCompression active its _fov build,
    // whose push constants take the packed layout at `fov_at` (fov_map.hlsli) after its own.
    void load_fov(Program& p, const std::string& name, uint32_t push_bytes, uint32_t fov_at) {
        if (!cfg.spatial.active) { load(p, name, push_bytes); return; }
        load(p, name + "_fov", fov_at + uint32_t(sizeof cfg.spatial.fov));
        p.fov_at = fov_at;
    }

    // One descriptor set of `p` with `views[binding]`; every binding the program declares must be given.
    VkDescriptorSet set_for(const Program& p, const std::map<uint32_t, VkImageView>& views,
                            const std::map<uint32_t, VkBuffer>& buffers, VkDescriptorPool from = VK_NULL_HANDLE) {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = from ? from : pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &p.dsl;
        VkDescriptorSet set{};
        check(vkAllocateDescriptorSets(device, &ai, &set), "descriptor set");
        std::vector<VkDescriptorImageInfo> ii;
        ii.reserve(p.bindings.size());
        std::vector<VkDescriptorBufferInfo> bi;
        bi.reserve(p.bindings.size());
        std::vector<VkWriteDescriptorSet> w;
        for (const auto& [b, t] : p.bindings) {
            if (t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
                const auto buf = buffers.find(b);
                if (buf == buffers.end()) throw std::runtime_error("RenoDX stage: buffer binding " + std::to_string(b) + " not given");
                bi.push_back({buf->second, 0, VK_WHOLE_SIZE});
                VkWriteDescriptorSet wd{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                wd.dstSet = set; wd.dstBinding = b; wd.descriptorCount = 1; wd.descriptorType = t;
                wd.pBufferInfo = &bi.back();
                w.push_back(wd);
                continue;
            }
            const auto v = views.find(b);
            if (v == views.end()) throw std::runtime_error("RenoDX stage: binding " + std::to_string(b) + " not given");
            ii.push_back({VK_NULL_HANDLE, v->second, VK_IMAGE_LAYOUT_GENERAL});
            VkWriteDescriptorSet wd{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            wd.dstSet = set; wd.dstBinding = b; wd.descriptorCount = 1; wd.descriptorType = t;
            wd.pImageInfo = &ii.back();
            w.push_back(wd);
        }
        vkUpdateDescriptorSets(device, uint32_t(w.size()), w.data(), 0, nullptr);
        return set;
    }
    // The set of `p` over these views, made on first use and kept (every image is the stage's own; a retired
    // image takes every kept set with it, see retire()).
    // this recording's frame view standing in for work0 (HDR, linear RGBA16F read in place) and its pool: a set
    // naming it is made there, never cached (the view lives for this recording)
    VkImageView borrowed_w0{};
    bool w0_logged = false;
    VkDescriptorPool borrowed_pool{};
    VkDescriptorSet S(P p, const std::map<uint32_t, VkImageView>& views, const std::map<uint32_t, VkBuffer>& buffers = {}) {
        if (borrowed_w0)
            for (const auto& [b, v] : views)
                if (v == borrowed_w0) return set_for(programs[p], views, buffers, borrowed_pool);
        std::string key = std::to_string(int(p));
        for (const auto& [b, v] : views) key += "," + std::to_string(b) + ":" + std::to_string(uint64_t(v));
        for (const auto& [b, v] : buffers) key += ";" + std::to_string(b) + ":" + std::to_string(uint64_t(v));
        const auto it = sets.find(key);
        if (it != sets.end()) return it->second;
        const VkDescriptorSet set = set_for(programs[p], views, buffers);
        sets.emplace(key, set);
        return set;
    }

    // The HDR frame read in place and the answer written straight into the output, the game's motion vectors read
    // in place by Detail stability (DLSSNR-AMD: no copy where the images allow it). The views of the game's images
    // and the sets naming them (the linearize's, the commit's, each pass's compose) are this recording's only - a
    // game's image handle can come back for another image once the game frees it - and are freed once the frames in
    // flight are past them, as the retired images are.
    // (guide_motion / guide_depth: NRSpatialCompression's views of the game's guides, fov_guides)
    struct Borrow { nr::gpu::Ticket gpu; VkImageView in{}, out{}, motion{}, depth{}, guide_motion{}, guide_depth{}; VkDescriptorPool pool{}; };
    std::vector<Borrow> borrows;
    uint32_t il_depth_mode_said = ~0u;   // the Interleaved depth mode last said in the log
    bool in_place_logged = false, motion_logged = false, il_depth_logged = false, il_nodepth_logged = false, il_missing_logged = false, fb_missing_logged = false;
    Borrow& borrow_slot() {
        if (borrows.empty()) borrows.resize(66);   // retire()'s 64 recordings, and two
        Borrow& b = nr::gpu::slot(borrows, size_t(recordings % borrows.size()));
        b.gpu = nr::gpu::current();
        if (b.in) vkDestroyImageView(device, b.in, nullptr);
        if (b.out) vkDestroyImageView(device, b.out, nullptr);
        if (b.motion) vkDestroyImageView(device, b.motion, nullptr);
        if (b.depth) vkDestroyImageView(device, b.depth, nullptr);
        if (b.guide_motion) vkDestroyImageView(device, b.guide_motion, nullptr);
        if (b.guide_depth) vkDestroyImageView(device, b.guide_depth, nullptr);
        b.in = b.out = b.motion = b.depth = b.guide_motion = b.guide_depth = VK_NULL_HANDLE;
        if (!b.pool) {
            // (+ Interleaved's: up to 3 sets per slot on a reset frame and 8 slots; a set: 21 sampled and 18 storage images,
            // preset 1's 26 and 15)
            constexpr uint32_t kBase = 16 + 2 * kMaxUnlockedPasses, kIlSets = 3 * kIlSlots + 8;   // + the HDR frame-as-work0 sets
            constexpr uint32_t kSets = kBase + kIlSets;
            VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 8 * kBase + 27 * kIlSets},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 12 * kBase + 18 * kIlSets},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4 * kSets}};
            VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pi.maxSets = kSets; pi.poolSizeCount = 3; pi.pPoolSizes = sizes;
            check(vkCreateDescriptorPool(device, &pi, nullptr, &b.pool), "descriptor pool");
        } else {
            vkResetDescriptorPool(device, b.pool, 0);
        }
        return b;
    }
    VkImageView view_of(VkImage im, VkFormat f) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = f;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView v{};
        return vkCreateImageView(device, &vi, nullptr, &v) == VK_SUCCESS ? v : VK_NULL_HANDLE;
    }

    // NRSpatialCompression: the game's motion vectors and depth on the packed grid (renodx_fov_guides.comp) as `out`'s
    // guides - normalised units of the packed grid (scale 1), regions at the origin. The game's vectors are sampled where
    // they are when they can be (else their region copied); its depth too, a colour-format depth that cannot be copied
    // otherwise; a depth-format depth that cannot be sampled is not read (as the network's own input does not read it,
    // nr_runtime.cpp).
    // `b`: this recording's borrow slot (the views and the set made here live as long as it does).
    void fov_guides(VkCommandBuffer cmd, const StageFrame& fr, StageFrame& out, Borrow& b) {
        const uint32_t W = cfg.width, H = cfg.height, NW = cfg.nr_width, NH = cfg.nr_height;
        const bool has_motion = fr.motion.image && fr.motion.width && fr.motion.height;
        const bool has_depth = fr.depth.image && fr.depth.width && fr.depth.height;
        const VkImageAspectFlags depth_aspects =
            fr.depth.format == VK_FORMAT_D32_SFLOAT || fr.depth.format == VK_FORMAT_D16_UNORM || fr.depth.format == VK_FORMAT_X8_D24_UNORM_PACK32
                ? VK_IMAGE_ASPECT_DEPTH_BIT
            : fr.depth.format == VK_FORMAT_D32_SFLOAT_S8_UINT || fr.depth.format == VK_FORMAT_D24_UNORM_S8_UINT || fr.depth.format == VK_FORMAT_D16_UNORM_S8_UINT
                ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        const bool depth_colour = depth_aspects == VK_IMAGE_ASPECT_COLOR_BIT;
        const bool motion_in_place = has_motion && (fr.motion.usage & VK_IMAGE_USAGE_SAMPLED_BIT);
        const bool depth_in_place = has_depth && (!fr.depth.usage || (fr.depth.usage & VK_IMAGE_USAGE_SAMPLED_BIT));
        const bool depth_copied = has_depth && !depth_in_place && depth_colour;
        VkImageView mv = VK_NULL_HANDLE, dv = VK_NULL_HANDLE;
        uint32_t mbase[2] = {fr.motion_x, fr.motion_y}, dbase[2] = {fr.depth_x, fr.depth_y};
        // the region of a guide that cannot be sampled where it is, copied to the origin of an image of the stage's
        const auto copy_region = [&](const ColourFrame& from, uint32_t x, uint32_t y, Image& to) {
            if (to.w != from.width || to.h != from.height || to.format != from.format) {
                retire(to);
                to = make_image(from.width, from.height, from.format, VK_IMAGE_USAGE_SAMPLED_BIT);
                init_fresh(cmd);
            }
            image_barrier(cmd, from.image, from.before, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, from.before_stage,
                          from.before_access, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            memory_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_TRANSFER_WRITE_BIT);
            VkImageCopy c{};
            c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.srcOffset = {int32_t(x), int32_t(y), 0};
            c.extent = {from.width, from.height, 1};
            vkCmdCopyImage(cmd, from.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to.handle, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            image_barrier(cmd, from.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, from.after, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                          from.after_stage, from.after_access);
            memory_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_SHADER_READ_BIT);
        };
        const auto to_general = [&](const ColourFrame& g, VkImageAspectFlags aspects, bool there) {
            VkImageMemoryBarrier x{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            x.oldLayout = there ? g.before : VK_IMAGE_LAYOUT_GENERAL; x.newLayout = there ? VK_IMAGE_LAYOUT_GENERAL : g.after;
            x.srcAccessMask = there ? g.before_access : 0; x.dstAccessMask = there ? VK_ACCESS_SHADER_READ_BIT : g.after_access;
            x.srcQueueFamilyIndex = x.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            x.image = g.image; x.subresourceRange = {aspects, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, there ? g.before_stage : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 there ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : g.after_stage, 0, 0, nullptr, 0, nullptr, 1, &x);
        };
        if (motion_in_place) {
            mv = view_of(fr.motion.image, fr.motion.format);
            b.guide_motion = mv;
        } else if (has_motion) {
            copy_region(fr.motion, fr.motion_x, fr.motion_y, motion);
            mv = motion.view;
            mbase[0] = mbase[1] = 0;
        }
        if (depth_in_place) {
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = fr.depth.image; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fr.depth.format;
            vi.subresourceRange = {VkImageAspectFlags(depth_colour ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT), 0, 1, 0, 1};
            if (vkCreateImageView(device, &vi, nullptr, &dv) != VK_SUCCESS) dv = VK_NULL_HANDLE;
            b.guide_depth = dv;
        } else if (depth_copied) {
            copy_region(fr.depth, fr.depth_x, fr.depth_y, fov_depth_src);
            dv = fov_depth_src.view;
            dbase[0] = dbase[1] = 0;
        }
        if (has_depth && !dv && !fov_said) {
            fov_said = true;
            nr::logf("[nr] RenoDX stage: peripheral compression: the game's depth (VkFormat %u) cannot be sampled - the network "
                     "and Interleaved go without it, as without peripheral compression", unsigned(fr.depth.format));
        }
        if (mv && motion_in_place) to_general(fr.motion, VK_IMAGE_ASPECT_COLOR_BIT, true);
        if (dv && depth_in_place) to_general(fr.depth, depth_aspects, true);
        struct {
            uint32_t size[2], frame[2], depth_rect[4], motion_rect[4];
            float motion_scale[2];
            uint32_t flags, pad;
        } push{{NW, NH}, {W, H}, {dbase[0], dbase[1], fr.depth.width, fr.depth.height},
               {mbase[0], mbase[1], fr.motion.width, fr.motion.height}, {fr.motion_scale_x, fr.motion_scale_y},
               (dv ? 1u : 0u) | (mv ? 2u : 0u), 0u};
        static_assert(sizeof push == 64, "renodx_fov_guides.comp's push block before the layout");
        if (dv || mv) {
            const std::map<uint32_t, VkImageView> views{{0, dv ? dv : ph16.view}, {1, mv ? mv : ph16.view},
                                                        {2, fov_motion.view}, {3, fov_depth.view}};
            dispatch(cmd, kFovGuides, set_for(programs[kFovGuides], views, {}, b.pool), &push, sizeof push,
                     (NW + 7) / 8, (NH + 7) / 8);
        }
        if (mv && motion_in_place) to_general(fr.motion, VK_IMAGE_ASPECT_COLOR_BIT, false);
        if (dv && depth_in_place) to_general(fr.depth, depth_aspects, false);
        const auto stage_image = [&](const Image& im) {
            ColourFrame c;
            c.image = im.handle; c.format = im.format; c.width = NW; c.height = NH;
            c.before = c.after = VK_IMAGE_LAYOUT_GENERAL;
            c.before_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT; c.before_access = VK_ACCESS_SHADER_WRITE_BIT;
            c.after_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT; c.after_access = VK_ACCESS_SHADER_WRITE_BIT;
            c.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            return c;
        };
        out.motion = mv ? stage_image(fov_motion) : ColourFrame{};
        out.motion_x = out.motion_y = 0;
        out.motion_scale_x = out.motion_scale_y = mv ? 1.0f : 0.0f;
        out.depth = dv ? stage_image(fov_depth) : ColourFrame{};
        out.depth_x = out.depth_y = 0;
    }

    // NR_RENODX_PROF (a measurement aid): a timestamp after every step of the stage, read back a few frames later,
    // each step's time (from the previous timestamp) averaged and logged.
    struct Prof {
        static constexpr uint32_t kSlots = 4, kMax = 128;
        // NR_RENODX_PROF=1: logged every 300 frames; =<n> (n > 1): every n frames
        uint64_t every = [] { const char* e = std::getenv("NR_RENODX_PROF"); const long v = e ? std::atol(e) : 0;
                              return uint64_t(v > 1 ? v : v == 1 ? 300 : 0); }();
        bool on = every != 0;
        VkQueryPool pool{};
        double ns = 1.0;
        uint32_t slot = 0;
        uint64_t frames = 0;
        std::vector<std::string> names[kSlots];
        std::vector<std::string> order;
        std::map<std::string, std::pair<double, uint32_t>> acc;
    } prof;
    VkPipeline step_pipeline = VK_NULL_HANDLE;   // the next dispatch's pipeline instead of the program's (a specialised step)
    std::string mark_name;   // (research NR_IL_PROFMODES: the next dispatches' profiler name instead of the program's)
    void mark(VkCommandBuffer cmd, const std::string& name) {
        if (!prof.on || !prof.pool) return;
        auto& n = prof.names[prof.slot];
        if (n.size() >= Prof::kMax) return;
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, prof.pool, prof.slot * Prof::kMax + uint32_t(n.size()));
        n.push_back(name);
    }
    void prof_begin(VkCommandBuffer cmd) {
        if (!prof.on) return;
        if (!prof.pool) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(physical, &props);
            prof.ns = props.limits.timestampPeriod;
            VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = Prof::kSlots * Prof::kMax;
            if (vkCreateQueryPool(device, &qi, nullptr, &prof.pool) != VK_SUCCESS) { prof.on = false; return; }
        }
        vkCmdResetQueryPool(cmd, prof.pool, prof.slot * Prof::kMax, Prof::kMax);
        prof.names[prof.slot].clear();
        mark(cmd, "start");
    }
    void prof_end() {
        if (!prof.on || !prof.pool) return;
        prof.slot = (prof.slot + 1) % Prof::kSlots;
        if (++prof.frames <= Prof::kSlots) return;
        auto& n = prof.names[prof.slot];   // the oldest
        if (n.size() < 2) return;
        std::vector<uint64_t> t(n.size());
        if (vkGetQueryPoolResults(device, prof.pool, prof.slot * Prof::kMax, uint32_t(n.size()), t.size() * 8, t.data(), 8,
                                  VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            return;
        for (size_t i = 1; i < n.size(); ++i) {
            if (!prof.acc.count(n[i])) prof.order.push_back(n[i]);
            auto& a = prof.acc[n[i]];
            a.first += double(t[i] - t[i - 1]) * prof.ns * 1e-6;
            ++a.second;
        }
        if (prof.frames % prof.every == 0) {
            const double frames = double(prof.acc[prof.order.front()].second);
            std::string line = "[nr] RenoDX stage time a frame (ms):";
            double total = 0;
            for (const auto& k : prof.order) {
                const double ms = prof.acc[k].first / frames;
                total += ms;
                char b[96];
                std::snprintf(b, sizeof b, " %s %.3f", k.c_str(), ms);
                line += b;
            }
            char b[48];
            std::snprintf(b, sizeof b, "; total %.3f", total);
            nr::logf("%s%s", line.c_str(), b);
            prof.acc.clear();
            prof.order.clear();
        }
    }

    void dispatch(VkCommandBuffer cmd, P p, VkDescriptorSet set, const void* push, uint32_t bytes, uint32_t x, uint32_t y) {
        const Program& pr = programs[p];
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, step_pipeline ? step_pipeline : pr.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pr.layout, 0, 1, &set, 0, nullptr);
        if (pr.fov_at) {   // NRSpatialCompression: the program's own constants, then the packed layout
            uint8_t with[256] = {};
            std::memcpy(with, push, std::min(bytes, pr.fov_at));
            std::memcpy(with + pr.fov_at, cfg.spatial.fov, sizeof cfg.spatial.fov);
            vkCmdPushConstants(cmd, pr.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, pr.push_bytes, with);
        } else {
            vkCmdPushConstants(cmd, pr.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, std::min(bytes, pr.push_bytes), push);
        }
        vkCmdDispatch(cmd, x, y, 1);
        mark(cmd, mark_name.empty() ? std::string(pr.name) : mark_name);
        // Every dispatch's writes before whatever the next one reads (RenoDX orders them the same way,
        // UAV barrier / storage-to-storage transition after each pass).
        memory_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    }
    static void memory_barrier(VkCommandBuffer cmd, VkPipelineStageFlags src, VkAccessFlags sa, VkPipelineStageFlags dst,
                               VkAccessFlags da) {
        VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        b.srcAccessMask = sa; b.dstAccessMask = da;
        vkCmdPipelineBarrier(cmd, src, dst, 0, 1, &b, 0, nullptr, 0, nullptr);
    }
    static void image_barrier(VkCommandBuffer cmd, VkImage im, VkImageLayout from, VkImageLayout to,
                              VkPipelineStageFlags src, VkAccessFlags sa, VkPipelineStageFlags dst, VkAccessFlags da) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = sa; b.dstAccessMask = da; b.oldLayout = from; b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = im; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, src, dst, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    // One of the stage's images onto another of the same extent (CopyMip0), both in GENERAL.
    static void copy_general(VkCommandBuffer cmd, const Image& from, const Image& to) {
        memory_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy region{};
        region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {from.w, from.h, 1};
        vkCmdCopyImage(cmd, from.handle, VK_IMAGE_LAYOUT_GENERAL, to.handle, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        memory_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }

    bool storage_capable(VkFormat f) {
        VkFormatProperties fp{}; vkGetPhysicalDeviceFormatProperties(physical, f, &fp);
        return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    }
    // An image out of use: destroyed once frames in flight are past it, with every kept set (one may name it).
    void retire(Image& im) {
        if (im.handle) {
            retired.push_back({recordings + 64, im, gpu_uses});
            for (const auto& [key, set] : sets) retired_sets.push_back({recordings + 64, set, gpu_uses});
            sets.clear();
        }
        im = {};
    }
    void collect() {
        for (auto it = retired.begin(); it != retired.end();)
            if (it->first <= recordings && it->uses.ready()) { destroy(it->second); it = retired.erase(it); } else ++it;
        for (auto it = retired_sets.begin(); it != retired_sets.end();)
            if (it->first <= recordings && it->uses.ready()) { vkFreeDescriptorSets(device, pool, 1, &it->second); it = retired_sets.erase(it); }
            else ++it;
    }

    // (a dynamic resolution) `src` (last frame's state at size `ss`) into `dst` at size `ds`; `half`: the side-by-side layout's
    // second region (at x = sx / dx)
    struct Size2 { uint32_t w, h; };
    void il_carry(VkCommandBuffer cmd, P prog, const Image& src, Size2 ss, const Image& dst, Size2 ds, bool nearest = false,
                  uint32_t sx = 0, uint32_t dx = 0) {
        if (!programs[prog].pipeline)
            load(programs[prog], prog == kIlCarry16 ? "il_carry16f" : prog == kIlCarry32 ? "il_carry32f" : "il_carryr32f", 48);
        struct { uint32_t src_size[2], dst_size[2], src_base[2], dst_base[2], nearest, pad[3]; } pc{
            {ss.w, ss.h}, {ds.w, ds.h}, {sx, 0}, {dx, 0}, nearest ? 1u : 0u, {0, 0, 0}};
        dispatch(cmd, prog, S(prog, {{0, src.view}, {1, dst.view}}), &pc, sizeof pc, (ds.w + 15) / 16, (ds.h + 15) / 16);
    }
    // The upsample programs (the network below the frame's extent, or the packed grid), loaded the first time a frame needs them.
    void ensure_upsample() {
        if (programs[kUpsample].pipeline) return;
        const uint32_t v6 = sizeof(V6Constants), lg = sizeof(LegacyConstants);
        load_fov(programs[kUpsample], "look_upsample", sizeof(look::Constants), 144);
        // look_upsample folded into the decode (NR_RDX_UP_FUSED=0: apart)
        static const bool up_fused_off = [] { const char* e = std::getenv("NR_RDX_UP_FUSED"); return e && e[0] == '0'; }();
        if (!hdr && !up_fused_off) load_fov(programs[kDecodeUpL], "legacy_decode_up", lg, lg);
        if (hdr && !up_fused_off) load_fov(programs[kResolveCommit6Up], "v6_resolve_commit_up", v6, v6);
    }
    // The exposure texel's image, (re)made when the game's exposure format changes.
    void ensure_exposure(VkFormat f) {
        if (exposure.handle && exposure.format == f) return;
        retire(exposure);
        exposure = make_image(1, 1, f, VK_IMAGE_USAGE_SAMPLED_BIT);
    }
    // Preprocess's images, state and programs, made the first time it runs.
    // Its image is the frame's alone (written before it is read): it goes when Preprocess is off and comes back with it;
    // the state (its meter) stays.
    void ensure_prep() {
        const VkImageUsageFlags rw = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        // (HDR's work_p is made by its first forward half)
        if (!hdr && !prep_keep.handle) prep_keep = make_image(capNW, capNH, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
        if (prep_state) return;
        make_buffer(16, &prep_state, &prep_state_memory);
        prep_state_fresh = true;
        load(programs[kPrep], "prep", sizeof(PrepPush));
        // the SDR encode / decode folded into Preprocess (NR_PREP_FUSED=0: apart)
        static const bool prep_fused_off = [] { const char* e = std::getenv("NR_PREP_FUSED"); return e && e[0] == '0'; }();
        if (!prep_fused_off) load(programs[kPrepFused], "prep_fused", sizeof(PrepFusedPush));
        if (hdr) {
            load_fov(programs[kPrepEncode], "prep_encode", 16, 16);
            load(programs[kResolve6Prep], "v6_resolve_prep", sizeof(V6PrepConstants));
            load(programs[kResolveCommit6Prep], "v6_resolve_commit_prep", sizeof(V6PrepConstants));
            load_fov(programs[kReduce6UnshapedPrep], "v6_pedestal_reduce_unshaped_prep", sizeof(V6PrepConstants), 128);
        }
    }
    // Local patch: the frame-sized `from` (in `layout`) onto StageFrame::first, whose old contents go.
    void blit_first(VkCommandBuffer cmd, VkImage from, VkImageLayout layout, VkImage first) {
        image_barrier(cmd, first, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                      VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageBlit b{};
        b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        b.srcOffsets[1] = b.dstOffsets[1] = {int32_t(cfg.width), int32_t(cfg.height), 1};
        vkCmdBlitImage(cmd, from, layout, first, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
        // The later passes' writes into `from` wait for the read; the host's copy of `first` for the write.
        memory_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        first_done = true;
    }
    Image& stack_out(uint32_t pass) { return hdr ? ((pass & 1u) ? work_b : work_a) : ((pass & 1u) ? decoded_alt : decoded); }
    VkImageView scale_or_work0() const { return units.absolute ? (work0.view ? work0.view : ph16.view) : scale.view; }

    // PassTransferStrength / PassColorStrength: pass 1 is the global pair, passes 2.. their own (4 and later: 4's).
    void strengths(uint32_t pass, float* transfer, float* color) const {
        if (pass == 0) { *transfer = settings.transfer_strength; *color = settings.color_strength; return; }
        const uint32_t i = std::min(pass, 3u) - 1u;
        *transfer = settings.pass_transfer[i];
        *color = settings.pass_color[i];
    }
    // ChainActive: whether any pass changes the image. A Display frame takes its brightness edit by transfer
    // strength and its colour edit by colour strength (v6_common.hlsli, local patch); a classic frame blends by
    // transfer strength.
    bool chain_active(uint32_t first, uint32_t passes) const {
        const bool display = frame_display_codec(settings, hdr, units);
        for (uint32_t k = 0; k < passes; ++k) {
            float t = 0.f, c = 0.f;
            strengths(first + k, &t, &c);
            if (display ? t > 0.f || c > 0.f : t > 0.f) return true;
        }
        return false;
    }

    // RunLookStage for one pass: the bands, the temporal filter on the pass's own history and every gain into
    // look_out (N'), then, below the frame's extent, P_up and N'_up. Returns whether it shaped.
    struct Route { bool shaped = false, transport = false, fused_decode = false; };
    // the SDR decode (and its black-level reduce) done by the compose itself (look_compose_decode), into `out`
    // (the pass's write surface; `borrowed`: a view of the recording's), with the pass's colour strength.
    struct ComposeDecode { VkImageView out{}; float color = 1.f; bool borrowed = false; };
    // `borrow`: the recording's borrowed views and pool when the game's motion vectors are read in place
    // (borrow->motion), else null.
    Route run_look(VkCommandBuffer cmd, uint32_t pass, VkImageView ref_view, const look::Settings& ls, bool motion_copied,
                   const StageFrame& fr, bool reset, const Borrow* borrow, const ComposeDecode* cd = nullptr,
                   bool up_fused = false) {
        const uint32_t W = cfg.width, H = cfg.height, NW = cfg.nr_width, NH = cfg.nr_height;
        Route route;
        // (up_proxy is made on demand - the transport is wanted below the frame's extent, as when the
        // constructor made it there; up_fused: the decode makes N'_up itself, no look_upsample)
        // (NRSpatialCompression: the packed grid always, NRSpatialUpsample bilinear - kFlagFovBilinear below)
        route.transport = cfg.spatial.active || ((NW < W || NH < H) && look::transport_wanted(ls, NW, NH, W, H));
        route.shaped = look::dispatched(ls, route.transport);
        PassLook& pl = looks[pass];
        bool temporal = route.shaped && ls.stabilize != 0;
        if (!temporal) {
            pl.hist.valid = false;
            if (pl.history[0].handle)
                for (int i = 0; i < 2; ++i) { retire(pl.history[i]); retire(pl.history_z[i]); }
        }
        if (!route.shaped) return route;
        if (!look_out.handle) look_out = make_image(capNW, capNH, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
        if (look::bands_wanted(ls) && !band_a.handle) {   // sticky, as RenoDX's workset
            const uint32_t bw = (capNW + 1) / 2, bh = (capNH + 1) / 2;
            band_a = make_image(bw, bh, VK_FORMAT_R32G32B32A32_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
            band_b = make_image(bw, bh, VK_FORMAT_R32G32B32A32_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
            band_max_a = make_image(bw, bh, VK_FORMAT_R32G32_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
            band_max_b = make_image(bw, bh, VK_FORMAT_R32G32_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
            if (!programs[kBand].pipeline) load(programs[kBand], "look_band", sizeof(look::Constants));
        }
        if (temporal && !pl.history[0].handle) {
            for (Image& h : pl.history) h = make_image(capNW, capNH, VK_FORMAT_R32G32_UINT, VK_IMAGE_USAGE_STORAGE_BIT);
            for (Image& h : pl.history_z) h = make_image(capNW, capNH, VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_STORAGE_BIT);
            pl.hist = {};
        }
        init_fresh(cmd);
        const int64_t now = now_ns();
        look::Frame lf;
        lf.nr_width = NW; lf.nr_height = NH; lf.full_width = W; lf.full_height = H;
        lf.reference_linear = hdr != 0;
        lf.transport = route.transport;
        const bool whole_edit = ls.stabilize_alpha > 0.f;
        if (temporal) {
            // PlanLookHistory
            const float gap = pl.hist.last_ns != 0 ? (now - pl.hist.last_ns) / 1e9f : 0.f;
            const bool restart = !pl.hist.valid || reset || pl.hist.whole_edit != whole_edit ||
                                 (!whole_edit && gap > look::kHistoryMaxGapSeconds);
            lf.history_valid = !restart;
            lf.frame_seconds = pl.hist.last_ns != 0 ? std::clamp(gap, 1.f / 240.f, look::kHistoryMaxGapSeconds) : 1.f / 60.f;
            if (ls.stabilize == 2u && motion_copied) {
                // DLSS motion vectors scaled to the NR grid (RunLookStage): texel * MVScale * NR / motion
                // extent; EngineFrame's scale is MVScale / motion extent already.
                lf.motion = true;
                lf.motion_scale[0] = fr.motion_scale_x * float(NW);
                lf.motion_scale[1] = fr.motion_scale_y * float(NH);
                lf.motion_grid[0] = fr.motion.width;
                lf.motion_grid[1] = fr.motion.height;
                if (borrow && borrow->motion) {   // the vectors' region where it is in the game's image
                    lf.motion_base[0] = fr.motion_x;
                    lf.motion_base[1] = fr.motion_y;
                }
            }
        }
        look::Settings shaping = ls;
        if (!temporal) shaping.stabilize = 0;
        look::Constants lc = look::make_constants(shaping, lf);
        if (cfg.spatial.active && settings.spatial_upsample == 1u) lc.flags |= look::kFlagFovBilinear;   // NRSpatialUpsample
        // (a dynamic resolution) the history written at another NR size: read through that size (look_compose's Padding)
        if (temporal && lf.history_valid && pl.hist.w && (pl.hist.w != NW || pl.hist.h != NH))
            lc.padding = pl.hist.w | (pl.hist.h << 16);
        const VkImageView mv = motion.view ? motion.view : original.view ? original.view : ph16.view;
        const bool motion_borrowed = borrow && borrow->motion;
        const VkImageView hist_out = temporal ? pl.history[pl.hist.written ^ 1u].view : look_out.view;
        const VkImageView hist_in = temporal ? pl.history[pl.hist.written].view : look_out.view;
        const VkImageView hist_out_z = temporal ? pl.history_z[pl.hist.written ^ 1u].view : look_out.view;
        const VkImageView hist_in_z = temporal ? pl.history_z[pl.hist.written].view : look_out.view;
        const VkImageView upp = up_proxy.handle ? up_proxy.view : look_out.view;
        const VkImageView upn = up_neural.handle ? up_neural.view : look_out.view;
        const VkImageView ba = band_a.handle ? band_a.view : look_out.view, bb = band_b.handle ? band_b.view : look_out.view;
        const VkImageView ma = band_max_a.handle ? band_max_a.view : look_out.view;
        const VkImageView mb = band_max_b.handle ? band_max_b.view : look_out.view;
        // The codec set [ref, P, N, ref] and, for the upsample, the look set [ref, P, N', ref].
        const auto look_views = [&](VkImageView n) {
            return std::map<uint32_t, VkImageView>{{0, ref_view}, {1, proxy.view}, {2, n}, {3, ref_view}, {4, mv},
                {5, look_out.view}, {6, ba}, {7, bb}, {8, ma}, {9, mb}, {10, upp}, {11, upn}, {13, look_out.view},
                {14, hist_out}, {15, hist_in}, {16, hist_out_z}, {17, hist_in_z}};
        };
        const std::map<uint32_t, VkBuffer> trace{{12, unread}};
        // the reference may be the frame itself (borrowed for this recording): its sets from the borrow pool
        const bool ref_borrowed = borrow && borrow->in && ref_view == borrow->in;
        const auto look_set = [&](P p, const std::map<uint32_t, VkImageView>& v) {
            return ref_borrowed ? set_for(programs[p], v, trace, borrow->pool) : S(p, v, trace);
        };
        // RecordCompose: the five band passes at half the network's extent, then the compose.
        if (lc.flags & look::kFlagBands) {
            look::Constants band = lc;
            band.size[0] = (NW + 1) / 2; band.size[1] = (NH + 1) / 2;
            const VkDescriptorSet set = look_set(kBand, look_views(neural.view));
            for (uint32_t mode = 0; mode < 5; ++mode) {
                band.mode = mode;
                dispatch(cmd, kBand, set, &band, sizeof band, (band.size[0] + 7) / 8, (band.size[1] + 7) / 8);
            }
        }
        lc.mode = 0;
        if (cd && !route.transport && NW == W && NH == H) {   // the compose decodes and measures too
            auto views = look_views(neural.view);
            if (motion_borrowed) views[4] = borrow->motion;
            views[18] = cd->out;
            views[19] = block_mean.view;
            look::Constants cl = lc;
            cl.padding = bits(cd->color);
            const bool pooled = motion_borrowed || ref_borrowed || cd->borrowed;
            dispatch(cmd, kComposeDecode,
                     pooled ? set_for(programs[kComposeDecode], views, trace, borrow->pool) : S(kComposeDecode, views, trace),
                     &cl, sizeof cl, (W + 31) / 32, (H + 31) / 32);
            route.fused_decode = true;
        } else if (motion_borrowed) {
            auto views = look_views(neural.view);
            views[4] = borrow->motion;
            dispatch(cmd, kCompose, set_for(programs[kCompose], views, trace, borrow->pool), &lc, sizeof lc,
                     (NW + 15) / 16, (NH + 15) / 16);
        } else {
            dispatch(cmd, kCompose, look_set(kCompose, look_views(neural.view)), &lc, sizeof lc, (NW + 15) / 16,
                     (NH + 15) / 16);
        }
        if (route.transport && !up_fused) {   // RecordUpsample: P_up and N'_up at the frame's extent
            look::Constants up = lc;
            up.size[0] = W; up.size[1] = H;
            dispatch(cmd, kUpsample, look_set(kUpsample, look_views(look_out.view)), &up, sizeof up, (W + 15) / 16,
                     (H + 15) / 16);
        }
        if (temporal) {   // FinishLookPass
            pl.hist.written ^= 1u;
            pl.hist.valid = true;
            pl.hist.w = NW; pl.hist.h = NH;
            pl.hist.whole_edit = whole_edit;
            pl.hist.last_ns = now;
        }
        return route;
    }
};

namespace {
VkFormat unorm_twin(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        default: return f;
    }
}
}  // namespace

Stage::Stage(const HostDevice& host, const StageConfig& cfg) : impl_(std::make_unique<Impl>()) {
    Impl& m = *impl_;
    m.device = host.device; m.physical = host.physical; m.cfg = cfg;
    m.settings = cfg.settings;
    vkGetPhysicalDeviceMemoryProperties(host.physical, &m.mem);
    // As nrvk.hpp's Context::adopt here: by the driver's feature (the host's own device), not upstream's
    // HostDevice::pipeline_robustness.
    {
        VkPhysicalDevicePipelineRobustnessFeaturesEXT prf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &prf};
        vkGetPhysicalDeviceFeatures2(host.physical, &f2);
        m.pipeline_robustness = prf.pipelineRobustness && !(std::getenv("NR_RENODX_ROBUST") && std::atoi(std::getenv("NR_RENODX_ROBUST")));
    }
    if (cfg.present) {
        // present_path.hpp: the colour space decides, units are absolute (PQ's 10000 nits, scRGB's 80).
        m.hdr = cfg.present == 2 ? 2 : cfg.present == 3 ? 1 : 0;
        if (cfg.present == 2) m.units = {codec::Encoding::Pq, true, 10000.f, true};
        else if (cfg.present == 3) m.units = {codec::Encoding::Linear, true, 80.f, false};
    } else {
        m.hdr = frame_hdr_mode(cfg.frame_format, cfg.hdr_flag);
        m.units = interpret_source_units(m.settings, m.hdr);
    }

    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4096}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4096},
                                    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 512}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpi.maxSets = 512; dpi.poolSizeCount = 3; dpi.pPoolSizes = sizes;
    check(vkCreateDescriptorPool(m.device, &dpi, nullptr, &m.pool), "descriptor pool");

    const uint32_t v6 = sizeof(V6Constants), lg = sizeof(LegacyConstants);
    if (m.hdr) {
        m.load(m.programs[Impl::kLinearize], "v6_linearize", v6);
        m.load(m.programs[Impl::kAutoscale], "v6_autoscale", v6);
        m.load(m.programs[Impl::kExposureScale], "v6_exposure_scale", 7 * 4);
        m.load(m.programs[Impl::kCommitExposure], "v6_commit_exposure", v6);
        m.load_fov(m.programs[Impl::kEncode6], "v6_encode", v6, v6);
        m.load(m.programs[Impl::kResolve6], "v6_resolve", v6);
        m.load(m.programs[Impl::kReduce6], "v6_pedestal_reduce", v6);
        m.load_fov(m.programs[Impl::kReduce6Unshaped], "v6_pedestal_reduce_unshaped", v6, v6);
        m.load(m.programs[Impl::kCommit6], "v6_commit", v6);
        m.load(m.programs[Impl::kResolveCommit6], "v6_resolve_commit", v6);
    } else {
        m.load_fov(m.programs[Impl::kEncodeL], "legacy_encode", lg, lg);
        m.load(m.programs[Impl::kDecodeL], "legacy_decode", lg);
        m.load(m.programs[Impl::kReduceL], "legacy_reduce", lg);
        m.load_fov(m.programs[Impl::kReduceLUnshaped], "legacy_reduce_unshaped", lg, lg);
        m.load(m.programs[Impl::kApplyL], "legacy_apply", lg);
        m.load_fov(m.programs[Impl::kDecodeReduceL], "legacy_decode_reduce", lg, lg);
        if (const char* e = std::getenv("NR_RDX_CD"); e && e[0] == '1') m.load(m.programs[Impl::kComposeDecode], "look_compose_decode", sizeof(look::Constants));   // tried, off
    }
    // (the look's push constants are 35 dwords: the packed layout at byte 144, its float4 boundary)
    m.load_fov(m.programs[Impl::kCompose], "look_compose", sizeof(look::Constants), 144);
    m.load_fov(m.programs[Impl::kDebug], "debug", 5 * sizeof(uint32_t), 32);   // NR Control's debug views (renodx_debug.comp)
    m.load_halo();
    m.capW = std::max(cfg.cap_width, cfg.width); m.capH = std::max(cfg.cap_height, cfg.height);
    m.capNW = std::max(cfg.cap_nr_width, cfg.nr_width); m.capNH = std::max(cfg.cap_nr_height, cfg.nr_height);
    if (cfg.nr_width < cfg.width || cfg.nr_height < cfg.height || cfg.spatial.active) m.ensure_upsample();
    if (cfg.spatial.active) {   // NRSpatialCompression: the game's guides on the packed grid
        m.load(m.programs[Impl::kFovGuides], "fov_guides", 64 + uint32_t(sizeof cfg.spatial.fov));
        m.programs[Impl::kFovGuides].fov_at = 64;
        m.fov_motion = m.make_image(cfg.nr_width, cfg.nr_height, VK_FORMAT_R32G32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
        m.fov_depth = m.make_image(cfg.nr_width, cfg.nr_height, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
    }

    const uint32_t W = cfg.width, H = cfg.height, NW = cfg.nr_width, NH = cfg.nr_height;
    const VkImageUsageFlags rw = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    const VkFormat frame = unorm_twin(cfg.frame_format);
    m.frame_fmt = frame;
    m.decoded_storage = m.storage_capable(frame);
    m.decoded_fmt = m.decoded_storage ? frame : VK_FORMAT_R16G16B16A16_SFLOAT;
    // Proxy, neural and look output are RGBA16F (dlssnr.hpp 5866, 5885), as are the v6 work surfaces.
    m.proxy = m.make_image(m.capNW, m.capNH, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
    m.neural = m.make_image(m.capNW, m.capNH, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
    m.block_mean = m.make_image((m.capW + 31) / 32, (m.capH + 31) / 32, VK_FORMAT_R32G32B32A32_SFLOAT, rw);
    m.ph16 = m.make_image(1, 1, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
    if (m.hdr) {
        m.scale = m.make_image(1, 1, VK_FORMAT_R32G32B32A32_SFLOAT, rw);
        m.commit = m.make_image(1, 1, VK_FORMAT_R32G32B32A32_SFLOAT, rw);
    }
    m.make_buffer(16 * 1024, &m.unread, &m.unread_memory);
    m.looks.resize(1);
    if (m.capW != W || m.capH != H || m.capNW != NW || m.capNH != NH)
        nr::logf("[nr] RenoDX stage: made for sizes up to %ux%u (network %ux%u)", m.capW, m.capH, m.capNW, m.capNH);
    nr::logf("[nr] RenoDX stage: %ux%u (network %ux%u), %s, frame format %d%s", W, H, NW, NH,
             m.hdr == 0 ? "SDR (legacy codec)" : m.units.absolute ? "absolute HDR (v6 codec)" : "relative HDR (v6 codec)",
             int(cfg.frame_format), m.decoded_storage ? "" : ", result through RGBA16F and a blit");
    if (cfg.first_format != VK_FORMAT_UNDEFINED) {
        const auto has = [&](VkFormat f, VkFormatFeatureFlags bit) {
            VkFormatProperties fp{}; vkGetPhysicalDeviceFormatProperties(host.physical, f, &fp);
            return (fp.optimalTilingFeatures & bit) != 0;
        };
        m.first_ok = has(m.decoded_fmt, VK_FORMAT_FEATURE_BLIT_SRC_BIT) && has(cfg.first_format, VK_FORMAT_FEATURE_BLIT_DST_BIT);
        m.first_bypass_ok = m.first_ok && has(cfg.frame_format, VK_FORMAT_FEATURE_BLIT_SRC_BIT);
    }
}

Stage::~Stage() {
    Impl& m = *impl_;
    if (m.halo_new.valid()) try { for (Image& im : m.halo_new.get()) m.destroy(im); } catch (...) {}
    if (m.prof.pool) vkDestroyQueryPool(m.device, m.prof.pool, nullptr);
    if (m.probe_memory) { vkUnmapMemory(m.device, m.probe_memory); vkFreeMemory(m.device, m.probe_memory, nullptr); }
    if (m.probe) vkDestroyBuffer(m.device, m.probe, nullptr);
    for (auto& b : m.borrows) {
        if (b.in) vkDestroyImageView(m.device, b.in, nullptr);
        if (b.out) vkDestroyImageView(m.device, b.out, nullptr);
        if (b.motion) vkDestroyImageView(m.device, b.motion, nullptr);
        if (b.depth) vkDestroyImageView(m.device, b.depth, nullptr);
        if (b.guide_motion) vkDestroyImageView(m.device, b.guide_motion, nullptr);
        if (b.guide_depth) vkDestroyImageView(m.device, b.guide_depth, nullptr);
        if (b.pool) vkDestroyDescriptorPool(m.device, b.pool, nullptr);
    }
    for (Image* im : {&m.original, &m.work0, &m.work_a, &m.work_b, &m.proxy, &m.neural, &m.look_out, &m.decoded,
                      &m.decoded_alt, &m.block_mean, &m.scale, &m.commit, &m.motion, &m.exposure, &m.up_proxy,
                      &m.up_neural, &m.band_a, &m.band_b, &m.band_max_a, &m.band_max_b, &m.work_p, &m.prep_keep,
                      &m.first_out, &m.ph16, &m.halo_keep, &m.halo_cell, &m.halo_edge[0], &m.halo_edge[1], &m.halo_far[0],
                      &m.halo_far[1], &m.halo_side[0], &m.halo_side[1],
                      &m.fov_motion, &m.fov_depth, &m.fov_depth_src})
        m.destroy(*im);
    for (Image* im : {&m.st_fineh, &m.st_fbadd, &m.st_d0, &m.st_d1, &m.st_t0, &m.st_t1, &m.st_g0, &m.st_g1, &m.st_f0[0], &m.st_f0[1], &m.st_f1[0], &m.st_f1[1]}) m.destroy(*im);
    m.destroy(m.il_hist); m.destroy(m.il_base2); m.destroy(m.il_trust); m.destroy(m.il_tdbg);
    for (auto& i : m.il_lf) m.destroy(i);
    for (auto& i : m.il_pyr) m.destroy(i);
    for (auto& i : m.il_dpyr) m.destroy(i);
    for (auto& i : m.il_depth) m.destroy(i);
    for (Image* im : {&m.il_base, &m.il_comp, &m.il_ring[0], &m.il_ring[1], &m.il_ring[2]}) m.destroy(*im);
    for (auto& a : m.il_inc) for (Image& im : a) m.destroy(im);
    for (auto& pl : m.looks)
        for (int i = 0; i < 2; ++i) { m.destroy(pl.history[i]); m.destroy(pl.history_z[i]); }
    for (auto& r : m.retired) m.destroy(r.second);
    for (Program& p : m.programs) {
        if (p.pipeline) vkDestroyPipeline(m.device, p.pipeline, nullptr);
        for (VkPipeline q : p.steps) if (q) vkDestroyPipeline(m.device, q, nullptr);
        if (p.module) vkDestroyShaderModule(m.device, p.module, nullptr);
        if (p.layout) vkDestroyPipelineLayout(m.device, p.layout, nullptr);
        if (p.dsl) vkDestroyDescriptorSetLayout(m.device, p.dsl, nullptr);
    }
    if (m.pool) vkDestroyDescriptorPool(m.device, m.pool, nullptr);
    for (auto [b, mem] : {std::pair{m.prep_state, m.prep_state_memory}, std::pair{m.unread, m.unread_memory}}) {
        if (b) vkDestroyBuffer(m.device, b, nullptr);
        if (mem) vkFreeMemory(m.device, mem, nullptr);
    }
}

namespace {
// RenoDX's SettingEffect: a change of a kHistory setting restarts every history (RequestHistoryReset), of a
// kRecreate one recreates the features (RecreateFeatures). The keys as RenoDX's own table marks them, those this
// stage has; NRUnlockPasses (ours) as NRPasses.
bool history_settings_differ(const Settings& a, const Settings& b) {
    auto same3 = [](const auto& x, const auto& y) { return x[0] == y[0] && x[1] == y[1] && x[2] == y[2]; };
    return a.passes_mode != b.passes_mode || a.fast_method != b.fast_method ||
           std::memcmp(a.fast_passes, b.fast_passes, sizeof a.fast_passes) != 0 ||
           std::memcmp(a.fast_halo_limit, b.fast_halo_limit, sizeof a.fast_halo_limit) != 0 ||
           std::memcmp(a.fast_fine, b.fast_fine, sizeof a.fast_fine) != 0 ||
           a.fast_edit_strength != b.fast_edit_strength || a.fast_interleaved_passes != b.fast_interleaved_passes ||
           a.fast_interleaved_preset != b.fast_interleaved_preset ||
           a.auto_mask != b.auto_mask || a.chained_history != b.chained_history || a.codec_mode != b.codec_mode ||
           a.depth_mode != b.depth_mode || a.feed_mode != b.feed_mode || a.intensity != b.intensity ||
           a.local_structure != b.local_structure || a.local_tone != b.local_tone ||
           a.mvec_scale_x != b.mvec_scale_x || a.mvec_scale_y != b.mvec_scale_y ||
           a.norm_governor != b.norm_governor || a.norm_slew_stops != b.norm_slew_stops ||
           a.pq_calibration != b.pq_calibration || a.paper_white_scale != b.paper_white_scale ||
           !same3(a.pass_auto_mask, b.pass_auto_mask) || !same3(a.pass_follow, b.pass_follow) ||
           !same3(a.pass_intensity, b.pass_intensity) || !same3(a.pass_local_tone, b.pass_local_tone) ||
           !same3(a.pass_skin_structure, b.pass_skin_structure) ||
           !same3(a.pass_local_structure, b.pass_local_structure) || !same3(a.pass_style, b.pass_style) ||
           a.present_encoding != b.present_encoding || a.present_guides != b.present_guides ||
           a.present_white_nits != b.present_white_nits || a.skin_independent != b.skin_independent ||
           a.skin_structure != b.skin_structure || a.style != b.style;
}
bool recreate_settings_differ(const Settings& a, const Settings& b) {
    return a.hook_point != b.hook_point || a.linear_unit_nits != b.linear_unit_nits || a.passes != b.passes ||
           a.unlock_passes != b.unlock_passes || a.source_encoding != b.source_encoding;
}
}  // namespace

void Stage::set(const Settings& s) {
    Impl& m = *impl_;
    if (recreate_settings_differ(m.settings, s)) m.recreate = true;
    else if (history_settings_differ(m.settings, s)) m.history_reset = true;
    if (m.cfg.present) {   // the Present path's units are its colour space's
        m.settings = s;
        return;
    }
    const codec::SourceUnits units = interpret_source_units(s, m.hdr);
    if (units.absolute != m.units.absolute)
        throw std::runtime_error("RenoDX stage: a change between relative and absolute units needs a new stage");
    m.settings = s;
    m.units = units;
}

uint8_t Stage::hdr_mode() const { return impl_->hdr; }
bool Stage::exports_first() const { return impl_->first_ok; }
bool Stage::first_written() const { return impl_->first_done; }
Stage::NetworkMotion Stage::network_motion() const { return impl_->network_motion; }
Stage::Facts Stage::facts() const {
    Facts f = impl_->facts;
    if (impl_->probe_mapped && f.hdr_mode && !f.absolute) {
        const float d = impl_->probe_mapped[0];
        if (d > 0.f && d < 1e9f) f.divisor = d;
    }
    return f;
}

void working_resolution(const Settings& s, uint32_t rw, uint32_t rh, uint32_t gw, uint32_t gh, uint32_t* nw,
                        uint32_t* nh) {
    if (s.follow_input_res && gw != 0 && gh != 0) {
        *nw = std::min(gw, rw);
        *nh = std::min(gh, rh);
    } else {
        const float scale = std::clamp(s.resolution_scale, 0.33f, 1.f);
        *nw = std::max(1u, uint32_t(std::lround(double(rw) * scale)));
        *nh = std::max(1u, uint32_t(std::lround(double(rh) * scale)));
    }
}

SpatialLayout spatial_layout(const Settings& s, uint32_t W, uint32_t H, uint32_t ow, uint32_t oh) {
    namespace sd = nr::wilsjo2::spatial_detail;
    SpatialLayout l;
    const auto value = [](float v, float d) { return std::isfinite(v) ? v : d; };
    // each axis's values within their ranges (the band inside the frame and its work area, the shift within what the
    // sides leave)
    float c[2], w[2], o[2], h[2];
    for (int i = 0; i < 2; ++i) {
        w[i] = std::clamp(value(s.spatial_work[i], 90.f), 25.f, 100.f);
        c[i] = std::clamp(value(s.spatial_centre[i], 80.f), 1.f, w[i] - 1.f);
        const float max_offset = std::max(0.f, (100.f - c[i]) * 0.5f - 0.5f);
        o[i] = std::clamp(value(s.spatial_offset[i], 0.f), -max_offset, max_offset);
        float lo = 0.f, hi = 0.f;
        sd::shift_limits(c[i] * 0.01f, w[i] * 0.01f, o[i] * 0.01f, &lo, &hi);
        h[i] = std::clamp(value(s.spatial_shift[i], 0.f), lo, hi);
    }
    char sig[256];
    std::snprintf(sig, sizeof sig, "%d %g %g %g %g %g %g %g %g %u %u %u %u", s.spatial ? 1 : 0, double(c[0]), double(c[1]),
                  double(w[0]), double(w[1]), double(o[0]), double(o[1]), double(h[0]), double(h[1]), W, H, ow, oh);
    l.signature = sig;
    if (!s.spatial || W < 2 || H < 2 || ow == 0 || oh == 0 || (w[0] >= 100.f && w[1] >= 100.f)) return l;
    const uint32_t N[2] = {W, H}, O[2] = {std::min(ow, W), std::min(oh, H)};
    nr::wilsjo2::SpatialAxis a[2];
    uint32_t M[2];
    for (int i = 0; i < 2; ++i) {
        const uint32_t R = sd::even_extent(N[i], double(w[i]) * .01);
        M[i] = std::min(R, sd::even_extent(N[i], double(O[i]) / double(N[i]) * double(w[i]) * .01));
        // every side with periphery keeps at least one pixel of the work extent: a shift that took a side's whole share
        // (or the band's whole-pixel placement at the working scale 1) is pulled back by what is missing
        float shift = h[i];
        for (int tries = 0; tries < 3; ++tries) {
            a[i] = sd::build_axis(float(N[i]), float(R), float(M[i]), c[i] * 0.01f, o[i] * 0.01f, shift * 0.01f);
            const float short0 = a[i].periphery[0] > 0.f ? 1.f - a[i].allotted[0] : 0.f;
            const float short1 = a[i].periphery[1] > 0.f ? 1.f - a[i].allotted[1] : 0.f;
            if (short0 <= 0.f && short1 <= 0.f) break;
            shift += (short1 > 0.f ? short1 : 0.f) * 100.f / float(N[i]) - (short0 > 0.f ? short0 : 0.f) * 100.f / float(N[i]);
        }
        for (int side = 0; side < 2; ++side)
            if (a[i].periphery[side] > 0.f && !(a[i].allotted[side] > 0.f)) return l;   // (a frame too small for the band)
    }
    const float fov[24] = {
        a[0].band_centre, a[1].band_centre, a[0].work_centre, a[1].work_centre,
        a[0].half_span[0], a[1].half_span[0], a[0].half_span[1], a[1].half_span[1],
        a[0].centre_frac[0], a[1].centre_frac[0], a[0].centre_frac[1], a[1].centre_frac[1],
        a[0].work_frac[0], a[1].work_frac[0], a[0].work_frac[1], a[1].work_frac[1],
        a[0].compression[0], a[1].compression[0], a[0].compression[1], a[1].compression[1],
        a[0].scale, a[1].scale, 0.f, 0.f};
    std::memcpy(l.fov, fov, sizeof fov);
    l.model_w = M[0];
    l.model_h = M[1];
    l.active = true;
    return l;
}

bool Stage::resize(uint32_t width, uint32_t height, uint32_t nr_width, uint32_t nr_height) {
    Impl& m = *impl_;
    if (width == m.cfg.width && height == m.cfg.height && nr_width == m.cfg.nr_width && nr_height == m.cfg.nr_height) return true;
    if (m.cfg.spatial.active || !width || !height || !nr_width || !nr_height || width > m.capW || height > m.capH ||
        nr_width > m.capNW || nr_height > m.capNH)
        return false;
    m.cfg.width = width; m.cfg.height = height; m.cfg.nr_width = nr_width; m.cfg.nr_height = nr_height;
    if (nr_width < width || nr_height < height) m.ensure_upsample();
    return true;
}

uint32_t Stage::record(VkCommandBuffer cmd, const StageFrame& fr, const Network& network) {
    return record_impl(cmd, fr, network, {});
}

uint32_t Stage::record_split(VkCommandBuffer cmd, const StageFrame& fr, const Network& network,
                             const Continuation& continuation) {
    return record_impl(cmd, fr, network, continuation);
}

void Stage::touch_submission() { impl_->gpu_uses.touch(); }

uint32_t Stage::record_impl(VkCommandBuffer cmd, const StageFrame& fr_in, const Network& network,
                            const Continuation& continuation) {
    // NRSpatialCompression: the frame with the game's guides on the packed grid (made below, once NR runs) - every reader
    // at the network's extent (the network, Interleaved, Feedback / Hybrid, Detail stability) takes them as the frame's
    const bool spatial = impl_->cfg.spatial.active;
    StageFrame packed_frame;
    if (spatial) packed_frame = fr_in;
    const StageFrame& fr = spatial ? packed_frame : fr_in;
    const auto invoke_network = [&](uint32_t pass, const ColourFrame& proxy, const ColourFrame& neural, bool reset) {
        if (spatial) {   // the network's own guides on the packed grid too (Interleaved may have set its vectors)
            Stage::NetworkMotion& nm = impl_->network_motion;
            if (!nm.use && fr.motion.image) { nm.use = true; nm.motion = fr.motion; }
            nm.depth = fr.depth;
        }
        network(pass, proxy, neural, reset);
        if (continuation) {
            const VkCommandBuffer next = continuation(cmd);
            if (!next) throw std::invalid_argument("split NR stage has no continuation command buffer");
            cmd = next;
        }
    };
    Impl& m = *impl_;
    m.gpu_uses.touch();
    ++m.recordings;
    m.collect();
    const Settings& s = m.settings;
    const uint32_t W = m.cfg.width, H = m.cfg.height, NW = m.cfg.nr_width, NH = m.cfg.nr_height;
    const uint32_t gx = (W + 15) / 16, gy = (H + 15) / 16, nx = (NW + 15) / 16, ny = (NH + 15) / 16;
    const uint32_t passes = stack_passes(s);
    m.first_done = false;

    // The colour into the output as it is: NR off (NeuralUplift), or every pass at zero strength (RenoDX's explicit
    // bypass).
    if (!s.nr_enabled || (m.hdr && !m.chain_active(0, passes))) {
        if (fr.colour.image != fr.output.image) {
            Impl::image_barrier(cmd, fr.colour.image, fr.colour.before, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                fr.colour.before_stage, fr.colour.before_access, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_ACCESS_TRANSFER_READ_BIT);
            Impl::image_barrier(cmd, fr.output.image, fr.output.before, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                fr.output.before_stage, fr.output.before_access, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_ACCESS_TRANSFER_WRITE_BIT);
            VkImageCopy region{};
            region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.extent = {W, H, 1};
            vkCmdCopyImage(cmd, fr.colour.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fr.output.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            Impl::image_barrier(cmd, fr.output.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, fr.output.after,
                                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, fr.output.after_stage,
                                fr.output.after_access);
            Impl::image_barrier(cmd, fr.colour.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fr.colour.after,
                                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, fr.colour.after_stage, fr.colour.after_access);
        } else if (fr.colour.before != fr.colour.after) {
            Impl::image_barrier(cmd, fr.colour.image, fr.colour.before, fr.colour.after, fr.colour.before_stage,
                                fr.colour.before_access, fr.colour.after_stage, fr.colour.after_access);
        }
        // Local patch: StageFrame::first is the frame as it goes out.
        if (fr.first && m.first_bypass_ok &&
            (fr.output.after == VK_IMAGE_LAYOUT_GENERAL || fr.output.after == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)) {
            Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            m.blit_first(cmd, fr.output.image, fr.output.after, fr.first);
        }
        m.recreate = true;
        return 0;
    }
    if (m.recreate) m.history_reset = true;

    const bool v6 = m.hdr;

    // The stack's own images and look histories, as this frame's depth needs them.
    if (passes > 1) {
        const VkImageUsageFlags rw = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        if (m.hdr && !m.work_b.handle) m.work_b = m.make_image(m.capW, m.capH, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
        if (!m.hdr && !m.decoded_alt.handle) m.decoded_alt = m.make_image(m.capW, m.capH, m.decoded_fmt, rw);
    } else if (m.work_b.handle || m.decoded_alt.handle) {   // one pass: the stack's images go
        m.retire(m.work_b);
        m.retire(m.decoded_alt);
    }
    while (m.looks.size() > passes) {
        for (int i = 0; i < 2; ++i) { m.retire(m.looks.back().history[i]); m.retire(m.looks.back().history_z[i]); }
        m.looks.pop_back();
    }
    m.looks.resize(passes);
    if (passes != m.logged_passes) {
        m.logged_passes = passes;
        nr::logf("[nr] RenoDX stage: %u model passes a frame", passes);
    }
    m.init_fresh(cmd);

    {
        // (NRSpatialCompression: its SDR input is always by area - NRLookUpsample does not apply)
        const bool area = spatial || s.look_upsample == look::kUpsampleAreaInput;
        if (m.area_known && area != m.area_input) m.history_reset = true;
        m.area_input = area; m.area_known = true;
    }
    m.f6.hdr_mode = m.hdr;
    m.f6.units = m.units;
    m.f6.divisor = m.hdr ? frame_codec_divisor(s, m.hdr, m.units) : 0.f;
    // The Present path's own divisor, from the HDR diffuse white; Anchored (1) and Display (3) keep their anchors.
    if (m.cfg.present && m.hdr && s.codec_mode != 1u && s.codec_mode != 3u)
        m.f6.divisor = codec::PresentDivisor(m.units, fr.present_white_nits, s.paper_white_scale, s.pq_calibration);
    m.f6.encoding = v6_encoding_constant(m.units);
    m.f6.gate = v6_dark_gate(m.units);
    m.f6.cap = codec::BlackPedestalCap(m.units);

    // Preprocess this frame (renodx_prep.comp's push block; RESET when it has just come on).
    const Preprocess& pp = fr.preprocess;
    m.prep_on = pp.active();
    if (m.prep_on != m.prep_was_on || (m.prep_on && pp != m.prep_last)) m.history_reset = true;
    if (m.prep_on) {
        m.ensure_prep();
        m.init_fresh(cmd);
        if (m.prep_state_fresh) {
            vkCmdFillBuffer(cmd, m.prep_state, 0, VK_WHOLE_SIZE, 0);
            Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            m.prep_state_fresh = false;
        }
        const uint32_t curve = uint32_t(std::clamp(pp.curve, 0, 6));
        const int64_t now = now_ns();
        m.prep_push = {m.hdr ? W : NW, m.hdr ? H : NH, 0u,
                       (pp.exposure == 1 ? uint32_t(kPrepAuto) : 0u) | (m.hdr ? uint32_t(kPrepLinear) : 0u) |
                           (m.prep_was_on ? 0u : uint32_t(kPrepReset)) | (pp.inverse ? 0u : uint32_t(kPrepRatio)),
                       curve, pp.exposure == 0 ? 0.0f : std::clamp(pp.bias_ev, -8.0f, 8.0f),
                       std::clamp(pp.contrast, 0.5f, 2.0f), std::clamp(pp.saturation, 0.05f, 2.0f), kPrepAnchor[curve],
                       4.0f, m.prep_was_on ? float(now - m.prep_metered_ns) / 1e9f : 0.0f, 0.0f};
        m.prep_metered_ns = now;
    } else if (m.work_p.handle || m.prep_keep.handle) {   // off: its image goes (ensure_prep)
        m.retire(m.work_p);
        m.retire(m.prep_keep);
    }
    m.prep_was_on = m.prep_on;
    m.prep_last = pp;
    const bool prep_exposure = m.prep_on && pp.exposure != 0;
    m.facts = Stage::Facts{};
    m.facts.spatial = spatial;
    m.facts.nr_width = NW; m.facts.nr_height = NH;
    m.facts.hdr_mode = m.hdr;
    m.facts.absolute = m.units.absolute;
    m.facts.prep_exposure = prep_exposure;
    // Preprocess's exposure replaces RenoDX's divisor; a frame of absolute units then takes the N/P resolve too,
    // so that Preprocess's change comes out of it as it does on relative frames.
    m.ratio_resolve = m.prep_on && m.hdr && !frame_display_codec(s, m.hdr, m.units);
    // Without Preprocess's exposure (HDR) RenoDX's own exposure stays: Preprocess's forward half divides by RenoDX's
    // divisor (or its same-frame scale, metered on the frame before it) and the encode then divides by 1.
    const bool prep_normalise = m.prep_on && m.hdr && !prep_exposure;
    if (prep_normalise) {
        m.prep_push.flags |= kPrepNormalise;
        m.prep_push.divisor = m.f6.divisor > 0.f ? m.f6.divisor : 0.f;
    }
    if (prep_exposure && m.hdr) m.f6.divisor = 1.f;
    const std::map<uint32_t, VkBuffer> prep_state{{0, m.prep_state}};
    // Binding 4 of Preprocess's sets: RenoDX's scale texel (HDR); an image of the stage's that is never read (SDR).
    const VkImageView prep_scale = m.hdr ? m.scale_or_work0() : m.block_mean.view;
    // SDR Preprocess with the network's input in its own image (NR_PREP_APART=0: in the proxy, P kept and restored)
    static const bool apart_on = [] { const char* e = std::getenv("NR_PREP_APART"); return !(e && e[0] == '0'); }();
    const bool prep_apart = apart_on && m.prep_on && !m.hdr;
    // HDR with Preprocess: the resolve's ratio is taken behind Preprocess's curve (the _prep programs); with its
    // Inverse off, in the picture the network was shown (RenoDX's own resolve).
    const bool prep_resolve = m.prep_on && m.hdr && pp.inverse;
    // Curve = none keeps v6_encode. Tell the inverse which codec it applied, rather than treating it as identity.
    // Internal curve IDs 7 / 8 are the display toe+shoulder / classic shoulder, not Preprocess menu choices.
    const uint32_t prep_inverse_curve = m.prep_push.curve != 0u ? m.prep_push.curve
        : frame_display_codec(s, m.hdr, m.units) ? 7u : 8u;
    const float floor_behind = prep_resolve ? prep_floor(prep_inverse_curve, m.prep_push.k, m.prep_push.contrast,
                                                          m.prep_push.saturation) : 0.f;
    const auto prep_constants = [&](const V6Constants& v) {
        V6PrepConstants c{v, m.prep_push.contrast, m.prep_push.saturation, floor_behind};
        c.v.padding[0] = prep_inverse_curve;
        std::memcpy(&c.v.padding[1], &m.prep_push.k, sizeof(float));
        return c;
    };
    // Preprocess's forward half (HDR): the pass's running image -> work_p, its meter first on the frame (work0).
    const auto prep_forward_hdr = [&](const Image& from, bool meter) {
        PrepPush pp_push = m.prep_push;
        m.ensure(cmd, m.work_p, m.capW, m.capH, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
        const VkDescriptorSet set = m.S(Impl::kPrep, {{1, from.view}, {2, m.work_p.view}, {3, m.work_p.view},
                                                      {4, prep_scale}}, prep_state);
        if (meter && pp.exposure == 1) m.dispatch(cmd, Impl::kPrep, set, &pp_push, sizeof pp_push, 1, 1);
        pp_push.mode = 1;
        m.dispatch(cmd, Impl::kPrep, set, &pp_push, sizeof pp_push, gx, gy);
    };

    m.prof_begin(cmd);
    // In place (HDR): the frame read where it is when it can be sampled as it is; the answer stored into the output
    // when the output takes storage in the answer's format. The frame may be the output itself when both hold: only
    // the linearize reads the frame, and the commit, the stage's last step, writes it.
    Impl::Borrow* borrow = nullptr;
    const bool same = fr.colour.image == fr.output.image;
    // SDR (legacy codec) in place too, one pass: the frame read where it is by the encode, the look and the
    // decode, the decode (with the black-level reduce in the same pass) storing into the output. NR_RDX_SDR_INPLACE=0:
    // as before (copy in, decode, reduce, apply, copy out).
    static const bool sdr_inplace_off = [] { const char* e = std::getenv("NR_RDX_SDR_INPLACE"); return e && e[0] == '0'; }();
    const bool sdr_inplace = !m.hdr && passes == 1 && !sdr_inplace_off;
    if (m.hdr || sdr_inplace) {
        const bool out_ok = m.decoded_storage && (fr.output.usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
                            fr.output.format == m.decoded_fmt && fr.output.width == W && fr.output.height == H;
        const bool in_ok = (!same || out_ok) && (fr.colour.usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
                           fr.colour.format == m.frame_fmt && fr.colour.width == W && fr.colour.height == H;
        if (in_ok || out_ok) {
            borrow = &m.borrow_slot();
            // the output's view first - the frame that is also the output is read in place
            // only when its answer is stored in place too (else the copy-out would start from the wrong layout)
            if (out_ok) borrow->out = m.view_of(fr.output.image, fr.output.format);
            if (in_ok && (!same || borrow->out)) borrow->in = m.view_of(fr.colour.image, fr.colour.format);
        }
    }
    if (spatial) {   // the game's guides on the packed grid, before anything reads them (the frame's from here on)
        if (!borrow) borrow = &m.borrow_slot();
        m.fov_guides(cmd, fr_in, packed_frame, *borrow);
    }
    const bool read_in_place = borrow && borrow->in;
    const bool store_in_place = borrow && borrow->out;
    // HDR with a linear (Encoding 1) RGBA16F or B10G11R11 frame read in place: v6_linearize would copy it into work0 bit for
    // bit (every half pattern through its Load and store unchanged), and every
    // reader of work0 Loads its own texels (no filtering) before the frame is written - so the frame is work0, no
    // linearize. NR_RDX_W0_FRAME=0: as before.
    static const bool w0_frame_off = [] { const char* e = std::getenv("NR_RDX_W0_FRAME"); return e && e[0] == '0'; }();
    // B10G11R11 too: every 11/10-bit pattern reads the same 32-bit floats directly and through work0's RGBA16F
    // (half/r11_copy) - but not when pass 0 has no strength (its copy of the running image, vkCmdCopyImage, needs
    // work0's format).
    float t0 = 0.f, c0 = 0.f;
    m.strengths(0, &t0, &c0);
    const bool w0_format = fr.colour.format == VK_FORMAT_R16G16B16A16_SFLOAT ||
                           ((fr.colour.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
                             fr.colour.format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32) &&
                            (t0 > 0.f || c0 > 0.f));
    // (Preprocess's forward binds work0 as an rgba16f storage image - with Preprocess on, only an RGBA16F
    // frame with storage usage stands in for it)
    const bool w0_prep_ok = !m.prep_on || (fr.colour.format == VK_FORMAT_R16G16B16A16_SFLOAT &&
                                           (fr.colour.usage & VK_IMAGE_USAGE_STORAGE_BIT));
    const bool w0_frame = v6 && read_in_place && !w0_frame_off && m.f6.encoding == 1u && w0_format && w0_prep_ok &&
                          fr.colour.width == W && fr.colour.height == H;
    Image frame_w0;
    if (w0_frame) {
        frame_w0 = m.work0;
        frame_w0.w = W; frame_w0.h = H; frame_w0.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        frame_w0.handle = fr.colour.image; frame_w0.memory = VK_NULL_HANDLE; frame_w0.view = borrow->in;
        m.borrowed_w0 = borrow->in; m.borrowed_pool = borrow->pool;
        if (!m.w0_logged) { m.w0_logged = true; nr::logf("[nr] RenoDX stage: the linear frame read as it is (no linearize)"); }
    } else {
        m.borrowed_w0 = VK_NULL_HANDLE; m.borrowed_pool = VK_NULL_HANDLE;
    }
    const Image& w0 = w0_frame ? frame_w0 : m.work0;
    if ((m.hdr || sdr_inplace) && !m.in_place_logged) {
        m.in_place_logged = true;
        nr::logf("[nr] RenoDX stage: the frame %s, the answer %s", read_in_place ? "read in place" : "copied in",
                 store_in_place ? "stored into the output" : "copied out");
    }
    // The output in GENERAL for the HDR store into it (after the linearize's reads when it is the frame itself).
    bool store_prepared = false;   // prepare_store ran (once a recording)
    const auto prepare_store = [&] {
        if (store_in_place && same && read_in_place)
            Impl::image_barrier(cmd, fr.output.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        else if (store_in_place)
            Impl::image_barrier(cmd, fr.output.image, fr.output.before, VK_IMAGE_LAYOUT_GENERAL, fr.output.before_stage,
                                fr.output.before_access, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    };
    // The last pass's resolve and the commit in one dispatch when the commit takes no pedestal (v6_resolve_commit).
    // The recorded RDNA4 fixtures matched the two-dispatch output. NR_RENODX_FUSE=0 keeps the two for comparison.
    static const bool fuse_off = [] { const char* e = std::getenv("NR_RENODX_FUSE"); return e && e[0] == '0'; }();
    const bool fuse = v6 && !fuse_off && !frame_pedestal_removal(s, m.hdr, m.units);
    bool fused = false;
    {   // the images this recording's path writes or reads, made the first time one needs them
        const VkImageUsageFlags rw = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        if (!read_in_place) m.ensure(cmd, m.original, m.capW, m.capH, m.frame_fmt, VK_IMAGE_USAGE_SAMPLED_BIT);
        if (!store_in_place || (!m.hdr && passes > 1)) m.ensure(cmd, m.decoded, m.capW, m.capH, m.decoded_fmt, rw);
        if (m.hdr && !w0_frame) m.ensure(cmd, m.work0, m.capW, m.capH, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
        if (m.hdr && (passes > 1 || !fuse || !(t0 > 0.f || c0 > 0.f)))
            m.ensure(cmd, m.work_a, m.capW, m.capH, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
    }
    if (read_in_place) {
        Impl::image_barrier(cmd, fr.colour.image, fr.colour.before, VK_IMAGE_LAYOUT_GENERAL, fr.colour.before_stage,
                            fr.colour.before_access, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    } else {
    // 1. The frame into `original` (its own bits; an *_SRGB frame into the UNORM twin).
    Impl::image_barrier(cmd, fr.colour.image, fr.colour.before, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        fr.colour.before_stage, fr.colour.before_access, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_ACCESS_TRANSFER_READ_BIT);
    Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {W, H, 1};
    vkCmdCopyImage(cmd, fr.colour.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m.original.handle,
                   VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    m.mark(cmd, "copy-in");
    Impl::image_barrier(cmd, fr.colour.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fr.colour.before,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    if (m.hdr) {
        // 2a. linearize: original (or the frame itself) -> work0, the linear source everything after reads.
        const V6Constants lin = make_v6(s, m.f6, W, H, W, H, W, H, W, H, 0.f, 0.f, 0.f);
        const VkImageView src = read_in_place ? borrow->in : m.original.view;
        const std::map<uint32_t, VkImageView> lv{{0, src}, {1, src}, {2, src}, {3, src}, {4, m.work0.view}};
        if (!w0_frame)
            m.dispatch(cmd, Impl::kLinearize,
                       read_in_place ? m.set_for(m.programs[Impl::kLinearize], lv, {}, borrow->pool) : m.S(Impl::kLinearize, lv),
                       &lin, sizeof lin, gx, gy);
        // with Preprocess's exposure the frame is metered after its forward half; without it before (RenoDX's scale)
        if (m.prep_on && !prep_normalise) prep_forward_hdr(w0, true);
        const Image& metered = m.prep_on && !prep_normalise ? m.work_p : w0;
        m.feed = kFeedV1;
        if (!m.units.absolute && !prep_exposure) {
            // 2b. this frame's scale texel: the v1 meter and the governor (feed v1).
            if (!m.commit_cleared) {
                Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                const VkClearColorValue zero{};
                const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdClearColorImage(cmd, m.commit.handle, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
                Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
                m.commit_cleared = true;
            }
            // The float formats v6_exposure_scale reads (.r), as RenoDX's Vulkan path lists them.
            bool readable = false;
            switch (fr.exposure.image ? fr.exposure.format : VK_FORMAT_UNDEFINED) {
                case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R16G16B16A16_SFLOAT:
                case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R32G32B32A32_SFLOAT:
                case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
                    readable = true;
                    break;
                default:
                    break;
            }
            m.feed = select_feed(s, m.hdr, m.units, readable, fr.auto_exposure || !fr.create_flags_known);
            m.facts.feed = m.feed == kFeedV1 ? 0 : m.feed == kFeedTexture ? 1 : 2;
            m.facts.exposure_texture = !fr.exposure.image ? 0 : readable ? 1 : 2;
            if (m.feed != m.logged_feed) {   // SelectFeed's line, once per decision
                m.logged_feed = m.feed;
                nr::logf("[nr] RenoDX stage: NR feed %s (NRFeedMode=%u; exposure texture %s, auto exposure %s, "
                         "pre-exposure %.4g, exposure scale %.4g)",
                         m.feed == kFeedV1 ? "v1 (the content meter)" : m.feed == kFeedTexture ? "v2 (the game's exposure)"
                                                                                       : "v2 (fixed 1)",
                         s.feed_mode, !fr.exposure.image ? "none" : readable ? "readable" : "unreadable",
                         !fr.create_flags_known ? "unknown" : fr.auto_exposure ? "1" : "0", fr.pre_exposure,
                         fr.exposure_scale);
            }
            const ScalePlan plan = plan_frame_scale(s, m.norm, fr.reset, m.feed, m.recreate || m.history_reset);
            if (m.feed == kFeedV1 || plan.guarded) {
                V6Constants meter = make_v6(s, m.f6, 1, 1, W, H, 1, 1, 1, 1, 0.f, 0.f, 0.f);
                meter.divisor = 0.f; meter.pedestal_cap = 0.f; meter.encoding = 1u; meter.dark_gate = 0.f;
                std::memcpy(&meter.slew_stops, plan.governor, sizeof plan.governor);
                m.dispatch(cmd, Impl::kAutoscale,
                           m.S(Impl::kAutoscale, {{0, metered.view}, {1, metered.view}, {2, metered.view},
                                                  {3, metered.view}, {4, m.scale.view}, {5, m.commit.view}}),
                           &meter, sizeof meter, 1, 1);
            }
            if (m.feed != kFeedV1) {
                const bool texture = m.feed == kFeedTexture && readable;
                if (texture) {
                    // Texel (0,0), the one v6_exposure_scale reads, into the stage's own image.
                    m.ensure_exposure(fr.exposure.format);
                    m.init_fresh(cmd);
                    Impl::image_barrier(cmd, fr.exposure.image, fr.exposure.before, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                        fr.exposure.before_stage, fr.exposure.before_access,
                                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                    Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                    VkImageCopy one{};
                    one.srcSubresource = one.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    one.extent = {1, 1, 1};
                    vkCmdCopyImage(cmd, fr.exposure.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m.exposure.handle,
                                   VK_IMAGE_LAYOUT_GENERAL, 1, &one);
                    Impl::image_barrier(cmd, fr.exposure.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fr.exposure.after,
                                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, fr.exposure.after_stage,
                                        fr.exposure.after_access);
                    Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
                }
                // v6_exposure_scale's own cbuffer view: dwords 0..6. The fixed feed reads no texture: the metered
                // image fills the slot, as RenoDX's own sets do.
                const uint32_t feed_constants[7] = {texture ? uint32_t(kFeedTexture) : uint32_t(kFeedFixed),
                                                    bits(fr.pre_exposure > 0.f ? fr.pre_exposure : 1.f),
                                                    bits(fr.exposure_scale > 0.f ? fr.exposure_scale : 1.f),
                                                    bits(plan.v2_snap ? 1.f : 0.f), plan.guarded ? 1u : 0u, W, H};
                const VkImageView tex = texture ? m.exposure.view : metered.view;
                m.dispatch(cmd, Impl::kExposureScale,
                           m.S(Impl::kExposureScale, {{0, tex}, {1, metered.view}, {2, tex}, {3, tex}, {4, m.scale.view},
                                                      {5, m.commit.view}}),
                           feed_constants, sizeof feed_constants, 1, 1);
            }
        }
        if (prep_normalise) prep_forward_hdr(w0, false);   // after RenoDX's scale, which it divides by
    }

    // 3. The stack: each pass encodes the running image, runs the network on it, shapes its edit and resolves it
    // onto that image with its own strengths; the next pass takes the result.
    const bool have_motion = fr.motion.image && fr.motion.width && fr.motion.height;
    const look::Settings ls = look::snapshot(s, fr.after_upscale && have_motion);
    // SDR without the black-level restore: the decode makes N'_up itself (legacy_decode_up) - no look_upsample,
    // no P_up / N'_up images
    // (NRSpatialCompression: the packed grid is always carried back by the transport, NRSpatialUpsample's - its bilinear
    // one apart from the decode)
    const bool transport_now = spatial || ((NW < W || NH < H) && look::transport_wanted(ls, NW, NH, W, H));
    const bool up_fused = transport_now && !(s.debug_view >= 1u && s.debug_view <= 3u) &&
        !(spatial && s.spatial_upsample == 1u) &&
        (m.hdr ? m.programs[Impl::kResolveCommit6Up].pipeline && fuse && passes == 1 && !prep_resolve
               : m.programs[Impl::kDecodeUpL].pipeline && !(s.codec_mode != 0u && s.sdr_black_restore != 0u));
    if (transport_now && !up_fused) {   // P_up / N'_up when first wanted
        const VkImageUsageFlags rw = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        m.ensure(cmd, m.up_proxy, m.capW, m.capH, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
        m.ensure(cmd, m.up_neural, m.capW, m.capH, VK_FORMAT_R16G16B16A16_SFLOAT, rw);
    }
    bool motion_copied = false;
    // Read in place where the game's image stays in GENERAL and can be sampled (the compose reads it at the region's
    // base); else the vectors' region, copied to the origin of an image of its own (once a frame, every pass reads it).
    // Edit strength (method 3) runs at any strength but 1 (its own slider; Passes (fast) is not its)
    // Interleaved (method 0) needs the motion vectors (it moves each pass's increment along them): without them it does
    // not run - one network pass, and NR Control says why (no other method in its place)
    const bool fast_motion = have_motion && fr.fast_motion_available;
    const uint32_t il_n = std::clamp(s.fast_interleaved_passes, 2u, Impl::kIlSlots);
    const bool il_chosen = s.passes_mode == 1u && s.fast_method == 0u;
    const bool il_on = il_chosen && fast_motion;
    // Interleaved's preset: 1 = 0.0.8.4's method, 2 = the later one (research NR_IL_PRESET=1|2 over the setting)
    static const uint32_t il_preset_env = [] { const char* e = std::getenv("NR_IL_PRESET"); return e && (e[0] == '1' || e[0] == '2') ? uint32_t(e[0] - '0') : 0u; }();
    const uint32_t il_preset = il_preset_env ? il_preset_env : s.fast_interleaved_preset == 1u || s.fast_interleaved_preset == 2u ? s.fast_interleaved_preset : fast::kDefaultInterleavedPreset;
    const uint32_t fast_slot = s.fast_method == 0u ? 0u : s.fast_method == 4u ? 2u : s.fast_method - 1u;   // the chosen method's own settings (Edit strength: none)
    // Feedback / Hybrid need the motion vectors too: without them they do not run either (one network pass, said)
    const bool fast_history = s.fast_method == 2u || s.fast_method == 3u;   // Feedback / Hybrid (Edit strength: none)
    const bool fb_missing = s.passes_mode == 1u && fast_history && !fast_motion;
    const bool fast = s.passes_mode == 1u && !il_chosen && !fb_missing &&
                      (s.fast_method == 4u ? s.fast_edit_strength != 1.f : s.fast_passes[fast_slot] > 1.f);
    const bool fast_feedback = fast && fast_history;
    m.facts.fast_passes = s.passes_mode == 1u ? (s.fast_method == 4u ? s.fast_edit_strength : s.fast_method == 0u ? (il_on ? float(il_n) : 0.f) : fb_missing ? 0.f : s.fast_passes[fast_slot]) : 0.f;
    m.facts.motion = fast_motion;
    m.facts.fast_fallback = fb_missing;
    if (fb_missing && !m.fb_missing_logged) {
        m.fb_missing_logged = true;
        nr::logf("[nr] RenoDX stage: Passes (fast) Feedback / Hybrid cannot run: no motion vectors (one network pass)");
    } else if (!fb_missing) {
        m.fb_missing_logged = false;
    }
    m.facts.il_missing = il_chosen && !il_on ? 1u : 0u;
    if (il_chosen && !il_on && !m.il_missing_logged) {
        m.il_missing_logged = true;
        nr::logf("[nr] RenoDX stage: Passes (fast) Interleaved cannot run: no motion vectors (one network pass)");
    } else if (il_on) {
        m.il_missing_logged = false;
    }
    m.facts.interleaved = il_on;
    if (!il_on && m.il_slots) m.retire_il();
    if (!fast) {
        for (Image* im : {&m.st_fineh, &m.st_fbadd, &m.st_d0, &m.st_d1, &m.st_t0, &m.st_t1, &m.st_g0, &m.st_g1, &m.st_f0[0], &m.st_f0[1], &m.st_f1[0], &m.st_f1[1]}) m.retire(*im);
        m.st_valid = false;
    }
    const bool halo_wanted = s.halo_filter && s.halo_filter_strength > 0.f && passes > 1;
    const bool motion_wanted = (ls.stabilize == 2u && have_motion && look::dispatched(ls, false)) || fast_feedback || il_on || (halo_wanted && have_motion);
    if (motion_wanted && fr.motion.before == VK_IMAGE_LAYOUT_GENERAL && fr.motion.after == VK_IMAGE_LAYOUT_GENERAL &&
        (fr.motion.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
        if (!borrow) borrow = &m.borrow_slot();
        borrow->motion = m.view_of(fr.motion.image, fr.motion.format);
        motion_copied = borrow->motion != VK_NULL_HANDLE;
        if (motion_copied && !m.motion_logged) {
            m.motion_logged = true;
            nr::logf("[nr] RenoDX stage: Detail stability reads the motion vectors in place");
        }
    }
    if (motion_wanted && !motion_copied) {
        if (m.motion.w < fr.motion.width || m.motion.h < fr.motion.height || m.motion.format != fr.motion.format) {
            m.retire(m.motion);
            m.motion = m.make_image(fr.motion.width, fr.motion.height, fr.motion.format, VK_IMAGE_USAGE_SAMPLED_BIT);
            m.init_fresh(cmd);
        }
        Impl::image_barrier(cmd, fr.motion.image, fr.motion.before, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            fr.motion.before_stage, fr.motion.before_access, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_ACCESS_TRANSFER_READ_BIT);
        Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy mc{};
        mc.srcSubresource = mc.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        mc.srcOffset = {int32_t(fr.motion_x), int32_t(fr.motion_y), 0};
        mc.extent = {fr.motion.width, fr.motion.height, 1};
        vkCmdCopyImage(cmd, fr.motion.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m.motion.handle,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &mc);
        Impl::image_barrier(cmd, fr.motion.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fr.motion.after,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, fr.motion.after_stage, fr.motion.after_access);
        Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        motion_copied = true;
    }
    const bool reset_all = fr.reset || m.history_reset;
    if (reset_all || !fast_feedback) m.st_valid = false;
    m.history_reset = false;
    m.recreate = false;
    ColourFrame p;
    p.image = m.proxy.handle; p.format = m.proxy.format; p.width = NW; p.height = NH;
    p.image_width = m.proxy.w; p.image_height = m.proxy.h;
    p.before = p.after = VK_IMAGE_LAYOUT_GENERAL;
    p.before_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT; p.before_access = VK_ACCESS_SHADER_WRITE_BIT;
    p.after_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT; p.after_access = VK_ACCESS_SHADER_READ_BIT;
    p.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
              VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ColourFrame n = p;
    n.image = m.neural.handle;
    n.before_access = VK_ACCESS_SHADER_READ_BIT;
    int32_t executed = -1;
    uint32_t ran = 0;
    float final_transfer = 0.f, final_color = 0.f;
    bool final_shaped = false;
    // SDR Preprocess (APART) at the frame's extent, the frame in place, no look shaping, black-level restore, debug
    // view or Passes (fast): RenoDX's encode and Preprocess's forward in one pass (renodx_prep_fused mode 3), its back
    // and RenoDX's decode in one (mode 4) - the proxy read back and the answer's round trip through the neural image go
    static const bool prep_recompute = [] { const char* e = std::getenv("NR_PREP_RECOMP"); return e && e[0] == '1'; }();
    const bool prep_fused = !m.hdr && m.prep_on && prep_apart && sdr_inplace && read_in_place && store_in_place &&
        passes == 1 && NW == W && NH == H && !look::dispatched(ls, false) && !(s.codec_mode != 0u && s.sdr_black_restore != 0u) &&
        !(s.debug_view >= 1u && s.debug_view <= 3u) && !fast && !il_on && !prep_recompute && m.programs[Impl::kPrepFused].pipeline;
    if (halo_wanted) m.start_halo();
    m.adopt_halo(cmd);
    const bool halo = halo_wanted && m.halo_ready && m.halo_keep.handle;
    // Kept at strength 0 and for a while after the switch, which can go back and forth live
    if (s.halo_filter && passes > 1) m.halo_idle = 0;
    else if (m.halo_keep.handle && ++m.halo_idle > Impl::kHaloIdle) m.retire_halo();
    const bool halo_past = m.halo_w == NW && m.halo_h == NH;   // (the last frame ran it)
    m.halo_w = m.halo_h = 0;
    uint32_t last_run = passes - 1u;   // (a zero-strength pass does not run)
    for (float t = 0.f, c = 0.f; halo && v6 && last_run; --last_run) {
        m.strengths(last_run, &t, &c);
        if (t > 0.f || c > 0.f) break;
    }
    for (uint32_t k = 0; k < passes; ++k) {
        // Local patch: StageFrame::first, before pass 2 can overwrite what it is made from. Pass 1's result as step 4
        // below turns the last pass's into the frame's encoding (HDR: the pedestal and the commit), into first_out.
        if (k == 1 && fr.first && m.first_ok) {
            const Image* first = &m.stack_out(0);
            if (m.hdr) {
                m.ensure(cmd, m.first_out, m.capW, m.capH, m.decoded_fmt,
                         VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
                if (frame_pedestal_removal(s, m.hdr, m.units)) {
                    const V6Constants red = make_v6(s, m.f6, W, H, W, H, NW, NH, NW, NH, final_transfer, final_color,
                                                    s.chroma_clamp_stops, m.ratio_resolve);
                    const VkDescriptorSet set = final_shaped
                        ? m.S(Impl::kReduce6Unshaped, {{0, w0.view}, {1, m.proxy.view}, {2, m.neural.view},
                                                       {3, m.scale_or_work0()}, {4, m.block_mean.view}})
                        : m.S(Impl::kReduce6, {{0, first->view}, {1, w0.view}, {2, m.scale_or_work0()},
                                               {3, w0.view}, {4, m.block_mean.view}});
                    m.dispatch(cmd, final_shaped ? Impl::kReduce6Unshaped : Impl::kReduce6, set, &red, sizeof red,
                               (W + 31) / 32, (H + 31) / 32);
                }
                const V6Constants com = make_v6(s, m.f6, W, H, W, H, W, H, W, H, final_transfer, final_color, 0.f);
                const Impl::P commit = !m.units.absolute && m.feed != kFeedV1 ? Impl::kCommitExposure : Impl::kCommit6;
                m.dispatch(cmd, commit,
                           m.S(commit, {{0, first->view}, {1, w0.view},
                                        {2, commit == Impl::kCommitExposure ? m.scale.view : m.scale_or_work0()},
                                        {3, w0.view}, {4, m.first_out.view}, {5, m.block_mean.view}}),
                           &com, sizeof com, gx, gy);
                first = &m.first_out;
            }
            m.blit_first(cmd, first->handle, VK_IMAGE_LAYOUT_GENERAL, fr.first);
        }
        float transfer = 1.f, color = 1.f;
        m.strengths(k, &transfer, &color);
        const Image& ref = k == 0 ? (m.hdr ? w0 : m.original) : m.stack_out(k - 1);
        Image& write = m.stack_out(k);
        // the SDR frame read where it is (one pass): its view and sets naming it from the borrow pool
        const bool ref_frame = !m.hdr && k == 0 && read_in_place;
        const VkImageView ref_view = ref_frame ? borrow->in : ref.view;
        const auto SR = [&](Impl::P prog, const std::map<uint32_t, VkImageView>& v) {
            return ref_frame ? m.set_for(m.programs[prog], v, {}, borrow->pool) : m.S(prog, v);
        };
        if (v6 && transfer <= 0.f && color <= 0.f) {
            // An explicit zero-strength pass carries the running image across exactly.
            Impl::copy_general(cmd, ref, write);
            executed = int32_t(k);
            final_transfer = final_color = 0.f;
            final_shaped = false;
            continue;
        }
        // 3a. encode: the running image -> the proxy at the network's extent.
        if (v6) {
            if (m.prep_on && k > 0) prep_forward_hdr(ref, false);
            const Image& src = m.prep_on ? m.work_p : ref;
            if (m.prep_on && pp.curve != 0) {
                // Preprocess's curve in place of RenoDX's: the same footprint and sRGB, no toe or shoulder.
                const uint32_t push[4] = {NW, NH, W, H};
                m.dispatch(cmd, Impl::kPrepEncode, m.S(Impl::kPrepEncode, {{0, m.work_p.view}, {4, m.proxy.view}}), push,
                           sizeof push, nx, ny);
            } else {
                V6Constants enc = make_v6(s, m.f6, NW, NH, W, H, NW, NH, NW, NH, transfer, color, 0.f);
                if (prep_normalise) enc.divisor = 1.f;   // Preprocess's forward half divided already
                m.dispatch(cmd, Impl::kEncode6,
                           m.S(Impl::kEncode6, {{0, src.view}, {1, src.view}, {2, src.view}, {3, m.scale_or_work0()},
                                                {4, m.proxy.view}}),
                           &enc, sizeof enc, nx, ny);
            }
        } else {
            LegacyConstants c{};
            c.size[0] = NW; c.size[1] = NH; c.source_size[0] = W; c.source_size[1] = H;
            c.proxy_size[0] = c.neural_size[0] = NW; c.proxy_size[1] = c.neural_size[1] = NH;
            c.paper_white_scale = s.paper_white_scale; c.transfer_strength = transfer; c.color_strength = color;
            c.hdr = 0; c.diffuse_white_nits = s.diffuse_white_nits;
            // NRLookUpsample 3 (area input) feeds the network the area mean instead of a point, where the edit is
            // carried back by the transport (RenoDX sets it after the shared bind, dword 16). NRSpatialCompression: always
            // (its compressed periphery would alias point by point; in the band at the working scale 1 one pixel either way)
            if (spatial || (ls.upsample == look::kUpsampleAreaInput && (NW < W || NH < H) &&
                            look::transport_wanted(ls, NW, NH, W, H)))
                c.padding[0] = look::kAreaEncode;
            if (prep_fused) {   // renodx_prep_fused - the meter on the frame, then the encode and the forward half
                PrepFusedPush fp{m.prep_push, color};
                fp.p.flags |= kPrepApart;
                const VkDescriptorSet set = m.set_for(m.programs[Impl::kPrepFused],
                    {{1, m.proxy.view}, {2, m.prep_keep.view}, {3, m.neural.view}, {4, prep_scale}, {5, ref_view},
                     {6, borrow->out}}, prep_state, borrow->pool);
                if (k == 0 && pp.exposure == 1) m.dispatch(cmd, Impl::kPrepFused, set, &fp, sizeof fp, 1, 1);
                fp.p.mode = 3;
                m.dispatch(cmd, Impl::kPrepFused, set, &fp, sizeof fp, nx, ny);
            } else {
            m.dispatch(cmd, Impl::kEncodeL,
                       SR(Impl::kEncodeL, {{0, ref_view}, {1, ref_view}, {2, ref_view}, {3, ref_view}, {4, m.proxy.view}}),
                       &c, sizeof c, nx, ny);
            }
            if (m.prep_on && !prep_fused) {   // the network's input in place, P kept (renodx_prep.comp mode 1); the meter once a frame
                // the network's input into prep_keep, the proxy left as P - nothing kept or put back
                PrepPush pp_push = m.prep_push;
                if (prep_apart) pp_push.flags |= kPrepApart;
                const VkDescriptorSet set = m.S(Impl::kPrep, {{1, m.proxy.view}, {2, m.prep_keep.view}, {3, m.neural.view}, {4, prep_scale}},
                                                prep_state);
                if (k == 0 && pp.exposure == 1) m.dispatch(cmd, Impl::kPrep, set, &pp_push, sizeof pp_push, 1, 1);
                pp_push.mode = 1;
                m.dispatch(cmd, Impl::kPrep, set, &pp_push, sizeof pp_push, nx, ny);
            }
        }
        // Work in the input the network actually reads, including SDR Preprocess APART.
        const VkImageView fast_input = prep_apart ? m.prep_keep.view : m.proxy.view;
        const float nfast = s.fast_method == 0u ? float(il_n) : std::clamp(s.fast_passes[fast_slot], 1.f, 8.f);
        const uint32_t segment = std::min(uint32_t(nfast), 3u) - 1u;
        const float kt[] = {1.f, 1.77f, 2.36f, 2.94f}, wt[] = {0.f, 0.5f, 0.67f, 0.75f};
        const float part = nfast - float(segment + 1u);
        const float fast_k = nfast > 4.f ? 2.94f + 0.58f * (nfast - 4.f) : kt[segment] + part * (kt[segment + 1] - kt[segment]);
        const float fast_w = nfast > 4.f ? std::min(0.8f, 1.f - 1.f / nfast) : wt[segment] + part * (wt[segment + 1] - wt[segment]);
        if (fast) m.ensure_st(cmd, NW, NH, fast_history);
        if (fast_feedback && motion_copied) {
            struct { uint32_t size[2], low[2], mbase[2], mgrid[2]; float mscale[2], w; uint32_t flags, block; float cstop, darkcol; }
                fp{{NW, NH}, {(NW + 3) / 4, (NH + 3) / 4}, {}, {fr.motion.width, fr.motion.height},
                   {fr.motion_scale_x * float(NW), fr.motion_scale_y * float(NH)}, fast_w,
                   16u | 2u | (m.st_valid ? 1u : 0u), 4u, 0.f, 0.45f};
            const bool borrowed = borrow && borrow->motion;
            if (borrowed) { fp.mbase[0] = fr.motion_x; fp.mbase[1] = fr.motion_y; }
            const std::map<uint32_t, VkImageView> views{{0, m.st_f0[m.st_cur].view}, {2, m.st_f1[m.st_cur].view},
                {1, borrowed ? borrow->motion : m.motion.view}, {4, fast_input}, {5, m.st_fbadd.view}};
            m.dispatch(cmd, Impl::kStFbIn, borrowed ? m.set_for(m.programs[Impl::kStFbIn], views, {}, borrow->pool)
                                                   : m.S(Impl::kStFbIn, views), &fp, sizeof fp, nx, ny);
        }
        // 3b. the network.
        const bool reset = reset_all || (k > 0 && !s.chained_history);
        p.image = prep_apart ? m.prep_keep.handle : m.proxy.handle;
        m.mark(cmd, "before-network");
        // The motion vectors as Interleaved reads them: in place or the stage's copy, the region's
        // base, normalised units to the network's pixels.
        const bool mv_borrowed = borrow && borrow->motion;
        const VkImageView mv_view = !motion_copied ? VK_NULL_HANDLE : mv_borrowed ? borrow->motion : m.motion.view;
        const uint32_t mv_base[2] = {mv_borrowed ? fr.motion_x : 0u, mv_borrowed ? fr.motion_y : 0u};
        const float mv_scale[2] = {fr.motion_scale_x * float(NW), fr.motion_scale_y * float(NH)};
        // (a set naming a borrowed view - the game's vectors, or Interleaved's view of the game's depth, made every
        // frame - is this recording's only: the set cache keys on view handles, and a freed view's handle comes back for
        // a later frame's view; a cached set then read another frame's depth guide copy)
        const auto set_of = [&](Impl::P prog, const std::map<uint32_t, VkImageView>& v) {
            return mv_borrowed || (borrow && borrow->depth) ? m.set_for(m.programs[prog], v, {}, borrow->pool) : m.S(prog, v);
        };
        const auto after_network = [&] {
            Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                                     VK_ACCESS_TRANSFER_WRITE_BIT);
        };
        if (il_on && mv_view) {
            // Both presets share the original input/history path; preset2 stabilizes the displayed result.
            // Passes (fast) Interleaved: one slot a frame (every slot, in order, on a reset = legacy N), its input the
            // frame + the earlier slots' moved increments, the answer the frame + every increment.
            m.ensure_il(cmd, NW, NH, il_n, il_preset);
            const bool stable = il_preset == 2u;
            auto il_program = stable ? Impl::kIl : Impl::kIl0;
            // each slot's network reads a history one frame old, made from last frame's increments (NR_IL_HIST=0, research:
            // its own history, several frames old, moved by the composed vectors)
            static const bool il_fresh_history = [] { const char* e = std::getenv("NR_IL_HIST"); return !(e && e[0] == '0'); }();
            // The anti-ghost set (on; NR_IL_ANTIGHOST=0 turns it off, NR_IL_VTRUST / BOX / FILL / DEPTH=0 one part): moved
            // increments are not used where they belong to something else now - disocclusion by the vectors and by the
            // game's depth (FSR2/3), the picture they were made on gone from the neighbourhood (FSR2's history box) - and
            // are filled from their usable surroundings (push-pull, as frame interpolation fills its holes).
            static const bool il_ag = [] { const char* e = std::getenv("NR_IL_ANTIGHOST"); return !(e && e[0] == '0'); }();
            const auto il_switch = [](const char* name) { const char* e = std::getenv(name); return e && e[0] ? e[0] != '0' : il_ag; };
            // NR_IL_JUDGE=k0,k1 (research): the network's own new increment for this slot against its moved old one - where they
            // disagree (relative difference k0..k1) the other slots' moved increments are not used
            static const std::pair<bool, std::pair<float, float>> il_judge = [] {
                const char* e = std::getenv("NR_IL_JUDGE"); float a = 0.6f, b = 1.2f;
                if (!e || !e[0] || e[0] == '0') {
                    const char* x = std::getenv("NR_IL_BOX"); a = 0.02f; b = 0.06f;   // (NR_IL_BOX=k0,k1: its range)
                    if (x && x[0] && x[0] != '0' && std::sscanf(x, "%f,%f", &a, &b) != 2) { a = 0.02f; b = 0.06f; }
                    return std::make_pair(false, std::make_pair(a, b));
                }
                std::sscanf(e, "%f,%f", &a, &b); return std::make_pair(true, std::make_pair(a, b)); }();
            // The game's depth for the disocclusion check (1, 2) and vector dilation (1, 3): NRFastInterleavedDepthDisocclusion picks
            // 1 (on, 0.0.9's) or 3 (off); NR_IL_DEPTH (research) overrides it
            static const int il_depth_env = [] { const char* e = std::getenv("NR_IL_DEPTH"); return e && e[0] ? std::atoi(e) : -1; }();
            const uint32_t il_depth_mode = il_depth_env >= 0 ? uint32_t(il_depth_env) : !il_ag ? 0u : s.fast_interleaved_depth_disocclusion ? 1u : 3u;
            if (il_depth_mode != m.il_depth_mode_said) {   // (the switch, live: said once each time it changes)
                m.il_depth_mode_said = il_depth_mode;
                nr::logf("[nr] RenoDX stage: Interleaved depth disocclusion check %s (depth mode %u%s)",
                         il_depth_mode == 1u || il_depth_mode == 2u ? "on" : "off", unsigned(il_depth_mode),
                         il_depth_env >= 0 ? ", NR_IL_DEPTH" : "");
            }
            VkImageView depth_view = VK_NULL_HANDLE;
            const VkImageAspectFlags depth_aspects =
                fr.depth.format == VK_FORMAT_D32_SFLOAT || fr.depth.format == VK_FORMAT_D16_UNORM || fr.depth.format == VK_FORMAT_X8_D24_UNORM_PACK32
                    ? VK_IMAGE_ASPECT_DEPTH_BIT
                : fr.depth.format == VK_FORMAT_D32_SFLOAT_S8_UINT || fr.depth.format == VK_FORMAT_D24_UNORM_S8_UINT || fr.depth.format == VK_FORMAT_D16_UNORM_S8_UINT
                    ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            if (il_depth_mode && fr.depth.image && (fr.depth.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
                VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                vi.image = fr.depth.image; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fr.depth.format;
                vi.subresourceRange = {VkImageAspectFlags(depth_aspects == VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT), 0, 1, 0, 1};
                if (vkCreateImageView(m.device, &vi, nullptr, &depth_view) == VK_SUCCESS) {
                    if (!borrow) borrow = &m.borrow_slot();
                    borrow->depth = depth_view;
                    if (!m.il_depth_logged) { m.il_depth_logged = true; nr::logf("[nr] RenoDX stage: Interleaved reads the game's depth (VkFormat %u, %ux%u, layout %d -> %d)", unsigned(fr.depth.format), fr.depth.width, fr.depth.height, int(fr.depth.before), int(fr.depth.after)); }
                } else depth_view = VK_NULL_HANDLE;
            }
            const auto depth_layout = [&](bool to_general) {
                VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                b.oldLayout = to_general ? fr.depth.before : VK_IMAGE_LAYOUT_GENERAL; b.newLayout = to_general ? VK_IMAGE_LAYOUT_GENERAL : fr.depth.after;
                b.srcAccessMask = to_general ? fr.depth.before_access : 0; b.dstAccessMask = to_general ? VK_ACCESS_SHADER_READ_BIT : fr.depth.after_access;
                b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = fr.depth.image; b.subresourceRange = {depth_aspects, 0, 1, 0, 1};
                vkCmdPipelineBarrier(cmd, to_general ? fr.depth.before_stage : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     to_general ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : fr.depth.after_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
            };
            struct { uint32_t size[2], mbase[2], mgrid[2]; float mscale[2]; uint32_t mode, slot, n, flags; float k0, k1; uint32_t dbase[2], dgrid[2];
                     uint32_t styles; float pad0; float inten[4]; } ip{
                {NW, NH}, {mv_base[0], mv_base[1]}, {fr.motion.width, fr.motion.height}, {mv_scale[0], mv_scale[1]}, 0u, 0u, il_n, 0u,
                il_judge.second.first, il_judge.second.second, {fr.depth_x, fr.depth_y}, {fr.depth.width ? fr.depth.width : 1u, fr.depth.height ? fr.depth.height : 1u},
                0u, 0.f, {1.f, 1.f, 1.f, 1.f}};
            // Each pass's Intensity and Style as the session gives them (pass_controls: pass 1's, or the pass's own once its
            // "Same as pass 1" is off; the Intensity always the pass's own). Not plain (a Style, an Intensity other than 1):
            // the slots' networks run plain and the stage composes - the slots' histories must be the network's own
            // output, not the graded answer, or the grade comes round again every frame (Natural: grey, then noise).
            bool il_graded = false, il_styled = false;
            for (uint32_t k = 0; k < 4; ++k) {
                const bool own = k > 0 && !s.pass_follow[k - 1];
                const uint32_t st = fr.style_grade ? std::min(own ? s.pass_style[k - 1] : s.style, 2u) : 0u;
                const float in = k == 0 ? s.intensity : s.pass_intensity[k - 1];
                ip.styles |= st << (2 * k); ip.inten[k] = in;
                if (k < il_n && (st != 0 || in != 1.0f)) il_graded = true;
                if (k < il_n && st != 0) il_styled = true;
            }
            // [Network] Style Grade Acceleration: a pass with a Style is graded by the program with the grade in closed
            // form (the same grade; a frame without a Style keeps the plain program)
            if (il_styled && fr.style_grade_accel) {
                il_program = stable ? Impl::kIlGa : Impl::kIl0Ga;
                m.ensure_il_ga(il_program);
            }
            if (il_styled && m.il_grade_form != (fr.style_grade_accel ? 2 : 1)) {
                m.il_grade_form = fr.style_grade_accel ? 2 : 1;
                nr::logf("[nr] RenoDX stage: Interleaved's Style grade %s",
                         fr.style_grade_accel ? "in closed form (Style Grade Acceleration)" : "step by step");
            }
            // (the increments mean the network's own output or the graded answer: a change between them starts over)
            if (il_graded != m.il_graded_last) { m.il_valid = false; m.il_graded_last = il_graded; }
            bool il_moved = false;   // (a normal frame: the slots' increments were moved, the judge may compare)
            static const bool il_fill = il_switch("NR_IL_FILL");
            // NR_IL_BOX=k0,k1 (research): not used where last frame's picture they come from is outside this frame's 3 x 3
            // range by k0..k1 (the judge's k0 / k1 are shared: the two are not tried together)
            static const bool il_box = il_switch("NR_IL_BOX");
            // The vector test predicts the flow's change over the move (a camera turn's flow is not uniform): 2 (default) the
            // gradient here, at the source and their mean; 1 here only; NR_IL_VLIN=0 as before (rejects static walls in turns)
            static const uint32_t il_vlin = [] { const char* e = std::getenv("NR_IL_VLIN"); return e && e[0] ? uint32_t(std::atoi(e)) : 2u; }();
            // NR_IL_VPREV (research): the vector test compares with last frame's vector at the source (il_mv's ring) - 1 only
            // that (fails: a shaking camera changes its velocity every frame), 2 the better of it and this frame's
            static const uint32_t il_vprev = [] { const char* e = std::getenv("NR_IL_VPREV"); return e && e[0] ? uint32_t(std::atoi(e)) : 0u; }();
            // Content coming in from outside the picture is filled from its neighbours (NR_IL_EDGE=0: left to this frame's slot)
            static const bool il_edge = il_switch("NR_IL_EDGE");
            // The fill takes from what lies at the hole's depth (a depth pyramid, joint bilateral; NR_IL_DFILL=0: from all around)
            static const bool il_dfill = il_switch("NR_IL_DFILL");
            // NR_IL_DEBUG (research): 1 the moved increments not used shown red, 2 each test in its colour, 3 the game's depth
            static const uint32_t il_debug = [] { const char* e = std::getenv("NR_IL_DEBUG"); return e && e[0] ? uint32_t(std::atoi(e)) : 0u; }();
            // the network's input: this frame's Base image, where steps 0 / 4 put the slot's input (the proxy kept)
            const auto il_input = [&] {
                ColourFrame in = p;
                in.image = (m.il_bcur ? m.il_base2 : m.il_base).handle;
                return in;
            };
            const auto il = [&](uint32_t mode, uint32_t slot, bool move) {
                if (mode == 3u) m.il_bcur ^= 1u;   // (Base: this frame's written, last frame's read)
                if (mode == 3u) return;   // (the proxy kept, il.comp flags & 268435456: no Base copy - the pair's turn only)
                if (mode == 0u) m.il_cur ^= 1u;
                const Image& base = m.il_bcur ? m.il_base2 : m.il_base;
                const Image& base_prev = m.il_bcur ? m.il_base : m.il_base2;
                const uint32_t d = m.il_cur, o = d ^ 1u;
                // NR_IL_TRUST=1 (research, off: no gain on the test sets): the moved increments not used where neither last
                // frame's moved picture nor the one in place fits this frame's
                static const bool il_trust = [] { const char* e = std::getenv("NR_IL_TRUST"); return e && e[0] == '1'; }();
                ip.mode = mode; ip.slot = slot;
                // NR_IL_VTRUST=1 (research): not used where the place they come from shows something moving differently now
                static const bool il_vtrust = il_switch("NR_IL_VTRUST");
                // NR_IL_FILL=1 (research): increments not used are replaced by their usable neighbours' (a pyramid)
                ip.flags = (move ? 1u : 0u) | (mode == 0u && move && il_fresh_history ? 2u : 0u) | (move && il_trust ? 4u : 0u) |
                           268435456u |
                           (stable && (mode == 6u || mode == 1u) && m.il_lf_valid ? 16u : 0u) |
                           (stable && depth_view ? 131072u : 0u) |
                           (move && il_vtrust ? 8u : 0u) | (mode == 1u && il_judge.first && il_moved ? 32u : 0u) |
                           (il_fill && il_moved ? 64u : 0u) | (move && il_box ? 128u : 0u) |
                           (mode == 0u && il_fill && il_moved ? 536870912u : 0u) |
                           (mode == 0u && il_fill && il_moved && il_dfill && depth_view ? 1073741824u : 0u) |
                           (depth_view && move && (il_depth_mode == 1u || il_depth_mode == 3u) ? 256u : 0u) |
                           (depth_view && move && (il_depth_mode == 1u || il_depth_mode == 2u) ? 512u : 0u) | (fr.depth_inverted ? 1024u : 0u) |
                           (il_graded ? 2048u : 0u) |
                           (mode == 1u && il_moved && (il_trust || il_vtrust || il_box || (depth_view && (il_depth_mode == 1u || il_depth_mode == 2u))) ? 65536u : 0u) |
                           (mode == 1u && il_moved && il_debug ? 262144u : 0u) | ((mode == 1u && il_moved) || (mode == 0u && move) ? (il_debug == 2u ? 2097152u : 0u) : 0u) |
                           (mode == 1u && il_moved && il_debug == 3u ? 4194304u : 0u) | (move && il_vlin ? 524288u : 0u) |
                           (move && il_vlin > 1u ? 1048576u : 0u) | (move && il_vprev == 1u ? 8388608u : 0u) | (move && il_vprev == 2u ? 16777216u : 0u) | (move && il_edge ? 33554432u : 0u) |
                           (mode == 4u && il_dfill && depth_view ? 67108864u : 0u);
                // slots beyond N: the first slot's images bound in their place (never read or written)
                // (the network's own input: the proxy, or with SDR [Preprocess] its image apart)
                std::map<uint32_t, VkImageView> v{{0, fast_input}, {1, m.neural.view}, {2, base.view}, {3, mv_view}, {20, m.il_hist.view},
                                                  {21, base_prev.view}, {22, m.il_trust.view}, {43, m.il_tdbg.view}};
                for (uint32_t l = 0; l < 6; ++l) { v[23 + l] = m.il_pyr[l].view; v[37 + l] = m.il_dpyr[l].view; }
                v[44] = m.il_pyr[0].view; v[45] = m.il_dpyr[0].view;   // (step 0 makes the pyramid's first level)
                if (stable) { v[46] = m.il_lf[m.il_lfcur ^ 1u].view; v[47] = m.il_lf[m.il_lfcur].view; }
                v[29] = depth_view ? depth_view : m.il_trust.view;
                v[30] = m.il_depth[m.il_dcur].view; v[31] = m.il_depth[m.il_dcur ^ 1u].view;
                v[36] = m.il_ring[(m.il_ring_cur + 2u) % 3u].view;
                for (uint32_t i = 0; i < Impl::kIlSlots; ++i) {
                    v[4 + i] = m.il_inc[o][i < il_n ? i : 0].view;
                    v[12 + i] = m.il_inc[d][i < il_n ? i : 0].view;
                }
                static const bool prof_modes = [] { const char* e = std::getenv("NR_IL_PROFMODES"); return e && e[0] == '1'; }();
                if (prof_modes) m.mark_name = "il" + std::to_string(mode);
                m.step_pipeline = mode < 8 ? m.programs[il_program].steps[mode] : VK_NULL_HANDLE;
                m.dispatch(cmd, il_program, set_of(il_program, v), &ip, sizeof ip, nx, ny);
                m.step_pipeline = VK_NULL_HANDLE;
                m.mark_name.clear();
            };
            // this frame's vectors into the ring; a slot's history `age` frames old: the composed vector
            struct { uint32_t size[2], mbase[2], mgrid[2]; float mscale[2]; uint32_t mode, cur, age; } vp{
                {NW, NH}, {mv_base[0], mv_base[1]}, {fr.motion.width, fr.motion.height}, {mv_scale[0], mv_scale[1]}, 0u, m.il_ring_cur, 0u};
            const auto vectors = [&](uint32_t mode, uint32_t age) {
                vp.mode = mode; vp.age = age;
                m.dispatch(cmd, Impl::kIlMv, set_of(Impl::kIlMv, {{0, mv_view}, {1, m.il_ring[0].view}, {2, m.il_ring[1].view},
                    {3, m.il_ring[2].view}, {4, m.il_ring[0].view}, {5, m.il_ring[1].view}, {6, m.il_ring[2].view}, {7, m.il_comp.view}}),
                    &vp, sizeof vp, nx, ny);
            };
            if (!il_fresh_history || il_vprev) vectors(0u, 0u);
            if (depth_view) { depth_layout(true); m.il_dcur ^= 1u; il(5u, 0u, false); m.il_depth_const = false; }
            else if (stable && !m.il_depth_const) {
                il(5u, 0u, false); m.il_dcur ^= 1u; il(5u, 0u, false);
                m.il_depth_const = true;
            }
            if (reset || !m.il_valid) {
                m.il_lf_valid = false;
                if (depth_view) depth_layout(false);   // (the game's depth back before the network reads it)
                m.network_motion = Stage::NetworkMotion{false, {}, {}, il_graded};
                for (uint32_t j = 0; j < il_n; ++j) {
                    il(3u, j, false); il(0u, j, false); invoke_network(j, il_input(), n, true); after_network(); il(1u, j, false);
                    if (j + 1 < il_n) ++ran;
                    m.il_last[j] = 0;
                }
                m.network_motion = {};
                m.il_valid = true; m.il_frame = 1;
            } else {
                const uint32_t slot = m.il_frame % il_n, age = std::min(m.il_frame - m.il_last[slot], 3u);   // (age: NR_IL_HIST=0 only)
                if (!il_fresh_history) vectors(1u, age);
                il(3u, slot, true); il_moved = true;
                il(0u, slot, true);
                if (il_fill) {
                    // the pyramid of the usable moved increments (this frame's, written by mode 0), then the fill
                    const bool dfill = il_dfill && depth_view;
                    uint32_t sw = NW, sh = NH;
                    for (uint32_t l = 0; l < 6; ++l) {
                        const uint32_t dw = (sw + 1) / 2, dh = (sh + 1) / 2;
                        if (l == 0) { sw = dw; sh = dh; continue; }   // (step 0 made the first level)
                        struct { uint32_t ssize[2], dsize[2], mode, n, flags; } pp{{sw, sh}, {dw, dh}, l ? 1u : 0u, il_n, dfill ? 1u : 0u};
                        std::map<uint32_t, VkImageView> v{{0, m.il_trust.view}, {9, m.il_pyr[l ? l - 1 : 1].view}, {10, m.il_pyr[l].view},
                                                          {11, m.il_depth[m.il_dcur].view}, {12, m.il_dpyr[l ? l - 1 : 1].view}, {13, m.il_dpyr[l].view}};
                        for (uint32_t i = 0; i < Impl::kIlSlots; ++i) v[1 + i] = m.il_inc[m.il_cur][i < il_n ? i : 0].view;
                        m.dispatch(cmd, Impl::kIlPp, set_of(Impl::kIlPp, v), &pp, sizeof pp, (dw * il_n + 15) / 16, (dh + 15) / 16);
                        sw = dw; sh = dh;
                    }
                    il(4u, slot, true);
                }
                if (depth_view) depth_layout(false);
                ColourFrame comp;
                comp.image = m.il_comp.handle; comp.format = VK_FORMAT_R16G16_SFLOAT; comp.width = NW; comp.height = NH;
                comp.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
                ColourFrame hist = comp;
                hist.image = m.il_hist.handle; hist.format = VK_FORMAT_R16G16B16A16_SFLOAT;
                m.network_motion = il_fresh_history ? Stage::NetworkMotion{false, {}, hist, il_graded} : Stage::NetworkMotion{true, comp, {}, il_graded};
                invoke_network(slot, il_input(), n, false);
                m.mark(cmd, "network-il");   // (NR_RENODX_PROF: the network apart from the slots' steps around it)
                m.network_motion = {};
                after_network();
                if (stable) { m.il_lfcur ^= 1u; il(6u, slot, false); m.il_lf_valid = true; }
                il(1u, slot, false);
                m.il_last[slot] = m.il_frame++;
            }
            m.il_ring_cur = (m.il_ring_cur + 1u) % 3u;
        } else {
            invoke_network(k, p, n, reset);
        }
        m.mark(cmd, "network");
        ++ran;
        // Its answer, whoever wrote it, before the compose and the resolve read it.
        Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT);
        if (fast) {
            const bool fb = fast_feedback && motion_copied;
            struct { uint32_t size[2], low[2]; float k; uint32_t mode; float halo, chroma; uint32_t satkeep;
                     float fine, base, rho, lam, dcol, cfloor, ring, ccap, nohalo; uint32_t restored; float ocap, darkcol; }
                ap{{NW, NH}, {(NW + 3) / 4, (NH + 3) / 4}, fast_k, fb ? (s.fast_method == 3u ? 8u : 6u) : 9u,
                   fb ? nfast - 1.f : (s.fast_halo_limit[fast_slot] ? 0.f : 1.f), fb ? 0.6f : 0.3f, bits(0.5f),
                   fb ? 1.f : 2.f, 1.f, 0.3f, 0.f, 0.5f, fb ? 0.f : 0.6f, 2.f, fb ? 0.f : 2.5f,
                   fb ? (s.fast_halo_limit[fast_slot] ? 1.f : 0.5f) : 0.f, 0u, fb ? -0.5f : 0.f, fb ? 0.45f : 0.f};
            if (fb && s.fast_method == 2u) ap.k = nfast - 1.f;
            // Fine detail: Extrapolation's fine band, Feedback's detail add (k), Hybrid's feedback branch's (halo);
            // (the chosen method's own Fine)
            const float fine = s.fast_fine[fast_slot];
            if (fine != 1.f) {
                if (!fb) ap.fine *= fine;
                else if (s.fast_method == 2u) ap.k *= fine;
                else { ap.halo *= fine; ap.fine = fine; }   // Hybrid: feedback branch and overlay's fine part
            }
            ap.restored = fb ? 1u : 0u;   // with feedback also P given back and this frame's edit's cell means
            const bool edit = s.fast_method == 4u;   // Edit strength: the apply alone (no fine part, no guided filter)
            if (edit) { ap.mode = 10u; ap.k = std::clamp(s.fast_edit_strength, 0.f, 4.f); }
            const uint32_t pp[5] = {NW, NH, (NW + 3) / 4, (NH + 3) / 4, fb ? 1u : 0u};
            if (!edit) {
                m.dispatch(cmd, Impl::kStPrep, m.S(Impl::kStPrep, {{0, fast_input}, {1, m.neural.view},
                    {4, m.st_fineh.view}, {5, m.st_d0.view}, {6, m.st_d1.view}}), pp, sizeof pp, nx, ny);
                m.st_gf(cmd, NW, NH, m.st_g0, m.st_g1, fb ? 2u : 4u, fb ? 1e9f : 1e-3f);
            }
            m.dispatch(cmd, Impl::kStApply, m.S(Impl::kStApply,
                {{0, fast_input}, {1, fb ? m.st_fbadd.view : m.st_fineh.view}, {2, m.st_g0.view}, {3, m.st_g1.view}, {4, m.neural.view}, {5, m.st_fineh.view},
                 {6, m.st_d0.view}, {7, m.st_d1.view}}),
                &ap, sizeof ap, nx, ny);
            if (fb) {   // filtered into the next frame's history
                m.st_gf(cmd, NW, NH, m.st_f0[m.st_cur ^ 1u], m.st_f1[m.st_cur ^ 1u], 2u, 1e9f);
                m.st_cur ^= 1u; m.st_valid = true;
            }
            m.mark(cmd, "fast-apply");
        }
        // SDR with Preprocess: transfer the edit back through the bounded inverse, restore P to the proxy (mode 2, RESTORE). Not on the
        // last pass while NR Control's debug view shows this layer: the view is of the network's own input and answer
        // (fix list B3), and it replaces the picture this pass would make.
        const bool debug_raw = s.debug_view >= 1u && s.debug_view <= 3u && k + 1 == passes;
        if (prep_fused) {   // the back half and RenoDX's decode into the frame (renodx_prep_fused mode 4)
            if (!store_prepared) prepare_store();
            store_prepared = true;
            PrepFusedPush fp{m.prep_push, color};
            fp.p.mode = 4;
            fp.p.flags = (fp.p.flags & ~uint32_t(kPrepReset)) | uint32_t(kPrepApart);
            m.dispatch(cmd, Impl::kPrepFused, m.set_for(m.programs[Impl::kPrepFused],
                {{1, m.prep_keep.view}, {2, m.proxy.view}, {3, m.neural.view}, {4, prep_scale}, {5, ref_view},
                 {6, borrow->out}}, prep_state, borrow->pool), &fp, sizeof fp, nx, ny);
        } else if (m.prep_on && !m.hdr && !debug_raw) {
            PrepPush back = m.prep_push;
            back.mode = 2;
            back.flags = (back.flags & ~uint32_t(kPrepReset)) | (prep_apart ? 0u : uint32_t(kPrepRestore));
            // (off; NR_PREP_RECOMP=1 runs it): the network's input made again from P, not
            // read - exact (half_rtz) but slower (4K prep 0.635 -> 0.757 ms: mode 2 is ALU-bound, the forward costs more)
            static const bool recompute = [] { const char* e = std::getenv("NR_PREP_RECOMP"); return e && e[0] == '1'; }();
            if (prep_apart && recompute) back.flags |= kPrepRecompute;
            const VkImageView nin = prep_apart ? m.prep_keep.view : m.proxy.view, kept = prep_apart ? m.proxy.view : m.prep_keep.view;
            m.dispatch(cmd, Impl::kPrep,
                       m.S(Impl::kPrep, {{1, nin}, {2, kept}, {3, m.neural.view}, {4, prep_scale}}, prep_state),
                       &back, sizeof back, nx, ny);
            m.mark(cmd, "prep-back");
        }
        // Local patch: the outline passes 2+ added beside strong edges, taken out of the last answer (halo_filter.comp)
        if (halo) {
            if (ran == 1) m.halo_steps(cmd, NW, NH, 0.f, {}, 0u, 0u);
            else if (k == last_run) {
                Impl::HaloMotion mv;
                if (motion_copied && !reset_all && halo_past) {
                    const bool in_place = borrow && borrow->motion;
                    mv = {in_place ? borrow->motion : m.motion.view, in_place ? borrow->pool : VK_NULL_HANDLE,
                          {in_place ? fr.motion_x : 0u, in_place ? fr.motion_y : 0u}, {fr.motion.width, fr.motion.height},
                          {fr.motion_scale_x * float(NW), fr.motion_scale_y * float(NH)}};
                }
                m.halo_cur ^= 1u;
                m.halo_steps(cmd, NW, NH, s.halo_filter_strength, mv, 1u, 7u);
                m.halo_w = NW; m.halo_h = NH;
            }
        }
        // 3c. the look: Adjust NR's look, Detail stability, edge-aware upsampling.
        // SDR in place at the frame's extent with the look shaping and the black-level restore: the compose decodes
        // (look_compose_decode); its store into the output comes after everything that read the frame. NR_RDX_CD=0: apart.
        static const bool cd_on = [] { const char* e = std::getenv("NR_RDX_CD"); return e && e[0] == '1'; }();
        // (tried 10-25: look_compose_decode is slower than the two programs - 1.10 / 1.43 ms against 0.70 + 0.37 at 4K,
        // the compose loses its occupancy - so it stays apart; NR_RDX_CD=1 runs the fused one)
        // RunBlackLevelRestore: on every codec but Classic, unless NRSdrBlackRestore is Off (0, the default)
        const bool sdr_restore = s.codec_mode != 0u && s.sdr_black_restore != 0u;
        const float restore_mode = float(s.sdr_black_restore == 3u ? 0u : s.sdr_black_restore);   // the apply's: 0 auto, 1, 2
        const bool fuse_cd = sdr_inplace && cd_on && sdr_restore && NW == W && NH == H && look::dispatched(ls, false);
        Impl::ComposeDecode cd;
        if (fuse_cd) {
            cd.out = store_in_place ? borrow->out : write.view;
            cd.color = color;
            cd.borrowed = store_in_place;
            prepare_store();
            store_prepared = true;
        }
        const Impl::Route route = m.run_look(cmd, k, ref_view, ls, motion_copied, fr, reset, borrow, fuse_cd ? &cd : nullptr,
                                             up_fused);
        const bool decode_up = up_fused && route.transport;   // the decode below makes N'_up (legacy_decode_up)
        const VkImageView rp = route.transport ? m.up_proxy.view : m.proxy.view;
        const VkImageView rn = route.transport ? m.up_neural.view : route.shaped ? m.look_out.view : m.neural.view;
        const uint32_t pw = route.transport ? W : NW, ph = route.transport ? H : NH;
        // 3d. resolve onto the running image.
        if (v6 && fuse && k + 1 == passes) {
            const uint32_t qw = decode_up ? NW : pw, qh = decode_up ? NH : ph;   // NrSize for v6_resolve_commit_up
            const V6Constants res = make_v6(s, m.f6, W, H, W, H, qw, qh, qw, qh, transfer, color, s.chroma_clamp_stops,
                                            m.ratio_resolve);
            // decode_up - the pass makes P_up / N'_up itself from P and N' at the network's extent
            const std::map<uint32_t, VkImageView> fv{{0, ref.view}, {1, decode_up ? m.proxy.view : rp},
                                                     {2, decode_up ? m.look_out.view : rn}, {3, m.scale_or_work0()},
                                                     {4, store_in_place ? borrow->out : m.decoded.view}};
            prepare_store();
            const Impl::P rc = decode_up ? Impl::kResolveCommit6Up : prep_resolve ? Impl::kResolveCommit6Prep : Impl::kResolveCommit6;
            const V6PrepConstants pres = prep_constants(res);
            m.dispatch(cmd, rc, store_in_place ? m.set_for(m.programs[rc], fv, {}, borrow->pool) : m.S(rc, fv),
                       prep_resolve ? static_cast<const void*>(&pres) : &res, prep_resolve ? sizeof pres : sizeof res,
                       gx, gy);
            fused = true;
        } else if (v6) {
            const V6Constants res = make_v6(s, m.f6, W, H, W, H, pw, ph, pw, ph, transfer, color, s.chroma_clamp_stops,
                                            m.ratio_resolve);
            const Impl::P rv = prep_resolve ? Impl::kResolve6Prep : Impl::kResolve6;
            const V6PrepConstants pres = prep_constants(res);
            m.dispatch(cmd, rv, m.S(rv, {{0, ref.view}, {1, rp}, {2, rn}, {3, m.scale_or_work0()}, {4, write.view}}),
                       prep_resolve ? static_cast<const void*>(&pres) : &res, prep_resolve ? sizeof pres : sizeof res,
                       gx, gy);
        } else if (sdr_inplace) {
            // the frame read where it is (ref_view), the answer stored into the output when it takes it; with
            // the black-level restore the decode and its reduce in one pass (legacy_decode_reduce: the same values),
            // then the apply on what was stored.
            LegacyConstants c{};
            c.size[0] = W; c.size[1] = H; c.source_size[0] = W; c.source_size[1] = H;
            c.proxy_size[0] = c.neural_size[0] = pw; c.proxy_size[1] = c.neural_size[1] = ph;
            c.paper_white_scale = s.paper_white_scale; c.transfer_strength = transfer; c.color_strength = color;
            c.hdr = 0; c.diffuse_white_nits = s.diffuse_white_nits;
            const VkImageView out_view = store_in_place ? borrow->out : write.view;
            const bool borrowed = ref_frame || store_in_place;
            // (10-25: the unshaped reduce first, on the frame in place, then the decode - 4K still tool 0.174 + 0.146 ms
            // against legacy_decode_reduce's 0.389, ReShade route 0.43 for the fused one; NR_RDX_SPLIT_UNSHAPED=0: fused)
            static const bool split_unshaped = [] { const char* e = std::getenv("NR_RDX_SPLIT_UNSHAPED"); return !(e && e[0] == '0'); }();
            const auto SB = [&](Impl::P prog, const std::map<uint32_t, VkImageView>& v) {
                return borrowed ? m.set_for(m.programs[prog], v, {}, borrow->pool) : m.S(prog, v);
            };
            if (!store_prepared) prepare_store();
            store_prepared = true;
            if (route.fused_decode) {   // decoded and measured by the compose: the apply
                LegacyConstants a = c;
                a.proxy_size[0] = a.neural_size[0] = NW; a.proxy_size[1] = a.neural_size[1] = NH;
                a.padding[0] = s.sdr_black_restore == 1u ? 2.f : 0.061f;
                a.padding[1] = restore_mode;
                m.dispatch(cmd, Impl::kApplyL,
                           SB(Impl::kApplyL, {{0, ref_view}, {1, m.proxy.view}, {2, m.neural.view}, {3, ref_view},
                                              {4, out_view}, {5, m.block_mean.view}}),
                           &a, sizeof a, gx, gy);
            } else if (sdr_restore && route.shaped && split_unshaped) {
                // the unshaped measure reads only the untouched frame and the network's answer, never the
                // decode: the reduce first, on the frame as it is, then the decode stored in place, then the apply
                LegacyConstants r = c;
                r.proxy_size[0] = r.neural_size[0] = NW; r.proxy_size[1] = r.neural_size[1] = NH;
                m.dispatch(cmd, Impl::kReduceLUnshaped,
                           SB(Impl::kReduceLUnshaped, {{0, ref_view}, {1, m.proxy.view}, {2, m.neural.view}, {3, ref_view},
                                                       {4, out_view}, {5, m.block_mean.view}}),
                           &r, sizeof r, (W + 31) / 32, (H + 31) / 32);
                m.dispatch(cmd, Impl::kDecodeL, SB(Impl::kDecodeL, {{0, ref_view}, {1, rp}, {2, rn}, {3, ref_view}, {4, out_view}}),
                           &c, sizeof c, gx, gy);
                LegacyConstants a = r;
                a.padding[0] = s.sdr_black_restore == 1u ? 2.f : 0.061f;
                a.padding[1] = restore_mode;
                m.dispatch(cmd, Impl::kApplyL,
                           SB(Impl::kApplyL, {{0, ref_view}, {1, m.proxy.view}, {2, m.neural.view}, {3, ref_view},
                                              {4, out_view}, {5, m.block_mean.view}}),
                           &a, sizeof a, gx, gy);
            } else if (sdr_restore) {
                LegacyConstants f = c;
                f.padding[0] = route.shaped ? 1.f : 0.f;   // the reduce's measure: the unshaped answer's resolve
                std::memcpy(&f.padding[2], &NW, 4);
                std::memcpy(&f.padding[3], &NH, 4);
                m.dispatch(cmd, Impl::kDecodeReduceL,
                           SB(Impl::kDecodeReduceL, {{0, ref_view}, {1, rp}, {2, rn}, {3, ref_view}, {4, out_view},
                                                     {5, m.block_mean.view}, {6, m.proxy.view}, {7, m.neural.view}}),
                           &f, sizeof f, (W + 31) / 32, (H + 31) / 32);
                LegacyConstants a = c;
                a.proxy_size[0] = a.neural_size[0] = NW; a.proxy_size[1] = a.neural_size[1] = NH;
                a.padding[0] = s.sdr_black_restore == 1u ? 2.f : 0.061f;
                a.padding[1] = restore_mode;
                m.dispatch(cmd, Impl::kApplyL,
                           SB(Impl::kApplyL, {{0, ref_view}, {1, m.proxy.view}, {2, m.neural.view}, {3, ref_view},
                                              {4, out_view}, {5, m.block_mean.view}}),
                           &a, sizeof a, gx, gy);
            } else if (prep_fused) {
                // decoded by renodx_prep_fused mode 4 above
            } else if (decode_up) {
                LegacyConstants u = c;   // ProxySize: the network's extent (look_upsample's NrSize)
                u.proxy_size[0] = u.neural_size[0] = NW; u.proxy_size[1] = u.neural_size[1] = NH;
                m.dispatch(cmd, Impl::kDecodeUpL, SB(Impl::kDecodeUpL, {{0, ref_view}, {1, m.proxy.view}, {2, m.look_out.view},
                                                                       {3, ref_view}, {4, out_view}}),
                           &u, sizeof u, gx, gy);
            } else {
                m.dispatch(cmd, Impl::kDecodeL, SB(Impl::kDecodeL, {{0, ref_view}, {1, rp}, {2, rn}, {3, ref_view}, {4, out_view}}),
                           &c, sizeof c, gx, gy);
            }
        } else {
            LegacyConstants c{};
            c.size[0] = W; c.size[1] = H; c.source_size[0] = W; c.source_size[1] = H;
            c.proxy_size[0] = c.neural_size[0] = pw; c.proxy_size[1] = c.neural_size[1] = ph;
            c.paper_white_scale = s.paper_white_scale; c.transfer_strength = transfer; c.color_strength = color;
            c.hdr = 0; c.diffuse_white_nits = s.diffuse_white_nits;
            if (decode_up) {
                LegacyConstants u = c;
                u.proxy_size[0] = u.neural_size[0] = NW; u.proxy_size[1] = u.neural_size[1] = NH;
                m.dispatch(cmd, Impl::kDecodeUpL,
                           m.S(Impl::kDecodeUpL, {{0, ref.view}, {1, m.proxy.view}, {2, m.look_out.view}, {3, ref.view},
                                                  {4, write.view}}), &u, sizeof u, gx, gy);
            } else
            m.dispatch(cmd, Impl::kDecodeL,
                       m.S(Impl::kDecodeL, {{0, ref.view}, {1, rp}, {2, rn}, {3, ref.view}, {4, write.view}}), &c, sizeof c,
                       gx, gy);
            // RunBlackLevelRestore (in RenoDX on D3D12 and on D3D11 through its D3D12 bridge; its Vulkan path runs the
            // legacy pair alone, no restore; kept here on every route): the reduce on the pass's codec set at the
            // network's extent, the unshaped one when the look shaped the answer, then the apply.
            if (sdr_restore) {
                c.proxy_size[0] = c.neural_size[0] = NW; c.proxy_size[1] = c.neural_size[1] = NH;
                const std::map<uint32_t, VkImageView> set{{0, ref.view}, {1, m.proxy.view}, {2, m.neural.view},
                                                          {3, ref.view}, {4, write.view}, {5, m.block_mean.view}};
                const Impl::P reduce = route.shaped ? Impl::kReduceLUnshaped : Impl::kReduceL;
                m.dispatch(cmd, reduce, m.S(reduce, set), &c, sizeof c, (W + 31) / 32, (H + 31) / 32);
                LegacyConstants a = c;
                a.padding[0] = s.sdr_black_restore == 1u ? 2.f : 0.061f;
                a.padding[1] = restore_mode;
                m.dispatch(cmd, Impl::kApplyL, m.S(Impl::kApplyL, set), &a, sizeof a, gx, gy);
            }
        }
        executed = int32_t(k);
        final_transfer = transfer;
        final_color = color;
        final_shaped = route.shaped;
    }

    // 4. The last pass's result back into the frame's encoding (HDR: the pedestal block means - a single shaped
    // pass measures NR's own lift, unshaped - and the commit), then into the output.
    const Image* result = &m.decoded;
    if (m.hdr && fused) {
        // committed by the last pass's resolve
    } else if (m.hdr) {
        const Image& work_final = m.stack_out(uint32_t(executed));
        if (frame_pedestal_removal(s, m.hdr, m.units)) {
            const bool unshaped = executed == 0 && final_shaped;
            const V6Constants red = make_v6(s, m.f6, W, H, W, H, NW, NH, NW, NH, final_transfer, final_color,
                                            s.chroma_clamp_stops, m.ratio_resolve);
            const Impl::P ru = prep_resolve ? Impl::kReduce6UnshapedPrep : Impl::kReduce6Unshaped;
            const VkDescriptorSet set = unshaped
                ? m.S(ru, {{0, w0.view}, {1, m.proxy.view}, {2, m.neural.view},
                           {3, m.scale_or_work0()}, {4, m.block_mean.view}})
                : m.S(Impl::kReduce6, {{0, work_final.view}, {1, w0.view}, {2, m.scale_or_work0()},
                                       {3, w0.view}, {4, m.block_mean.view}});
            const V6PrepConstants pred = prep_constants(red);
            const bool prep_red = unshaped && prep_resolve;
            m.dispatch(cmd, unshaped ? ru : Impl::kReduce6, set, prep_red ? static_cast<const void*>(&pred) : &red,
                       prep_red ? sizeof pred : sizeof red, (W + 31) / 32, (H + 31) / 32);
        }
        const V6Constants com = make_v6(s, m.f6, W, H, W, H, W, H, W, H, final_transfer, final_color, 0.f);
        const bool v2 = !m.units.absolute && m.feed != kFeedV1;
        const Impl::P commit = v2 ? Impl::kCommitExposure : Impl::kCommit6;
        const std::map<uint32_t, VkImageView> cv{{0, work_final.view}, {1, w0.view},
                                                 {2, v2 ? m.scale.view : m.scale_or_work0()}, {3, w0.view},
                                                 {4, store_in_place ? borrow->out : m.decoded.view}, {5, m.block_mean.view}};
        prepare_store();
        m.dispatch(cmd, commit, store_in_place ? m.set_for(m.programs[commit], cv, {}, borrow->pool) : m.S(commit, cv),
                   &com, sizeof com, gx, gy);
    } else {
        result = &m.stack_out(uint32_t(executed));
    }
    // NR Control's debug view of this layer ([Inspect] DebugView), over what goes to the frame
    if (s.debug_view >= 1u && s.debug_view <= 3u) {
        const uint32_t dv[5] = {W, H, NW, NH, s.debug_view};
        // the network's input: with SDR Preprocess apart, prep_keep (the proxy holds the frame); else the proxy
        const VkImageView shown_in = m.prep_on && !m.hdr && prep_apart ? m.prep_keep.view : m.proxy.view;
        const std::map<uint32_t, VkImageView> v{{0, shown_in}, {1, m.neural.view},
                                                {4, store_in_place ? borrow->out : result->view}};
        m.dispatch(cmd, Impl::kDebug,
                   store_in_place ? m.set_for(m.programs[Impl::kDebug], v, {}, borrow->pool) : m.S(Impl::kDebug, v), dv,
                   sizeof dv, gx, gy);
    }

    if (store_in_place) {
        Impl::image_barrier(cmd, fr.output.image, VK_IMAGE_LAYOUT_GENERAL, fr.output.after,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, fr.output.after_stage,
                            fr.output.after_access);
    } else {
    Impl::image_barrier(cmd, fr.output.image, fr.output.before, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        fr.output.before_stage, fr.output.before_access, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_ACCESS_TRANSFER_WRITE_BIT);
    if (m.decoded_storage) {
        VkImageCopy out{};
        out.srcSubresource = out.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        out.extent = {W, H, 1};
        vkCmdCopyImage(cmd, result->handle, VK_IMAGE_LAYOUT_GENERAL, fr.output.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &out);
    } else {
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = blit.dstOffsets[1] = {int32_t(W), int32_t(H), 1};
        // (nrvk::blit: on a compute-only command list a compute pass - a format no storage image takes, the sRGB ones
        // this branch is for, is left out there and said)
        nrvk::blit(m.physical, m.device, cmd, result->handle, result->format, VK_IMAGE_LAYOUT_GENERAL, fr.output.image,
                   fr.output.format, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    }
    Impl::image_barrier(cmd, fr.output.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, fr.output.after,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, fr.output.after_stage,
                        fr.output.after_access);
    }
    if (read_in_place && !same)
        Impl::image_barrier(cmd, fr.colour.image, VK_IMAGE_LAYOUT_GENERAL, fr.colour.after, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            0, fr.colour.after_stage, fr.colour.after_access);
    else if (fr.colour.image != fr.output.image && fr.colour.before != fr.colour.after)
        Impl::image_barrier(cmd, fr.colour.image, fr.colour.before, fr.colour.after, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            0, fr.colour.after_stage, fr.colour.after_access);
    // The next frame's writes into the stack's images after this copy read them.
    Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    m.mark(cmd, "copy-out");
    // the engine-data panel's divisor (Facts::divisor): the scale texel, every 32nd frame
    if (v6 && !m.units.absolute && m.scale.handle && (m.recordings & 31u) == 1u) {
        if (!m.probe) {
            VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = 256; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            if (vkCreateBuffer(m.device, &bi, nullptr, &m.probe) == VK_SUCCESS) {
                VkMemoryRequirements req{}; vkGetBufferMemoryRequirements(m.device, m.probe, &req);
                const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
                uint32_t type = m.mem.memoryTypeCount;
                for (uint32_t i = 0; i < m.mem.memoryTypeCount; ++i)
                    if ((req.memoryTypeBits & (1u << i)) && (m.mem.memoryTypes[i].propertyFlags & want) == want) { type = i; break; }
                VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize = req.size; ai.memoryTypeIndex = type;
                void* p = nullptr;
                if (type == m.mem.memoryTypeCount || vkAllocateMemory(m.device, &ai, nullptr, &m.probe_memory) != VK_SUCCESS ||
                    vkBindBufferMemory(m.device, m.probe, m.probe_memory, 0) != VK_SUCCESS ||
                    vkMapMemory(m.device, m.probe_memory, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS) {
                    if (m.probe_memory) vkFreeMemory(m.device, m.probe_memory, nullptr);
                    vkDestroyBuffer(m.device, m.probe, nullptr);
                    m.probe = VK_NULL_HANDLE; m.probe_memory = VK_NULL_HANDLE;
                } else {
                    m.probe_mapped = static_cast<float*>(p);
                    m.probe_mapped[0] = 0.f;
                }
            }
        }
        if (m.probe) {
            Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy c{};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {1, 1, 1};
            vkCmdCopyImageToBuffer(cmd, m.scale.handle, VK_IMAGE_LAYOUT_GENERAL, m.probe, 1, &c);
            Impl::memory_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        }
    }
    m.prof_end();
    return ran;
}

}  // namespace nr::renodx

namespace nr::renodx { bool Stage::recordings_done() const { return impl_->gpu_uses.ready(); } }
