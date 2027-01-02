// source: funkhouser2000, hable2010, hill-aces-fit, khronos-pbr-neutral, w3c2026, own, manual 15 "Frame"
#include "jage/renderer/camera_depth.hpp"
#include "jage/core/profile_stream.hpp"
#include "light2d.hpp"
#include "jage/core/detmath.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/camera_fade.hpp"
#include "camera_block.hpp"
#include "jage/renderer/sky_tables.hpp"

#include <charconv>
#include <algorithm>
#include <cstddef>
#include <limits>
#include <array>
#include <utility>
#include <iterator>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <set>

#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/start_refusal.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/work.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/memory.hpp"
#include "jage/rhi/gles.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/stand_in_requests.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/renderer/exposure.hpp"
#include "jage/shadergraph/library.hpp"
#include "jage/renderer/blue_noise.hpp"
#include <functional>
#include <optional>
#include <tuple>
#include <unordered_map>
#include "cluster_lists.hpp"
#include "cull_stage.hpp"
#include "loader_threads.hpp"
#include "local_shadows.hpp"
#include "screen_passes.hpp"
#include "shader_internal.hpp"
#include "upscaler_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;


namespace {
r::BindingKind kind_of(shaders::BindingKind k) {
    switch (k) {
        case shaders::BindingKind::ConstantBuffer: return r::BindingKind::ConstantBuffer;
        case shaders::BindingKind::Texture: return r::BindingKind::Texture;
        case shaders::BindingKind::Sampler: return r::BindingKind::Sampler;
        case shaders::BindingKind::StorageTexture: return r::BindingKind::StorageTexture;
        case shaders::BindingKind::PushConstant: return r::BindingKind::PushConstants;
        default: return r::BindingKind::StorageBuffer;
    }
}
constexpr std::uint32_t kMaxLightsPerCluster = 64;
constexpr std::size_t kShadowRecordFloats = 32;  // common.slang's ShadowData
constexpr std::size_t kRecordTableBytes = 65536;  // common.slang's LightTable (1024 lights) in the low profile

static_assert(kClusterStride == kMaxLightsPerCluster + 6, "common.slang's kClusterStride");
constexpr float kFoldCosine = 0.5f;  // cluster_cull.slang: a folded light lights half a sphere of normals

// The list cluster_cull.slang writes into every cluster when each light reaches all of them (directional lights only, no probes): the same
// entries in the same order, so the frame skips the compute pass. False where the cap drops lights, which the shader decides per cluster.
bool uniform_cluster_row(const std::vector<float>& light_records, std::uint32_t light_count, std::uint32_t main_light, std::uint32_t light_limit, bool fold, std::vector<std::uint32_t>& row) {
    for (std::uint32_t i = 0; i < light_count; ++i) if (light_records[static_cast<std::size_t>(i) * 16 + 7] >= 0.5f) return false;
    const std::uint32_t limit = std::min(light_limit & 0xFFFFu, kMaxLightsPerCluster);
    const bool main_only = (light_limit & 0x80000000u) != 0u;
    row.assign(kClusterStride, 0u);
    std::uint32_t count = 0, others = 0;
    float folded[3] = {0, 0, 0};
    for (std::uint32_t i = 0; i < light_count && count < kMaxLightsPerCluster; ++i) {
        const bool is_main = i + 1u == main_light;
        const float* rec = light_records.data() + static_cast<std::size_t>(i) * 16;
        if (!is_main && (main_only || (fold && rec[15] < -0.5f))) {
            if (fold) for (int k = 0; k < 3; ++k) folded[k] += rec[8 + k] * rec[11] * kFoldCosine;
            continue;
        }
        if (!is_main && others >= limit) return false;
        row[1 + count] = i;
        ++count;
        if (!is_main) ++others;
    }
    if (count == kMaxLightsPerCluster && light_count > kMaxLightsPerCluster) return false;
    row[0] = count;
    if (folded[0] > 0 || folded[1] > 0 || folded[2] > 0) {
        row[0] |= kClusterFoldBit;
        for (int k = 0; k < 3; ++k) std::memcpy(&row[1 + kMaxLightsPerCluster + static_cast<std::uint32_t>(k)], &folded[k], 4);
    }
    return true;
}

// The water renderer's shore fields and surf body relative to the render origin, the water clock split (manual 37, "Shore surf")
void fill_shore_surf(const WaterFrame& w, const schema::Vec3& origin, CameraBlock& cb) {
    const ShoreSurfFrame& s = w.shore;
    // the foam's texture alone too: a river foams with it where no surf runs
    cb.surf_header[2] = (s.wet ? 1u : 0u) | ((s.foam_sampler & 0x1FFFu) << 4) | ((s.foam_sampler_flat & 0x1FFFu) << 17);
    cb.surf_header[3] = s.foam_texture;
    if (s.ground.index == 0 && s.water.index == 0) return;
    cb.surf_header[0] = s.ground.index;
    cb.surf_header[1] = s.water.index;
    const auto rect = [&](const ShoreSurfFrame::Field& f, float (&out)[4]) {
        out[0] = static_cast<float>(f.corner[0] - static_cast<double>(origin.x));
        out[1] = static_cast<float>(f.corner[1] - static_cast<double>(origin.z));
        out[2] = f.extent > 0.0f ? 1.0f / f.extent : 0.0f;
        out[3] = f.cell;
    };
    rect(s.ground, cb.surf_ground);
    rect(s.water, cb.surf_water);
    cb.surf_body[0] = s.level - origin.y; cb.surf_body[1] = s.height; cb.surf_body[2] = s.wavelength; cb.surf_body[3] = s.speed;
    cb.surf_shape[0] = s.band; cb.surf_shape[1] = s.reach; cb.surf_shape[2] = s.foam; cb.surf_shape[3] = static_cast<float>(s.look);
    shader_clock_split(w.flow_time, cb.surf_clock);
    shore_surf_place(w, cb.surf_phase, cb.surf_place);
}
// Where surfaces read the map from above (lying snow, wetness, rain on water): what stands closer over one than the bias is its own relief.
void fill_covers(const OverheadMap& m, const schema::Vec3& origin, std::uint32_t sampler, CameraBlock& cb) {
    constexpr float kCoverBias = 0.4f;
    m.rows(origin, kCoverBias, &cb.overhead[0][0]);
    cb.overhead_map[0] = m.index;
    cb.overhead_map[1] = sampler;
    cb.overhead_map[2] = std::bit_cast<std::uint32_t>(m.half_extent - m.recentre - 1.0f);  // the map holds every place that near the camera
    cb.overhead_map[3] = std::bit_cast<std::uint32_t>(1.0f / static_cast<float>(m.size));
}

// The lying snow in the camera block; the relief's place along the wind and across it wraps where every wave of snow.slang does.
void fill_lying_snow(const FrameOverride::LyingSnow& s, const core::Vec3d& origin, CameraBlock& cb) {
    if (!(s.amount > 0.0f)) return;
    constexpr double kRepeat = 4096.0;
    const double x = origin.x, z = origin.z, dx = static_cast<double>(s.towards[0]), dz = static_cast<double>(s.towards[1]);
    const auto wrapped = [](double v) { return static_cast<float>(v - kRepeat * std::floor(v / kRepeat)); };
    cb.snow[0] = s.amount; cb.snow[1] = static_cast<float>(static_cast<double>(s.height) - origin.y); cb.snow[2] = 1.0f / std::max(s.band, 0.01f); cb.snow[3] = s.steepest;
    cb.snow_wind[0] = s.towards[0]; cb.snow_wind[1] = s.towards[1]; cb.snow_wind[2] = s.whole;
    cb.snow_place[0] = wrapped(x * dx + z * dz); cb.snow_place[1] = wrapped(z * dx - x * dz);
}

// The gust fronts for gusts.slang and the ground's exposure round the camera (manual 38, "Gust fronts").
void fill_gusts(const weather::GustField& now, const weather::GustField& before, const FrameOverride::GustGround& ground, const schema::Vec3& origin, CameraBlock& cb) {
    if (!now.active) return;
    cb.gusts = weather::gust_rows(now, before, static_cast<double>(origin.x), static_cast<double>(origin.z));
    if (!ground.present) return;
    cb.gusts.ground[0] = static_cast<float>(ground.first[0] - static_cast<double>(origin.x)); cb.gusts.ground[1] = static_cast<float>(ground.first[1] - static_cast<double>(origin.z));
    cb.gusts.ground[2] = 1.0f / weather::kExposureNode;
    static_assert(sizeof cb.gust_exposure == sizeof ground.exposure);
    std::memcpy(cb.gust_exposure, ground.exposure, sizeof cb.gust_exposure);
}

// The rain on water: both grids of rain_rings.slang repeat after kRepeat metres and kSeconds.
void fill_rain_rings(float rain, double seconds, const core::Vec3d& origin, CameraBlock& cb) {
    constexpr double kRepeat = 700.0, kSeconds = 4096.0;
    const auto wrapped = [](double v, double by) { return static_cast<float>(v - by * std::floor(v / by)); };
    cb.rain[0] = std::max(rain, 0.0f);
    cb.rain[1] = wrapped(origin.x, kRepeat);
    cb.rain[2] = wrapped(origin.z, kRepeat);
    cb.rain[3] = rain >= 0.0f && std::isfinite(seconds) ? wrapped(seconds, kSeconds) : -1.0f;
}

// Where the rain of single clouds falls and how wet its showers left the ground.
void fill_showers(const RainShowers& s, const core::Vec3d& origin, std::uint32_t sampler, CameraBlock& cb) {
    const RainShowers::Rows rows = s.rows(origin.x, origin.y, origin.z);
    std::copy_n(rows.place, 4, cb.rain_place);
    std::copy_n(rows.fall, 4, cb.rain_fall);
    std::copy_n(rows.fold, 4, cb.rain_fold);
    cb.rain_trail[0] = s.soaks; cb.rain_trail[1] = s.dries;
    for (int k = 0; k < 2; ++k) {
        cb.rain_trail[k + 2] = s.wet_wind[k]; cb.rain_aside[k] = s.wet_aside[k];
        cb.rain_between[k] = s.between[k]; cb.rain_between[k + 2] = s.trail_at_camera[k];
    }
    cb.rain_aside[2] = s.wet_coverage;
    std::memcpy(cb.rain_land, s.land, sizeof cb.rain_land);
    cb.rain_map[0] = s.map; cb.rain_map[1] = sampler;
    cb.rain_map[2] = std::bit_cast<std::uint32_t>(s.haze); cb.rain_map[3] = std::bit_cast<std::uint32_t>(s.haze_reach);
}

// The rain's wetness in the camera block, each zone's own in 16 bits a number.
void fill_wetness(const FrameOverride::Wet& w, CameraBlock& cb) {
    static_assert(kWeatherZones == 16, "zone_wet holds one word a zone");
    const auto share = [](float v) { return static_cast<std::uint32_t>(std::clamp(v, 0.0f, 1.0f) * 65535.0f + 0.5f); };
    cb.wet[0] = w.film; cb.wet[1] = w.share; cb.wet[2] = w.fine ? 1.0f : 0.0f;
    cb.wet[3] = static_cast<float>(std::min(w.zones, kWeatherZones));
    for (std::uint32_t i = 0; i < std::min(w.zones, kWeatherZones); ++i) cb.zone_wet[i / 4][i % 4] = share(w.zone[i][0]) | share(w.zone[i][1]) << 16u;
}

// The water the camera is in (manual 37, "Underwater"); the rows stay zero in the air
void fill_underwater(const UnderwaterFrame& u, const schema::Vec3& origin, CameraBlock& cb) {
    if (u.lens == WaterLens::Air) return;
    std::copy_n(u.extinction, 3, cb.water_medium);
    cb.water_medium[3] = static_cast<float>(static_cast<int>(u.lens));
    std::copy_n(u.glow, 3, cb.water_glow);
    cb.water_glow[3] = u.height - origin.y;
    std::copy_n(u.scatter, 3, cb.water_scatter);
    cb.water_scatter[3] = u.light_loss;
    cb.water_tilt[0] = u.slope[0];
    cb.water_tilt[1] = u.slope[1];
    cb.water_tilt[2] = static_cast<float>(u.map);
    cb.water_tilt[3] = u.map_half;
}

}  // namespace

// Frame bits of Lit's reduced specialised variants; 0 draws the full lighting (lit_bucket_variant's desktop form).
std::uint32_t lit_frame_bits(const RenderSettings& s, bool low_profile) noexcept {
    const ShEvaluation sh = s.sh_evaluation == ShEvaluation::Auto ? (low_profile ? ShEvaluation::PerVertex : ShEvaluation::PerPixel) : s.sh_evaluation;
    std::uint32_t bits = sh == ShEvaluation::PerVertex ? kLitShVertex : sh == ShEvaluation::Mixed ? kLitShMixed : 0u;
    if (s.additional_lights == AdditionalLights::PerVertex) bits |= kLitVertexLights;
    if (bits == 0 && !low_profile) return 0;
    // the shadow kernel's radius fixed at compile time where it is 0 or 1, the probe loop only with blending
    const std::uint32_t kernel = s.shadow_filter == 0 ? kLitPcf0 : s.shadow_filter == 1 ? kLitPcf1 : 0u;
    return bits | kernel | kLitReduced | kLitSpecialised | (shader_debug_view(s) != 0 ? kLitDebug : 0u) | (s.reflection_probe_blending ? kLitProbeBlend : 0u);
}

RenderSettings settings_of_camera(const RenderSettings& settings, const CameraEffects& effects) {
    RenderSettings out = settings;
    out.effects.shadows = settings.effects.shadows && effects.shadows;
    out.effects.decals = settings.effects.decals && effects.decals;
    out.effects.clouds = settings.effects.clouds && effects.clouds;
    out.effects.fog = settings.effects.fog && effects.fog;
    out.effects.particles = settings.effects.particles && effects.particles;
    out.effects.precipitation = settings.effects.precipitation && effects.precipitation;
    if (!effects.ambient_occlusion) out.ambient_occlusion = AmbientOcclusionForm::Off;
    if (!effects.contact_shadows || !out.effects.shadows) out.contact_shadows = ContactShadowsTier::Off;
    return out;
}

double detail::picture_seconds(const RenderSettings& settings) noexcept {
    if (settings.sim_base_hz == 0) return std::isfinite(settings.time_seconds) ? std::max(0.0, settings.time_seconds) : 0.0;
    const sim::Clock clock{settings.sim_base_hz, 0, settings.sim_step};
    const std::int64_t end = clock.elapsed_ns(clock.step);
    if (clock.step == 0 || settings.fixed_frames || !(settings.sim_alpha < 1)) return static_cast<double>(end) / 1e9;
    const std::int64_t start = clock.elapsed_ns(clock.step - 1);
    return (static_cast<double>(start) + std::max(0.0, settings.sim_alpha) * static_cast<double>(end - start)) / 1e9;
}

// every value in double until it is taken: a float clock steps the delta by 1.95 ms after 4.55 hours
ShaderTime shader_time(double t, double dt, double period) noexcept {
    ShaderTime s{};
    if (!(period > 0) || !std::isfinite(period)) period = kShaderTimePeriod;
    const double y = std::isfinite(t) ? static_cast<double>(wrap_phase(t, period)) : 0.0;
    const double time[4] = {y / 20, y, y * 2, y * 3}, scaled[4] = {t / 8, t / 4, t / 2, t};
    const double inv = dt > 0 ? 1.0 / dt : 0.0, delta[4] = {dt, inv, dt, inv};
    for (int i = 0; i < 4; ++i) {
        s.time[i] = static_cast<float>(time[i]);
        s.sin_time[i] = static_cast<float>(std::sin(scaled[i]));
        s.cos_time[i] = static_cast<float>(std::cos(scaled[i]));
        s.delta_time[i] = static_cast<float>(delta[i]);
    }
    shader_clock_split(t, s.clock);
    return s;
}

ShaderTime ShaderClock::advance(double seconds, double period) noexcept {
    if (!std::isfinite(seconds)) seconds = started ? last : 0.0;  // a NaN time holds the clock
    if (!started || seconds != last) { delta = !started || seconds < last ? 0.0 : seconds - last; last = seconds; started = true; }  // a clock that went back restarts
    return shader_time(seconds, delta, period);
}

void shader_clock_split(double seconds, float (&out)[4]) noexcept {
    out[0] = out[1] = out[2] = out[3] = 0;
    if (!std::isfinite(seconds) || seconds <= 0) return;
    const double periods = std::floor(seconds / kShaderClockPeriod);
    double rest = seconds - periods * kShaderClockPeriod;
    if (!(rest < kShaderClockPeriod)) rest = 0;
    double n = std::fmod(periods, 16777216.0);
    if (n < 0) n += 16777216.0;
    const auto whole = static_cast<std::uint32_t>(n);
    out[0] = static_cast<float>(whole & 0xFFu);
    out[1] = static_cast<float>((whole >> 8) & 0xFFu);
    out[2] = static_cast<float>((whole >> 16) & 0xFFu);
    out[3] = static_cast<float>(rest);
    if (out[3] >= static_cast<float>(kShaderClockPeriod)) out[3] = std::nextafter(static_cast<float>(kShaderClockPeriod), 0.0f);
}

namespace {
void add_scaled_byte(float f, float n, std::uint32_t& whole, float& fraction) noexcept {
    const float hi = std::floor(f * 65536.0f) / 65536.0f;
    const float p = hi * n;
    const float w = std::floor(p);
    whole += static_cast<std::uint32_t>(w);
    fraction += (p - w) + (f - hi) * n;
}
ClockCycles positive_cycles(const float (&clock)[4], float rate) noexcept {
    ClockCycles c;
    const float a = rate * 256.0f, ia = std::floor(a), f0 = a - ia;
    const float g1 = f0 * 256.0f, i1 = std::floor(g1), f1 = g1 - i1;
    const float g2 = f1 * 256.0f, i2 = std::floor(g2), f2 = g2 - i2;
    const auto n0 = static_cast<std::uint32_t>(clock[0]), n1 = static_cast<std::uint32_t>(clock[1]), n2 = static_cast<std::uint32_t>(clock[2]);
    const std::uint32_t periods = n0 + (n1 << 8u) + (n2 << 16u);
    const auto u1 = static_cast<std::uint32_t>(i1), u2 = static_cast<std::uint32_t>(i2);
    c.whole = static_cast<std::uint32_t>(ia) * periods + u1 * n1 + (u1 * 256u + u2) * n2;
    add_scaled_byte(f0, clock[0], c.whole, c.fraction);
    add_scaled_byte(f1, clock[1], c.whole, c.fraction);
    add_scaled_byte(f2, clock[2], c.whole, c.fraction);
    const float p = rate * clock[3], w = std::floor(p);
    c.whole += static_cast<std::uint32_t>(w);
    c.fraction += p - w;
    const float carry = std::floor(c.fraction);
    c.whole += static_cast<std::uint32_t>(carry);
    c.fraction -= carry;
    return c;
}
}  // namespace

ClockCycles clock_cycles(const float (&clock)[4], float rate) noexcept {
    if (!(std::fabs(rate) < 16777216.0f)) return {};
    for (int i = 0; i < 3; ++i) if (!(clock[i] >= 0.0f && clock[i] < 256.0f) || clock[i] != std::floor(clock[i])) return {};
    if (!(clock[3] >= 0.0f && clock[3] < 256.0f)) return {};
    const ClockCycles c = positive_cycles(clock, std::fabs(rate));
    if (rate >= 0) return c;
    ClockCycles n;
    n.whole = 0u - c.whole - (c.fraction > 0 ? 1u : 0u);
    n.fraction = c.fraction > 0 ? 1.0f - c.fraction : 0.0f;
    if (n.fraction >= 1.0f) { n.whole += 1u; n.fraction = 0; }
    return n;
}

float wrap_phase(double value, double period) noexcept {
    if (!std::isfinite(value) || !(period > 0) || !std::isfinite(period)) return 0.0f;
    const double r = value - period * std::floor(value / period);
    const float f = static_cast<float>(r);
    return r < period && f < static_cast<float>(period) ? f : 0.0f;
}

float PhaseClock::advance(double s, double rate, double period, double max_step) noexcept {
    if (!std::isfinite(s) || !std::isfinite(rate)) { step = 0; return wrap_phase(value, period); }
    const double dt = s - seconds;
    if (!started || !(std::fabs(dt) <= max_step)) { value = rate * s; step = 0; }
    else { step = rate * dt; value += step; }
    if (std::isfinite(period) && period > 0) value -= period * std::floor(value / period);  // keeps the integral small: its double stays exact
    seconds = s;
    started = true;
    return wrap_phase(value, period);
}

ClockCycles PhaseClock::cells(double cell) const noexcept {
    if (!(cell > 0) || !std::isfinite(cell) || !std::isfinite(value)) return {};
    const double q = value / cell, whole = std::floor(q);
    double wrapped = std::fmod(whole, 4294967296.0);
    if (wrapped < 0) wrapped += 4294967296.0;
    ClockCycles c;
    c.whole = static_cast<std::uint32_t>(wrapped);
    c.fraction = static_cast<float>(q - whole);
    if (c.fraction >= 1.0f) { c.whole += 1u; c.fraction = 0; }
    return c;
}

float post_time_of(double seconds) noexcept {
    if (!std::isfinite(seconds)) return 0.0f;
    const double r = std::fmod(seconds, 64.0);
    return static_cast<float>(r < 0 ? r + 64.0 : r);
}

// kLitGraphOpaque for a graph material that neither clips nor fades: its stages compile without a discard
std::uint32_t graph_opaque_bit(std::uint32_t program, const GpuMaterial& rec, bool fading) noexcept {
    return program >= Renderer::kMaterialPrograms && (rec.flags & kAlphaClip) == 0 && !fading ? static_cast<std::uint32_t>(kLitGraphOpaque) : 0u;
}

// kLitReduced for a lit graph material of a reduced frame: its forward stage takes the reduced lighting
static std::uint32_t graph_reduced_bit(std::uint32_t program, const GpuMaterial& rec, std::uint32_t lit_frame) noexcept {
    const bool lit = program >= Renderer::kMaterialPrograms && (rec.flags & kUnlit) == 0u && (rec.features & GpuMaterial::kFeatureSkin) == 0u;
    return lit ? lit_frame & static_cast<std::uint32_t>(kLitReduced) : 0u;
}

// JAGE/Water's form without the frame's bits
static constexpr std::uint32_t water_form(std::uint32_t variant) noexcept { return variant & ~static_cast<std::uint32_t>(kLitBounce | kLitDebug); }
static constexpr bool water_lens_form(std::uint32_t variant) noexcept {
    const auto form = water_form(variant);
    return form >= kWaterMediumVariant && form <= kWaterLineVariant;
}

// kLitSkin of a Lit skin material: a profile bound during play turns it, so a census asks for both forms
static std::uint32_t skin_turn_bit(std::uint32_t program, std::uint32_t variant, const GpuMaterial& rec) noexcept {
    return program == 0u && (variant & kLitPbr) != 0u && (rec.features & GpuMaterial::kFeatureSkin) != 0u ? static_cast<std::uint32_t>(kLitSkin) : 0u;
}

std::uint32_t bounce_bit(const RenderSettings& s) noexcept { return s.gi_bounce != GiBounce::Off && s.scene_clipmap != SceneClipmapTier::Off ? static_cast<std::uint32_t>(kLitBounce) : 0u; }
// The variant with kLitStraightEdges for a program that lights, in a frame with straight shadow edges; a kernel fixed at compile time holds none
static std::uint32_t with_straight_edges(std::uint32_t program, std::uint32_t variant, const RenderSettings& s) noexcept {
    const bool lights = !Renderer::program_is_water(program) && program != Renderer::kSpriteProgram && program != Renderer::kSpriteMaskProgram;
    return lights && s.shadow_straight_edges && (variant & kLitStraightEdges) == 0u ? variant | static_cast<std::uint32_t>(kLitStraightEdges) : variant;
}

// A Lit-family bucket's variant: Lit and Lit/GroundSplat always through their specialised entries, the full lighting where lit_frame is 0.
static std::uint32_t lit_bucket_variant(std::uint32_t program, std::uint32_t variant, std::uint32_t lit_frame, const RenderSettings& s, const GpuMaterial& rec, bool fading) noexcept {
    // the programs with a Debug entry: a frame with a debug view draws them through it
    const bool debug_entry = program == Renderer::kTerrainLitProgram || program == Renderer::kParticlesProgram || program == Renderer::kTerrainProgram || program == Renderer::kTerrainHolesProgram || Renderer::program_is_water(program) || program >= Renderer::kMaterialPrograms;
    variant |= graph_opaque_bit(program, rec, fading);
    if (program != Renderer::kSpriteProgram && program != Renderer::kSpriteMaskProgram) variant |= bounce_bit(s);
    variant |= graph_reduced_bit(program, rec, lit_frame);
    if (program >= Renderer::kMaterialPrograms && !s.reflection_probe_blending) variant |= kLitGraphSingleProbe;
    // the world terrain lights in the frame's reduced form, as Lit does
    if (program == Renderer::kTerrainProgram || program == Renderer::kTerrainHolesProgram) variant |= lit_frame & static_cast<std::uint32_t>(kTerrainFrameBits);
    if (program != 0 && program != Renderer::kGroundSplatProgram) return with_straight_edges(program, debug_entry && shader_debug_view(s) != 0 ? variant | static_cast<std::uint32_t>(kLitDebug) : variant, s);
    std::uint32_t frame = lit_frame != 0 ? lit_frame : kLitSpecialised | (shader_debug_view(s) != 0 ? kLitDebug : 0u) | (s.reflection_probe_blending ? kLitProbeBlend : 0u);
    // the ground's vertex stage carries no per-vertex probe or lights: it evaluates both per pixel
    if (program == Renderer::kGroundSplatProgram) frame &= ~static_cast<std::uint32_t>(kLitShVertex | kLitShMixed | kLitVertexLights);
    const std::uint32_t material = lit_material_bits(rec);
    const bool gathers = (material & kLitUnlit) == 0u || (frame & kLitDebug) != 0u;
    return with_straight_edges(program, frame | material | (fading ? kLitLodFade : 0u) | (gathers ? bounce_bit(s) : 0u), s);
}

// The push word of an impostor draw: march steps in bits 0 to 5, transmission 6, wind 7, several samples a pixel 8, the debug view's level from 9.
std::uint32_t impostor_options(const RenderSettings& s, std::uint32_t program, std::uint32_t samples = 1) noexcept {
    if (program != Renderer::kImpostorProgram) return 0u;
    return std::min<std::uint32_t>(s.impostor_march_steps, 32u) | (s.impostor_transmission ? 64u : 0u) | (s.impostor_wind ? 128u : 0u) | (samples > 1 ? 256u : 0u);
}

// An impostor bucket's variant; the ambient probe stays per pixel (a quad vertex has no atlas normal).
std::uint32_t impostor_variant(const RenderSettings& s, const GpuMaterial& impostor, bool fading, bool low_profile) noexcept {
    std::uint32_t v = kLitSpecialised;
    if (s.impostor_blend) v |= kImpostorBlend;
    if (s.impostor_parallax) v |= kImpostorParallax;
    if (s.impostor_march_steps > 0u) v |= kImpostorMarch;
    if ((impostor.features & 1u) != 0) v |= kImpostorSphere;
    if ((impostor.features & 2u) != 0) v |= kImpostorEmission;
    if ((impostor.flags & kReceiveShadowsOff) == 0) v |= kLitShadows;
    if ((impostor.flags & kEnvironmentReflectionsOff) == 0) v |= kLitReflections;
    if (fading) v |= kLitLodFade;
    if (shader_debug_view(s) != 0) v |= kLitDebug;
    if (s.reflection_probe_blending) v |= kLitProbeBlend;
    v |= bounce_bit(s);
    return with_straight_edges(Renderer::kImpostorProgram, v | (lit_frame_bits(s, low_profile) & (kLitReduced | kLitVertexLights | kLitPcf0 | kLitPcf1)), s);
}

// A far-field proxy bucket's variant: Lit's frame forms, the dither clip when the cell cross-fades.
std::uint32_t hlod_variant(const RenderSettings& s, const GpuMaterial& proxy, bool fading, bool low_profile) noexcept {
    std::uint32_t v = kLitSpecialised;
    if ((proxy.flags & kReceiveShadowsOff) == 0) v |= kLitShadows;
    if ((proxy.flags & kEnvironmentReflectionsOff) == 0) v |= kLitReflections;
    if (fading) v |= kLitLodFade;
    if (shader_debug_view(s) != 0) v |= kLitDebug;
    if (s.reflection_probe_blending) v |= kLitProbeBlend;
    v |= bounce_bit(s);
    return with_straight_edges(Renderer::kHlodProgram, v | (lit_frame_bits(s, low_profile) & (kLitReduced | kLitShVertex | kLitVertexLights | kLitPcf0 | kLitPcf1)), s);
}

namespace {
struct CensusSet {
    ShaderCensusFn fn = nullptr;
    std::vector<std::string> components;
    std::string joined;  // the components with commas, the set's record group
    bool forms = false;  // register_form_census
};
std::vector<CensusSet>& shader_census_list() {
    static std::vector<CensusSet> list;
    return list;
}
constexpr std::string_view kMaterialGroup = "material/", kFeatureGroup = "feature";
std::vector<ViewShadersFn>& view_shaders_list() {
    static std::vector<ViewShadersFn> list;
    return list;
}
}  // namespace
void register_view_shaders(ViewShadersFn fn) { view_shaders_list().push_back(fn); }
namespace {
void add_census_set(ShaderCensusFn fn, std::initializer_list<std::string_view> components, bool forms) {
    auto& list = shader_census_list();
    if (std::find_if(list.begin(), list.end(), [&](const CensusSet& c) { return c.fn == fn; }) != list.end()) return;
    CensusSet set{fn, {}, {}, forms};
    for (const std::string_view c : components) {
        set.joined += (set.joined.empty() ? "" : ",") + std::string(c);
        for (std::string_view left = c; !left.empty();) {
            const std::size_t plus = left.find('+');
            set.components.emplace_back(left.substr(0, plus));
            left = plus == std::string_view::npos ? std::string_view() : left.substr(plus + 1);
        }
    }
    list.push_back(std::move(set));
}
}  // namespace
bool census_set_asks_forms(std::string_view components) {
    return std::any_of(shader_census_list().begin(), shader_census_list().end(), [&](const CensusSet& c) { return c.forms && c.joined == components; });
}
void register_shader_census(ShaderCensusFn fn, std::initializer_list<std::string_view> components) { add_census_set(fn, components, false); }
void register_form_census(ShaderCensusFn fn, std::initializer_list<std::string_view> components) { add_census_set(fn, components, true); }
namespace {
std::set<std::string>& feature_components() {
    static std::set<std::string> names;
    return names;
}
std::set<std::string>& feature_groups() {
    static std::set<std::string> groups;
    return groups;
}
// Under Direct3D 12's validation each draw of a pass stands between markers that name it: the crash report prints them (manual 08, "Device loss").
class DrawNames {
public:
    DrawNames(r::CommandList& list, const r::Device& device, const MaterialStore& materials, const MeshStore& meshes)
        : list_(device.validation() && device.capabilities().backend == r::Backend::D3D12 ? &list : nullptr), materials_(materials), meshes_(meshes) {}
    ~DrawNames() { close(); }
    DrawNames(const DrawNames&) = delete;
    DrawNames& operator=(const DrawNames&) = delete;
    // The marker of a bucket's draw, or of the `buckets` that one draw of a run takes.
    void open(const Bucket& b, std::uint32_t buckets) {
        if (list_ == nullptr) return;
        close();
        std::string name = "material " + std::string(materials_.key_of(b.material)) + ", shader " + b.shader + ", mesh " + std::string(meshes_.key_of(b.mesh)) + " level " + std::to_string(b.lod) +
                           ", queue " + std::to_string(b.queue);
        if (buckets > 1) name += ", and " + std::to_string(buckets - 1) + " more meshes of this material";
        list_->push_marker(name);
        open_ = true;
    }
    void close() {
        if (open_) list_->pop_marker();
        open_ = false;
    }

private:
    r::CommandList* list_;
    const MaterialStore& materials_;
    const MeshStore& meshes_;
    bool open_ = false;
};
}  // namespace
std::vector<std::string> shader_census_set_groups() {
    std::set<std::string> out;
    for (const CensusSet& c : shader_census_list()) if (!c.joined.empty()) out.insert(std::string(kFeatureGroup) + "|" + c.joined);
    return {out.begin(), out.end()};
}
std::vector<std::string> shader_census_components() {
    std::set<std::string> out = feature_components();
    for (const CensusSet& c : shader_census_list()) out.insert(c.components.begin(), c.components.end());
    return {out.begin(), out.end()};
}
std::string census_feature_group(std::initializer_list<std::string_view> components) {
    std::string group(kFeatureGroup);
    bool first = true;
    for (const std::string_view c : components) {
        group += first ? "|" : ",";
        group += c;
        first = false;
        feature_components().emplace(c);
    }
    feature_groups().insert(group);
    return group;
}
const std::string& post_pipeline_group() {
    static const std::string group = census_feature_group({"Camera", "Volume", "EnvironmentRegion"});
    return group;
}
const std::string& particle_pipeline_group() {
    static const std::string group = census_feature_group({"ParticleEmitter", "ParticleEffect", "ParticleRenderer", "TrailRenderer"});
    return group;
}
const std::string& scene_pipeline_group() {
    static const std::string group = census_feature_group({"Camera"});
    return group;
}
[[maybe_unused]] const bool g_feature_groups = !post_pipeline_group().empty() && !particle_pipeline_group().empty() && !scene_pipeline_group().empty();

namespace {
// The variant bits a surface draws with where it `lies` in the weather or `samples` the terrain: the plain form first, which every pack holds, then those the content adds.
struct LyingForms {
    std::array<std::uint32_t, 8> bits{};
    std::size_t count = 1;
    [[nodiscard]] const std::uint32_t* begin() const noexcept { return bits.data(); }
    [[nodiscard]] const std::uint32_t* end() const noexcept { return bits.data() + count; }
};
LyingForms lying_forms(std::uint32_t program, const FeatureCensus& scene, bool lies, bool samples) noexcept {
    LyingForms f;
    if (lies && scene.lying_snow) f.bits[f.count++] = Renderer::snow_bit(program);
    if (lies && scene.wet_surfaces) for (std::size_t k = 0, dry = f.count; k < dry; ++k) f.bits[f.count++] = f.bits[k] | Renderer::wet_bit(program);
    if (samples && scene.terrain_cells) for (std::size_t k = 0, plain = f.count; k < plain; ++k) f.bits[f.count++] = f.bits[k] | static_cast<std::uint32_t>(kLitGraphCells);
    return f;
}
}  // namespace

namespace {
// What the features of a list say of the content's lights; a list that names none holds every effect
void lights_of_list(std::span<const std::string> features, ShaderCensus& content) {
    const auto named = [&](std::string_view feature) { return std::ranges::find(features, feature) != features.end(); };
    content.plain_scene = named(kPlainLightsFeature);
    content.light_effects = named(kEveryLightFeature) || !content.plain_scene;
    content.sun_shadow = named(kSunShadowFeature);
    content.penumbra_switch = named(kPenumbraSwitchFeature) || (!named(kEveryLightFeature) && !content.plain_scene);
}
// Whether a scene without effects gets a form of its own: beside a sun's shadow it saves too little
bool two_light_forms(bool plain_scene, bool sun_shadow) noexcept { return plain_scene && !sun_shadow; }
// The light forms of that content, the fullest first
std::vector<StageGroup> light_forms_of(const ShaderCensus& content) {
    if (!content.light_effects) return {content.sun_shadow ? kPlainLightStages : kLightStages};
    return content.plain_scene ? std::vector<StageGroup>{0, kLightStages} : std::vector<StageGroup>{0};
}
}  // namespace

std::size_t Renderer::census(const RenderSettings& settings, const ShaderCensus& census) {
    if (!ready_) return 0;
    // the frame's guard: a census under another one makes pipelines the next frame discards
    const bool want_guard = settings.metal_quad_guard || core::in_test_scene();
    apply_metal_quad_guard(want_guard);
    const shaders::ScopedMetalQuadGuard guard_scope(want_guard);
    struct CensusBatchGuard {
        std::optional<shaders::BatchScope> sessions{std::in_place};
        Renderer& r;
        bool prev, prev_running;
        explicit CensusBatchGuard(Renderer& renderer) noexcept : r(renderer), prev(renderer.census_batching_), prev_running(renderer.census_running_) { r.census_batching_ = true; r.census_running_ = true; }
        ~CensusBatchGuard() {
            r.flush_census_shaders();
            sessions.reset();  // the compiler's memory goes before the driver's comes
            platform::release_free_heap();
            r.make_listed_pipelines();
            r.census_asked_.clear();
            r.census_batching_ = prev;
            r.census_running_ = prev_running;
            r.census_report_ = nullptr;
            r.census_settings_ = nullptr;
        }
    } const batch_guard(*this);
    census_report_ = census.report;
    census_settings_ = &settings;
    census_list_only_ = census.list_only;
    census_gives_back_ = census.gives_back;
    census_stopped_ = census_over_ = false;
    census_forms_.clear();
    census_stages_ = 0;
    census_groups_.clear();
    census_only_materials_.clear();
    census_feature_programs_.clear();
    census_content_programs_.clear();
    census_content_.content_known = census.content_known;
    census_content_.content_components = census.content_components;
    census_content_.camera_sky = census.camera_sky;
    census_content_.camera_post = census.camera_post;
    census_content_.held_groups = census.held_groups;
    census_content_.camera_msaa = census.camera_msaa;
    census_content_.dynamic_gi = census.dynamic_gi || (extractor_.environment.valid && extractor_.environment.environment.dynamic_gi);  // the frames before it count too
    if (const auto& groups = census.held_groups) {
        // A camera named only in source leaves no sample count for the built game's scan.
        census_content_.camera_msaa = std::ranges::find(*groups, kSeveralSamplesFeature) != groups->end() ? 8u : 1u;
        census_content_.dynamic_gi = std::ranges::find(*groups, kDynamicGiFeature) != groups->end();
        lights_of_list(*groups, census_content_);
    } else {
        const StageGroup world = world_light_stages();  // the frames before it count too
        census_content_.light_effects = census.light_effects || world == 0;
        census_content_.sun_shadow = census.sun_shadow || (world & kNoSunShadowStages) == 0;
        census_content_.plain_scene = two_light_forms(census.plain_scene, census_content_.sun_shadow);
        census_content_.penumbra_switch = census.penumbra_switch;
    }
    if (!census_form_held_) census_no_clipmap_ = scene_clipmap_capable(device_.capabilities()) && (settings.scene_clipmap == SceneClipmapTier::Off || !(settings.dynamic_gi || census_content_.dynamic_gi));
    census_asked_lookup_ = !census_no_clipmap_;
    // a tier that traces reflections draws every scene in the fullest form
    if (!census_form_held_) census_light_stages_ = reflections_wanted(settings) ? std::vector<StageGroup>{0} : light_forms_of(census_content_);
    list_light_forms(census_form_held_ ? census_light_stages_ : light_forms_of(census_content_));
    penumbra_listed_ = census_content_.penumbra_switch;
    if (!census_form_held_) census_covered_ = r::supported_samples(device_.capabilities(), std::min(settings.msaa, census_content_.camera_msaa)) > 1 && !temporal_asked(settings);
    const bool low_profile = low_forms(settings);
    const std::uint32_t lit_frame = lit_frame_bits(settings, low_profile);
    {
        std::set<std::uint8_t> sample_set{1u};
        for (const std::uint32_t s : {1u, 2u, 4u, 8u}) {
            if (r::supported_samples(device_.capabilities(), s) == s) sample_set.insert(static_cast<std::uint8_t>(s));
        }
        for (const auto& [key, handle] : pipelines_) if (handle.valid()) sample_set.insert(key.samples);
        for (const auto& [key, handle] : skybox_pipelines_) if (handle.valid()) sample_set.insert(static_cast<std::uint8_t>(std::get<0>(key)));
        census_samples_.assign(sample_set.begin(), sample_set.end());
    }
    // what the project's renderer features draw with, and what they ask of the scene's materials
    FeatureCensus scene;
    census_shore_ = census_snow_ = census_wet_ = false;
    census_prepass_plane_ = sun_visibility_asked(settings);
    for (const std::unique_ptr<RendererFeature>& f : features_) {
        if (!census_goes_on()) return census_stages_;
        f->census(*this, settings, scene);
    }
    // the sets built on first use: their stages, and their materials, which the enumeration below asks with the scene's
    if (!census_goes_on()) return census_stages_;
    census_reflections(*this, settings);
    for (const CensusSet& set : shader_census_list()) {
        const std::string group = set.joined.empty() ? std::string() : std::string(kFeatureGroup) + "|" + set.joined;
        // a set whose components the content cannot hold is not asked: no stage of it enters the pack
        if (!group.empty() && !census_holds(group)) continue;
        if (!census_goes_on()) return census_stages_;
        const r::RecordGroup listed(group);
        census_feature_ = set.joined;
        set.fn(*this);
        census_feature_.clear();
    }
    scene.shore_surf = census_shore_;
    scene.lying_snow = census_snow_;
    scene.wet_surfaces = census_wet_;
    scene.terrain_cells = census_terrain_cells(settings);
    // a copy of every material per keyword set, recorded the way a script's change is
    std::vector<std::uint64_t> sources;
    for (const auto& [id, slot] : asset_materials_) sources.push_back(id);
    for (const auto& [id, slot] : graph_asset_materials_) sources.push_back(id);
    for (const auto& [id, slot] : runtime_materials_) sources.push_back(id);
    struct Clone { std::uint64_t id; bool flipped; std::string_view file; };
    std::vector<Clone> clones;
    for (const std::vector<std::string>& set : census.keyword_sets) {
        for (const std::uint64_t id : sources) {
            const AssetMaterialSlot* asset = asset_materials_.contains(id) ? &asset_materials_.at(id) : nullptr;
            RuntimeMaterial copy = asset != nullptr ? asset->shared->material : graph_asset_materials_.contains(id) ? graph_asset_materials_.at(id).shared->material : runtime_materials_.at(id).material;
            bool changed = false;
            // a keyword the material's shader does not have leaves it as it is
            for (const std::string& k : set) {
                const bool off = k.starts_with("!");
                const std::string_view name = std::string_view(k).substr(off ? 1 : 0);
                if (copy.has_keyword(name) && copy.keyword(name) == off) changed = copy.set_keyword(name, !off) || changed;
            }
            if (changed) {
                const std::uint64_t cloned = create_material("census", copy);
                if (const auto only = census_only_materials_.find(id); only != census_only_materials_.end()) census_only_materials_.emplace(cloned, only->second);
                const auto source = material_binding_.find(id);
                const auto file = source == material_binding_.end() ? census_material_files_.end() : census_material_files_.find(source->second);
                const bool flipped = census_flipped_configured_ && source != material_binding_.end() && material_is_flipped_in_census(source->second);
                clones.push_back({cloned, flipped, file == census_material_files_.end() ? std::string_view{} : std::string_view(file->second)});
            }
        }
    }
    sync_runtime_assets();
    for (const auto& [id, flipped, file] : clones) {
        const auto clone = material_binding_.find(id);
        if (clone == material_binding_.end()) continue;
        if (census_flipped_configured_) set_census_material_flipped(clone->second, flipped);
        if (!file.empty()) set_census_material_file(clone->second, file);
    }
    // every global keyword combination of the shader graphs, then each material in every form it can draw in
    // the forward fragments with the depth target always (any game can show clouds, rain, soft particles or a decal), with velocity where a frame can read it
    const bool temporal_reachable = census.temporal_unlocked && settings.aa_method != AaMethod::Temporal &&
                                    temporal_capable(device_.capabilities()) && scene_hdr_active(settings) && !low_forms(settings);
    const bool motion = census_reads_velocity(settings) || temporal_reachable;
    const bool census_ldr = !scene_hdr_active(settings);
    const bool census_hdr = !census_ldr || env_half_format_ == r::Format::RGBA16Float;
    const bool census_equal = settings.depth_equal && !low_forms(settings) && device_.capabilities().binding != r::BindingModel::TextureSlots && prepass_depth_proven(device_.capabilities().backend);
    const bool float_rt = device_.capabilities().hdr_targets && device_.supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled);
    // the pipelines are listed for the settings without the temporal method, then for its frames
    RenderSettings base_settings = settings, temporal_settings = settings;
    temporal_settings.aa_method = AaMethod::Temporal;
    temporal_settings.msaa = 1;
    const bool temporal_selected = temporal_asked(settings);
    if (temporal_selected) {
        base_settings.aa_method = AaMethod::None;
        base_settings.upscaler = UpscalerBackend::None;
    }
    const bool base_motion = census_reads_velocity(base_settings);
    const bool skip_temporal = temporal_selected && r::supported_samples(device_.capabilities(), base_settings.msaa) != 1;
    {
        std::vector<CensusPass> passes{census_pass(base_settings, lit_frame, low_profile, scene, base_motion, false)};
        if (temporal_selected || temporal_reachable) passes.push_back(census_pass(temporal_settings, lit_frame, low_profile, scene, true, true));
        name_census_forms(passes, base_motion && census_hdr, skip_temporal);
        census_over_ = census.ceiling != 0 && census_forms_.size() > census.ceiling;
        if (census_over_ || census.forms_only) {
            census_stopped_ = true;
            census_queue_.clear();
            census_pipelines_.clear();
            return 0;
        }
    }
    bool graphs_lie = false;
    for (std::uint32_t slot = 0; (scene.lying_snow || scene.wet_surfaces) && !graphs_lie && slot < materials_->count(); ++slot) {
        const std::uint32_t m = materials_->handle_at(slot);
        const GpuMaterial* rec = materials_->record(m);
        graphs_lie = rec != nullptr && is_graph_shader(materials_->shader_of(m)) && takes_snow(kMaterialPrograms, *rec, materials_->transparent(m));
    }
    const bool sun_read = census_prepass_plane_;
    const auto ask_outputs = [&](std::string_view shader, std::uint32_t v, StageGroup group, bool split = false) {
        (void)ask_material(shader, v, false, false, false, false, false, false, group);
        if (census_ldr && !split) (void)ask_material(shader, v, false, false, false, true, false, false, group);
        if (motion && census_hdr) (void)ask_material(shader, v, false, true, false, false, false, false, group);
        if (census_hdr) (void)ask_material(shader, v, false, false, true, false, false, false, group);
    };
    // a script can turn a blended material of the content opaque; a census set's surfaces stay as their subsystem makes them
    std::set<std::uint32_t> of_sets;
    for (const auto& [id, m] : material_binding_) if (census_only_materials_.contains(id)) of_sets.insert(m);
    for (const auto& [id, m] : material_binding_) if (!census_only_materials_.contains(id)) of_sets.erase(m);
    // A graph keyword can also be the material's local surface override.
    std::set<std::uint32_t> switchable_graphs;
    const auto note_graph = [&](std::uint32_t m, const RuntimeMaterial& mat) {
        if (mat.is_graph() && mat.graph()->graph.target.allow_material_override && mat.has_keyword("_Surface") && !of_sets.contains(m)) switchable_graphs.insert(m);
    };
    for (const auto& [id, slot] : graph_asset_materials_) note_graph(slot.index, slot.shared->material);
    for (const auto& [id, slot] : runtime_materials_) note_graph(slot.index, slot.material);
    const auto selections = materials_->graph_variant_material_shaders();
    std::set<std::string_view> opaque_graphs;
    for (const auto& [m, shader] : selections) {
        if ((materials_->transparent(m) && !switchable_graphs.contains(m)) || !opaque_graphs.insert(shader).second) continue;
        for (const std::uint32_t lying : lying_forms(kMaterialPrograms, scene, graphs_lie, samples_terrain(shader))) for (std::uint32_t form = 0; form < 8u; ++form) {
            const bool dry = (lying & lying_bits(kMaterialPrograms)) == 0u;
            if (((form & 2u) != 0u && bounce_bit(settings) == 0u) || ((form & 4u) != 0u && !settings.shadow_straight_edges)) continue;
            const std::uint32_t v = ((form & 1u) != 0u ? static_cast<std::uint32_t>(kLitGraphOpaque) : 0u) | ((form & 2u) != 0u ? static_cast<std::uint32_t>(kLitBounce) : 0u) | ((form & 4u) != 0u ? static_cast<std::uint32_t>(kLitStraightEdges) : 0u) | lying;
            ask_outputs(shader, v, 0);
            if ((v & ~static_cast<std::uint32_t>(kLitGraphCells)) == 0u && census_equal) (void)ask_material(shader, v, false, false, false, false, true);
            if (dry && scene.rendering_layers) (void)ask_material(shader, v, true);
            if (dry && sun_read) (void)ask_material(shader, v, false, false, false, false, false, true);
            if (dry && sun_read && scene.rendering_layers) (void)ask_material(shader, v, true, false, false, false, false, true);
            // the frame's whole form is the one that also reads the resolved sun shadow
            if (!sun_read || ((form & 2u) == 0u && bounce_bit(settings) != 0u) || ((form & 4u) == 0u && settings.shadow_straight_edges)) continue;
            const std::uint32_t reads = v | static_cast<std::uint32_t>(kLitSunRead);
            ask_outputs(shader, reads, 0);
        }
    }
    bool water_start = false;
    const bool trace_glass = census_hdr && settings.reflections_transparent && reflections_wanted(settings);
    const auto ask_surface = [&](std::uint32_t m, std::string_view shader) {
        const GpuMaterial* rec = materials_->record(m);
        if (rec == nullptr || shader.empty()) return;
        const std::uint32_t program = is_graph_shader(shader) ? kMaterialPrograms : program_of(shader);
        if (program == kWaterProgram && !water_start) {
            water_start = true;
            const StageGroup group = low_profile_ ? StageGroup{0} : kBlendedStages;
            for (const bool ldr : {false, true}) (void)ask_material(shader, kPlainWaterVariant, false, false, false, ldr, false, false, group);
        }
        const bool lit = program == 0 || program == kGroundSplatProgram;
        const bool fades = settings.lod_cross_fade && (lit || program == kHlodProgram || program == kImpostorProgram || (program >= kMaterialPrograms && !is_terrain_graph_shader(shader)));
        const bool opaque = !materials_->transparent(m);
        const bool glass = trace_glass && material_reflects_through(program, *rec, !opaque, materials_->depth_normals(m));
        const bool content = !of_sets.contains(m);
        const bool needs_plain = material_has_outline(*rec, shader) || (content && (program == kParticlesProgram || program == kWaterProgram || switchable_graphs.contains(m)));
        if (!opaque && is_graph_shader(shader)) (void)ask_material(shader, 0);  // material_program checks the plain base on registration
        // a Lit-family form with its emission switched too: a colour a script sets reaches it
        for (const std::uint32_t form : {0u, 1u, 2u, 3u}) {
            const bool fading = (form & 1u) != 0, switched = (form & 2u) != 0;
            if ((fading && !fades) || (switched && !lit)) continue;
            std::uint32_t variant = lit_bucket_variant(program, rec->variant, lit_frame, settings, *rec, fading) ^ (switched ? static_cast<std::uint32_t>(kLitEmission) : 0u);
            if (program == kImpostorProgram) variant = impostor_variant(settings, *rec, fading, low_profile);
            if (program == kHlodProgram) variant = hlod_variant(settings, *rec, fading, low_profile);
            const bool shore = scene.shore_surf && takes_shore(program, variant);
            const bool samples = samples_terrain(shader);
            const LyingForms on_it = lying_forms(program, scene, takes_snow(program, *rec, !opaque), samples);
            // the forms of the stages that read nothing of the weather
            const LyingForms grounds = lying_forms(program, scene, false, samples);
            const std::uint32_t queue = rec->queue != 0 ? rec->queue : (opaque ? 2000u : 3000u);
            const bool reads_sun = sun_read && takes_sun_read(program, variant, *rec, !opaque, queue, materials_->depth_normals(m));
            // ask_material selects the input, clipmap, light and penumbra forms.
            const auto surface_group = [&](std::uint32_t v, bool blended) {
                return static_cast<StageGroup>(stage_group(program, v, blended, settings, 1) & ~(kCoveredStages | kNoClipmapStages | kLightStages | kNoPenumbraStages));
            };
            const auto ask_forward = [&](std::uint32_t base, bool split) {
                // a tier with gi.bounce or straight shadow edges also draws without them: a player's option and the frames until the form is made
                for (const std::uint32_t lying : on_it) for (std::uint32_t turned = 0; turned < 8u; ++turned) {
                    if (((turned & 1u) != 0u && !shore) || ((turned & 2u) != 0u && (base & kLitBounce) == 0u) || ((turned & 4u) != 0u && !has_straight_edges(base))) continue;
                    const std::uint32_t edges = (turned & 4u) != 0u ? without_straight_edges(base) : base;
                    const std::uint32_t drawn = ((turned & 2u) != 0u ? edges & ~static_cast<std::uint32_t>(kLitBounce) : edges) | ((turned & 1u) != 0u ? static_cast<std::uint32_t>(kLitShore) : 0u) | lying;
                    // the frame's whole form, with the shore's bit and without, is the one that also reads the resolved sun shadow
                    for (const std::uint32_t asked : {drawn, drawn | static_cast<std::uint32_t>(kLitSunRead)}) {
                        if (asked != drawn && ((turned & 6u) != 0u || !reads_sun)) continue;
                        const StageGroup own = surface_group(asked, !opaque);
                        ask_outputs(shader, asked, own, split);
                        // The every-path fragment cannot reproduce stochastic sampling after a surface switch.
                        const bool cells = content && lit && (asked & kLitStochastic) != 0u;
                        if ((needs_plain || cells) && (own & kBlendedStages) != 0) ask_outputs(shader, asked, surface_group(asked, false), split);
                        // The glass prepass loads a plain base. A Lit surface switched to opaque can then select that base.
                        if (glass) {
                            const auto prepass = depth_normals_variant(program, asked);
                            if (content && lit) ask_outputs(shader, prepass, 0);
                            else (void)ask_material(shader, prepass);
                        }
                    }
                }
            };
            ask_forward(variant, false);
            const std::uint32_t turn = skin_turn_bit(program, variant, *rec);
            if (turn != 0u) ask_forward(variant ^ turn, false);
            if (census_equal && opaque && (rec->flags & kAlphaClip) != 0) {
                for (const std::uint32_t v : {variant, variant ^ turn}) {
                    for (const std::uint32_t ground : grounds) (void)ask_material(shader, v | ground, false, false, false, false, true);
                    if (shore) (void)ask_material(shader, v | kLitShore, false, false, false, false, true);
                }
            }
            if (scene.decal_buffers && opaque && (lit || program == program_of("TerrainLit"))) {
                ask_forward(variant | kLitDBuffer, false);
                if (turn != 0u) ask_forward((variant ^ turn) | kLitDBuffer, false);
            }
            if (scene.rendering_layers && (opaque || glass) && program_has_depth_normals(program)) {
                for (const std::uint32_t ground : grounds) (void)ask_material(shader, variant | ground, true);
                if (shore && (variant & kLitAlphaClip) != 0u) (void)ask_material(shader, variant | kLitShore, true);
            }
            // every surface of the prepass writes the plane there, one that reads no shadow too
            const auto ask_plane = [&](std::uint32_t v) {
                for (const bool layers : {false, true}) {
                    if (!sun_read || (!opaque && !glass) || !program_has_depth_normals(program) || (layers && !scene.rendering_layers)) continue;
                    for (const std::uint32_t ground : grounds) (void)ask_material(shader, v | ground, layers, false, false, false, false, true);
                    if (shore && (v & kLitAlphaClip) != 0u) (void)ask_material(shader, v | kLitShore, layers, false, false, false, false, true);
                }
            };
            ask_plane(variant);
            if (turn != 0u) ask_plane(variant ^ turn);
            const bool skin_split_mat = turn != 0u || (program >= kMaterialPrograms && (rec->features & GpuMaterial::kFeatureSkin) != 0u);
            if (census_hdr && !low_profile && opaque && skin_split_mat && materials_->depth_normals(m)) {
                const std::uint32_t sv = variant | turn | kLitSkinSplit;
                ask_forward(sv, true);
                if (scene.decal_buffers) ask_forward(sv | kLitDBuffer, true);
                ask_plane(sv);
                if (scene.rendering_layers) {
                    for (const std::uint32_t ground : grounds) (void)ask_material(shader, sv | ground, true);
                    if (shore && (variant & kLitAlphaClip) != 0u) (void)ask_material(shader, sv | kLitShore, true);
                }
            }
        }
    };
    for (std::uint32_t slot = 0; slot < materials_->count(); ++slot) {
        const std::uint32_t m = materials_->handle_at(slot);
        ask_surface(m, materials_->shader_of(m));
    }
    for (const auto& [m, shader] : selections)
        if (materials_->transparent(m) && shader != materials_->shader_of(m)) ask_surface(m, shader);
    flush_census_shaders();
    if (census_stopped_) return census_stages_;
    settle_named_graphs();
    note_census_programs();
    census_groups_.clear();
    (void)make_material_pipelines(base_settings, lit_frame, low_profile, scene, base_motion);
    // the every-path stages a variant the pack lacks draws through, with their layers form and the clips of a cutout shaded once
    for (const std::string_view shader : {std::string_view("Lit"), std::string_view(kGroundSplatShader)}) {
        for (const std::uint32_t every : {0u, static_cast<std::uint32_t>(kLitSnow)}) {
            if (every != 0u && !scene.lying_snow) break;
            for (const StageGroup group : {StageGroup{0}, kBlendedStages}) {
                (void)ask_material(shader, every, false, false, false, false, false, false, group);
                if (census_ldr) (void)ask_material(shader, every, false, false, false, true, false, false, group);
                if (motion && census_hdr) (void)ask_material(shader, every, false, true, false, false, false, false, group);
                if (census_hdr) (void)ask_material(shader, every, false, false, true, false, false, false, group);
                if (every != 0u || low_profile_) break;  // a script can blend any surface at run time; a blended one takes no snow
            }
            (void)ask_material(shader, every, true);
            if (census_equal) (void)ask_material(shader, every, false, false, false, false, true);
        }
        if (sun_read) for (const bool layers : {false, true}) (void)ask_material(shader, 0, layers, false, false, false, false, true);
    }
    if (motion && census_hdr) (void)ask_shader("skybox.slang", "fsSky", rhi::ShaderStage::Fragment, {"JAGE_FORWARD_MOTION=1"});
    (void)ask_shader("skybox.slang", "fsSky", rhi::ShaderStage::Fragment, {"JAGE_SCENE_LDR=1"});
    for (const char* sdef : {"JAGE_SHADOW_PACKED=1", "JAGE_SHADOW_HALF=1"}) {
        (void)ask_shader("shadow.slang", "fsDepth", rhi::ShaderStage::Fragment, {sdef});
        (void)ask_shader("shadow.slang", "fsMain", rhi::ShaderStage::Fragment, {sdef});
    }
    (void)ask_fullscreen("exposure_mean.slang", "fsLogLuminance");
    (void)ask_fullscreen("exposure_mean.slang", "fsDownsampleMean");
    flush_census_shaders();
    if (census_stopped_) return census_stages_;
    const bool census_skin_scatter = census_hdr && !low_profile && device_.capabilities().binding != r::BindingModel::TextureSlots && skin_diffuse_format() != r::Format::Unknown;
    if (census_skin_scatter) {
        (void)ask_shader("skin_scatter.slang", "vsMain", rhi::ShaderStage::Vertex);
        (void)ask_shader("skin_scatter.slang", "fsMain", rhi::ShaderStage::Fragment);
        flush_census_shaders();
    }
    const bool independent_blend = device_.capabilities().independent_blend;
    for (const std::uint8_t s : census_samples_) {
        if (!census_goes_on()) return census_stages_;
        for (const std::uint8_t form : {kFormColor, kFormDepth, kFormMotion}) {
            if (census_ldr && form != kFormColor) continue;
            if (form == kFormMotion && !base_motion && !(s == 1 && motion)) continue;
            if (independent_blend || form != kFormDepth) (void)skybox_pipeline(s, form, census_ldr);
            if (independent_blend || form == kFormColor) (void)background_pipeline(s, form, census_ldr);
        }
        if (census_skin_scatter) (void)ensure_skin_scatter_gpu(s, false);
    }
    (void)make_form_pipelines(base_motion && census_hdr, skip_temporal);
    // after the base's forms, which would multiply it: a temporal frame draws the one-sample motion form alone
    if (temporal_selected || temporal_reachable) (void)make_material_pipelines(temporal_settings, lit_frame, low_profile, scene, true, true);
    (void)make_switched_pipelines();
    // the sets built on first use: queue stages before building finite global pipelines so replay_pipelines makes them ahead
    ask_skinning();
    if (settings.occlusion != Occlusion::Off && occlusion_capable(device_.capabilities())) ask_occlusion();
    if (takes_gpu_cull(settings) && gpu_cull_capable(device_.capabilities())) ask_cull();
    if (contact_shadows_) contact_shadows_->ask_shaders(*this);
    // with the straight shadow edges also the plain form, which a player's option draws
    const unsigned visibility = (settings.sky_visibility ? 1u : 0u) | (settings.local_visibility ? 2u : 0u);
    if (sun_visibility_asked(settings)) {
        for (unsigned v = 0; v <= visibility; ++v) {
            if ((v & visibility) != v) continue;
            (void)ask_fullscreen(kSunVisibilityShader, kSunVisibilityEntry, sun_visibility_defines(false, v));
            if (settings.shadow_straight_edges) (void)ask_fullscreen(kSunVisibilityShader, kSunVisibilityEntry, sun_visibility_defines(true, v));
        }
    }
    if (light_shafts_capable(device_)) {
        (void)ask_shader("light_shafts.slang", "csShafts", rhi::ShaderStage::Compute, light_shafts_defines());
        (void)ask_shader("light_shafts.slang", "csJageCloudVisibility", rhi::ShaderStage::Compute, {});
        (void)ask_shader("light_shafts.slang", "csShaftsSmooth", rhi::ShaderStage::Compute, {});
    }
    if (fog_lights_capable(device_)) {
        (void)ask_shader("fog_lights.slang", "csFogLights", rhi::ShaderStage::Compute, light_shafts_defines());
        (void)ask_shader("fog_lights_clear.slang", "vsClear", rhi::ShaderStage::Vertex, {});
        (void)ask_shader("fog_lights_clear.slang", "fsClear", rhi::ShaderStage::Fragment, {});
        (void)ask_shader("fog_lights_clear.slang", "fsClear", rhi::ShaderStage::Fragment, {"JAGE_SCENE_LDR=1"});
        if (motion && census_hdr) (void)ask_shader("fog_lights_clear.slang", "fsClear", rhi::ShaderStage::Fragment, {"JAGE_FORWARD_MOTION=1"});
    }
    for (auto& req : upscaler_census(device_)) queue_census_shader(std::move(req), true);
    (void)ask_fullscreen("camera_background.slang", "fsBackground");
    // the sky-view table's pass of the GPU path (the authored physical sky's and the weather's), when compute+storage textures exist
    const bool sky_tables_ok = device_.capabilities().compute && device_.capabilities().storage_textures;
    if (sky_tables_ok) queue_census_shader(sky_table_request(device_), true);
    (void)ask_fullscreen("camera_background.slang", "fsBackgroundEncoded");
    for (const std::string_view entry : {"fsPresent", "fsPresentBicubic", "fsPresentOver", "fsPresentBicubicOver", "fsUpscale", "fsUpscaleBicubic"}) (void)ask_fullscreen("present.slang", entry);
    (void)ask_fullscreen("texture_draw.slang", "fsTextureDraw");
    ask_light_layers();
    flush_census_shaders();
    if (census_stopped_) return census_stages_;
    if (shaders::compiler_available()) {
        const std::source_location where = std::source_location::current();
        const std::vector<shaders::CompileRequest> extra{
            shader_request(device_, "present.slang", "fsFit", r::ShaderStage::Fragment, {}, {}, where),
            shader_request(device_, "present.slang", "fsTurn", r::ShaderStage::Fragment, {}, {}, where),
            shader_request(device_, "present.slang", "fsDisplay", r::ShaderStage::Fragment, {}, {}, where),
        };
        shaders::precompile_batch(extra);
    }
    if (!census_goes_on()) return census_stages_;
    ensure_skinning_pipelines();
    if (!census_goes_on()) return census_stages_;
    if (settings.occlusion != Occlusion::Off) occlusion_ensure_built();
    if (!census_goes_on()) return census_stages_;
    if (takes_gpu_cull(settings)) ensure_cull_pipelines();
    if (!census_goes_on()) return census_stages_;
    if (contact_shadows_) contact_shadows_->census_pipelines(*this, settings);
    if (sun_visibility_asked(settings)) {
        for (unsigned v = 0; v <= visibility; ++v) if ((v & visibility) == v) (void)visibility_program(settings.shadow_straight_edges, v);
    }
    if (!census_goes_on()) return census_stages_;
    if (sky_tables_ok) (void)census_sky_tables(device_);
    {
        std::string fs_err;
        if (settings.planar_probes != 0 && settings.reflection_probe_blending) {
            (void)fullscreen_program("planar_probe.slang", "fsPlanarCopy", probe_atlas_format_, 1, Blend::None, fs_err);
            (void)fullscreen_program("planar_probe.slang", "fsPlanarBlur", env_half_format_, 1, Blend::None, fs_err);
        }
        if (penumbra_compiled_ && device_.supports_format(r::Format::RG32Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled))
            (void)fullscreen_program("shadow_near.slang", "fsNear", r::Format::RG32Float, 1, Blend::None, fs_err);
        for (const r::Format fmt : {r::Format::RGBA8Unorm, r::Format::BGRA8Unorm})
            (void)fullscreen_program("camera_background.slang", "fsBackgroundEncoded", fmt, 1, Blend::None, fs_err);
        for (const r::Format fmt : {r::Format::RGBA8Srgb, r::Format::BGRA8Srgb})
            (void)fullscreen_program("camera_background.slang", "fsBackground", fmt, 1, Blend::None, fs_err);
        if (float_rt) {
            (void)fullscreen_program("camera_background.slang", "fsBackground", r::Format::RGBA16Float, 1, Blend::None, fs_err);
            if (settings.output_mode != r::OutputMode::SDR) {
                for (const std::string_view entry : {"fsPresent", "fsPresentBicubic"})
                    (void)fullscreen_program("present.slang", entry, r::Format::RGBA16Float, 1, Blend::None, fs_err);
                for (const std::string_view entry : {"fsPresentOver", "fsPresentBicubicOver"})
                    (void)fullscreen_program("present.slang", entry, r::Format::RGBA16Float, 1, Blend::Premultiplied, fs_err);
                const auto display = settings.output_mode == r::OutputMode::HDR10 ? r::Format::RGB10A2Unorm : r::Format::RGBA16Float;
                if (device_.supports_format(display, r::TextureUsage::RenderTarget))
                    (void)fullscreen_program("present.slang", "fsDisplay", display, 1, Blend::None, fs_err);
            }
            for (const std::string_view entry : {"fsUpscale", "fsUpscaleBicubic"})
                (void)fullscreen_program("present.slang", entry, r::Format::RGBA16Float, 1, Blend::None, fs_err);
        }
        if (census_ldr)
            for (const std::string_view entry : {"fsUpscale", "fsUpscaleBicubic"})
                (void)fullscreen_program("present.slang", entry, r::Format::RGBA8Srgb, 1, Blend::None, fs_err);
        for (const r::Format fmt : {r::Format::RGBA8Unorm, r::Format::BGRA8Unorm}) {
            for (const std::string_view entry : {"fsPresent", "fsPresentBicubic", "fsFit", "fsTurn"})
                (void)fullscreen_program("present.slang", entry, fmt, 1, Blend::None, fs_err);
            for (const std::string_view entry : {"fsPresentOver", "fsPresentBicubicOver"})
                (void)fullscreen_program("present.slang", entry, fmt, 1, Blend::Premultiplied, fs_err);
        }
    }
    if (!census_goes_on()) return census_stages_;
    (void)ensure_texture_draw_pipelines();
    std::string external_error;
    census_stages_ += 7;
    if (!r::ask_external_image_stages(device_.capabilities().shader_code, external_error)) core::emit(core::Severity::Error, "renderer", "census: " + external_error);
    // the pipelines made at first use, described at init and here: a replay of the recording makes them ahead
    r::record_described_pipelines();
    return census_stages_;
}

const std::string& Renderer::census_material_group(std::uint32_t program) {
    const auto [it, added] = census_groups_.try_emplace(program);
    if (!added) return it->second;
    it->second = std::string(kMaterialGroup) + std::to_string(program);
    if (const auto f = census_feature_programs_.find(program); f != census_feature_programs_.end() && !f->second.empty()) it->second += "|" + f->second;
    return it->second;
}

// a set's components: listed when the content holds one, or when the content is not known, which adds no form to the scene's materials
bool Renderer::census_holds(std::string_view group) const {
    const auto bar = group.find('|');
    if (bar == std::string_view::npos) return false;
    if (census_content_.held_groups.has_value()) {
        const std::string feature = std::string(kFeatureGroup) + std::string(group.substr(bar));
        return std::find(census_content_.held_groups->begin(), census_content_.held_groups->end(), feature) != census_content_.held_groups->end();
    }
    if (!census_content_.content_known && !census_set_asks_forms(group.substr(bar + 1))) return true;
    if (group == scene_pipeline_group() && !census_content_.camera_sky) return false;
    if (group == post_pipeline_group() && !census_content_.camera_post) return false;
    // each name between the commas, or all that a + joins
    const auto held = [&](std::string_view names) {
        while (!names.empty()) {
            const std::size_t plus = names.find('+');
            if (!census_content_.content_components.contains(names.substr(0, plus))) return false;
            names = plus == std::string_view::npos ? std::string_view() : names.substr(plus + 1);
        }
        return true;
    };
    auto components = group.substr(bar + 1);
    while (!components.empty()) {
        const std::size_t comma = components.find(',');
        if (held(components.substr(0, comma))) return true;
        components = comma == std::string_view::npos ? std::string_view() : components.substr(comma + 1);
    }
    return false;
}

std::vector<std::string> Renderer::census_listed_features() const {
    std::set<std::string> out;
    const auto add = [&](const std::string& group) {
        if (census_holds(group)) out.insert(group);
    };
    for (const std::string& g : feature_groups()) add(g);
    for (const CensusSet& set : shader_census_list()) if (!set.joined.empty()) add(std::string(kFeatureGroup) + "|" + set.joined);
    if (census_content_.camera_msaa > 1) out.emplace(kSeveralSamplesFeature);
    if (census_content_.dynamic_gi) out.emplace(kDynamicGiFeature);
    if (census_content_.light_effects) out.emplace(kEveryLightFeature);
    if (!census_content_.light_effects || census_content_.plain_scene) {
        out.emplace(kPlainLightsFeature);
        if (census_content_.sun_shadow) out.emplace(kSunShadowFeature);
    }
    if (census_content_.penumbra_switch) out.emplace(kPenumbraSwitchFeature);
    return {out.begin(), out.end()};
}

bool lists_census_set(std::span<const std::string> features, std::string_view components) noexcept {
    return std::ranges::any_of(features, [&](std::string_view g) { return g.substr(g.find('|') + 1) == components; });
}

void Renderer::set_listed_forms(std::span<const std::string> features) noexcept {
    snow_packed_ = lists_census_set(features, kLyingSnowSet);
    wet_packed_ = lists_census_set(features, kWetnessSet) || lists_census_set(features, kWetBanksSet);
    lookup_listed_ = std::ranges::find(features, kDynamicGiFeature) != features.end();
    ShaderCensus content;
    lights_of_list(features, content);
    const std::vector<StageGroup> forms = light_forms_of(content);
    list_light_forms(forms);
    penumbra_listed_ = content.penumbra_switch;
    fuller_first_ = forms.size() > 1;
}

void Renderer::set_content_forms(const ShaderCensus& content) noexcept {
    ShaderCensus lights;
    lights.light_effects = content.light_effects;
    lights.sun_shadow = content.sun_shadow;
    lights.plain_scene = two_light_forms(content.plain_scene, content.sun_shadow);
    list_light_forms(light_forms_of(lights));
    penumbra_listed_ = content.penumbra_switch;
}

std::vector<std::string> Renderer::census_unlisted_groups() const {
    std::vector<std::string> out;
    for (std::string& g : r::recorded_pipeline_groups()) {
        const std::string_view group(g);
        const std::size_t bar = group.find('|');
        const std::string_view head = group.substr(0, bar);
        bool listed = census_holds(group);
        if (head.starts_with(kMaterialGroup)) {
            std::uint32_t program = 0;
            const std::string_view digits = head.substr(kMaterialGroup.size());
            const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), program);
            listed = listed || (ec == std::errc{} && end == digits.data() + digits.size() && census_content_programs_.contains(program));
        } else if (head != kFeatureGroup) {
            listed = true;
        }
        if (!listed) out.push_back(std::move(g));
    }
    return out;
}

bool Renderer::material_has_outline(const GpuMaterial& rec, std::string_view shader) noexcept {
    return (rec.flags & kOutline) != 0 || shader == "Toon";
}

bool Renderer::material_takes_depth_normals(std::uint32_t program, bool transparent, std::uint32_t queue, bool depth_normals_flag) noexcept {
    return !transparent && !material_is_after_depth_copy(transparent, queue) && program_has_depth_normals(program) && depth_normals_flag;
}

bool Renderer::material_reflects_through(std::uint32_t program, const GpuMaterial& rec, bool transparent, bool depth_normals_flag) const noexcept {
    const bool lit = program == kLitProgram ? (lit_material_bits(rec) & (kLitPbr | kLitReflections)) == (kLitPbr | kLitReflections) : program >= kMaterialPrograms;
    return transparent && lit && depth_normals_flag && program_has_depth_normals(program) && (rec.flags & kEnvironmentReflectionsOff) == 0;
}

bool Renderer::material_is_occlusion_occluder(std::uint32_t program, const GpuMaterial& rec, bool transparent, std::uint32_t queue, const RenderState& rs, std::uint32_t stencil) noexcept {
    const bool prog = program == kLitProgram || program == kTerrainProgram || program == kTerrainLitProgram || program == kGroundSplatProgram || program == kHlodProgram;
    const bool clips = (rec.flags & (kAlphaClip | kTerrainHoles | kUserValueFade)) != 0;
    return !transparent && !material_is_after_depth_copy(transparent, queue) && prog && !clips && rs.depth_write && !rs.blend && (rs.ztest == 0 || rs.ztest == 5) &&
           stencil_passes_all(stencil);
}

void Renderer::set_census_material_layouts(std::uint32_t material, std::span<const std::uint32_t> layouts) {
    if (layouts.empty()) { census_material_layouts_.erase(material); return; }
    std::vector<std::uint32_t> sorted(layouts.begin(), layouts.end());
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    census_material_layouts_[material] = std::move(sorted);
}

void Renderer::sync_derived_flipped_flags() {
    if (!census_flipped_configured_) return;
    for (const auto& [pair, d] : derived_materials_) {
        if (material_is_flipped_in_census(pair.first)) census_flipped_indices_.insert(d.index);
        else census_flipped_indices_.erase(d.index);
    }
}

void Renderer::set_census_flipped_materials(std::span<const std::string> keys, bool read_only) {
    census_flipped_configured_ = true;
    census_flipped_read_only_ = read_only;
    census_flipped_keys_.clear();
    census_flipped_indices_.clear();
    unflagged_flipped_warned_.clear();
    for (const std::string& k : keys) if (!k.empty()) census_flipped_keys_.insert(k);
    sync_derived_flipped_flags();
    ++census_flipped_serial_;
    if (cull_) { cull_->gpu_bucket_signature = 0; cull_->order_dirty = true; }
}

void Renderer::add_census_flipped_materials(std::span<const std::string> keys) {
    census_flipped_configured_ = true;
    bool added = false;
    for (const std::string& k : keys) {
        if (!k.empty() && census_flipped_keys_.insert(k).second) added = true;
    }
    if (added) {
        unflagged_flipped_warned_.clear();
        sync_derived_flipped_flags();
        ++census_flipped_serial_;
        if (cull_) { cull_->gpu_bucket_signature = 0; cull_->order_dirty = true; }
    }
}

void Renderer::set_census_material_flipped(std::uint32_t material, bool flipped) {
    census_flipped_configured_ = true;
    if (flipped) {
        census_flipped_indices_.insert(material);
        unflagged_flipped_warned_.erase(material);
    } else {
        census_flipped_indices_.erase(material);
    }
    ++census_flipped_serial_;
    if (cull_) { cull_->gpu_bucket_signature = 0; cull_->order_dirty = true; }
}

bool Renderer::material_is_flipped_in_census(std::uint32_t material) const noexcept {
    if (census_flipped_indices_.contains(material)) return true;
    if (census_flipped_keys_.empty()) return false;
    const std::string_view key = materials_->key_of(material);
    return !key.empty() && census_flipped_keys_.contains(key);
}

bool Renderer::allow_flipped_in_census_check(std::uint32_t material) const noexcept {
    return !census_flipped_configured_ || !census_flipped_read_only_ || material_is_flipped_in_census(material);
}

bool Renderer::effective_bucket_flipped(std::uint32_t material, bool requested_flipped, bool warn) {
    if (!requested_flipped) return false;
    if (!census_flipped_configured_ || material_is_flipped_in_census(material)) return true;
    if (warn && !flipped_awaited_ && unflagged_flipped_warned_.insert(material).second) {
        const std::string_view key = materials_->key_of(material);
        const std::string label = !key.empty() ? std::string(key) : ("material#" + std::to_string(material));
        core::emit(core::Severity::Warning, "renderer",
                   "material " + label + " is drawn under a negative-determinant transform but is not in the flipped shader census" +
                   (census_flipped_read_only_ ? ": falling back to CCW winding (add it to build.shader_census.flipped_materials)" : ": compiling CW pipeline at runtime"));
    }
    return !census_flipped_read_only_;
}

std::vector<std::uint32_t> Renderer::material_census_layouts(std::uint32_t material) const {
    if (const auto it = census_material_layouts_.find(material); it != census_material_layouts_.end() && !it->second.empty()) {
        std::vector<std::uint32_t> out;
        for (const std::uint32_t l : it->second) if (l <= meshes_->layout_count()) out.push_back(l);
        if (!out.empty()) return out;
        return {0u};
    }
    std::vector<std::uint32_t> out;
    out.reserve(meshes_->layout_count() + 1);
    for (std::uint32_t l = 0; l <= meshes_->layout_count(); ++l) out.push_back(l);
    return out;
}

namespace {
template <class Fn>
void visit_material_variants(std::uint32_t program, bool mesh_graph, bool samples, const GpuMaterial& rec, bool transparent, const RenderSettings& settings, std::uint32_t lit_frame,
                             bool low_profile, const FeatureCensus& scene, bool reads_sun, Fn&& fn) {
    const bool lit = program == Renderer::kLitProgram || program == Renderer::kGroundSplatProgram;
    const bool fades = settings.lod_cross_fade && (lit || program == Renderer::kHlodProgram || program == Renderer::kImpostorProgram || mesh_graph);
    const bool dbuffer = scene.decal_buffers && !transparent && (lit || program == Renderer::kTerrainLitProgram);
    for (const bool fading : {false, true}) {
        if (fading && !fades) continue;
        std::uint32_t base = lit_bucket_variant(program, rec.variant, lit_frame, settings, rec, fading);
        if (program == Renderer::kImpostorProgram) base = impostor_variant(settings, rec, fading, low_profile);
        if (program == Renderer::kHlodProgram) base = hlod_variant(settings, rec, fading, low_profile);
        for (const bool switched : {false, true}) {
            if (switched && !lit) continue;
            const std::uint32_t v = switched ? (base ^ static_cast<std::uint32_t>(kLitEmission)) : base;
            const bool shore = scene.shore_surf && Renderer::takes_shore(program, v);
            const LyingForms on_it = lying_forms(program, scene, Renderer::takes_snow(program, rec, transparent), samples);
            const auto forms = [&](std::uint32_t form) {
                for (const std::uint32_t lying : on_it) {
                    for (const std::uint32_t edges : {form, without_straight_edges(form)}) {
                        for (const std::uint32_t f : {edges, edges & ~static_cast<std::uint32_t>(kLitBounce)}) {
                            fn(f | lying);
                            if (shore) fn(f | lying | static_cast<std::uint32_t>(kLitShore));
                            if ((form & kLitBounce) == 0u) break;
                        }
                        if (!has_straight_edges(form)) break;
                    }
                    if (!reads_sun || (form & kLitSunRead) != 0u) continue;
                    fn(form | lying | static_cast<std::uint32_t>(kLitSunRead));
                    if (shore) fn(form | lying | static_cast<std::uint32_t>(kLitSunRead | kLitShore));
                }
            };
            const std::uint32_t turn = skin_turn_bit(program, v, rec);
            forms(v);
            if (turn != 0u) forms(v ^ turn);
            if (dbuffer) {
                forms(v | static_cast<std::uint32_t>(kLitDBuffer));
                if (turn != 0u) forms((v ^ turn) | static_cast<std::uint32_t>(kLitDBuffer));
            }
            const bool skin_split_var = turn != 0u || (program >= Renderer::kMaterialPrograms && (rec.features & GpuMaterial::kFeatureSkin) != 0u);
            if (!low_profile && !transparent && skin_split_var) {
                forms(v | turn | static_cast<std::uint32_t>(kLitSkinSplit));
                if (dbuffer) forms(v | turn | static_cast<std::uint32_t>(kLitSkinSplit | kLitDBuffer));
            }
        }
    }
}
}  // namespace

Renderer::MaterialPassKeys Renderer::material_pass_keys(std::uint32_t program, std::string_view shader, const GpuMaterial& rec, bool transparent, bool depth_normals_flag,
                                                        std::uint32_t stencil_state, const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile,
                                                        const FeatureCensus& scene, bool ldr, bool motion, std::span<const std::uint8_t> samples, std::span<const std::uint32_t> layouts, bool include_flipped) const {
    MaterialPassKeys out;
    const RenderState rs = material_render_state(rec);
    const std::uint32_t render_state = make_render_state(rs);
    const std::uint32_t eff_stencil = stencil_active_ ? stencil_state : 0u;
    // sprite masks draw their events and interactions with states of their own, and a material that shares their bits is cut to 0xF0
    std::vector<std::uint32_t> stencils{eff_stencil};
    if (stencil_active_) {
        if (program == kSpriteMaskProgram) stencils = {sprite_mask_stencil(0), sprite_mask_stencil(2)};
        if (program == kSpriteProgram) stencils.insert(stencils.end(), {sprite_interaction_stencil(1), sprite_interaction_stencil(2)});
        if (eff_stencil != 0 && stencil_outside_sprite_masks(eff_stencil) != eff_stencil) stencils.push_back(stencil_outside_sprite_masks(eff_stencil));
    }
    const std::uint32_t queue = rec.queue != 0 ? rec.queue : (transparent ? 3000u : 2000u);
    const bool after_depth = material_is_after_depth_copy(transparent, queue);
    const bool has_outline = material_has_outline(rec, shader);
    const bool outline_after_depth = material_is_after_depth_copy(false, queue);
    const bool independent_blend = device_.capabilities().independent_blend;
    const TemporalResponse resp = resolved_temporal_response(rs.response, transparent);
    const TemporalResponse outline_resp = resolved_temporal_response(rs.response, false);
    const bool color_only = after_depth || (transparent && settings.forward_split == ForwardSplit::Always) ||
                            (!independent_blend && (transparent || rs.blend || resp == TemporalResponse::None || resp == TemporalResponse::Reactive));
    const bool outline_color_only = outline_after_depth || (!independent_blend && (outline_resp == TemporalResponse::None || outline_resp == TemporalResponse::Reactive));
    // a frame of the temporal method draws late opaques and transparents in the motion form, a blended material that owns its motion with other masks
    const bool motion_view = settings.debug_view == kMotionDebugView || settings.debug_view == kReactiveDebugView;
    const bool method = (motion_view || settings.aa_method == AaMethod::Temporal || settings.upscaler != UpscalerBackend::None) && temporal_capable(device_.capabilities()) && !ldr;
    const bool method_masks = method && transparent && (rs.response == TemporalResponse::Surface || rs.response == TemporalResponse::SurfaceReactive);
    const bool glass = settings.reflections_transparent && reflections_wanted(settings) && !ldr && material_reflects_through(program, rec, transparent, depth_normals_flag);
    const bool wants_dn = glass || material_takes_depth_normals(program, transparent, queue, depth_normals_flag);
    const bool sun_read = sun_visibility_asked(settings), reads_sun = sun_read && takes_sun_read(program, 0u, rec, transparent, queue, depth_normals_flag);
    const bool wants_occ = settings.occlusion != Occlusion::Off && material_is_occlusion_occluder(program, rec, transparent, queue, rs, eff_stencil);
    const bool opaque = !transparent && !color_only, cutout = opaque && material_is_cutout(program, rec, render_state);
    visit_material_variants(program, program >= kMaterialPrograms && !is_terrain_graph_shader(shader), samples_terrain(shader), rec, transparent, settings, lit_frame, low_profile, scene, reads_sun, [&](std::uint32_t variant) {
        for (const std::uint32_t layout : layouts) {
            for (const bool flipped : {false, true}) {
                if (flipped && !include_flipped) continue;
                for (const std::uint8_t s : samples) {
                    for (const std::uint8_t aux : {kFormColor, kFormDepth, kFormMotion}) {
                        if ((ldr && aux != kFormColor) || (aux == kFormMotion && !motion)) continue;
                        if (!color_only || aux == kFormColor || (method && aux == kFormMotion)) {
                            for (const std::uint32_t st : stencils) {
                                PipelineKey k;
                                k.program = program; k.variant = variant; k.debug_group = stage_group(program, variant, transparent, settings, s); k.shader = std::string(shader); k.transparent = transparent;
                                k.render_state = resolved_render_state(render_state, transparent); k.stencil_state = st; k.outline = false; k.samples = s; k.aux = aux; k.layout = layout; k.flipped = flipped; k.ldr = ldr;
                                if (method_masks && aux == kFormMotion) { PipelineKey t = k; t.temporal = true; out.forward.push_back(std::move(t)); }
                                const bool solid = s > 1 && opaque && material_is_solid(program, variant, rec, render_state);
                                if ((cutout || solid) && st == 0 && (variant & kLitSkinSplit) == 0 && (s > 1 || wants_dn) && cutouts_shade_once(settings, s)) {
                                    PipelineKey once = k;
                                    once.depth_equal = kEqualShade;
                                    out.forward.push_back(once);
                                    if (s > 1) { once.depth_pass(solid); out.forward.push_back(std::move(once)); }
                                }
                                out.forward.push_back(std::move(k));
                            }
                        }
                        if (has_outline && !has_sun_read(variant) && (!outline_color_only || aux == kFormColor || (method && aux == kFormMotion))) {
                            PipelineKey ok;
                            ok.program = program; ok.variant = variant; ok.debug_group = stage_group(program, variant, false, settings, s); ok.shader = std::string(shader); ok.transparent = false;
                            ok.render_state = resolved_render_state(render_state, false); ok.stencil_state = 0u; ok.outline = true; ok.samples = s; ok.aux = aux; ok.layout = layout; ok.flipped = flipped; ok.ldr = ldr;
                            out.forward.push_back(std::move(ok));
                        }
                    }
                    if (wants_occ) out.occlusion.push_back(OcclusionKey{program, without_sun_read(variant) & ~(static_cast<std::uint32_t>(kLitDebug | kLitShore | kLitBounce) | lying_bits(program)), rs.cull, layout, s, false, flipped});
                }
                // the depth-normals prepass's own test draws the occluders at one sample where the forward pass multisamples
                if (wants_occ && wants_dn && settings.occlusion_depth_normals != Occlusion::Off && std::find(samples.begin(), samples.end(), std::uint8_t{1}) == samples.end())
                    out.occlusion.push_back(OcclusionKey{program, without_sun_read(variant) & ~(static_cast<std::uint32_t>(kLitDebug | kLitShore | kLitBounce) | lying_bits(program)), rs.cull, layout, 1, false, flipped});
                if (wants_dn) {
                    const std::uint32_t dnv = depth_normals_variant(program, variant);
                    out.depth_normals.push_back(DepthNormalsKey{program, dnv, rs.cull, false, layout, flipped});
                    if (scene.rendering_layers) out.depth_normals.push_back(DepthNormalsKey{program, dnv, rs.cull, true, layout, flipped});
                    if (sun_read) out.depth_normals.push_back(DepthNormalsKey{program, dnv, rs.cull, false, layout, flipped, true});
                    if (sun_read && scene.rendering_layers) out.depth_normals.push_back(DepthNormalsKey{program, dnv, rs.cull, true, layout, flipped, true});
                }
            }
        }
    });
    // a census of two light forms lists both; the depth alone has one pipeline for them
    for (std::size_t n = census_running_ ? out.forward.size() : 0, k = 0; k < n; ++k) for (std::size_t f = 1; f < census_light_stages_.size(); ++f) {
        if (out.forward[k].depth_equal == kEqualDepth) break;
        PipelineKey other = out.forward[k];
        other.debug_group = form_of(program, other.variant, static_cast<StageGroup>((other.debug_group & ~kLightStages) | census_light_stages_[f]));
        if (other.debug_group != out.forward[k].debug_group) out.forward.push_back(std::move(other));
    }
    return out;
}

void Renderer::check_forward_key_in_census(const Bucket& b, const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile,
                                           const FeatureCensus& scene, bool motion, const PipelineKey& key) {
    const core::ScopedZone zone("census-key-check", "renderer");
    const GpuMaterial* rec = materials_->record(b.material);
    if (rec == nullptr) return;
    const std::string_view shader = materials_->shader_of(b.material);
    const std::uint32_t program = material_program(shader);
    const std::array<std::uint8_t, 1> expected_samples{static_cast<std::uint8_t>(forward_samples(settings, camera_.camera))};
    const std::vector<std::uint32_t> layouts = material_census_layouts(b.material);
    const MaterialPassKeys keys = material_pass_keys(program, shader, *rec, materials_->transparent(b.material), materials_->depth_normals(b.material),
                                                     materials_->stencil_state(b.material), settings, lit_frame, low_profile, scene, !frame_scene_hdr_, motion, expected_samples, layouts, allow_flipped_in_census_check(b.material));
    const auto asked = [&](PipelineKey k) {
        if (k == key) return true;
        k.debug_group = static_cast<StageGroup>(k.debug_group & ~kLightStages);
        return fuller_first_ && k == key;  // the fuller form, drawn until both are made
    };
    if (std::ranges::any_of(keys.forward, asked)) return;
    if (!forward_key_warned_.insert(key).second) return;
    core::emit(core::Severity::Error, "renderer",
               "forward pass key not in material_pass_keys: shader=" + key.shader + " program=" + std::to_string(key.program) +
               " variant=" + std::to_string(key.variant) + " transparent=" + std::to_string(key.transparent ? 1 : 0) +
               " state=" + std::to_string(key.render_state) + " stencil=" + std::to_string(key.stencil_state) +
               " outline=" + std::to_string(key.outline ? 1 : 0) + " flipped=" + std::to_string(key.flipped ? 1 : 0) +
               " samples=" + std::to_string(key.samples) + " aux=" + std::to_string(key.aux) + " layout=" + std::to_string(key.layout));
}

void Renderer::check_depth_normals_key_in_census(const Bucket& b, const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile,
                                                 const FeatureCensus& scene, const DepthNormalsKey& key) {
    const core::ScopedZone zone("census-key-check", "renderer");
    const GpuMaterial* rec = materials_->record(b.material);
    if (rec == nullptr) return;
    const std::string_view shader = materials_->shader_of(b.material);
    const std::uint32_t program = material_program(shader);
    const std::array<std::uint8_t, 1> expected_samples{static_cast<std::uint8_t>(forward_samples(settings, camera_.camera))};
    const std::vector<std::uint32_t> layouts = material_census_layouts(b.material);
    const MaterialPassKeys keys = material_pass_keys(program, shader, *rec, materials_->transparent(b.material), materials_->depth_normals(b.material),
                                                     materials_->stencil_state(b.material), settings, lit_frame, low_profile, scene, !frame_scene_hdr_, false, expected_samples, layouts, allow_flipped_in_census_check(b.material));
    if (std::find(keys.depth_normals.begin(), keys.depth_normals.end(), key) != keys.depth_normals.end()) return;
    if (!depth_normals_key_warned_.insert(key).second) return;
    core::emit(core::Severity::Error, "renderer",
               "depth-normals pass key not in material_pass_keys: program=" + std::to_string(key.program) +
               " variant=" + std::to_string(key.variant) + " cull=" + std::to_string(key.cull) +
               " layers=" + std::to_string(key.layers ? 1 : 0) + " plane=" + std::to_string(key.plane ? 1 : 0) + " layout=" + std::to_string(key.layout) +
               " flipped=" + std::to_string(key.flipped ? 1 : 0));
}

void Renderer::check_occlusion_key_in_census(const Bucket& b, const RenderSettings& settings, const FeatureCensus& scene, const OcclusionKey& key) {
    const core::ScopedZone zone("census-key-check", "renderer");
    const GpuMaterial* rec = materials_->record(b.material);
    if (rec == nullptr) return;
    const std::string_view shader = materials_->shader_of(b.material);
    const std::uint32_t program = material_program(shader);
    const bool low_profile = low_forms(settings);
    const std::uint32_t lit_frame = lit_frame_bits(settings, low_profile);
    const std::array<std::uint8_t, 1> expected_samples{static_cast<std::uint8_t>(forward_samples(settings, camera_.camera))};
    const std::vector<std::uint32_t> layouts = material_census_layouts(b.material);
    const MaterialPassKeys keys = material_pass_keys(program, shader, *rec, materials_->transparent(b.material), materials_->depth_normals(b.material),
                                                     materials_->stencil_state(b.material), settings, lit_frame, low_profile, scene, !frame_scene_hdr_, false, expected_samples, layouts, allow_flipped_in_census_check(b.material));
    if (std::find(keys.occlusion.begin(), keys.occlusion.end(), key) != keys.occlusion.end()) return;
    if (!occlusion_key_warned_.insert(key).second) return;
    core::emit(core::Severity::Error, "renderer",
               "occlusion pass key not in material_pass_keys: program=" + std::to_string(key.program) +
               " variant=" + std::to_string(key.variant) + " cull=" + std::to_string(key.cull) +
               " layout=" + std::to_string(key.layout) + " samples=" + std::to_string(key.samples) +
               " flipped=" + std::to_string(key.flipped ? 1 : 0));
}

// A material no census frame drew has its pipelines in the list too, so a player's loader makes them before play (manual 28, "Pipelines of every material").
std::size_t Renderer::make_material_pipelines(const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile, const FeatureCensus& scene, bool motion, bool one_sample) {
    if (settings.occlusion != Occlusion::Off) occlusion_ensure_built();
    const CensusPass pass = census_pass(settings, lit_frame, low_profile, scene, motion, one_sample);
    const std::size_t before = pipelines_.size() + depth_normals_pipelines_.size() + stage_shadow_pipelines_.size() + shadow_pipelines_.size();
    const bool warming = warming_;
    warming_ = true;
    each_census_material([&](std::uint32_t m, const std::string& shader) {
        const auto file = census_material_files_.find(m);
        if (file != census_material_files_.end()) census_material_file_ = file->second;
        const CensusKeys keys = census_keys(m, shader, pass);
        for (const PipelineKey& k : keys.passes.forward) (void)pipeline(k);
        for (const DepthNormalsKey& k : keys.passes.depth_normals) (void)depth_normals_pipeline(k.program, k.variant, k.cull, k.layers, k.layout, k.flipped, k.plane);
        for (const OcclusionKey& k : keys.passes.occlusion) (void)occlusion_pipeline(k);
        for (const StageShadowKey& k : keys.stage_shadows) (void)stage_shadow_pipeline(k.program, k.variant, k.cull, k.layout, k.flipped);
        for (const ShadowCasterKey& k : keys.shadows) (void)shadow_pipeline(k);
        census_material_file_ = {};
    });
    warming_ = warming;
    return pipelines_.size() + depth_normals_pipelines_.size() + stage_shadow_pipelines_.size() + shadow_pipelines_.size() - before;
}

Renderer::CensusPass Renderer::census_pass(const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile, const FeatureCensus& scene, bool motion, bool one_sample) const {
    CensusPass pass{.settings = settings, .scene = scene, .lit_frame = lit_frame, .low_profile = low_profile, .motion = motion, .one_sample = one_sample};
    std::set<std::uint8_t> samples{one_sample ? std::uint8_t{1} : static_cast<std::uint8_t>(r::supported_samples(device_.capabilities(), settings.msaa))};
    if (!one_sample) for (const auto& [key, handle] : pipelines_) if (handle.valid() && !key.outline) samples.insert(key.samples);
    pass.samples.assign(samples.begin(), samples.end());
    pass.caster_culls.insert(0u);
    for (const auto& [key, handle] : stage_shadow_pipelines_) if (handle.valid()) pass.caster_culls.insert(std::get<2>(key));
    for (const auto& [key, handle] : shadow_pipelines_) if (handle.valid()) pass.caster_culls.insert(key.cull);
    return pass;
}

void Renderer::each_census_material(const std::function<void(std::uint32_t material, const std::string& shader)>& each) const {
    const auto visit = [&](std::uint32_t m, const std::string& shader) { if (materials_->record(m) != nullptr && !shader.empty()) each(m, shader); };
    for (std::uint32_t slot = 0; slot < materials_->count(); ++slot)
        if (const std::uint32_t m = materials_->handle_at(slot); materials_->live(m)) visit(m, std::string(materials_->shader_of(m)));
    for (const auto& [m, variant_shader] : materials_->graph_variant_material_shaders())
        if (variant_shader != materials_->shader_of(m)) visit(m, variant_shader);
}

Renderer::CensusKeys Renderer::census_keys(std::uint32_t m, const std::string& shader, const CensusPass& pass) {
    CensusKeys out;
    const GpuMaterial& rec = *materials_->record(m);
    const RenderSettings& settings = pass.settings;
    const bool ldr = !scene_hdr_active(settings);
    const std::uint32_t program = material_program(shader);
    // Graph selections and world proxies need no asset binding of their own.
    if (is_graph_shader(shader) || program == kHlodProgram || program == kTerrainProgram || program == kTerrainHolesProgram)
        census_content_programs_.insert(program);
    const bool transparent = materials_->transparent(m), dn_flag = materials_->depth_normals(m), flipped_mat = material_is_flipped_in_census(m);
    const std::vector<std::uint32_t> layouts = material_census_layouts(m);
    out.passes = material_pass_keys(program, shader, rec, transparent, dn_flag, materials_->stencil_state(m), settings, pass.lit_frame, pass.low_profile, pass.scene, ldr, pass.motion, pass.samples, layouts, flipped_mat);
    if (pass.one_sample) std::erase_if(out.passes.forward, [](const PipelineKey& k) { return k.aux != kFormMotion; });  // a temporal frame draws the motion form alone
    if (ldr && env_half_format_ == r::Format::RGBA16Float) {
        constexpr std::array<std::uint8_t, 1> capture_samples{1};
        auto capture = material_pass_keys(program, shader, rec, transparent, dn_flag, materials_->stencil_state(m), settings, pass.lit_frame, pass.low_profile,
                                          pass.scene, false, settings.forward_targets == ForwardTargets::Motion, capture_samples, layouts, flipped_mat);
        for (PipelineKey& k : capture.forward) if (k.depth_equal == kEqualNone && !has_sun_read(k.variant)) out.passes.forward.push_back(std::move(k));  // a capture shades in draw order
    }
    if (!settings.shadows || !material_casts_shadows(program, rec)) return out;
    // A script can switch alpha clip. Indirect draws still need the graph vertex without a mask.
    GpuMaterial caster = rec;
    const bool mesh = program >= kMaterialPrograms && (program_requirements(program) & shadergraph::kSharedShadowDepth) != 0;
    if (mesh) caster.flags &= ~static_cast<std::uint32_t>(kAlphaClip);
    out.shadows = shadow_caster_keys(program, caster, layouts, true, flipped_mat);
    if (!program_has_shadow_stages(program)) return out;
    const bool fades = mesh || (settings.lod_cross_fade && (program == kHlodProgram || program == kImpostorProgram));
    const std::uint32_t scull = shadow_caster_cull(program, rec);
    const bool cells = pass.scene.terrain_cells && samples_terrain(shader);
    for (const bool fading : {false, true}) {
        if (fading && !fades) continue;
        for (const auto ground : {0u, static_cast<std::uint32_t>(kLitGraphCells)}) {
            if (ground != 0u && !cells) continue;
            const std::uint32_t sv = shadow_program_variant(program, caster, settings, fading, pass.low_profile) | ground;
            for (const std::uint32_t layout : layouts) {
                for (const bool flipped : {false, true}) {
                    if (flipped && !flipped_mat) continue;
                    out.stage_shadows.push_back({program, sv, scull, layout, flipped});
                    for (const std::uint32_t cull : pass.caster_culls) if (cull != scull) out.stage_shadows.push_back({program, sv, cull, layout, flipped});
                }
            }
        }
    }
    return out;
}

// The programs the game's own materials draw with; one only a census set's materials take is listed with that set.
void Renderer::note_census_programs() {
    for (const auto& [id, index] : material_binding_) {
        const std::string_view shader = materials_->shader_of(index);
        if (shader.empty()) continue;
        const std::uint32_t program = material_program(shader);
        if (const auto only = census_only_materials_.find(id); only != census_only_materials_.end()) census_feature_programs_.try_emplace(program, only->second);
        else census_content_programs_.insert(program);
    }
}

void Renderer::census_material(const RuntimeMaterial& material) { census_only_materials_.emplace(create_material("census", material), census_feature_); }
void Renderer::census_material(std::uint32_t material) {
    const std::uint64_t id = runtime_id("material", "census");
    bind_material(id, material);
    census_only_materials_.emplace(id, census_feature_);
}

// A velocity reader of any frame: motion blur in any bound profile (the census binds the project's), a feature that reads it, the temporal method or the switch.
bool Renderer::census_reads_velocity(const RenderSettings& settings) const {
    if (settings.forward_targets == ForwardTargets::Motion) return true;
    if ((settings.aa_method == AaMethod::Temporal || settings.upscaler != UpscalerBackend::None) && temporal_capable(device_.capabilities()) && scene_hdr_active(settings)) return true;
    for (const std::unique_ptr<RendererFeature>& f : features_) if (f->requires_velocity()) return true;
    if (settings.post && settings.post_effects) for (const auto& [id, profile] : volumes_.profiles()) if (profile.settings.motion_blur_active()) return true;
    return false;
}

bool Renderer::ask_shader(std::string_view file, std::string_view entry, rhi::ShaderStage stage, const std::vector<std::string>& defines, const std::vector<std::string>& disabled_warnings) {
    ++census_stages_;
    shaders::CompileRequest req = shader_request(device_, file, entry, stage, defines, disabled_warnings, std::source_location::current());
    if (census_batching_) {
        census_queue_.push_back(std::move(req));
        return true;
    }
    return shaders::compile(req).ok;
}

bool Renderer::ask_fullscreen(std::string_view file, std::string_view fragment_entry, const std::vector<std::string>& defines) {
    const bool vs = ask_shader(fullscreen_vertex_file(file), "vsMain", rhi::ShaderStage::Vertex, defines);
    return ask_shader(file, fragment_entry, rhi::ShaderStage::Fragment, defines) && vs;
}

void Renderer::queue_census_shader(shaders::CompileRequest req, bool count_stage) {
    if (count_stage) ++census_stages_;
    if (census_batching_) {
        census_queue_.push_back(std::move(req));
        return;
    }
    (void)shaders::compile(req);
}

bool Renderer::census_goes_on(std::size_t ended) {
    if (!census_stopped_ && census_report_ != nullptr && census_report_->next && !census_report_->next(ended)) census_stopped_ = true;
    return !census_stopped_;
}

void Renderer::flush_census_shaders() {
    if (census_queue_.empty() || census_collecting_) return;
    std::vector<shaders::CompileRequest> batch;
    batch.swap(census_queue_);
    if (census_report_ == nullptr) { (void)census_asked_.ask(batch); return; }
    if (!census_stopped_) census_stopped_ = !census_asked_.ask(batch, census_report_->next, census_report_->stage);
}

// Selects each bucket's bindless window on change; the pass end returns to window 0.
BindlessWindowTracker::BindlessWindowTracker(rhi::CommandList& list, std::atomic<std::uint32_t>* switches) : list_(list), switches_(switches) {}
BindlessWindowTracker::~BindlessWindowTracker() { if (current_ != 0 && current_ != rhi::kInvalidBindless) list_.set_bindless_window(0, 0); }
void BindlessWindowTracker::use(std::uint32_t window) {
    if (window == current_) return;
    if (current_ != rhi::kInvalidBindless || window != 0) {
        list_.set_bindless_window(window, 0);
        if (switches_ != nullptr) switches_->fetch_add(1, std::memory_order_relaxed);
    }
    current_ = window;
}

std::string renderer_shader_path(std::string_view file) {
    const std::string library_file = platform::join(platform::join(shaders::engine_library_path(), "renderer"), std::string(file));
    if (shaders::has_request_index()) return platform::is_absolute(file) ? std::string(file) : library_file;  // its table answers by the path, no file is there
    // a graph's generated shader lies in the engine's own cache, also for a confined session; any other name of that folder stays shut
    std::optional<platform::EngineRootAccess> generated;
    if (const std::string folder = platform::join(shaders::cache_directory(), "shadergraph"); platform::parent_path(file) == folder) generated.emplace(platform::EngineRoot::ShaderCache, folder, platform::EngineFolderOnly{});
    return platform::exists(library_file) || !platform::exists(file) ? library_file : std::string(file);  // project shaders (renderer features) by path
}

bool build_shader(r::Device& dev, std::string_view file, std::string_view entry, r::ShaderStage stage, Renderer::Shader& out, std::string& error, std::source_location where) {
    return build_shader(dev, file, entry, stage, std::vector<std::string>{}, std::vector<std::string>{}, out, error, where);
}

bool build_shader(r::Device& dev, std::string_view file, std::string_view entry, r::ShaderStage stage, const std::vector<std::string>& defines, Renderer::Shader& out, std::string& error, std::source_location where) {
    return build_shader(dev, file, entry, stage, defines, std::vector<std::string>{}, out, error, where);
}

bool build_shader(r::Device& dev, std::string_view file, std::string_view entry, r::ShaderStage stage, Renderer::Shader& out, std::string& error, const std::vector<std::string>& disabled_warnings, std::source_location where) {
    return build_shader(dev, file, entry, stage, std::vector<std::string>{}, disabled_warnings, out, error, where);
}

shaders::CompileRequest shader_request(r::Device& dev, std::string_view file, std::string_view entry, r::ShaderStage stage, const std::vector<std::string>& defines, const std::vector<std::string>& disabled_warnings, std::source_location where, shaders::MetalQuadGuard quad_guard) {
    shaders::CompileRequest req;
    req.defines = defines;
    req.site = shaders::site_of(where);
    req.disabled_warnings = disabled_warnings;
    req.source_path = renderer_shader_path(file);
    if (req.source_path != platform::join(platform::join(shaders::engine_library_path(), "renderer"), file) &&
        shaders::inside_shader_roots(req.source_path, {shaders::project_root(), shaders::editor_shader_directory()}))
        req.search_paths.emplace_back(platform::parent_path(req.source_path));
    for (std::string& p : shaders::library_search_paths(req.source_path)) req.search_paths.push_back(std::move(p));
    req.entry = std::string(entry);
    req.stage = stage == r::ShaderStage::Vertex ? shaders::Stage::Vertex : stage == r::ShaderStage::Fragment ? shaders::Stage::Fragment : shaders::Stage::Compute;
    req.target = r::shader_target(dev);
    req.metal_quad_guard = quad_guard;
    return req;
}

bool build_shader(r::Device& dev, std::string_view file, std::string_view entry, r::ShaderStage stage, const std::vector<std::string>& defines, const std::vector<std::string>& disabled_warnings, Renderer::Shader& out, std::string& error, std::source_location where, shaders::MetalQuadGuard quad_guard) {
    const shaders::UncheckedAnswers for_a_frame;
    out.result = shaders::compile(shader_request(dev, file, entry, stage, defines, disabled_warnings, where, quad_guard));
    return create_shader_object(dev, file, entry, stage, out, error);
}

namespace {
// what the device makes of a compiled stage; it views `out`, whose bindings it fills
r::ShaderDesc shader_object_desc(std::string_view file, std::string_view entry, r::ShaderStage stage, Renderer::Shader& out) {
    out.bindings.clear();
    for (const shaders::Binding& b : out.result.bindings) out.bindings.push_back(r::ShaderBinding{b.name, kind_of(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    r::ShaderDesc sd;
    sd.stage = stage;
    sd.code = out.result.code;
    sd.entry = shaders::entry_function_name(entry);
    sd.bindings = out.bindings;
    if (out.result.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) sd.threadgroup[i] = out.result.threadgroup[static_cast<std::size_t>(i)];
    sd.code_hash = out.result.key;
    sd.name = file;
    return sd;
}
}  // namespace

bool create_shader_object(r::Device& dev, std::string_view file, std::string_view entry, r::ShaderStage stage, Renderer::Shader& out, std::string& error, bool on_first_use) {
    if (!out.result.ok) { error = "shader " + std::string(file) + ": " + out.result.diagnostics; return false; }
    r::ShaderDesc desc = shader_object_desc(file, entry, stage, out);
    desc.on_first_use = on_first_use;
    out.object = dev.create_shader(desc);
    if (out.object == nullptr) { error = "create_shader failed for " + std::string(file); return false; }
    return true;
}

std::string extract_spans_mismatch(std::span<const Extractor::Span> spans, std::size_t instances) {
    std::size_t next = 0;
    for (const Extractor::Span& s : spans) {
        const std::size_t end = static_cast<std::size_t>(s.first) + s.count;
        if (s.first < next || end > instances)
            return "renderer: the extract's chunk " + std::to_string(s.serial) + " spans instances " + std::to_string(s.first) + " to " + std::to_string(end) + " of " + std::to_string(instances) +
                   ": a pass erased, added or moved instances between the extract and the instance store";
        next = end;
    }
    return {};
}

void world_bounds(const Mat4& world, const GpuMesh& mesh, float lo[4], float hi[4]) noexcept {
    lo[0] = lo[1] = lo[2] = 1e30f; hi[0] = hi[1] = hi[2] = -1e30f;
    const auto& low = mesh.cull_min();
    const auto& high = mesh.cull_max();
    for (int c = 0; c < 8; ++c) {
        const schema::Vec3 w = world.transform_point({(c & 1) ? high.x : low.x, (c & 2) ? high.y : low.y, (c & 4) ? high.z : low.z});
        lo[0] = std::min(lo[0], w.x); lo[1] = std::min(lo[1], w.y); lo[2] = std::min(lo[2], w.z);
        hi[0] = std::max(hi[0], w.x); hi[1] = std::max(hi[1], w.y); hi[2] = std::max(hi[2], w.z);
    }
    lo[3] = hi[3] = 0;
}

std::atomic<std::size_t> Renderer::global_held_entities_{0};

namespace {
std::mutex& active_renderers_mutex() { static auto* m = new std::mutex(); return *m; }
std::vector<Renderer*>& active_renderers() { static auto* v = new std::vector<Renderer*>(); return *v; }
void ecs_instantiate_bridge(ecs::World& w, ecs::Entity source, ecs::Entity copy) {
    if (Renderer::global_held_entities() == 0) return;
    const std::lock_guard lock(active_renderers_mutex());
    for (Renderer* r : active_renderers()) r->on_entity_instantiated(w.id(), source.id(), copy.id());
}
}  // namespace

void Renderer::ecs_destroy_bridge(ecs::World& world, ecs::Entity entity) {
    const bool whole = !entity.valid();
    const bool pending = pending_probe_requests_.load(std::memory_order_acquire) != 0;
    if (!whole && !pending && global_held_entities() == 0) return;
    std::vector<std::uint64_t> refused;
    {
        const std::lock_guard lock(active_renderers_mutex());
        for (Renderer* r : active_renderers()) {
            if (whole) r->clear_held_world(world.id());
            else r->on_entity_destroyed(world.id(), entity.id());
            if (whole || pending) r->cancel_probe_requests(world.id(), whole ? 0 : entity.id(), refused);
        }
    }
    for (auto id : refused)
        core::emit(core::Severity::Warning, "renderer", "reflection probe " + std::to_string(id) + (whole ? " lost its world" : " was destroyed"));
}

void Renderer::ensure_renderer_ecs_hooks() {
    static std::atomic<bool> done{false};
    if (done.exchange(true, std::memory_order_acq_rel)) return;
    ecs::on_entity_instantiate(&ecs_instantiate_bridge);
    ecs::on_entity_destroy(&ecs_destroy_bridge);
    ecs::on_world_destroy([](ecs::World& w) { ecs_destroy_bridge(w, ecs::kNullEntity); });
}

Renderer::Renderer(r::Device& device) : device_(device), meshes_(std::make_unique<MeshStore>(device)), textures_(std::make_unique<TextureStore>(device)), materials_(std::make_unique<MaterialStore>(device)) {
    const auto& caps = device_.capabilities();
    if (caps.device_memory == 0 || (caps.backend == r::Backend::D3D12 && caps.unified_memory))
        store_host_memory_ = platform::physical_memory_bytes();
    decal_materials_ = std::make_unique<DecalMaterialStore>(device);
    decal_materials_->set_window_registry(materials_->window_registry());
    textures_->renderer_ = this;
    textures_->set_window_registry(materials_->window_registry());
    materials_->set_sampler_source(textures_.get());
    // the profile the device's shaders compile in: the GL device's two GLSL ES forms and WGSL compile in the slots profile only
    const shaders::Target target = r::shader_target(device);
    const shaders::ProfileRules rules = shaders::profile_rules(shaders::slots_only(target) ? std::string(shaders::kSlotsProfile) : shaders::default_profile());
    low_profile_ = rules.low_variant;
    // WGSL reads buffers in every stage: its records stay buffers, the lights the low profile's constant table
    slot_records_ = rules.bindless_table == shaders::BindlessTable::Slots && target != shaders::Target::Wgsl;
    penumbra_compiled_ = rules.shadow_penumbra;
    ensure_renderer_ecs_hooks();
    const std::lock_guard lock(active_renderers_mutex());
    active_renderers().push_back(this);
}

std::vector<MeshPrimitiveSink>& mesh_primitive_sinks() {
    static std::vector<MeshPrimitiveSink> list;
    return list;
}
void register_mesh_primitive_sink(MeshPrimitiveSink sink) {
    auto& list = mesh_primitive_sinks();
    if (std::find(list.begin(), list.end(), sink) == list.end()) list.push_back(sink);
}

std::vector<RendererExtension>& renderer_extensions() {
    static std::vector<RendererExtension> list;
    return list;
}
void register_renderer_extension(RendererExtension ext) {
    auto& list = renderer_extensions();
    if (std::find(list.begin(), list.end(), ext) == list.end()) list.push_back(ext);
}

std::vector<RendererStartWork>& renderer_start_work() {
    static std::vector<RendererStartWork> list;
    return list;
}
void register_renderer_start(RendererStartWork work) {
    auto& list = renderer_start_work();
    if (std::find(list.begin(), list.end(), work) == list.end()) list.push_back(work);
}
static std::string_view shadow_define_of(r::Format atlas) noexcept {
    return atlas == r::Format::RGBA8Unorm ? "JAGE_SHADOW_PACKED=1" : atlas == r::Format::R16Float ? "JAGE_SHADOW_HALF=1" : "";
}
// The pack of a game without water holds none of these stages.
static bool holds_plain_water(r::Device& device, r::Format shadows) {
    return std::ranges::all_of(plain_water_requests(r::shader_target(device), shadow_define_of(shadows)), shaders::answers);
}
// The water's first surface: it needs only the colour target, even in a frame with motion.
static Bucket plain_water(bool low_profile) {
    MaterialAsset water;
    water.shader = kJageWater;
    water.water.surface_detail = 1;
    const GpuMaterial rec = water.record();
    Bucket plain;
    plain.program = Renderer::kWaterProgram;
    plain.shader = kJageWater;
    plain.transparent = plain.double_sided = true;
    plain.render_state = make_render_state(material_render_state(rec));
    plain.variant = rec.variant;
    plain.debug_group = low_profile ? StageGroup{0} : kBlendedStages;
    return plain;
}
void Renderer::start_is_over() noexcept {
    if (std::exchange(start_over_, true)) return;
    plain_water_comes_ = asks_plain_water_ && plain_water_ahead_;
    world_looked_ = true;  // the first frame of play asks for what is left
    world_unfinished_.store(world_left_.size(), std::memory_order_relaxed);
}
void Renderer::set_plain_water_ahead(bool on) noexcept {
    plain_water_ahead_ = on;
    plain_water_comes_ = on && start_over_ && asks_plain_water_;
}
void Renderer::ask_plain_water(std::uint32_t samples, bool ldr) {
    if (!asks_plain_water_ || !plain_water_ahead_ || !start_over_ || pipeline_maker_ == nullptr || capturing_ || secondary_ || census_running_) return;
    const std::uint64_t asked = threaded_jobs_asked();
    const bool rests = std::exchange(asked_before_, asked) == asked && threaded_jobs_unfinished() == 0;
    if (!plain_water_) plain_water_ = plain_water(low_profile_);
    const PipelineKey surface = pipeline_key(*plain_water_, samples, kFormColor, ldr);
    const auto comes = [&] { return !pipelines_.contains(surface) || pending_pipelines_.contains(surface); };
    if ((rests || (world_ahead_ && world_water_)) && comes()) {
        asks_stand_in_ = asks_ahead_ = true;
        (void)pipeline(surface);
        asks_stand_in_ = asks_ahead_ = false;
    }
    plain_water_comes_ = comes();
}
bool Renderer::ask_drawn_water(const PipelineKey& key) {
    asks_stand_in_ = true;
    const bool made = pipeline(key).valid();
    asks_stand_in_ = false;
    return made;
}
void Renderer::run_start_work() {
    asks_plain_water_ = holds_plain_water(device_, shadow_atlas_format());
    for (const RendererStartWork work : renderer_start_work()) started_.emplace_back(work, work(*this));
}
std::shared_ptr<void> Renderer::take_started(RendererStartWork work) {
    const auto it = std::find_if(started_.begin(), started_.end(), [&](const auto& s) { return s.first == work; });
    return it != started_.end() ? std::exchange(it->second, nullptr) : nullptr;
}

Renderer::~Renderer() {
    impostors_beside_.reset();  // its threads ask this renderer what is bound
    if (textures_) textures_->cancel_loads();
    loader_threads_.reset();    // the stores free what it made once its copies ended
    end_picture_reads(true);
    {
        const std::lock_guard lock(active_renderers_mutex());
        std::erase(active_renderers(), this);
    }
    std::vector<std::uint64_t> refused;
    cancel_probe_requests(0, 0, refused);
    for (auto id : refused)
        core::emit(core::Severity::Warning, "renderer", "reflection probe " + std::to_string(id) + " lost its renderer");
    {
        const std::lock_guard lock(held_mutex_);
        if (!entity_to_group_.empty()) {
            global_held_entities_.fetch_sub(entity_to_group_.size(), std::memory_order_release);
            entity_to_group_.clear();
            held_by_world_.clear();
            held_by_group_.clear();
            bound_groups_.clear();
            held_count_.store(0, std::memory_order_release);
        }
    }
    set_threaded_pipelines(false);
    settle_retired_programs();
    if (ready_) for (const RendererExtension ext : renderer_extensions()) ext(*this, false);
    started_.clear();
    scene_clipmap_.reset();
    retired_clipmaps_.clear();
    contact_shadows_.reset();
    reflections_.reset();
    sun_visibility_release();
    light_shafts_release();
    fog_lights_release();
    release_light_layers();
    physical_gpu_.reset();
    end_physical_view();
    camera_graphs_.clear();
    release_skin_scatter();
    release_skinning();
    for (const auto& [l, v] : upload_lists_) device_.destroy_command_list(l);
    for (const TerrainSampleCopy& c : terrain_sample_copies_) device_.destroy_command_list(c.list);
    if (store_buffer_.valid()) device_.destroy(store_buffer_);
    if (store_retired_.valid()) device_.destroy(store_retired_);
    occlusion_release();
    cull_release();
    for (auto& [k, st] : screen_targets_) if (st.texture.valid()) device_.destroy(st.texture);
    if (background_.texture.valid()) device_.destroy(background_.texture);
    for (auto& [k, p] : background_pipelines_) if (p.valid()) device_.destroy(p);
    release_camera_background();
    for (auto& [k, m] : runtime_meshes_) { if (m.vertices.valid()) device_.destroy(m.vertices); if (m.splat.valid()) device_.destroy(m.splat); if (m.shadow.valid()) device_.destroy(m.shadow); }
    for (auto& [k, p] : pipelines_) if (p.valid()) device_.destroy(p);  // a variant without stages keeps an empty handle
    for (auto& [k, p] : depth_normals_pipelines_) if (p.valid()) device_.destroy(p);
    for (r::LazyPipeline& p : basemap_pipelines_) p.release();
    for (auto& [k, smp] : samplers_) device_.destroy(smp);
    for (auto& [k, p] : shadow_pipelines_) if (p.valid()) device_.destroy(p);
    for (auto& [k, p] : stage_shadow_pipelines_) if (p.valid()) device_.destroy(p);
    for (const r::BufferHandle b : {zero_stream_, default_vertex_, default_draw_buffer_, terrain_sample_records_}) if (b.valid()) device_.destroy(b);  // the globals buffer is a frame buffer
    for (const GraphPropertySlot& slot : graph_combined_ring_) if (slot.buffer.valid()) device_.destroy(slot.buffer);
    for (auto& [k, s] : draw_buffers_) if (s.buffer.valid()) device_.destroy(s.buffer);
    for (const DrawUpload& upload : draw_uploads_) {
        if (upload.list != nullptr) device_.destroy_command_list(upload.list);
        if (upload.source.valid()) device_.destroy(upload.source);
    }
    cluster_pipeline_.release();
    cluster_fold_pipeline_.release();
    if (shadow_atlas_.valid()) device_.destroy(shadow_atlas_);
    if (shadow_near_.valid()) device_.destroy(shadow_near_);
    if (local_shadow_atlas_.valid()) device_.destroy(local_shadow_atlas_);
    shadow_reset_.release();
    if (overhead_.texture.valid()) device_.destroy(overhead_.texture);
    if (overhead_readback_.valid()) device_.destroy(overhead_readback_);
    if (shadow_sampler_.valid()) device_.destroy(shadow_sampler_);
    for (auto& list : frame_buffers_) for (const r::BufferHandle& b : list) device_.destroy(b);
    if (kept_cluster_probes_.valid()) device_.destroy(kept_cluster_probes_);
    if (kept_clusters_.valid()) device_.destroy(kept_clusters_);
    destroy_cluster_rings();
    destroy_reflection_probes();
    destroy_decals();
    release_upscaler();
    release_temporal();
    for (auto& [entity, lower] : lower_temporal_) if (lower.state) release_temporal(*lower.state);
    destroy_post();
    texture_draw_graph_.reset();
    destroy_texture_draw();
    for (auto& [k, p] : target_pipelines_) if (p.valid()) device_.destroy(p);
    if (material_draw_zero_.valid()) device_.destroy(material_draw_zero_);
    destroy_view_modes();
    destroy_exposure();
    destroy_depth_pyramid();
    destroy_environment();
    decal_materials_.reset();
    materials_.reset();
    textures_.reset();
    meshes_.reset();
}

void Renderer::cut_camera() noexcept {
    camera_cut_ = true;
    for (auto& [entity, lower] : lower_temporal_) lower.cut = true;
}

bool Renderer::scene_hdr_active(const RenderSettings& settings) const noexcept {
    return settings.scene_hdr && device_.capabilities().hdr_targets && device_.supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled);
}

std::vector<shaders::CompileRequest> Renderer::init_requests() const {
    const std::source_location where = std::source_location::current();
    std::vector<shaders::CompileRequest> reqs;
    if (!shaders::compiler_available()) return reqs;
    reqs.reserve(96);
    auto add = [&](std::string_view file, std::string_view entry, r::ShaderStage stage, const std::vector<std::string>& defs = {}) {
        reqs.push_back(shader_request(device_, file, entry, stage, defs, {}, where));
    };
    auto add_fs = [&](std::string_view file, std::string_view entry) {
        add(fullscreen_vertex_file(file), "vsMain", r::ShaderStage::Vertex);
        add(file, entry, r::ShaderStage::Fragment);
    };
    const r::Capabilities& caps = device_.capabilities();
    const std::uint32_t rt_need = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    const r::Format sfmt = shadow_atlas_format();
    const std::vector<std::string> shadow_defs = sfmt == r::Format::RGBA8Unorm ? std::vector<std::string>{"JAGE_SHADOW_PACKED=1"} : sfmt == r::Format::R16Float ? std::vector<std::string>{"JAGE_SHADOW_HALF=1"} : std::vector<std::string>{};
    if (caps.compute && caps.compute_buffers) {
        add("cluster_cull.slang", "csMain", r::ShaderStage::Compute);
        add("cluster_cull.slang", "csFold", r::ShaderStage::Compute);
    }
    add_fs("shadow_far.slang", "fsShadowFar");
    add("shadow.slang", "vsMain", r::ShaderStage::Vertex);
    add("shadow.slang", "fsMain", r::ShaderStage::Fragment, shadow_defs);
    add("shadow.slang", "vsPacked", r::ShaderStage::Vertex);
    add("shadow.slang", "fsDepth", r::ShaderStage::Fragment, shadow_defs);
    collect_post_init_shaders(reqs);
    collect_temporal_shaders(reqs);
    if (caps.compute && caps.compute_buffers) {
        add("exposure.slang", "csHistogram", r::ShaderStage::Compute);
        add("exposure.slang", "csReduce", r::ShaderStage::Compute);
    }
    if (caps.hdr_targets && device_.supports_format(r::Format::RGBA16Float, rt_need)) {
        add_fs("exposure_mean.slang", "fsLogLuminance");
        add_fs("exposure_mean.slang", "fsDownsampleMean");
    }
    collect_material_init_shaders(reqs);
    add("skybox.slang", "vsSky", r::ShaderStage::Vertex);
    add("skybox.slang", "fsSky", r::ShaderStage::Fragment);
    for (const char* entry : {"fsSkyRaster", "fsSky", "fsConvolve", "fsFade"}) add_fs("environment_bake.slang", entry);
    if (device_.supports_format(r::Format::RGBA32Float, rt_need)) {
        for (const char* entry : {"fsProjectSH", "fsScaleBlocks", "fsScale"}) add_fs("environment_bake.slang", entry);
    }
    add_fs("skybox.slang", "fsSkyMap");
    collect_decal_init_shaders(reqs);
    add_fs("probe_bake.slang", "fsProbeFaces");
    add_fs("probe_bake.slang", "fsProbeBlit");
    add_fs("planar_probe.slang", "fsPlanarCopy");
    add_fs("planar_probe.slang", "fsPlanarBlur");
    if (penumbra_compiled_ && device_.supports_format(r::Format::RG32Float, rt_need)) add_fs("shadow_near.slang", "fsNear");
    return reqs;
}

std::vector<shaders::CompileRequest> Renderer::stand_in_requests() const {
    return renderer::stand_in_requests(r::shader_target(device_), shadow_define_of(shadow_atlas_format()));
}

std::vector<shaders::CompileRequest> Renderer::view_requests(std::span<const std::pair<std::string, std::string>> fullscreen) {
    std::vector<shaders::CompileRequest> reqs = init_requests();
    if (!shaders::compiler_available()) return reqs;
    // the census's asks, queued and taken instead of compiled
    const bool batching = std::exchange(census_batching_, true);
    census_collecting_ = true;
    const std::size_t stages = census_stages_;
    std::vector<shaders::CompileRequest> queued;
    queued.swap(census_queue_);
    const r::Capabilities& caps = device_.capabilities();
    ask_skinning();
    if (occlusion_capable(caps)) ask_occlusion();
    if (gpu_cull_capable(caps)) ask_cull();
    ContactShadows(device_).ask_shaders(*this);
    if (light_shafts_capable(device_)) (void)ask_shader("light_shafts.slang", "csShafts", r::ShaderStage::Compute, light_shafts_defines());
    if (caps.compute && caps.storage_textures) queue_census_shader(sky_table_request(device_));
    (void)ask_shader("skybox.slang", "fsSky", r::ShaderStage::Fragment, {"JAGE_FORWARD_MOTION=1"});
    (void)ask_shader("skybox.slang", "fsSky", r::ShaderStage::Fragment, {"JAGE_SCENE_LDR=1"});
    for (const std::string_view entry : {"fsBackground", "fsBackgroundEncoded"}) (void)ask_fullscreen("camera_background.slang", entry);
    for (const std::string_view entry : {"fsPresent", "fsPresentBicubic", "fsPresentOver", "fsPresentBicubicOver", "fsUpscale", "fsUpscaleBicubic", "fsFit", "fsTurn", "fsDisplay"})
        (void)ask_fullscreen("present.slang", entry);
    (void)ask_fullscreen("texture_draw.slang", "fsTextureDraw");
    ask_light_layers();
    for (const auto& [file, entry] : fullscreen) (void)ask_fullscreen(file, entry);
    for (const ViewShadersFn fn : view_shaders_list()) fn(*this);
    for (shaders::CompileRequest& req : r::external_image_requests(caps.shader_code)) queue_census_shader(std::move(req));
    census_queue_.swap(queued);
    census_collecting_ = false;
    census_batching_ = batching;
    census_stages_ = stages;
    reqs.insert(reqs.end(), std::make_move_iterator(queued.begin()), std::make_move_iterator(queued.end()));
    return reqs;
}

namespace {
// a null device draws nothing by contract: a renderer on one was not refused
void note_refused_start(const r::Device& device, std::string_view why) {
    if (device.capabilities().backend != r::Backend::Null) core::report_start_refusal(core::StartKind::Renderer, why);
}
}  // namespace

bool Renderer::init(std::string& error) {
    const bool live_start = shaders_ahead_;  // the player supplied its program batch before init
    if (!make_device_objects(error)) { note_refused_start(device_, error); return false; }
    if (live_start) asks_plain_water_ = holds_plain_water(device_, shadow_atlas_format());
    attach_extensions();
    return true;
}

void Renderer::attach_extensions() {
    JAGE_PROFILE_ZONE("renderer.attach-extensions", "renderer");
    ready_ = true;
    for (const RendererExtension ext : renderer_extensions()) ext(*this, true);
}

std::function<void(const shaders::CompileRequest&)> Renderer::shader_maker() {
    shaders_ahead_ = true;
    // Metal compiles its text when the object is made, tens of milliseconds each on a machine that never made it; the others take compiled code
    if (device_.capabilities().backend != r::Backend::Metal || !shaders::compiler_available()) return {};
    return [this](const shaders::CompileRequest& q) {
        Shader s;
        const shaders::UncheckedAnswers for_a_frame;
        s.result = shaders::compile(q);
        if (!s.result.ok) return;  // the create that needs it says so
        {
            const std::lock_guard lock(ahead_mutex_);
            if (!ahead_taken_.insert(s.result.key).second) return;
        }
        const r::ShaderStage stage = q.stage == shaders::Stage::Vertex ? r::ShaderStage::Vertex : q.stage == shaders::Stage::Fragment ? r::ShaderStage::Fragment : r::ShaderStage::Compute;
        const r::ShaderDesc desc = shader_object_desc(platform::file_name(q.source_path), q.entry, stage, s);
        device_.keep_ahead(desc, device_.create_shader(desc));
    };
}

void on_makers(const char* name, std::size_t count, const std::function<void(std::size_t)>& body) {
    std::atomic<std::size_t> next{0};
    const auto make = [&] { for (std::size_t i = next.fetch_add(1, std::memory_order_relaxed); i < count; i = next.fetch_add(1, std::memory_order_relaxed)) body(i); };
    if (!jobs::started()) return make();
    constexpr std::size_t kMakers = 8;  // more gain nothing: Apple's compiler serves so many at once
    jobs::Counter done;
    const std::size_t makers = std::min({kMakers, count, static_cast<std::size_t>(std::max(1u, jobs::worker_count()))});
    for (std::size_t i = 0; i < makers; ++i) jobs::run(jobs::JobDesc{.name = name, .subsystem = "renderer", .fn = make, .signal = &done, .background = true, .ahead = true});
    jobs::wait(done);
}

void Renderer::make_shaders_ahead(std::span<const shaders::CompileRequest> requests) {
    const std::function<void(const shaders::CompileRequest&)> maker = shader_maker();
    if (!maker || requests.empty() || !jobs::started()) return;
    JAGE_PROFILE_ZONE("renderer.shaders-ahead", "renderer");
    on_makers("shaders-ahead", requests.size(), [&](std::size_t i) { maker(requests[i]); });
}

bool Renderer::make_device_objects(std::string& error) {
    JAGE_PROFILE_ZONE("renderer.init", "renderer");
    if (device_.capabilities().backend == r::Backend::Null) { error = "renderer needs a native backend"; return false; }
    const shaders::BatchScope batch_scope;
    const std::vector<shaders::CompileRequest> own = init_requests();
    shaders::precompile_batch(own);
    if (!shaders_ahead_) make_shaders_ahead(own);
    const std::uint32_t rt_need = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    const r::Format sfmt = shadow_atlas_format();
    const std::vector<std::string> shadow_defs = sfmt == r::Format::RGBA8Unorm ? std::vector<std::string>{"JAGE_SHADOW_PACKED=1"} : sfmt == r::Format::R16Float ? std::vector<std::string>{"JAGE_SHADOW_HALF=1"} : std::vector<std::string>{};
    // a device whose draws cannot read what compute writes takes the cluster lists from the job system
    const bool compute_clusters = device_.capabilities().compute && device_.capabilities().compute_buffers;
    if (compute_clusters) {
        cs_ = std::make_unique<Shader>();
        if (!build_shader(device_, "cluster_cull.slang", "csMain", r::ShaderStage::Compute, *cs_, error)) return false;
        cs_fold_ = std::make_unique<Shader>();
        if (!build_shader(device_, "cluster_cull.slang", "csFold", r::ShaderStage::Compute, *cs_fold_, error)) return false;
    }
    shadow_vs_ = std::make_unique<Shader>(); shadow_fs_ = std::make_unique<Shader>();
    if (!build_shader(device_, "shadow.slang", "vsMain", r::ShaderStage::Vertex, *shadow_vs_, error)) return false;
    if (!build_shader(device_, "shadow.slang", "fsMain", r::ShaderStage::Fragment, shadow_defs, *shadow_fs_, error)) return false;
    shadow_fs_depth_ = std::make_shared<Shader>();
    shadow_vs_packed_ = std::make_unique<Shader>();
    if (!build_shader(device_, "shadow.slang", "vsPacked", r::ShaderStage::Vertex, *shadow_vs_packed_, error)) return false;
    if (!build_shader(device_, "shadow.slang", "fsDepth", r::ShaderStage::Fragment, shadow_defs, *shadow_fs_depth_, error)) return false;
    {
        shadow_reset_vs_ = std::make_unique<Shader>();
        shadow_reset_fs_ = std::make_unique<Shader>();
        if (!build_shader(device_, "fullscreen_vs.slang", "vsMain", r::ShaderStage::Vertex, *shadow_reset_vs_, error) ||
            !build_shader(device_, "shadow_far.slang", "fsShadowFar", r::ShaderStage::Fragment, *shadow_reset_fs_, error)) return false;
        r::GraphicsPipelineDesc pd;
        pd.vertex = shadow_reset_vs_->object.get();
        pd.fragment = shadow_reset_fs_->object.get();
        pd.raster.cull = r::CullMode::None;
        pd.color_formats[0] = sfmt;
        pd.depth_format = r::Format::D32Float;
        pd.depth.test = true;
        pd.depth.compare = r::CompareOp::Always;
        pd.depth.write = false;
        pd.name = "renderer-shadow-far";
        shadow_reset_.describe(device_, pd);
    }
    slot_shadow_views_ = shadow_vs_->slot("gShadows"); slot_shadow_instances_ = shadow_vs_->slot("gInstances"); slot_shadow_camera_ = shadow_fs_->slot("gCamera"); slot_shadow_materials_ = shadow_fs_->slot("gMaterials");
    slot_packed_views_ = shadow_vs_packed_->slot("gShadows"); slot_packed_instances_ = shadow_vs_packed_->slot("gInstances"); slot_packed_materials_ = shadow_vs_packed_->slot("gMaterials");
    slot_shadow_vs_camera_ = shadow_vs_->slot("gCamera"); slot_packed_camera_ = shadow_vs_packed_->slot("gCamera");
    {
        r::SamplerDesc sd;
        sd.min = sd.mag = sd.mip = r::Filter::Nearest;
        sd.u = sd.v = sd.w = r::AddressMode::ClampToEdge;
        sd.name = "shadow-atlas";
        shadow_sampler_ = device_.create_sampler(sd);
        shadow_sampler_index_ = device_.bindless_index(shadow_sampler_);
    }
    if (compute_clusters) {
        slot_cluster_out_ = cs_->slot("gClusterLightsOut"); slot_cull_camera_ = cs_->slot("gCamera"); slot_cull_lights_ = cs_->slot("gLights");
        slot_cull_probes_ = cs_->slot("gProbes"); slot_cluster_probes_out_ = cs_->slot("gClusterProbesOut");
        r::ComputePipelineDesc cd;
        cd.compute = cs_->object.get();
        cd.name = "renderer-cluster-cull";
        cluster_pipeline_.describe(device_, cd);
        cd.compute = cs_fold_->object.get();
        cd.name = "renderer-cluster-fold";
        cluster_fold_pipeline_.describe(device_, cd);
    }
    cull_init();  // the cull stage's state; its kernels are built when a frame takes the GPU stage
    occlusion_init();
    if (!init_post(error)) return false;
    if (!init_temporal(error)) return false;
    if (!init_exposure(error)) return false;
    if (!init_material_programs(error)) return false;
    if (!init_environment(error)) return false;
    if (!init_decals(error)) return false;
    contact_shadows_ = std::make_unique<ContactShadows>(device_);
    probe_faces_program_ = fullscreen_program("probe_bake.slang", "fsProbeFaces", env_raster_format_, 1, Blend::None, error);
    if (device_.supports_format(r::Format::RG11B10Float, rt_need)) probe_blit_program_[0] = fullscreen_program("probe_bake.slang", "fsProbeBlit", r::Format::RG11B10Float, 1, Blend::None, error);
    if (device_.supports_format(r::Format::RGBA16Float, rt_need)) probe_blit_program_[1] = fullscreen_program("probe_bake.slang", "fsProbeBlit", r::Format::RGBA16Float, 1, Blend::None, error);
    probe_blit_program_[2] = fullscreen_program("probe_bake.slang", "fsProbeBlit", r::Format::RGBA8Srgb, 1, Blend::None, error);
    if (probe_faces_program_ == nullptr || probe_blit_program_[2] == nullptr) return false;
    {
        // a 1x1 placeholder atlas: the shaders always hold a valid atlas index (the first frame picks URP's format)
        r::TextureDesc d;
        d.format = device_.supports_format(r::Format::RGBA16Float, rt_need) ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
        d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
        d.name = "reflection-probe-atlas";
        probe_atlas_tex_ = device_.create_texture(d);
        if (!probe_atlas_tex_.valid()) { error = "reflection probe atlas failed"; return false; }
    }
    {
        // the cross-fade dither patterns: the 8x8 Bayer matrix and JAGE's 64x64 blue noise
        static const int bayer[64] = {0, 32, 8, 40, 2, 34, 10, 42, 48, 16, 56, 24, 50, 18, 58, 26, 12, 44, 4, 36, 14, 46, 6, 38, 60, 28, 52, 20, 62, 30, 54, 22,
                                      3, 35, 11, 43, 1, 33, 9, 41, 51, 19, 59, 27, 49, 17, 57, 25, 15, 47, 7, 39, 13, 45, 5, 37, 63, 31, 55, 23, 61, 29, 53, 21};
        std::vector<std::uint8_t> b(64 * 4);
        for (int k = 0; k < 64; ++k) { const auto v = static_cast<std::uint8_t>((bayer[k] * 4) + 2); b[static_cast<std::size_t>(k) * 4] = b[static_cast<std::size_t>(k) * 4 + 1] = b[static_cast<std::size_t>(k) * 4 + 2] = b[static_cast<std::size_t>(k) * 4 + 3] = v; }
        bayer_index_ = textures_->add_rgba8("jage/bayer-8", 8, 8, b, false, r::BindlessResidency::Global);  // read by every material draw: global
        static const std::vector<std::uint8_t> n = blue_noise(64);  // an editor makes several renderers
        std::vector<std::uint8_t> nb(n.size() * 4);
        for (std::size_t k = 0; k < n.size(); ++k) nb[k * 4] = nb[k * 4 + 1] = nb[k * 4 + 2] = nb[k * 4 + 3] = n[k];
        lod_blue_noise_index_ = textures_->add_rgba8("jage/blue-noise-64", 64, 64, nb, false, r::BindlessResidency::Global);
        // the camera block's dither_sampler: point repeat, which a texture slots device binds with the texture
        (void)sampler_index(false, true);
        for (const std::uint32_t t : {bayer_index_, lod_blue_noise_index_}) device_.set_table_sampler(t, samplers_.at(2));
    }
    {
        // what a packed mesh's vertex does not carry: normal +z, tangent +x, white, no uv; and a buffer for the graphs that read none
        const GpuVertex defaults{0, 0, 0, 0, 0, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0xFFFFFFFFu, 0};
        r::BufferDesc bd;
        bd.size = sizeof defaults;
        bd.usage = r::BufferUsage::Vertex;
        bd.name = "default-vertex";
        default_vertex_ = r::create_drawn_buffer(device_, bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&defaults), sizeof defaults));
        const std::uint32_t none[4] = {0, 0, 0, 0};
        bd.size = sizeof none;
        bd.usage = r::BufferUsage::Storage;
        bd.name = "default-draw-buffer";
        default_draw_buffer_ = r::create_drawn_buffer(device_, bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(none), sizeof none));
    }
    materials_->ensure_default();
    return true;
}

struct RendererStart::Shared {
    std::unique_ptr<Renderer> renderer;
    std::string error, profile = shaders::default_profile();
    std::unique_ptr<core::Work> work;
    std::atomic<bool> done{false};
    bool begun = false, made = false, quad_guard = shaders::metal_quad_guard();
    platform::ThreadHandle thread{};

    std::function<void(Renderer&)> more;

    void make() {
        made = renderer->make_device_objects(error);
        if (!made) note_refused_start(renderer->device(), error);
        if (made) renderer->run_start_work();
        if (made && more) more(*renderer);
        done.store(true, std::memory_order_release);
    }
    static void run(void* user) {
        Shared& s = *static_cast<Shared*>(user);
        platform::set_current_thread_name("jage-renderer-start");
        s.make();
        s.work.reset();  // after done: its end wakes the shell, which then asks
    }
};

RendererStart::RendererStart(rhi::Device& device) : shared_(std::make_unique<Shared>()) { shared_->renderer = std::make_unique<Renderer>(device); }
RendererStart::~RendererStart() { if (shared_->thread.joinable) platform::join_thread(shared_->thread); }
Renderer& RendererStart::renderer() noexcept { return *shared_->renderer; }
void RendererStart::also(std::function<void(Renderer&)> more) { shared_->more = std::move(more); }
bool RendererStart::done() const noexcept { return shared_->done.load(std::memory_order_acquire); }
bool RendererStart::fits() const { return shared_->renderer != nullptr && shared_->profile == shaders::default_profile() && shared_->quad_guard == shaders::metal_quad_guard(); }

void RendererStart::begin(std::string_view title) {
    Shared& s = *shared_;
    if (std::exchange(s.begun, true)) return;
    s.work = std::make_unique<core::Work>(title);
    if (platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &Shared::run, &s, s.thread)) return;
    s.work.reset();
    s.make();
}

std::unique_ptr<Renderer> RendererStart::take(std::string& error) {
    Shared& s = *shared_;
    if (!done()) {
        const core::LoadWait here("the start of a renderer");
        if (std::exchange(s.begun, true)) { platform::join_thread(s.thread); s.thread = {}; }
        else s.make();
    }
    if (!s.made) { error = s.error; return nullptr; }
    s.renderer->share_content();  // here: only the owner's thread uses what the views share
    s.renderer->attach_extensions();
    return std::move(s.renderer);
}

r::BufferHandle Renderer::frame_buffer(std::span<const std::uint8_t> bytes, std::uint32_t usage, std::string_view name) {
    r::BufferDesc bd;
    bd.size = std::max<std::uint64_t>(bytes.size(), 256);
    bd.usage = usage;
    bd.memory = r::MemoryKind::Upload;
    bd.name = name;
    const r::BufferHandle b = device_.create_buffer(bd, bytes);
    frame_buffers_[frame_ % 3].push_back(b);
    return b;
}

rhi::BufferHandle Renderer::kept_buffer(rhi::BufferHandle& kept, std::vector<std::uint8_t>& kept_bytes, rhi::BufferDesc desc, std::span<const std::uint8_t> bytes) {
    if (kept.valid() && std::ranges::equal(bytes, kept_bytes)) return kept;
    if (kept.valid()) frame_buffers_[frame_ % 3].push_back(kept);
    desc.memory = r::MemoryKind::Device;  // written once at creation and never again
    kept = device_.create_buffer(desc, bytes);
    kept_bytes.assign(bytes.begin(), bytes.end());
    return kept;
}

void Renderer::warm_cluster_pipelines() {
    if (cs_ == nullptr) return;
    (void)cluster_pipeline_.get();
    (void)cluster_fold_pipeline_.get();
}

rhi::BufferHandle Renderer::acquire_cluster_buffer(ClusterBufferRing& ring, const rhi::BufferDesc& desc) {
    const std::uint32_t f = frame_ % 3;
    std::vector<ClusterBufferSlot>& list = ring.slots[f];
    const std::uint32_t idx = ring.used[f]++;
    if (idx >= list.size()) list.resize(idx + 1);
    ClusterBufferSlot& slot = list[idx];
    if (!slot.handle.valid() || slot.bytes != desc.size) {
        if (slot.handle.valid()) frame_buffers_[f].push_back(slot.handle);
        slot.handle = device_.create_buffer(desc);
        slot.bytes = slot.handle.valid() ? desc.size : 0;
    }
    return slot.handle;
}

void Renderer::reset_cluster_rings() noexcept {
    const std::uint32_t f = frame_ % 3;
    cluster_device_ring_.used[f] = 0;
    cluster_probe_device_ring_.used[f] = 0;
    cluster_upload_ring_.used[f] = 0;
    cluster_probe_upload_ring_.used[f] = 0;
}

void Renderer::destroy_cluster_rings() {
    for (ClusterBufferRing* ring : {&cluster_device_ring_, &cluster_probe_device_ring_, &cluster_upload_ring_, &cluster_probe_upload_ring_}) {
        for (auto& list : ring->slots) {
            for (const ClusterBufferSlot& s : list) if (s.handle.valid()) device_.destroy(s.handle);
            list.clear();
        }
        for (std::uint32_t& u : ring->used) u = 0;
    }
}

schema::Vec3 Renderer::level_eye(const schema::Vec3& eye) const noexcept {
    const float dx = eye.x - level_eye_.x, dy = eye.y - level_eye_.y, dz = eye.z - level_eye_.z;
    return level_eye_held_ && history() && (dx * dx + dy * dy) + dz * dz <= kLevelHold * kLevelHold ? level_eye_ : eye;
}

float mesh_lod_scale(const RenderSettings& s, std::uint32_t lines) noexcept {
    return static_cast<float>(std::max(lines, 1u)) / 1080.0f / std::max(s.mesh_lod_threshold, 1.0f / 1024);
}
float mesh_lod_scale(const RenderSettings& s) noexcept { return mesh_lod_scale(s, unscaled_height(s)); }
float impostor_lod_scale(const RenderSettings& s) noexcept {
    const std::uint32_t lines = std::max(unscaled_height(s), 1u);
    const float threshold = std::max(s.mesh_lod_threshold, 1.0f / 1024);
    return static_cast<float>(lines) / static_cast<float>(s.low_forms ? std::min(lines, 1080u) : 1080u) * (std::max(threshold, 1.0f) / threshold);
}

std::uint32_t Renderer::select_lod(const GpuMesh& mesh, const Mat4& world, const RenderSettings& settings, float lod_bias, float impostor_fraction) const {
    const bool impostor = impostor_fraction > 0 && !mesh.lods.empty();
    if (mesh.lods.size() <= 1 && !impostor) return 0;
    const cull::MeshProjection projection(camera_.camera, camera_.camera.orthographic ? schema::Vec3{} : level_eye(camera_.world.transform_point({})), mesh_lod_scale(settings));
    return cull::mesh_level(mesh, world, lod_bias, projection.span2(world.transform_point(mesh.bounds_center)),
                            settings.triangle_budget != 0 ? triangle_frame_.step : 0u, impostor_fraction * impostor_lod_scale(settings));
}

std::uint32_t Renderer::impostor_of(const ExtractedInstance& e, const RenderSettings& settings) const {
    if (!settings.impostors || e.impostor_key == 0 || impostor_mesh_ == 0) return 0xFFFFFFFFu;
    const auto it = impostor_binding_.find(e.impostor_key);
    return it != impostor_binding_.end() ? it->second : 0xFFFFFFFFu;
}

namespace {
// Keep the same level on the positive side of the sample mask when a fade reverses.
auto animated_pair(std::uint32_t current, std::uint32_t previous, float part) noexcept {
    const float coarse = current > previous ? part : 1.0f - part;
    return std::tuple{std::max(current, previous), std::min(current, previous), std::max(coarse, 1.0f / 512)};
}
}  // namespace

float Renderer::fade_part(const LodFadeState& st, const RenderSettings& settings) noexcept {
    return settings.lod_cross_fade_duration > 0 ? static_cast<float>((settings.time_seconds - st.start) / static_cast<double>(settings.lod_cross_fade_duration)) : 1.0f;
}
// A fade that runs ends before the next change begins, a change back to the level it left turns it round; a camera cut or a paused game changes at once
void Renderer::turn_fade(LodFadeState& st, std::uint32_t level, bool hard, const RenderSettings& settings) const noexcept {
    constexpr std::uint32_t none = 0xFFFFFFFFu;
    if (st.current == none || frame_cut_ || (st.current != level && (hard || fade_stands_ >= kFadeStands))) { st.current = level; st.previous = none; return; }
    if (st.current == level) return;
    const float t = fade_part(st, settings);
    if (st.previous == none || t < 0.0f || t >= 1.0f) { st.previous = std::exchange(st.current, level); st.start = settings.time_seconds; }
    else if (st.previous == level) { std::swap(st.current, st.previous); st.start = settings.time_seconds - static_cast<double>(1.0f - t) * static_cast<double>(settings.lod_cross_fade_duration); }
}

Renderer::LodPick Renderer::pick_lod(const GpuMesh& mesh, const ExtractedInstance& e, const RenderSettings& settings) {
    LodPick pick;
    pick.levels = static_cast<std::uint32_t>(mesh.lods.size());
    const bool impostor = impostor_of(e, settings) != 0xFFFFFFFFu && e.impostor_fraction > 0;
    const float impostor_fraction = impostor ? e.impostor_fraction : 0.0f;
    pick.lod = select_lod(mesh, e.world, settings, e.lod_bias, impostor_fraction);
    const std::uint32_t mesh_levels = static_cast<std::uint32_t>(mesh.lods.size());
    const std::uint32_t levels = mesh_levels + (impostor ? 1u : 0u);
    if (!settings.lod_cross_fade || levels <= 1) return pick;
    if (e.lod_fade_animate) {
        // Animated cross-fading: every change fades over the duration, the new LOD growing in.
        // Only a replay of the frame camera can borrow its timed fade.
        if (!reads_history()) return pick;
        if (!history()) {
            const auto it = lod_fade_states_.find(e.entity.id());
            if (it == lod_fade_states_.end() || it->second.previous == 0xFFFFFFFFu || it->second.levels != mesh_levels) return pick;
            const float t = fade_part(it->second, settings);
            if (t < 1.0f && t >= 0.0f) std::tie(pick.lod, pick.other, pick.fade) = animated_pair(it->second.current, it->second.previous, t);
            return pick;
        }
        LodFadeState& st = lod_fade_states_[e.entity.id()];
        st.seen = pick_stamp_;
        if (std::exchange(st.levels, mesh_levels) != mesh_levels) st.current = st.previous = 0xFFFFFFFFu;  // levels came: the indices mean others now
        turn_fade(st, pick.lod, !settings.impostor_cross_fade && (st.current >= mesh_levels || pick.lod >= mesh_levels), settings);
        const float t = fade_part(st, settings);
        if (st.previous != 0xFFFFFFFFu && t < 1.0f && t >= 0.0f) std::tie(pick.lod, pick.other, pick.fade) = animated_pair(st.current, st.previous, t);
        return pick;
    }
    return pick;  // Fade Transition Width: the cull stage's pick (cull::pick_of)
}

namespace {
std::uint32_t float_bits(float f) noexcept { std::uint32_t u; std::memcpy(&u, &f, 4); return u; }
}  // namespace
void Renderer::add_procedural_source(ProceduralSource* source) {
    if (source != nullptr && std::find(procedural_sources_.begin(), procedural_sources_.end(), source) == procedural_sources_.end()) procedural_sources_.push_back(source);
}
void Renderer::remove_procedural_source(ProceduralSource* source) { std::erase(procedural_sources_, source); }
bool Renderer::unsettled() const noexcept { return water_unsettled_ || std::any_of(procedural_sources_.begin(), procedural_sources_.end(), [](const ProceduralSource* s) { return s->unsettled(); }); }
void Renderer::add_terrain_sample_source(TerrainSampleSource* source) {
    const std::lock_guard lock(terrain_sources_mutex_);
    if (source != nullptr && std::find(terrain_sample_sources_.begin(), terrain_sample_sources_.end(), source) == terrain_sample_sources_.end()) {
        terrain_sample_sources_.push_back(source);
        ++terrain_sample_list_version_;
    }
}
void Renderer::remove_terrain_sample_source(TerrainSampleSource* source) {
    {
        const std::lock_guard lock(terrain_sources_mutex_);
        if (std::erase(terrain_sample_sources_, source) != 0) ++terrain_sample_list_version_;
    }
    if (source != terrain_sample_records_source_) return;
    // the source's textures go with it: the materials let their window entries go now
    terrain_sample_records_source_ = nullptr;
    if (materials_) materials_->set_terrain_sample_textures({});
}
// Texture slots (manual 42, "Sampling the surface from a mesh graph"): the changed words go through a frame buffer into the record buffer.
void Renderer::upload_terrain_sample_records(const RenderSettings& settings) {
    const std::uint64_t done = device_.completed_value(r::QueueType::Graphics);
    std::erase_if(terrain_sample_copies_, [&](const TerrainSampleCopy& c) { if (c.fence > done) return false; device_.destroy_command_list(c.list); return true; });
    TerrainSampleSource* source = terrain_sample_sources_.front();
    TerrainSampleRecords rec;
    source->write_terrain_sample_records(*this, settings, source != terrain_sample_records_source_ || !terrain_sample_records_.valid(), rec);
    if (rec.words == 0) {
        materials_->set_terrain_sample_textures({});
        return;
    }
    if (!terrain_sample_records_.valid() || source != terrain_sample_records_source_ || rec.layout != terrain_sample_records_layout_) {
        if (terrain_sample_records_.valid()) frame_buffers_[frame_ % 3].push_back(terrain_sample_records_);
        r::BufferDesc bd;
        bd.size = std::max<std::uint64_t>(std::uint64_t{rec.words} * 4u, 256u);
        bd.usage = r::BufferUsage::Storage | r::BufferUsage::CopyDest;
        bd.name = "terrain-sample-records";
        terrain_sample_records_ = device_.create_buffer(bd);
        terrain_sample_records_source_ = source;
        terrain_sample_records_layout_ = rec.layout;
        if (!terrain_sample_records_.valid()) return;
    }
    materials_->set_terrain_sample_textures(rec.textures);
    std::vector<std::uint32_t> staged;
    for (const TerrainSampleRecords::Piece& piece : rec.pieces) staged.insert(staged.end(), piece.words.begin(), piece.words.end());
    if (!staged.empty()) {
        const r::BufferHandle staging = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(staged.data()), staged.size() * 4u), r::BufferUsage::CopySource, "terrain-sample-staging");
        r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "terrain-sample-records");
        cl->begin();
        std::uint64_t at = 0;
        for (const TerrainSampleRecords::Piece& piece : rec.pieces) {
            const std::uint64_t bytes = std::uint64_t{piece.words.size()} * 4u;
            if (bytes != 0) cl->copy_buffer(staging, at, terrain_sample_records_, std::uint64_t{piece.first} * 4u, bytes);
            at += bytes;
        }
        cl->end();
        r::CommandList* lists[] = {cl};
        terrain_sample_copies_.push_back(TerrainSampleCopy{cl, device_.submit(r::QueueType::Graphics, lists)});
    }
    terrain_sample_buffer_ = 1u;
}
std::uint64_t Renderer::terrain_sample_key() const noexcept {
    if (terrain_sample_buffer() == 0) return 0;
    return core::xxh64(terrain_sample_words_.data(), terrain_sample_words_.size() * sizeof(std::uint32_t), terrain_sample_list_version_);
}

bool Renderer::samples_terrain(std::string_view shader) const noexcept {
    const MaterialStore::GraphShader* g = is_graph_shader(shader) ? materials_->graph_shader(shader) : nullptr;
    return g != nullptr && !shadergraph::is_terrain_domain(g->domain) && (g->requirements & shadergraph::kNeedsTerrainSample) != 0u;
}

// The low profile's stages read no cells, and texture slots' block holds none.
bool Renderer::terrain_cells(const RenderSettings& settings) const noexcept {
    return !low_profile_ && !slot_records_ && !terrain_sample_sources_.empty() && terrain_sample_sources_.front()->terrain_cells(settings);
}

// Whether a terrain of the content, resident or not yet, has a stochastic layer that the settings draw.
bool Renderer::census_terrain_cells(const RenderSettings& settings) const {
    if (low_profile_ || slot_records_ || !settings.terrain || !settings.terrain_layers || !settings.terrain_stochastic || settings.terrain_sample != TerrainSample::Full) return false;
    for (std::uint32_t slot = 0; slot < materials_->count(); ++slot) {
        const std::uint32_t m = materials_->handle_at(slot);
        const GpuMaterial* rec = materials_->record(m);
        const std::string_view shader = materials_->shader_of(m);
        if (rec != nullptr && (rec->variant & kLitStochastic) != 0u && (shader == kTerrainShader || shader == kTerrainHolesShader || is_terrain_graph_shader(shader))) return true;
    }
    return false;
}

void Renderer::upload_terrain_sample(const RenderSettings& settings) {
    terrain_sample_cells_ = false;
    terrain_sample_buffer_ = 0;
    terrain_sample_frame_ = frame_;
    materials_->refresh_graph_variants();
    const bool heights_alone = !capturing_ && !slot_records_ && (terrain_sample_wanted_ || water_frame_.shore.water.index != 0);
    if (terrain_sample_sources_.empty() || (!heights_alone && materials_->terrain_sample_shaders() == 0)) return;
    if (terrain_sample_sources_.size() > 1 && terrain_sample_warned_version_ != terrain_sample_list_version_) {
        core::emit(core::Severity::Warning, "terrain",
                   "two unpaired terrain renderers in one renderer: sampling " + std::string(terrain_sample_sources_[0]->key()) +
                       ", leaving " + std::string(terrain_sample_sources_[1]->key()) + " unsampled");
        terrain_sample_warned_version_ = terrain_sample_list_version_;
    }
    if (slot_records_) { upload_terrain_sample_records(settings); return; }
    terrain_sample_words_.clear();
    if (heights_alone && settings.terrain_sample == TerrainSample::Off) {
        RenderSettings heights = settings;
        heights.terrain_sample = TerrainSample::Colour;
        terrain_sample_sources_.front()->write_terrain_sample(*this, heights, terrain_sample_words_);
    } else {
        terrain_sample_sources_.front()->write_terrain_sample(*this, settings, terrain_sample_words_);
    }
    if (terrain_sample_words_.empty()) return;
    const r::BufferHandle buf = upload_frame_buffer(
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(terrain_sample_words_.data()),
                                      terrain_sample_words_.size() * sizeof(std::uint32_t)),
        r::BufferUsage::Storage | r::BufferUsage::Bindless, "terrain-sample");
    const std::uint32_t idx = buf.valid() ? device_.bindless_index(buf) : r::kInvalidBindless;
    if (idx == r::kInvalidBindless) {
        if (!terrain_sample_buf_warned_) {
            terrain_sample_buf_warned_ = true;
            core::emit(core::Severity::Warning, "terrain", "terrain sample block skipped: bindless buffer table has no free entry");
        }
        return;
    }
    terrain_sample_buf_warned_ = false;
    terrain_sample_buffer_ = idx + 1u;
    terrain_sample_cells_ = terrain_cells(settings);
}

void Renderer::set_global_float(std::string_view name, float value) { const std::uint32_t w[4] = {float_bits(value), 0, 0, 0}; materials_->set_global(name, w); }
void Renderer::set_global_vector(std::string_view name, const float value[4]) { const std::uint32_t w[4] = {float_bits(value[0]), float_bits(value[1]), float_bits(value[2]), float_bits(value[3])}; materials_->set_global(name, w); }
void Renderer::set_global_matrix(std::string_view name, const Mat4& value) {
    std::uint32_t w[16];
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) w[r * 4 + c] = float_bits(value.at(r, c));
    materials_->set_global(name, w);
}
void Renderer::set_global_vectors(std::string_view name, std::span<const float> values) {
    std::vector<std::uint32_t> w(values.size());
    for (std::size_t i = 0; i < values.size(); ++i) w[i] = float_bits(values[i]);
    materials_->set_global(name, w);
}
void Renderer::write_global_texture(std::string_view name, std::uint32_t texture, std::uint32_t sampler, std::uint32_t width, std::uint32_t height, bool premultiplied) {
    const float w = static_cast<float>(std::max(1u, width)), h = static_cast<float>(std::max(1u, height));
    const std::uint32_t words[12] = {texture, sampler, premultiplied ? 1u : 0u, 0, float_bits(1 / w), float_bits(1 / h), float_bits(w), float_bits(h), float_bits(1), float_bits(1), 0, 0};
    materials_->set_global(name, words);
    materials_->mark_global_texture(name);
}
bool Renderer::reads_global_texture(std::uint32_t material, r::TextureHandle texture) const {
    if (!texture.valid()) return false;
    for (const std::string& name : materials_->material_global_names(material)) {
        const auto it = global_texture_bindings_.find(name);
        if (it != global_texture_bindings_.end() && !it->second.key.empty() && textures_->texture(it->second.key) == texture) return true;
    }
    return false;
}
void Renderer::set_global_texture(std::string_view name, std::uint32_t texture, std::uint32_t width, std::uint32_t height, std::uint32_t sampler) {
    const std::string_view key = textures_->key_of(texture);
    const bool explicit_sampler = sampler != 0xFFFFFFFFu;
    const std::uint32_t resolved = explicit_sampler ? sampler : (!key.empty() && textures_->has_sampler_settings(key)) ? textures_->material_sampler(textures_->sampler_settings(key), key) : textures_->sampler();
    write_global_texture(name, texture, resolved, width, height, !key.empty() && textures_->premultiplied(key));
    if (const auto it = global_texture_bindings_.find(name); it != global_texture_bindings_.end()) {
        it->second.key.assign(key);
        it->second.texture = texture;
        it->second.width = width;
        it->second.height = height;
        it->second.explicit_sampler = explicit_sampler;
    } else global_texture_bindings_.emplace(std::string(name), GlobalTextureBinding{std::string(key), texture, width, height, explicit_sampler});
}

void Renderer::configure_stencil(bool enabled) {
    if (stencil_configured_) return;
    stencil_configured_ = true;
    if (!enabled) {
        scene_depth_format_ = r::Format::D32Float;
        stencil_active_ = false;
        stencil_device_refused_ = false;
        return;
    }
    if (device_.supports_format(r::Format::D32FloatS8, r::TextureUsage::DepthStencil)) {
        scene_depth_format_ = r::Format::D32FloatS8;
        stencil_active_ = true;
        stencil_device_refused_ = false;
        return;
    }
    scene_depth_format_ = r::Format::D32Float;
    stencil_active_ = false;
    stencil_device_refused_ = true;
    const std::string adapter = device_.capabilities().device_name.empty() ? std::string(r::backend_name(device_.capabilities().backend)) : device_.capabilities().device_name;
    core::emit(core::Severity::Error, "renderer", "stencil disabled: adapter " + adapter + " does not support D32FloatS8 DepthStencil");
}

void Renderer::enable_stencil_for_editor() {
    if (stencil_active_ || stencil_device_refused_) return;
    if (!device_.supports_format(r::Format::D32FloatS8, r::TextureUsage::DepthStencil)) {
        stencil_configured_ = true;
        stencil_device_refused_ = true;
        const std::string adapter = device_.capabilities().device_name.empty() ? std::string(r::backend_name(device_.capabilities().backend)) : device_.capabilities().device_name;
        core::emit(core::Severity::Error, "renderer", "stencil disabled: adapter " + adapter + " does not support D32FloatS8 DepthStencil");
        return;
    }
    const bool threaded = pipeline_maker_ != nullptr;
    if (threaded) set_threaded_pipelines(false);
    if (stencil_turn_ != nullptr) { drop_stencil_turn(); stencil_turn_.reset(); }
    pending_pipelines_.clear();
    device_.wait_idle();
    for (const auto& [k, h] : pipelines_) if (h.valid()) device_.destroy(h);
    pipelines_.clear();
    refused_casters_.clear();
    forward_skip_.clear();
    for (const auto& [k, h] : skybox_pipelines_) if (h.valid()) device_.destroy(h);
    skybox_pipelines_.clear();
    for (const auto& [k, h] : background_pipelines_) if (h.valid()) device_.destroy(h);
    background_pipelines_.clear();
    clear_decal_pipelines();
    scene_depth_format_ = r::Format::D32FloatS8;
    stencil_configured_ = true;
    stencil_active_ = true;
    if (drawn_settings_) drawn_settings_->stencil = true;
    if (threaded) restart_threaded_pipelines();
}

void Renderer::apply_bucket_stencil(Bucket& b, std::uint32_t material) {
    const std::uint32_t st = materials_->stencil_state(material);
    if (st == 0u || b.outline) { b.stencil_state = 0u; b.stencil_ref = 0u; return; }
    if (stencil_active_) {
        b.stencil_state = st;
        b.stencil_ref = materials_->stencil_ref(material);
        return;
    }
    b.stencil_state = 0u;
    b.stencil_ref = 0u;
    if (stencil_device_refused_ || stencil_awaited_ || stencil_turn_ != nullptr) return;
    const std::string_view key = materials_->key_of(material);
    const std::string label = !key.empty() ? std::string(key) : (!b.shader.empty() ? b.shader : ("material#" + std::to_string(material)));
    if (stencil_warned_materials_.insert(label).second)
        core::emit(core::Severity::Warning, "renderer", "material " + label + " sets stencil, but this run has no stencil target: draw ignores stencil (set renderer.stencil or save stencil on a project material)");
}

// Sort opaques within each queue by kind, state and material. Keep the transparent order.
// opaque kinds: procedural draws (the terrain, vegetation) occlude first, indirect ones (ground cover) meet a filled depth buffer
static int opaque_kind_rank(const Bucket& b) noexcept { return b.sort_class == 1 ? 0 : b.sort_class == 0 ? 1 : 2; }
bool bucket_draws_before(const Bucket& a, const Bucket& b) noexcept {
    if (a.transparent != b.transparent) return !a.transparent;
    if (a.transparent) return a.transparent_seq < b.transparent_seq;
    if (a.queue != b.queue) return a.queue < b.queue;
    if (const int ka = opaque_kind_rank(a), kb = opaque_kind_rank(b); ka != kb) return ka < kb;
    if (const auto l = std::tie(a.window, a.program_order, a.variant, a.render_state, a.stencil_state, a.stencil_ref, a.double_sided, a.flipped, a.store_first, a.material_order, a.mesh_order, a.lod, a.outline, a.fading), r = std::tie(b.window, b.program_order, b.variant, b.render_state, b.stencil_state, b.stencil_ref, b.double_sided, b.flipped, b.store_first, b.material_order, b.mesh_order, b.lod, b.outline, b.fading); l != r) return l < r;
    return a.cull_key < b.cull_key;
}
bool bucket_draws_before_slots(const Bucket& a, const Bucket& b) noexcept {
    if (a.transparent != b.transparent) return !a.transparent;
    if (a.transparent) return a.transparent_seq < b.transparent_seq;
    if (a.queue != b.queue) return a.queue < b.queue;
    if (const int ka = opaque_kind_rank(a), kb = opaque_kind_rank(b); ka != kb) return ka < kb;
    if (const auto l = std::tie(a.program_order, a.variant, a.render_state, a.stencil_state, a.stencil_ref, a.double_sided, a.flipped, a.layout, a.outline, a.window, a.store_first, a.material_order, a.mesh_order, a.lod, a.fading),
                        r = std::tie(b.program_order, b.variant, b.render_state, b.stencil_state, b.stencil_ref, b.double_sided, b.flipped, b.layout, b.outline, b.window, b.store_first, b.material_order, b.mesh_order, b.lod, b.fading);
             l != r) return l < r;
    return a.cull_key < b.cull_key;
}

// A camera bucket of store instances: the material's program, render state and queue, Lit's variant for the frame.
std::uint32_t Renderer::bucket_variant(std::uint32_t program, const GpuMaterial& rec, std::uint32_t lit_frame, const RenderSettings& settings, bool fading) noexcept {
    return lit_bucket_variant(program, rec.variant, lit_frame, settings, rec, fading);
}

Bucket Renderer::instance_bucket(std::uint32_t material, std::uint32_t mesh, std::uint32_t lod, bool outline, bool fading, bool flipped, const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile, bool warn_flipped) {
    Bucket b;
    b.mesh = mesh; b.lod = lod; b.material = material; b.shader = std::string(materials_->shader_of(material));
    b.transparent = !outline && materials_->transparent(material); b.double_sided = !outline && materials_->double_sided(material); b.outline = outline; b.fading = fading;
    b.flipped = effective_bucket_flipped(material, flipped, warn_flipped);
    b.window = materials_->window(material);
    b.program = material_program(b.shader);
    if (const GpuMaterial* rec = materials_->record(material)) {
        b.render_state = make_render_state(material_render_state(*rec)); b.variant = rec->variant; b.queue = rec->queue != 0 ? rec->queue : (rec->flags & kTransparent) != 0 ? 3000u : 2000u; b.record = rec->extension;
        apply_bucket_stencil(b, material);
        b.variant = lit_bucket_variant(b.program, b.variant, lit_frame, settings, *rec, fading);
        if (b.program == kImpostorProgram) { b.variant = impostor_variant(settings, *rec, fading, low_profile); ++stats_.impostor_draws; }
        if (b.program == kHlodProgram) { b.variant = hlod_variant(settings, *rec, fading, low_profile); ++stats_.hlod_proxy_draws; stats_.hlod_proxy_triangles += meshes_->mesh(mesh)->lods[lod].index_count / 3; }
        b.debug_group = stage_group(b.program, b.variant, b.transparent, settings, forward_samples(settings, camera_.camera));
    }
    return b;
}

Bucket Renderer::procedural_bucket(std::uint32_t material, const GpuMaterial& rec, const RenderSettings& settings, std::uint32_t lit_frame) {
    Bucket b;
    b.material = material; b.shader = std::string(materials_->shader_of(material));
    b.transparent = materials_->transparent(material); b.double_sided = materials_->double_sided(material);
    b.window = materials_->window(material);
    b.program = material_program(b.shader);
    b.render_state = make_render_state(material_render_state(rec)); b.queue = rec.queue != 0 ? rec.queue : (rec.flags & kTransparent) != 0 ? 3000u : 2000u; b.record = rec.extension;
    apply_bucket_stencil(b, material);
    b.variant = lit_bucket_variant(b.program, rec.variant, lit_frame, settings, rec, false);
    b.debug_group = stage_group(b.program, b.variant, b.transparent, settings, forward_samples(settings, camera_.camera));
    return b;
}

void Renderer::make_ahead(std::uint32_t material, std::uint32_t drawn) {
    ahead_materials_[material] = {drawn, std::ranges::none_of(buckets_, [&](const Bucket& b) { return b.material == drawn; })};
}

Bucket Renderer::follower_bucket(const Bucket& b, const GpuMaterial& old, std::uint32_t material, const GpuMaterial& rec, const RenderSettings& settings, std::uint32_t lit_frame) {
    Bucket n = b;
    const Bucket own = procedural_bucket(material, rec, settings, lit_frame);
    n.material = material; n.shader = own.shader; n.program = own.program; n.window = own.window;
    n.transparent = own.transparent; n.double_sided = own.double_sided;
    n.render_state = own.render_state; n.queue = own.queue; n.record = own.record;
    n.stencil_state = own.stencil_state; n.stencil_ref = own.stencil_ref;
    // the bits this frame gave the drawn bucket beyond its material's, where both take the same ones
    const bool fading = (b.variant & kLitLodFade) != 0 && b.program == kLitProgram;
    const std::uint32_t frame_bits = without_sun_read(b.variant) & ~lit_bucket_variant(b.program, old.variant, lit_frame, settings, old, fading) & ~(samples_terrain(b.program) ? static_cast<std::uint32_t>(kLitGraphCells) : 0u);
    n.variant = lit_bucket_variant(n.program, rec.variant, lit_frame, settings, rec, fading) | (n.program == b.program || (n.program >= kMaterialPrograms && b.program >= kMaterialPrograms) ? frame_bits : 0u) | cells_bit(n.program);
    n.debug_group = own.debug_group;
    return n;
}

bool Renderer::follower_casts(const Bucket& b, const GpuMaterial& old, Bucket follower, const GpuMaterial& rec, std::uint32_t cells) {
    if (!b.draw_buffer.valid()) follower.program = mesh_shadow_program(follower.program, rec);
    if (!program_has_shadow_stages(follower.program)) return true;
    follower.variant = mesh_shadow_variant(follower.program, rec, b.outline) | (samples_terrain(follower.program) ? cells : 0u);
    if (b.shadow_cull == shadow_caster_cull(b.program, old)) follower.shadow_cull = shadow_caster_cull(follower.program, rec);
    return stage_shadow_pipeline(follower.program, follower.variant, follower.shadow_cull, follower.layout, follower.flipped).valid() ||
           !record_stage_shadow_pending(follower.program, follower.variant, follower.shadow_cull, follower.layout, follower.flipped);
}

// The draws of a material about to be replaced, with its follower's program and state: their pipelines are asked, nothing is drawn.
void Renderer::warm_ahead_materials(const RenderSettings& settings, std::uint32_t lit_frame, std::uint32_t samples) {
    const bool shade_once = cutouts_shade_once(settings, samples);
    for (auto& [material, ahead] : ahead_materials_) {
        const GpuMaterial *rec = materials_->record(material), *old = materials_->record(ahead.drawn);
        ahead.made = true;
        if (rec == nullptr || old == nullptr) continue;
        const auto follower = [&](const Bucket& b) {
            Bucket n = follower_bucket(b, *old, material, *rec, settings, lit_frame);
            if (prepass_wants_plane_ && takes_sun_read(n.program, n.variant, *rec, n.transparent, n.queue, materials_->depth_normals(material))) n.variant |= kLitSunRead;
            return n;
        };
        for (const Bucket& b : buckets_) {
            if (b.material != ahead.drawn || b.outline) continue;
            const Bucket n = follower(b);
            const PipelineKey key = frame_forward_key(n, samples);
            if (forward_program(key) == MaterialPrograms::Making) ahead.made = false;
            if (shade_once && equal_programs(key, equal_pass(n, samples)) == MaterialPrograms::Making) ahead.made = false;
            const DepthNormalsKey dkey{n.program, depth_normals_variant(n.program, n.variant), unpack_render_state(n.render_state).cull, prepass_wants_layers_, n.layout, n.flipped, prepass_wants_plane_};
            if (material_takes_depth_normals(n.program, n.transparent, n.queue, materials_->depth_normals(material)) &&
                !depth_normals_pipeline(dkey.program, dkey.variant, dkey.cull, dkey.layers, dkey.layout, dkey.flipped, dkey.plane).valid() && depth_normals_in_making(dkey)) ahead.made = false;
        }
        for (const Bucket& b : shadow_buckets_) {
            if (b.material != ahead.drawn) continue;
            if (!follower_casts(b, *old, follower(b), *rec, terrain_sample_cells_ ? static_cast<std::uint32_t>(kLitGraphCells) : 0u)) ahead.made = false;
        }
    }
}

Bucket Renderer::group_bucket(const CasterId& id, const GpuMaterial& rec, const RenderSettings& settings) {
    auto b = procedural_bucket(id.material, rec, settings, lit_frame_bits(settings, low_forms(settings)));
    b.layout = id.layout;
    b.flipped = id.flipped;
    b.color_only = !device_.capabilities().independent_blend && frame_scene_hdr_ && forward_form_ != kFormColor && bucket_needs_color_only(b);
    return b;
}

bool Renderer::group_program_ready(const CasterId& id, const RenderSettings& settings) {
    const auto* rec = materials_->record(id.material);
    if (!rec) return false;
    const auto b = group_bucket(id, *rec, settings);
    const auto samples = forward_samples(settings, camera_.camera);
    const auto key = frame_forward_key(b, samples);
    return forward_made(b, key) && (capturing_ || !cutouts_shade_once(settings, samples) || equal_programs(key, equal_pass(b, samples), false) != MaterialPrograms::Making);
}

bool Renderer::group_stand_in_ready(const CasterId& id, const RenderSettings& settings) {
    const auto* rec = materials_->record(id.material);
    if (!rec || !stand_ins_ || settings.debug_view != 0) return false;
    auto b = group_bucket(id, *rec, settings);
    const std::uint32_t program = stand_in_program(b);
    if (program == kMaterialPrograms) return false;
    take_stand_in(b, program);
    return forward_made(b, frame_forward_key(b, forward_samples(settings, camera_.camera)));
}

bool Renderer::procedural_ready(std::uint32_t material, const RenderSettings& settings) {
    const GpuMaterial* rec = materials_->record(material);
    if (rec == nullptr) return false;
    Bucket b = procedural_bucket(material, *rec, settings, lit_frame_bits(settings, low_forms(settings)));
    const auto made = [&] {
        const auto it = pipelines_.find(split_forward_key(b, forward_samples(settings, camera_.camera), !scene_hdr_active(settings)));
        return it != pipelines_.end() ? it->second.valid() : pipeline_maker_ == nullptr;  // without a worker the warm-up makes it in the frame
    };
    const std::uint32_t cells = samples_terrain(b.program) ? static_cast<std::uint32_t>(kLitGraphCells) : 0u;
    b.variant |= cells_bit(b.program);
    // keeps_former_form draws the forms of the other gi.bounce state and those of the last frames
    const StageGroup own = b.debug_group;
    for (std::size_t i = 0; i <= kept_forms_.size(); ++i) {
        if (i != 0) b.debug_group = static_cast<StageGroup>((own & ~(kNoClipmapStages | kLightStages | kNoPenumbraStages)) | kept_forms_[i - 1]);
        for (std::uint32_t bounce = 0; bounce < 2u; ++bounce, b.variant ^= static_cast<std::uint32_t>(kLitBounce)) {
            if (made()) return true;
            if (cells == 0u) continue;
            b.variant ^= cells;
            if (made()) return true;
            b.variant ^= cells;
        }
    }
    return false;
}

bool Renderer::ahead_made(std::uint32_t material) const noexcept { return pipeline_maker_ == nullptr || std::ranges::find(ahead_made_, material) != ahead_made_.end(); }

bool Renderer::ask_opaque_ahead(const Bucket& b, const PipelineKey& key, bool prepass, bool shade_once) {
    bool making = forward_program(key) == MaterialPrograms::Making;
    if (shade_once && equal_programs(key, equal_pass(b, key.samples)) == MaterialPrograms::Making) making = true;
    if (prepass && material_takes_depth_normals(b.program, b.transparent, b.queue, materials_->depth_normals(b.material))) {
        const DepthNormalsKey dn{b.program, depth_normals_variant(b.program, b.variant), unpack_render_state(b.render_state).cull, prepass_wants_layers_, b.layout, b.flipped, prepass_wants_plane_};
        making = (!depth_normals_pipeline(dn.program, dn.variant, dn.cull, dn.layers, dn.layout, dn.flipped, dn.plane).valid() && depth_normals_in_making(dn)) || making;
    }
    const GpuMaterial* rec = materials_->record(b.material);
    if (rec != nullptr && program_has_shadow_stages(mesh_shadow_program(b.program, *rec))) {
        const std::uint32_t cull = shadow_caster_cull(b.program, *rec);
        const std::uint32_t variant = mesh_shadow_variant(b.program, *rec, b.fading) | cells_bit(b.program);
        making = (!stage_shadow_pipeline(b.program, variant, cull, b.layout, b.flipped).valid() && record_stage_shadow_pending(b.program, variant, cull, b.layout, b.flipped)) || making;
    }
    return !making;
}

// The binding counts of the newest frame whose submissions all completed; table devices count the window switches recorded last.
void Renderer::settle_binding_counts() {
    if (device_.capabilities().binding != r::BindingModel::TextureSlots) {
        settled_texture_binds_ = 0;
        settled_table_writes_ = window_switches_.load(std::memory_order_relaxed);
    } else {
        for (auto it = binding_frames_.rbegin(); it != binding_frames_.rend(); ++it) {
            r::gles::BindingCounts c;
            if (!r::gles::frame_binding_counts(device_, *it, c)) continue;
            settled_texture_binds_ = c.unit_binds;
            settled_table_writes_ = c.slot_map_writes + c.record_map_writes;
            binding_frames_.erase(binding_frames_.begin(), it.base());
            break;
        }
        while (binding_frames_.size() > 8) binding_frames_.pop_front();
    }
    stats_.texture_binds = settled_texture_binds_;
    stats_.table_writes = settled_table_writes_;
    core::counter("texture-binds", "renderer", static_cast<std::int64_t>(settled_texture_binds_));
    core::counter("table-writes", "renderer", static_cast<std::int64_t>(settled_table_writes_));
}

void Renderer::build_frame(const RenderSettings& settings) {
    if (!stencil_configured_) configure_stencil(settings.stencil);
    core::ZoneSequence part("frame-setup", "renderer");
    fresh_stats();
    (void)materials_->refresh_graph_variants();  // global keywords pick the graph materials' variants
    settle_binding_counts();
    binding_frames_.push_back(device_.frame_index());
    window_switches_.store(0, std::memory_order_relaxed);
    store_rebinds_.store(0, std::memory_order_relaxed);
    stats_.extract.instances = static_cast<std::uint32_t>(extracted_.size());
    buckets_.clear();
    visible_.clear();
    indirect_args_.clear();
    stats_.instances = static_cast<std::uint32_t>(extracted_.size());
    if (!capturing_) refresh_store_probes(settings);
    part.next("hlod-and-groups");
    const float aspect = camera_.camera.aspect > 0 ? camera_.camera.aspect : static_cast<float>(unscaled_width(settings)) / static_cast<float>(std::max(1u, unscaled_height(settings)));
    const Mat4 view = camera_.world.inverse_rigid();
    const Mat4 projection = camera_projection(camera_.camera, aspect);
    begin_jitter(settings, projection);
    const Mat4 vp = cull_projection_ * view;
    const Frustum frustum = Frustum::from(vp);
    if (history() && settings.view_work) {
        work_ = std::make_unique<ViewWork>();
        work_->camera = frustum;
    } else if (history() && work_) work_.reset();
    // frozen culling: the frame camera's culls and LOD picks keep the view it had when the switch turned on, the image follows the camera
    if (history()) {
        if (!settings.freeze_culling) frozen_ = false;
        else if (!frozen_) { frozen_ = true; frozen_camera_ = camera_; frozen_origin_ = render_origin_; }
    }
    const ExtractedCamera live_camera = camera_;
    const bool frozen = frozen_ && history();
    if (frozen) {
        camera_.camera = frozen_camera_.camera;
        camera_.world = frozen_camera_.world;
        camera_.world.m[12] += frozen_origin_.x - render_origin_.x; camera_.world.m[13] += frozen_origin_.y - render_origin_.y; camera_.world.m[14] += frozen_origin_.z - render_origin_.z;
    }
    const Mat4 cull_view = frozen ? camera_.world.inverse_rigid() : view;
    const Mat4 frozen_projection = frozen ? camera_projection(camera_.camera, aspect) : projection;
    const Mat4 cull_vp = frozen ? (frame_jittered_ ? padded_projection(frozen_projection, settings.width, settings.height, 1.0f) : frozen_projection) * cull_view : vp;
    const std::uint32_t lit_frame = lit_frame_bits(settings, low_forms(settings));
    ++pick_stamp_;
    const std::int64_t hlod_start = platform::monotonic_ns();
    update_hlod_states(settings);
    for (const HlodCell& c : hlod_cells_) { if (c.state == HlodState::Fading) ++stats_.hlod_fading_cells; if (c.state == HlodState::Stale) ++stats_.hlod_stale_cells; }
    stats_.hlod_ns = hlod_begin_ns_ + (platform::monotonic_ns() - hlod_start);
    stats_.hlod_streamed_sets = static_cast<std::uint32_t>(streamed_sets_.size());
    stats_.hlod_streamed_shown = streamed_shown_sets_;
    stats_.hlod_streamed_bytes = streamed_bytes_;
    const bool low_profile = low_forms(settings);
    const bool procedural = frame_world_ != nullptr && !procedural_sources_.empty();
    const auto select_levels = [&] {
        // the cull stage: the renderers' records and picks, then the camera's lists (manual 15, "Cull stage")
        part.next("cull-sync");
        cull_begin(settings, cull_vp);
        part.next("cull-camera");
        cull_camera(settings, cull_view, lit_frame, low_profile);
        camera_ = live_camera;
        stats_.derived_materials = derived_count_;
        part.next("other-draws");
        // vegetation cells: one bucket a class and page, drawn by count (manual 48, "Drawing")
        add_vegetation_buckets(settings, view, frustum, lit_frame);
    };
    if (!procedural || settings.triangle_budget == 0) select_levels();
    collect_group_draws(settings, lit_frame);
    // procedural draws (particles and trails): one bucket each with an identity instance, culled by their world bounds
    procedural_drawn_ = 0;
    ahead_buckets_.clear();
    frame_procedural_boxes_.clear();
    procedural_casters_.clear();
    if (procedural) {
        auto& draws = procedural_draws_;
        draws.clear();
        const ProceduralView pv{*frame_world_, settings, live_camera, view, raster_projection_, settings.width, settings.height, frame_, history(), nullptr, cull_projection_, false, capturing_};
        for (ProceduralSource* s : procedural_sources_) if (!capturing_ || s->in_probes()) s->collect(*this, pv, draws);
        if (!capturing_ && water_frame_.programs_pending) materials_->water_pending_ = water_unsettled_ = true;
        // The first surf camera can request the directory after the graph upload.
        if (!capturing_ && water_frame_.shore.water.index != 0 && terrain_sample_buffer() == 0 && !terrain_sample_sources_.empty())
            upload_terrain_sample(settings);
        if (settings.triangle_budget != 0) {
            for (const auto& d : draws) {
                if (d.ahead || (d.layers & live_camera.camera.layers) == 0) continue;
                const auto* mesh = meshes_->mesh(d.mesh);
                if (mesh == nullptr || mesh->lods.empty() || materials_->record(d.material) == nullptr) continue;
                const schema::Vec3 lo{d.bounds_min.x - render_origin_.x, d.bounds_min.y - render_origin_.y, d.bounds_min.z - render_origin_.z};
                const schema::Vec3 hi{d.bounds_max.x - render_origin_.x, d.bounds_max.y - render_origin_.y, d.bounds_max.z - render_origin_.z};
                if (settings.frustum_culling && !frustum.intersects_box(lo, hi)) continue;
                const auto indices = d.index_count != 0 ? d.index_count : mesh->lods[0].index_count;
                triangle_frame_.camera.fixed(static_cast<std::uint64_t>(indices / 3) * d.instance_count);
            }
            select_levels();
        }
        // a source's vertices are in the world: its instance moves them to the render origin
        const auto box = [&](const ProceduralDraw& d) {
            return DrawBounds{{d.bounds_min.x - render_origin_.x, d.bounds_min.y - render_origin_.y, d.bounds_min.z - render_origin_.z}, {d.bounds_max.x - render_origin_.x, d.bounds_max.y - render_origin_.y, d.bounds_max.z - render_origin_.z}};
        };
        const auto drawable = [&](const ProceduralDraw& d) {
            const GpuMesh* mesh = meshes_->mesh(d.mesh);
            return mesh != nullptr && !mesh->lods.empty() && materials_->record(d.material) != nullptr && (d.layers & camera_.camera.layers) != 0;
        };
        const auto outside = [&](const ProceduralDraw& d) { const DrawBounds b = box(d); return !d.ahead && settings.frustum_culling && !frustum.intersects_box(b.min, b.max); };
        if (makes_side_by_side()) {
            std::vector<std::uint32_t> drawn;
            for (const ProceduralDraw& d : draws) if (drawable(d) && !outside(d)) drawn.push_back(d.material);
            make_graph_programs(std::move(drawn));
        }
        for (const ProceduralDraw& d : draws) {
            if (!d.ahead) {
                const auto bounds = box(d);
                procedural_casters_.push_back({{bounds.min, bounds.max}, d.layers});
            }
            if (!drawable(d)) continue;
            const GpuMesh* mesh = meshes_->mesh(d.mesh);
            const GpuMaterial* rec = materials_->record(d.material);
            const auto [lo, hi] = box(d);
            if (!d.ahead) frame_procedural_boxes_.push_back({lo, hi});
            if (outside(d)) { world_holds(d.material, mesh->layout); continue; }
            Bucket b = procedural_bucket(d.material, *rec, settings, lit_frame);
            b.mesh = d.mesh;
            if (d.ahead) { b.layout = mesh->layout; ahead_buckets_.push_back(std::move(b)); continue; }
            const schema::Vec3 centre{(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2};
            b.depth = sort_metric(centre, view) + d.sort_bias;
            b.sorting_layer = d.sorting_layer; b.order_in_layer = d.order_in_layer;
            // a particle system's draw sorts in the group of its entity unless its source names one
            const std::uint32_t member = d.sorting_group_entity == 0 && d.entity != 0 ? extractor_.sorting_group_of(d.entity) : 0u;
            b.sorting_group = d.sorting_group_entity != 0 ? d.sorting_group_entity : member != 0 ? extractor_.sorting_groups[member - 1].entity : 0;
            b.sort_class = 1; b.sort_index = procedural_drawn_;
            b.index_count = d.index_count != 0 ? d.index_count : mesh->lods[0].index_count;
            b.first_instance = static_cast<std::uint32_t>(visible_.size());
            b.instance_count = d.instance_count;
            b.draw_buffer = d.draw_buffer; b.draw_base = d.draw_base; b.draw_stride = d.draw_stride; b.terrain_range = d.terrain_range;
            b.count_args = d.count_args;
            b.count_args_offset = d.count_args_offset;
            GpuInstance gi{};
            const Mat4 id, to_origin = d.relative ? Mat4{} : Mat4::translation(0.0f - render_origin_.x, 0.0f - render_origin_.y, 0.0f - render_origin_.z);
            const Mat4 placed = d.place != nullptr ? to_origin * d.place->world : to_origin;
            std::memcpy(gi.world, placed.m, 64);
            std::memcpy(gi.world_inverse_transpose, d.place != nullptr ? d.place->words.m : id.m, 64);
            std::memcpy(gi.prev_world, placed.m, 64);
            gi.material = MaterialStore::gpu_index(d.material); gi.layers = d.layers; gi.flags = d.flags;
            gi.bounds_min[0] = lo.x; gi.bounds_min[1] = lo.y; gi.bounds_min[2] = lo.z;
            gi.bounds_max[0] = hi.x; gi.bounds_max[1] = hi.y; gi.bounds_max[2] = hi.z;
            if (d.color_scale != 1.0f) { gi.flags |= kInstanceColorScale; gi.bounds_max[3] = d.color_scale; }
            visible_.push_back({store_transient(gi), 0u});
            buckets_.push_back(std::move(b));
            ++procedural_drawn_;
        }
    }
    // indirect draws (draw_mesh_indirect): a bucket per command, culled by the draw's bounds
    if (!frame_indirect_draws_.empty()) add_indirect_buckets(settings, frustum, view, lit_frame);
    part.next("sort-args");
    // every transparent unit in one order (manual 46, "The transparent order"), then the CPU's buckets sorted, the GPU stage's merged in
    order_transparents(cull_view, settings, lit_frame, low_profile);
    for (Bucket& b : buckets_) order_bucket(b);
    std::stable_sort(buckets_.begin(), buckets_.end(), bucket_order(device_.capabilities()));
    cull_merge_buckets();
    cut_sprite_mask_bits();
    // indirect arguments: one draw per bucket
    for (Bucket& b : buckets_) {
        const GpuMesh& bucket_mesh = *meshes_->mesh(b.mesh);
        const GpuLod& lod = bucket_mesh.lods[b.lod];
        b.layout = bucket_mesh.layout;
        const std::uint32_t indices = b.index_count != 0 ? b.index_count : lod.index_count;
        indirect_args_.push_back(indices); indirect_args_.push_back(b.instance_count); indirect_args_.push_back(b.first_index); indirect_args_.push_back(b.base_vertex); indirect_args_.push_back(0);
        ++stats_.draws;
        stats_.triangles += static_cast<std::uint64_t>(indices / 3) * b.instance_count;
        stats_.vertices += static_cast<std::uint64_t>(lod.vertex_count) * b.instance_count;
        if (program_is_water(b.program)) ++stats_.water_draws;
        if (b.transparent) ++stats_.transparent_draws;
        if (b.outline) ++stats_.outline_draws;
    }
    stats_.buckets = static_cast<std::uint32_t>(buckets_.size());
    // the frame's camera draw counts as profiler counters (manual 15, "Statistics"): what a recorder reads
    core::counter("buckets", "renderer", stats_.buckets);
    core::counter("hlod-proxy-draws", "renderer", stats_.hlod_proxy_draws);
    core::counter("hlod-proxy-triangles", "renderer", static_cast<std::int64_t>(stats_.hlod_proxy_triangles));
    core::counter("hlod-culled-sources", "renderer", stats_.hlod_culled_sources);
    core::counter("triangles", "renderer", static_cast<std::int64_t>(stats_.triangles));
    core::counter("vertices", "renderer", static_cast<std::int64_t>(stats_.vertices));
    core::counter("visible-instances", "renderer", stats_.visible);
    part.next("lights");
    light_records_.clear();
    resolve_main_light();
    if (sun_sealed_ && settings.shadows && main_light_ != 0 && lights_[main_light_ - 1].light.shadows &&
        lights_[main_light_ - 1].light.shadow_strength == 1 && procedural_drawn_ == 0 && ahead_buckets_.empty() &&
        frame_indirect_draws_.empty() && stats_.vegetation_draws == 0) {
        stats_.portal_sun_skipped = std::count_if(lights_.begin(), lights_.end(), [](const ExtractedLight& light) {
            return light.light.kind == LightKind::Directional;
        }) == 1;
    }
    if (history()) {
        if (stats_.portal_sun_skipped) sun_history_stale_ = true;
        else if (sun_history_stale_) {
            sun_cache_emptied_ = true;
            reset_contact_shadows_history();
        }
    }
    main_shadow_fills_ = false;
    for (const ExtractedLight& l : lights_) {
        if (light_records_.size() / 16 >= 1024) break;
        const std::uint32_t idx = static_cast<std::uint32_t>(light_records_.size() / 16);
        const float cos_outer = std::cos(l.light.spot_angle * 3.14159265f / 360), cos_inner = std::cos(l.light.spot_angle * (1 - l.light.spot_blend) * 3.14159265f / 360);
        const bool use_main = l.light.kind == LightKind::Directional && l.light.use_main_light_shadow && (idx + 1u != main_light_);
        const float spot_x = use_main ? -2.0f : cos_outer;
        main_shadow_fills_ = main_shadow_fills_ || use_main;
        float layers_bits;
        std::memcpy(&layers_bits, &l.light.layers, 4);
        std::array<double, 3> k{1, 1, 1};
        if (l.light.color_temperature > 0) k = correlated_color_temperature_rgb(static_cast<double>(l.light.color_temperature));
        if (light_scale_.on && idx + 1u == main_light_) for (std::size_t c = 0; c < 3; ++c) k[c] *= static_cast<double>(light_scale_.rgb[c]);
        const float rec[16] = {l.position.x, l.position.y, l.position.z, l.light.range, l.direction.x, l.direction.y, l.direction.z, static_cast<float>(l.light.kind),
                               l.light.color.r * static_cast<float>(k[0]), l.light.color.g * static_cast<float>(k[1]), l.light.color.b * static_cast<float>(k[2]), light_shader_intensity(l.light), spot_x, cos_inner, layers_bits, 0.0f};
        light_records_.insert(light_records_.end(), rec, rec + 16);
        if (stats_.portal_sun_skipped && idx + 1u == main_light_) {
            // Keep the main slot reserved in clusters and the extracted sunlight intact for sky and bounce.
            light_records_[idx * 16u + 11u] = 0;
            light_records_[idx * 16u + 14u] = 0;
        }
    }
    stats_.lights = static_cast<std::uint32_t>(light_records_.size() / 16);
    frame_view_ = view; frame_projection_ = projection;
}

std::uint64_t Renderer::queued_draws_hash() const noexcept {
    if (draws_.empty()) return 0;
    std::uint64_t h = 0xD3A5u;
    for (const QueuedDraw& d : draws_) {
        const DrawParams& p = d.params;
        const std::uint64_t words[] = {p.mesh, p.submesh, p.material, p.layers, static_cast<std::uint64_t>(p.shadow_casting_mode), p.property_block, p.has_bounds ? 1u : 0u, d.first, d.count};
        const float bounds[6] = {p.bounds_min.x, p.bounds_min.y, p.bounds_min.z, p.bounds_max.x, p.bounds_max.y, p.bounds_max.z};
        h = core::xxh64(words, sizeof words, h);
        h = core::xxh64(bounds, sizeof bounds, h);
    }
    h = core::xxh64(draw_worlds_.data(), draw_worlds_.size() * sizeof(Mat4), h);
    return core::xxh64(draw_values_.data(), draw_values_.size() * sizeof(std::uint32_t), h);
}

void Renderer::find_bare_camera(const RenderSettings& settings) {
    camera_bare_ = bare_lists_ = bare_shadows_ = false;
    const std::uint32_t layers = camera_.camera.layers;
    if (!secondary_ || capturing_ || settings.debug_view != 0 || !buckets_.empty() || !ahead_buckets_.empty()) return;
    // a decal mesh is no draw of the camera's lists
    if (layers != 0 && !decal_material_binding_.empty() && std::ranges::any_of(extracted_, [&](const ExtractedInstance& e) { return (e.layers & layers) != 0 && is_decal_mesh(e); })) return;
    camera_bare_ = true;
    for (const std::unique_ptr<RendererFeature>& f : features_) f->left_out = f->left_out || f->needs_renderers();
    // the shafts and the lamps in the fog show the shadows of what stands beside the picture
    const bool medium = frame_override_.active && frame_override_.fog && frame_override_.fog_medium;
    bool shadows = settings.effects.fog && !low_profile_ && !planar_clip_ && !camera_.camera.orthographic && (medium || settings.fog_lights == FogLightsMode::On);
    for (const std::unique_ptr<RendererFeature>& f : features_) if (f->in_picture()) {
        bare_lists_ = bare_lists_ || f->takes_scene_light() != SceneLightNeed::None;
        shadows = shadows || f->takes_scene_light() == SceneLightNeed::Shadows;
    }
    if (!shadows || layers == 0) return;
    bare_shadows_ = casters_on_layers(layers) || !vegetation_caster_boxes_.empty() || !frame_indirect_draws_.empty() ||
                    std::ranges::any_of(procedural_sources_, [&](const ProceduralSource* s) { return s->reaches_shadow_distance(settings); });
}

void Renderer::add_vegetation_buckets(const RenderSettings& settings, const Mat4& view, const Frustum& frustum, std::uint32_t lit_frame) {
    if (!triangle_frame_.prepared) vegetation_draws_.clear();
    vegetation_camera_draws_ = 0;
    vegetation_caster_boxes_.clear();
    vegetation_casts_ = false;
    stats_.vegetation_commands = vegetation_commands_.exchange(0, std::memory_order_relaxed);
    if ((capturing_ && !capture_plants_) || vegetation_source_ == nullptr || frame_world_ == nullptr) return;
    const ProceduralView pv{*frame_world_, settings, camera_, view, raster_projection_, settings.width, settings.height, frame_, history(), nullptr, cull_projection_, frame_cut_, capturing_};
    if (!triangle_frame_.prepared) vegetation_source_->collect(*this, pv, vegetation_draws_);
    const std::size_t camera = vegetation_draws_.size();
    vegetation_camera_draws_ = camera;
    if (settings.shadows && (settings.effects.shadows || (history() && overhead_request_.active))) { vegetation_source_->collect_casters(*this, pv, vegetation_caster_boxes_); vegetation_casts_ = true; }
    const auto draws = [&](const VegetationDraw& d) {
        const GpuMesh* mesh = meshes_->mesh(d.mesh);
        return mesh != nullptr && d.lod < mesh->lods.size() && materials_->record(d.material) != nullptr && d.buffer.valid() && !d.keys.empty() && (!settings.frustum_culling || frustum.intersects_box(d.lo, d.hi));
    };
    if (makes_side_by_side()) {
        std::vector<std::uint32_t> drawn;
        for (std::size_t i = 0; i < camera; ++i) if (draws(vegetation_draws_[i])) drawn.push_back(vegetation_draws_[i].material);
        make_graph_programs(std::move(drawn));
    }
    for (std::size_t i = 0; i < camera; ++i) {
        const VegetationDraw& d = vegetation_draws_[i];
        if (!draws(d)) continue;
        const GpuMaterial* rec = materials_->record(d.material);
        Bucket b;
        b.mesh = d.mesh; b.lod = d.lod; b.material = d.material; b.shader = std::string(materials_->shader_of(d.material));
        b.double_sided = materials_->double_sided(d.material);
        b.window = materials_->window(d.material);
        b.program = material_program(b.shader);
        b.render_state = make_render_state(material_render_state(*rec)); b.variant = rec->variant; b.queue = rec->queue != 0 ? rec->queue : 2000u; b.record = rec->extension;
        b.variant = lit_bucket_variant(b.program, b.variant, lit_frame, settings, *rec, false);
        b.debug_group = stage_group(b.program, b.variant, b.transparent, settings, forward_samples(settings, camera_.camera));
        b.procedural = true;
        b.draw_buffer = d.buffer; b.draw_base = d.list_word; b.draw_stride = d.words;
        b.vegetation = static_cast<std::uint32_t>(i);
        b.sort_class = 1; b.sort_index = 0x80000000u + static_cast<std::uint32_t>(i);
        buckets_.push_back(std::move(b));
        ++stats_.vegetation_draws;
    }
}

void Renderer::draw_vegetation(r::CommandList& list, const Bucket& b, GpuDrawPush push, bool count) const {
    if (b.vegetation >= vegetation_draws_.size()) return;
    const VegetationDraw& d = vegetation_draws_[b.vegetation];
    const r::Capabilities& caps = device_.capabilities();
    const auto bind = [&](std::uint32_t mesh, std::uint32_t level) {
        const GpuMesh* m = meshes_->mesh(mesh);
        if (m == nullptr || level >= m->lods.size()) return false;
        const GpuLod& lod = m->lods[level];
        if (lod.page != 0xFFFFFFFFu) {
            list.set_vertex_buffer(0, meshes_->page(lod.page), 0);
            if (b.layout != 0) list.set_vertex_buffer(1, default_vertex_, 0);
            list.set_index_buffer(meshes_->page(lod.page), lod.index_type, 0);
        } else {
            bind_mesh_streams(list, b, lod);
        }
        return true;
    };
    if (d.records.valid() && (caps.draw_count || (caps.indirect_draws && caps.base_instance))) {
        if (!bind(d.mesh, d.lod)) return;
        push.instance_base = 0;
        list.push_constants(push_bytes(push));
        if (caps.draw_count) {
            list.draw_indexed_indirect_count(d.records, d.first, d.records, d.range_offset, d.max_draws);
            if (count) vegetation_commands_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // without draw counts: each key's record by itself, its indexed arguments from the record's second word
        for (std::uint32_t k = 0; k < d.max_draws; ++k) {
            list.draw_indexed_indirect(d.records, static_cast<std::uint64_t>(d.first + k) * sizeof(r::DrawCountRecord) + 4u, 1, sizeof(r::DrawCountRecord));
            if (count) vegetation_commands_.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    // GL: no base instance and no count form; the CPU stage's counts, one instanced draw a key, its first instance in word 0
    if (!d.counts_known) return;
    for (const VegetationKey& k : d.keys) {
        const GpuMesh* m = meshes_->mesh(k.mesh);
        if (k.count == 0 || m == nullptr || k.lod >= m->lods.size()) continue;
        bind_mesh_streams(list, b, m->lods[k.lod]);
        push.instance_base = k.first;
        list.push_constants(push_bytes(push));
        list.draw_indexed(m->lods[k.lod].index_count, k.count, 0, 0, 0);
        if (count) vegetation_commands_.fetch_add(1, std::memory_order_relaxed);
    }
}

bool Renderer::prepass_follows_time() const noexcept {
    if (vegetation_source_ != nullptr && stats_.vegetation_draws != 0 && vegetation_source_->sways(*this)) return true;
    for (const Bucket& b : buckets_) {
        if (b.outline || !material_takes_depth_normals(b.program, b.transparent, b.queue, materials_->depth_normals(b.material))) continue;
        const std::uint32_t needs = program_requirements(b.program);
        if ((needs & shadergraph::kNeedsTime) != 0 || ((needs & shadergraph::kNeedsGlobals) != 0 && materials_->globals_step())) return true;
        if (const GpuMaterial* rec = materials_->record(b.material); rec != nullptr && rec->sways() && scene_wind().speed > 0.0f) return true;
    }
    return false;
}

void Renderer::resolve_main_light() noexcept {
    const ExtractedEnvironment& env = extractor_.environment;
    const std::uint64_t sun_id = sun_entity_ != 0 ? sun_entity_ : env.valid ? env.environment.sun.id : 0u;
    const std::uint32_t limit = static_cast<std::uint32_t>(std::min<std::size_t>(lights_.size(), 1024u));
    std::uint32_t best = 0;
    float best_intensity = -1;
    for (std::uint32_t i = 0; i < limit; ++i) {
        const ExtractedLight& l = lights_[i];
        if (l.light.kind != LightKind::Directional) continue;
        if (sun_id != 0) { if (l.entity == sun_id) { best = i + 1; break; } continue; }
        if (l.light.intensity > best_intensity) { best_intensity = l.light.intensity; best = i + 1; }
    }
    main_light_ = best;
}

bool Renderer::cloud_shadow_capable(const r::Device& device) noexcept {
    return device.capabilities().binding != r::BindingModel::TextureSlots && device.supports_format(r::Format::R16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled);
}

void Renderer::fill_camera_block(const RenderSettings& settings, std::uint32_t sprite_lights, std::uint32_t sprite_edges) {
    const Mat4& view = frame_view_;
    const Mat4& projection = frame_projection_;
    const Mat4 vp = projection * view;
    // camera block
    const Mat4 raster_vp = raster_projection_ * view;
    CameraBlock cb{};
    std::memcpy(cb.view, view.m, 64); std::memcpy(cb.projection, raster_projection_.m, 64); std::memcpy(cb.view_projection, raster_vp.m, 64);
    const schema::Vec3 cam_pos = camera_.world.transform_point({0, 0, 0});
    cb.position[0] = cam_pos.x; cb.position[1] = cam_pos.y; cb.position[2] = cam_pos.z; cb.position[3] = frame_pre_exposure_;
    cb.viewport[0] = static_cast<float>(settings.width); cb.viewport[1] = static_cast<float>(settings.height); cb.viewport[2] = camera_.camera.near_plane; cb.viewport[3] = camera_.camera.far_plane;
    cb.cluster[0] = static_cast<float>(settings.cluster_x); cb.cluster[1] = static_cast<float>(settings.cluster_y); cb.cluster[2] = static_cast<float>(settings.cluster_z); cb.cluster[3] = frame_jittered_ ? 1.0f : 0.0f;
    cb.jitter[0] = frame_jitter_.ndc[0]; cb.jitter[1] = frame_jitter_.ndc[1]; cb.jitter[2] = frame_temporal_ ? temporal_fade_phase(frame_jitter_) : 0.0f;
    cb.jitter[3] = device_.capabilities().independent_blend ? 1.0f : 0.0f;
    cb.light_count = stats_.lights; cb.layers = camera_.camera.layers;
    std::memcpy(cb.shadow_level_ends, shadow_level_ends_, 16);
    cb.shadow_params[0] = static_cast<float>(shadow_atlas_size_); cb.shadow_params[1] = shadow_near_program_ != nullptr && shadow_near_.valid() ? static_cast<float>(device_.bindless_index(shadow_near_)) + 1.0f : 0.0f; cb.shadow_params[2] = hlod_cell_size_ > 0 ? hlod_cell_size_ : settings.hlod_cell_size; cb.shadow_params[3] = settings.shadows && !shadow_views_.empty() ? 1.0f : 0.0f;
    cb.shadow_atlas = shadow_atlas_index_; cb.shadow_sampler = shadow_sampler_index_;
    cb.local_shadows[0] = local_shadow_atlas_.valid() ? local_shadow_atlas_index_ : shadow_atlas_index_; cb.local_shadows[1] = local_shadow_atlas_size_;
    cb.local_shadows[2] = std::bit_cast<std::uint32_t>(ao_max_distance_);
    cb.debug_view = shader_debug_view(settings);
    cb.frame = frame_;
    cb.dither_texture = settings.lod_dither_blue_noise ? lod_blue_noise_index_ : bayer_index_;
    cb.dither_sampler = sampler_index(false, true);
    cb.dither_inv_size = settings.lod_dither_blue_noise ? 1.0f / 64.0f : 1.0f / 8.0f;
    cb.env_sh = device_.bindless_index(env_sh_[env_front_]);
    std::memcpy(cb.ambient_sh, ambient_sh_, sizeof cb.ambient_sh);
    if (light_scale_.on) {
        // the ambient probe as seven rows: constant and linear per channel, quadratic per channel, the last band
        for (int row = 0; row < 6; ++row) for (float& v : cb.ambient_sh[row]) v *= light_scale_.rgb[static_cast<std::size_t>(row % 3)];
        for (std::size_t c = 0; c < 3; ++c) cb.ambient_sh[6][c] *= light_scale_.rgb[c];
    }
    std::memcpy(cb.env_mip, env_mip_, sizeof cb.env_mip);
    std::memcpy(cb.fog_color, env_fog_color_, 16);
    if (env_fog_lit_) for (std::size_t c = 0; c < 3; ++c) {
        // a white surface facing the directional lights shows `suns`, the fog scatters a quarter of it into every direction
        float suns = 0;
        for (std::size_t i = 0; i < lights_.size() && i * 16 + 16 <= light_records_.size(); ++i)
            if (lights_[i].light.kind == LightKind::Directional) suns += light_records_[i * 16 + 8 + c] * light_shader_intensity(lights_[i].light);
        const float ambient = std::max(cb.ambient_sh[c][3] + cb.ambient_sh[c + 3][2] / 3.0f, 0.0f);  // the probe's mean over all directions
        cb.fog_color[c] = env_fog_albedo_[c] * (0.25f * suns + ambient);
    }
    std::memcpy(cb.fog_params, env_fog_params_, 16);
    cb.env_reflection = device_.bindless_index(env_atlas_[env_front_]);
    cb.env_mips = env_mips_;
    cb.env_intensity = light_scale_.on ? env_intensity_ * (light_scale_.rgb[0] + light_scale_.rgb[1] + light_scale_.rgb[2]) / 3 : env_intensity_;
    cb.fog_mode = env_fog_mode_;
    std::memcpy(cb.fog_air, env_fog_air_, 16);
    std::memcpy(cb.fog_heights, env_fog_heights_, 16);
    std::memcpy(cb.fog_sky_sun, env_fog_sky_sun_, 16);
    std::memcpy(cb.fog_layer, env_fog_layer_, 12);
    cb.fog_layer[3] = std::bit_cast<float>(light_arrays_word_);
    cb.fog_sky_view = env_fog_sky_view_;
    cb.fog_sky_sampler = sampler_index(true, false);
    cb.fog_zone_count = env_fog_mode_ == 4 ? env_fog_zone_count_ : 0u;
    cb.fog_zone_base = env_fog_zone_base_;
    std::memcpy(cb.fog_zones, env_fog_mode_ == 4 ? env_fog_zones_ : frame_override_.fog_zones, sizeof cb.fog_zones);  // the wetness blends them without the fog too
    for (WeatherZoneGpu& z : cb.fog_zones) { z.centre[0] -= render_origin_.x; z.centre[2] -= render_origin_.z; }  // heights stay the world's
    for (std::uint32_t i = 0; i < cb.fog_zone_count; ++i) cb.fog_zones[i].centre[1] += static_cast<float>(scene_origin_flat_.y);
    cb.render_origin[0] = render_origin_.x; cb.render_origin[1] = render_origin_.y; cb.render_origin[2] = render_origin_.z;
    const core::Vec3d world_origin = world_origin_double();
    cb.world_origin[0] = static_cast<float>(world_origin.x); cb.world_origin[1] = static_cast<float>(world_origin.y); cb.world_origin[2] = static_cast<float>(world_origin.z); cb.world_origin[3] = 0.0f;
    cb.gather[1] = gather_result_ == 0xFFFFFFFFu ? 0u : sampler_index(false, false);
    cb.gather[0] = gather_result_;
    // cells lit for the reflections' rays alone leave the surfaces as they are
    if (scene_clipmap_) cb.gather[2] = scene_clipmap_->lookup(render_origin_, cb.clipmap, settings.gi_bounce != GiBounce::Off);
    reflection_camera_words(cb.reflections, cb.reflections_glass);
    if (planar_clip_) std::memcpy(cb.fog_plane, &planar_fog_, sizeof cb.fog_plane);
    cb.gather[3] = settings.gi_bounce == GiBounce::Vertex ? 1u : 0u;
    if (settings.scene_clipmap != SceneClipmapTier::Off && !dynamic_gi_on(settings)) cb.clipmap.header[3] |= kClipmapNoGiHemisphere;
    cb.terrain_sample[0] = settings.terrain_sample != TerrainSample::Off ? terrain_sample_buffer() : 0u;
    cb.local_shadows[3] = sprite_lights | sprite_edges << 16u;
    texture_lod_bias_ = capturing_ ? 0.0f : mip_bias_of(settings, frame_temporal_, frame_upscaler_);
    cb.texture_lod[0] = texture_lod_bias_; cb.texture_lod[1] = std::exp2(texture_lod_bias_);
    if (history()) {
        stats_.texture_lod_bias = texture_lod_bias_;
        mip_demand_ = static_cast<float>(settings.width) / static_cast<float>(std::max(1u, unscaled_width(settings))) / cb.texture_lod[1];
    }
    fill_shore_surf(water_frame_, render_origin_, cb);
    if (snow_frame()) fill_lying_snow(frame_override_.snow, world_origin, cb);
    fill_rain_rings(frame_override_.rain_rings, settings.time_seconds, world_origin, cb);
    fill_wetness(frame_override_.wet, cb);
    RainShowers showers = frame_override_.showers;
    if (!settings.effects.precipitation) showers.from_clouds = 0;  // no shower stands in the distance
    fill_showers(showers, world_origin_double(), sampler_index(true, false), cb);
    if (covers_frame() && overhead_.valid && device_.capabilities().binding != r::BindingModel::TextureSlots) fill_covers(overhead_, render_origin_, shadow_sampler_index_, cb);
    else cb.overhead_map[0] = 0xFFFFFFFFu;
    if (settings.specular_aa) { cb.surf_place[2] = kSpecularAaVariance; cb.surf_place[3] = kSpecularAaLimit; }
    if (!capturing_ && !planar_clip_) fill_underwater(water_frame_.under, render_origin_, cb);  // a probe's faces are not in the main camera's water
    if (const auto tw_slot = materials_->find_global_slot("_TreeWind", 1)) {
        cb.terrain_sample[1] = *tw_slot + 1u;
        if (const auto tm_slot = materials_->find_global_slot("_TreeWindMatrices", 18)) {
            cb.terrain_sample[2] = *tm_slot + 1u;
        }
    }
    cb.env_sampler = sampler_index(true, false);
    cb.probe_atlas = device_.bindless_index(probe_atlas_tex_);
    cb.probe_count = capturing_ ? 0u : static_cast<std::uint32_t>(probe_records_.size());
    if (wet_frame() && !water_frame_.banks.empty()) {
        cb.banks[0] = cb.probe_count + static_cast<std::uint32_t>(extractor_.ambient.size());
        cb.banks[1] = static_cast<std::uint32_t>(water_frame_.banks.size());
        std::memcpy(cb.bank_dry, water_frame_.dry.at, sizeof cb.bank_dry);
        if (water_frame_.bank_index) {
            cb.bank_dry[0] = (cb.banks[0] + cb.banks[1]) * static_cast<std::uint32_t>(sizeof(WaterBank) / 16u);
            cb.bank_dry[1] = cb.bank_dry[0] + static_cast<std::uint32_t>(water_frame_.bank_index->size() / 16u);
        }
        water_frame_.dry.place(render_origin_, cb.bank_dry_place);
    }
    const std::size_t shadow_views = shadow_records_.size() / kShadowRecordFloats;  // the frame buffer holds at least one record
    cb.shadow_last[0] = shadow_views == 0 ? 0u : static_cast<std::uint32_t>(shadow_views - 1);
    cb.shadow_last[1] = settings.debug_view == kSunCacheDebugView ? sun_cache_debug_word() : 0u;
    cb.shadow_last[2] = frame_scene_hdr_ ? 0u : static_cast<std::uint32_t>(frame_ldr_tonemap_);
    cb.shadow_last[3] = main_light_ != 0u && main_shadow_fills_ ? 1u : 0u;
    cb.probe_flags = capturing_ ? 0u : (settings.reflection_probe_blending ? 1u : 0u) | (settings.reflection_probe_box_projection ? 2u : 0u) | (settings.reflection_probe_rotation ? 4u : 0u) | (reads_history() ? 8u : 0u);
    cb.main_light = main_light_;
    {
        const float inv_h = env_fog_linear_[0];
        const float k = (cb.main_light != 0u && env_fog_linear_[1] > 0.0f) ? env_fog_linear_[1] : 0.0f;
        const float g = env_fog_linear_[2];
        const float one_minus_g = 1.0f - g;
        cb.fog_linear[0] = inv_h;
        cb.fog_linear[1] = k;
        cb.fog_linear[2] = g;
        cb.fog_linear[3] = one_minus_g * one_minus_g;
        cb.fog_sun_dir[0] = 0.0f; cb.fog_sun_dir[1] = 1.0f; cb.fog_sun_dir[2] = 0.0f; cb.fog_sun_dir[3] = env_fog_linear_[3];
        cb.fog_sun_color[0] = env_fog_color_[0]; cb.fog_sun_color[1] = env_fog_color_[1]; cb.fog_sun_color[2] = env_fog_color_[2]; cb.fog_sun_color[3] = 0.0f;
        if (k > 0.0f) {
            const std::size_t off = static_cast<std::size_t>(cb.main_light - 1u) * 16u;
            if (off + 11u <= light_records_.size()) {
                const float dx = -light_records_[off + 4], dy = -light_records_[off + 5], dz = -light_records_[off + 6];
                const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (len > 1e-6f) { cb.fog_sun_dir[0] = dx / len; cb.fog_sun_dir[1] = dy / len; cb.fog_sun_dir[2] = dz / len; }
                const float sr = light_records_[off + 8], sg = light_records_[off + 9], sb = light_records_[off + 10];
                const float luma = 0.2126f * sr + 0.7152f * sg + 0.0722f * sb;
                const float tr = luma > 1e-6f ? sr / luma : 1.0f;
                const float tg = luma > 1e-6f ? sg / luma : 1.0f;
                const float tb = luma > 1e-6f ? sb / luma : 1.0f;
                const float scale = 1.0f + k;
                cb.fog_sun_color[0] = scale * env_fog_color_[0] * tr;
                cb.fog_sun_color[1] = scale * env_fog_color_[1] * tg;
                cb.fog_sun_color[2] = scale * env_fog_color_[2] * tb;
            }
        }
    }
    decal_camera_indices(cb.decal_dbuffer);
    {
        // _Time, _SinTime, _CosTime, unity_DeltaTime; the delta is the step since the last frame with another time.
        ShaderClock unchanged = shader_clock_;
        const double seconds = settings.effects.motion ? settings.time_seconds : 0.0;
        const ShaderTime st = reference_frame_ ? (has_prev_camera_ ? frame_shader_time_ : unchanged.advance(seconds, settings.shader_time_period))
                                               : shader_clock_.advance(seconds, settings.shader_time_period);
        std::memcpy(cb.clock, st.clock, 16);
        const ShaderTime previous = !has_prev_camera_ ? st : reference_frame_ ? frame_prev_shader_time_ : frame_shader_time_;
        if (has_prev_camera_ && motion()) {
            std::memcpy(cb.prev_time, previous.time, 16);
            std::memcpy(cb.prev_sin_time, previous.sin_time, 16);
            std::memcpy(cb.prev_cos_time, previous.cos_time, 16);
        }
        if (reference_frame_) std::memcpy(cb.prev_clock, has_prev_camera_ ? frame_prev_clock_ : st.clock, 16);
        else std::memcpy(cb.prev_clock, has_prev_camera_ && motion() ? prev_clock_ : st.clock, 16);
        if (history()) { std::memcpy(prev_clock_, st.clock, 16); std::memcpy(frame_prev_clock_, cb.prev_clock, 16); frame_prev_shader_time_ = previous; frame_shader_time_ = st; }
        const SceneWind w = scene_wind();
        float wind[4] = {w.velocity[0], 0.0f, w.velocity[2], w.speed};
        if (reference_frame_ && has_prev_camera_) std::memcpy(wind, frame_wind_, 16);
        std::memcpy(cb.wind, wind, 16);
        if (reference_frame_) std::memcpy(cb.prev_wind, has_prev_camera_ ? frame_prev_wind_ : wind, 16);
        else std::memcpy(cb.prev_wind, has_prev_camera_ && motion() ? prev_wind_ : wind, 16);
        const weather::GustField gusts = reference_frame_ && has_prev_camera_ ? frame_gusts_ : frame_override_.wind ? frame_override_.gusts : weather::GustField{};
        const weather::GustField gusts_before = reference_frame_ ? (has_prev_camera_ ? frame_prev_gusts_ : gusts) : has_prev_camera_ && motion() ? prev_gusts_ : gusts;
        fill_gusts(gusts, gusts_before, frame_override_.gust_ground, render_origin_, cb);
        float way[4];
        shader_clock_split(scene_wind_way(frame_override_, seconds), way);
        if (reference_frame_ && has_prev_camera_) std::memcpy(way, frame_wind_way_, 16);
        std::memcpy(cb.wind_way, way, 16);
        std::memcpy(cb.prev_wind_way, !has_prev_camera_ ? way : reference_frame_ ? frame_prev_wind_way_ : motion() ? prev_wind_way_ : way, 16);
        if (history()) {
            std::memcpy(prev_wind_way_, way, 16); std::memcpy(frame_prev_wind_way_, cb.prev_wind_way, 16); std::memcpy(frame_wind_way_, way, 16);
            std::memcpy(prev_wind_, wind, 16); std::memcpy(frame_prev_wind_, cb.prev_wind, 16); std::memcpy(frame_wind_, wind, 16);
            prev_gusts_ = frame_gusts_ = gusts; frame_prev_gusts_ = gusts_before;
        }
        std::memcpy(cb.time, st.time, 16);
        std::memcpy(cb.sin_time, st.sin_time, 16);
        std::memcpy(cb.cos_time, st.cos_time, 16);
        std::memcpy(cb.delta_time, st.delta_time, 16);
    }
    {
        const float reach = std::min(camera_.camera.far_plane, settings.shadow_distance);
        const float border = settings.sun_shadows == SunShadows::Floor ? std::max(settings.shadow_fade, kSunShadowFloorFade) : settings.shadow_fade;
        float width = reach * border;
        for (const ShadowView& level : shadow_views_) {
            if (level.kind == 0) width = std::max(width, level.texel_world);
        }
        // The shaft slices read these endpoints in squared units, the surfaces in metres.
        const float start = std::max(0.0f, reach - width);
        const float span = (reach - start) * (reach + start);
        cb.shadow_fade_scale = span > 0 ? 1.0f / span : 0.0f;
        cb.shadow_fade_bias = span > 0 ? -start * start / span : 1.0f;
    }
    if (!reference_frame_ || !has_prev_camera_) {
        // a reference frame keeps the last frame camera frame's: the history it reads
        frame_prev_view_projection_ = has_prev_camera_ && motion() ? prev_view_projection_ : vp;
        frame_previous_jitter_ = has_prev_camera_ && motion() ? prev_jitter_ : frame_jitter_;
        if (!has_prev_camera_ || !motion()) frame_prev_raster_view_projection_ = frame_jittered_ ? with_jitter(projection, frame_jitter_.ndc) * view : vp;
        else frame_prev_raster_view_projection_ = prev_jittered_ ? with_jitter(prev_view_projection_, prev_jitter_.ndc) : prev_view_projection_;
    }
    std::memcpy(cb.prev_view_projection, frame_prev_view_projection_.m, 64);
    if (motion() && !(reference_frame_ && has_prev_camera_)) {  // a frame drawn again hands nothing on
        prev_view_projection_ = vp; has_prev_camera_ = true;
        prev_jitter_ = frame_jitter_; prev_jittered_ = frame_jittered_;
        settle_temporal();
    }
    if (contact_shadows_) {
        const bool skin_changed = skin_pose_hash_ != prev_skin_pose_hash_;
        const std::uint64_t draws_hash = core::hash_combine(queued_draws_hash(), forward_samples(settings, camera_.camera) > 1u ? 1u : 0u);
        const bool content_changed = extractor_.world_changed() || extract_rebuilt_ || !presented_index_.empty() || !frame_indirect_draws_.empty() || skin_changed ||
                                     draws_hash != prev_draws_hash_ || prepass_follows_time();
        contact_shadows_->prepare(*this, settings, lights_, stats_.portal_sun_skipped ? 0u : main_light_, view, projection, frame_prev_view_projection_, raster_projection_, frame_prev_raster_view_projection_, camera_, frame_world_ != nullptr ? frame_world_->id() : 0ull, frame_, reads_history(), capturing_ || camera_bare_, content_changed, history());
        if (history()) { prev_skin_pose_hash_ = skin_pose_hash_; prev_draws_hash_ = draws_hash; extract_rebuilt_ = false; }
        cb.contact_shadows = contact_shadows_->camera_block();
    }
    // every camera's frame, a capture's too: the sun's pass and the screen occlusion's read both go by it
    cb.sun_visibility[3] = forward_samples(settings, camera_.camera);
    sun_visibility_prepare(settings, cb.sun_visibility, cb.visibility, cb.clipmap.header[0] != 0);
    if (cloud_shadow_.texture.valid()) {
        cb.cloud_shadow[0] = cloud_shadow_.lights ? device_.bindless_index(cloud_shadow_.texture) + 1u : 0u;
        cb.cloud_shadow[1] = sampler_index(true, false);
        std::memcpy(cb.cloud_shadow_map, cloud_shadow_.map, sizeof cb.cloud_shadow_map);
        std::memcpy(cb.cloud_shadow_sun, cloud_shadow_.sun, sizeof cb.cloud_shadow_sun);
        std::memcpy(cb.cloud_shadow_shell, cloud_shadow_.shell, sizeof cb.cloud_shadow_shell);
        if (const std::uint32_t last = cloud_shadow_.last.valid() ? device_.bindless_index(cloud_shadow_.last) + 1u : 0u; last != 0 && last <= 0xFFFFu) {
            cb.cloud_shadow[2] = last | static_cast<std::uint32_t>(std::clamp(cloud_shadow_.share, 0.0f, 1.0f) * 65535.0f + 0.5f) << 16;
            const auto eighths = [&](int k) { return static_cast<std::uint32_t>(static_cast<std::uint16_t>(static_cast<std::int16_t>(std::clamp(std::round((cloud_shadow_.last_centre[k] - cloud_shadow_.map[k]) * 8.0f), -32768.0f, 32767.0f)))); };
            cb.cloud_shadow[3] = eighths(0) | eighths(1) << 16;
        }
    }
    light_shafts_prepare(settings, cb.light_shafts);
    fog_lights_prepare(settings, cb.light_shafts);
    cb.light_shafts.range[3] = capturing_ || low_profile_ || env_fog_mode_ != 4 || camera_.camera.orthographic ? 0.0f : static_cast<float>(frame_override_.mist_volume);
    camera_block_.assign(reinterpret_cast<const float*>(&cb), reinterpret_cast<const float*>(&cb) + sizeof(CameraBlock) / 4);
}

// A material draw's camera: the given view-projection, no lights, shadows, fog, probes or decals; the environment's ambient and reflection.
std::vector<float> Renderer::target_camera_block(const Mat4& view_projection, std::uint32_t width, std::uint32_t height) {
    CameraBlock cb{};
    const Mat4 identity;
    std::memcpy(cb.view, identity.m, 64); std::memcpy(cb.projection, view_projection.m, 64); std::memcpy(cb.view_projection, view_projection.m, 64);
    std::memcpy(cb.prev_view_projection, view_projection.m, 64);
    cb.position[3] = 1.0f;
    cb.viewport[0] = static_cast<float>(width); cb.viewport[1] = static_cast<float>(height); cb.viewport[2] = 0.3f; cb.viewport[3] = 1000.0f;
    cb.cluster[0] = 1.0f; cb.cluster[1] = 1.0f; cb.cluster[2] = 1.0f;
    cb.layers = 0xFFFFFFFFu;
    cb.shadow_atlas = shadow_atlas_index_; cb.shadow_sampler = shadow_sampler_index_;
    cb.local_shadows[0] = shadow_atlas_index_;
    cb.frame = frame_;
    cb.dither_texture = bayer_index_;
    cb.dither_sampler = sampler_index(false, true);
    cb.dither_inv_size = 1.0f / 8.0f;
    cb.env_sh = device_.bindless_index(env_sh_[env_front_]);
    std::memcpy(cb.ambient_sh, ambient_sh_, sizeof cb.ambient_sh);
    std::memcpy(cb.env_mip, env_mip_, sizeof cb.env_mip);
    cb.env_reflection = device_.bindless_index(env_atlas_[env_front_]);
    cb.env_mips = env_mips_;
    cb.env_intensity = env_intensity_;
    cb.env_sampler = sampler_index(true, false);
    cb.fog_sky_sampler = sampler_index(true, false);
    cb.probe_atlas = device_.bindless_index(probe_atlas_tex_);
    for (std::uint32_t& d : cb.decal_dbuffer) d = 0xFFFFFFFFu;
    cb.gather[0] = cb.reflections[0] = cb.reflections_glass[0] = cb.overhead_map[0] = 0xFFFFFFFFu;
    cb.reflections_glass[3] = 1u;  // the caller supplied a forward matrix for a draw without a depth attachment
    std::memcpy(cb.time, frame_shader_time_.time, 16);
    std::memcpy(cb.sin_time, frame_shader_time_.sin_time, 16);
    std::memcpy(cb.cos_time, frame_shader_time_.cos_time, 16);
    std::memcpy(cb.delta_time, frame_shader_time_.delta_time, 16);
    std::memcpy(cb.clock, frame_shader_time_.clock, 16);
    std::memcpy(cb.prev_clock, frame_shader_time_.clock, 16);
    return std::vector<float>(reinterpret_cast<const float*>(&cb), reinterpret_cast<const float*>(&cb) + sizeof(CameraBlock) / 4);
}

// The low tier's map keys on the sky and on what of the camera block its bake reads: the medium, the zones, the camera among them.
void Renderer::prepare_sky_map() {
    if (!sky_map_active_) return;
    CameraBlock cb;
    std::memcpy(&cb, camera_block_.data(), sizeof cb);
    // the map holds no body: the bodies' and the night sky's slots move with the camera and the time without changing it
    GpuSkyParams keyed = sky_seen_gpu_;
    keyed.flags &= ~static_cast<std::uint32_t>(kSkySunDisc);
    keyed.physical[3][2] = keyed.physical[3][3] = 0;
    for (const int i : {4, 5, 6, 8, 9})
        for (float& v : keyed.physical[i]) v = 0;
    for (float& v : keyed.shape) v = 0;
    keyed.texture[1] = keyed.sampler[1] = 0;
    if ((keyed.flags & kSkyLayerPixels) != 0) {
        // nor the cloud layer: without a cirrus nothing in the map drifts
        for (float& v : keyed.cloud_map) v = 0;
        for (auto& row : keyed.cloud_land) for (float& v : row) v = 0;
        for (const int i : {2, 3, 4, 5}) keyed.texture[i] = keyed.sampler[i] = 0;
        keyed.physical[2][0] = keyed.physical[2][1] = 0;
        for (auto& row : keyed.rain) for (float& v : row) v = 0;
        if (keyed.physical[3][1] <= 0) for (const int i : {1, 2}) for (float& v : keyed.physical[i]) v = 0;
    }
    std::string key(reinterpret_cast<const char*>(&keyed), sizeof keyed);
    auto add = [&key](const void* p, std::size_t n) { key.append(static_cast<const char*>(p), n); };
    // the table's contents: the authored sky's key, a presented sky's steps
    add(&physical_table_key_, sizeof physical_table_key_);
    if (frame_override_.active && frame_override_.sky) add(&frame_override_.sky_key, sizeof frame_override_.sky_key);
    add(&cb.fog_mode, sizeof cb.fog_mode);
    add(cb.fog_color, sizeof cb.fog_color);
    add(cb.render_origin, sizeof cb.render_origin);
    add(cb.world_origin, sizeof cb.world_origin);
    if (cb.fog_mode == 4u) {
        add(cb.fog_air, sizeof cb.fog_air); add(cb.fog_heights, sizeof cb.fog_heights); add(cb.fog_sky_sun, sizeof cb.fog_sky_sun); add(cb.fog_layer, sizeof cb.fog_layer);
        add(&cb.fog_sky_view, sizeof cb.fog_sky_view); add(&cb.fog_zone_count, sizeof cb.fog_zone_count); add(&cb.fog_zone_base, sizeof cb.fog_zone_base);
        const std::uint32_t zones = std::min<std::uint32_t>(cb.fog_zone_count, kWeatherZones);
        add(cb.fog_zones, sizeof(WeatherZoneGpu) * zones);
        if (zones > 0) add(cb.position, 3 * sizeof(float));
    }
    const double shift = std::floor(std::log2(std::max(static_cast<double>(frame_pre_exposure_), 1.0)));
    sky_map_scale_ = static_cast<float>(std::ldexp(1.0, static_cast<int>(std::clamp(shift, 0.0, 24.0))));
    add(&sky_map_scale_, sizeof sky_map_scale_);
    sky_map_pending_ = core::fnv1a64(key);
    if (sky_map_pending_ == 0) sky_map_pending_ = 1;
}

// where the built-in steps lie among the injection points (see Renderer::has_features)
constexpr int kSlotShadows = 50;       // main light shadows at BeforeRenderingShadows
constexpr int kSlotPrePasses = 150;    // depth and depth-normals prepasses at BeforeRenderingPrePasses
constexpr int kSlotOpaques = 250;      // opaques at BeforeRenderingOpaques
constexpr int kSlotSkybox = 350;       // the skybox at BeforeRenderingSkybox
constexpr int kSlotTransparents = 450; // transparents at BeforeRenderingTransparents
constexpr int kSlotLate = 500;         // AfterRenderingTransparents still sees the MSAA target
constexpr int kSlotPost = 550;         // post-processing at BeforeRenderingPostProcessing
constexpr int kSlotReconstructed = static_cast<int>(RenderPassEvent::AfterReconstruction);  // within it, after the resolve or the upscaler

float Renderer::group_height(const ExtractedLodGroup& g, const RenderSettings& settings, const schema::Vec3& eye, float tan_half) const {
    const schema::Vec3 c = group_point(g);
    const float scale = group_scale(g);
    const schema::Vec3 cam = g.group.cross_fade && settings.lod_cross_fade && !g.group.animate_cross_fade ? eye : level_eye(eye);  // a fade band follows the camera itself
    const float dist = std::max(0.001f, std::sqrt((c.x - cam.x) * (c.x - cam.x) + (c.y - cam.y) * (c.y - cam.y) + (c.z - cam.z) * (c.z - cam.z)));
    return (camera_.camera.orthographic ? g.group.size * scale / (2 * camera_.camera.ortho_size) : g.group.size * scale / (2 * dist * tan_half)) * std::pow(2.0f, settings.lod_bias);
}

float Renderer::budget_height(const ExtractedLodGroup& g, float height, unsigned step) const {
    if (step == 0 || g.group.levels.empty() || triangle_frame_.heroes.contains(g.entity)) return height;
    if (g.impostor_height > 0) return height / level_error(step);
    const auto& levels = g.group.levels;
    const float low = levels.back().screen_height;
    const float high = levels.size() == 1 ? std::max(1.0f, low * 2) : levels[levels.size() - 2].screen_height;
    const float last = g.group.cross_fade && !g.group.animate_cross_fade ? low + std::clamp(levels.back().fade_width, 0.0f, 1.0f) * (high - low) : low;
    return std::min(height, std::max(last, height / level_error(step)));
}

// The relative screen height of the group (its size over the view height at its distance, times the LOD bias)
// picks the first level whose height it reaches; a cross-fade band at the far end of a level fades it into the next.
Renderer::GroupPick Renderer::pick_group(const ExtractedLodGroup& g, const RenderSettings& settings, const schema::Vec3& eye, float tan_half) {
    const std::size_t count = g.group.levels.size();
    GroupPick pick;
    pick.level = static_cast<std::uint32_t>(count);
    if (count == 0) return pick;
    const float original = group_height(g, settings, eye, tan_half);
    const float height = budget_height(g, original, settings.triangle_budget != 0 ? triangle_frame_.step : 0u);
    if (view_work() && g.impostor_height > 0) {
        const float threshold = std::max(g.impostor_height, g.group.levels.front().screen_height);
        work_->tree_rules[g.entity] = {original >= threshold, height < threshold && original >= threshold};
    }
    // the group's impostor is the level past its last
    if (!(height < g.impostor_height)) for (std::size_t i = 0; i < count; ++i) if (height >= g.group.levels[i].screen_height) { pick.level = static_cast<std::uint32_t>(i); break; }
    if (!cull_->partial_groups.empty()) {
        auto& pending = cull_->partial_groups;
        if (const auto it = pending.find(g.entity); it != pending.end()) {
            auto& state = it->second;
            const auto wanted = pick.level;
            if (wanted < count && state.ready[wanted] != 1) ++stats_.lod_fallback_searches;
            const auto drawn = state.choose(wanted);
            const bool fades = g.group.cross_fade && settings.lod_cross_fade && settings.lod_cross_fade_duration > 0;
            state.wanted = wanted;
            if (history()) {
                const bool arrived = state.changed && drawn < state.drawn && state.drawn < count && state.ready[state.drawn] == 1;
                if (state.drawn != drawn || !fades) {
                    state.previous = arrived && fades && settings.lod_arrival_fade ? state.drawn : cull::kNone;
                    state.start = settings.time_seconds;
                }
                state.changed = false;
                state.drawn = drawn;
                if (drawn != wanted || arrived) group_fade_states_.erase(g.entity);
            }
            if (fades && state.previous < count && state.ready[state.previous] == 1 && drawn == state.drawn) {
                const auto t = static_cast<float>((settings.time_seconds - state.start) / static_cast<double>(settings.lod_cross_fade_duration));
                if (t >= 0 && t < 1) return {drawn, state.previous, std::max(t, 1.0f / 512)};
            }
            if (state.whole && history()) pending.erase(it);
            else if (drawn != wanted) return {drawn, cull::kNone, 0};
        }
    }
    if (g.group.cross_fade && settings.lod_cross_fade) {
        if (g.group.animate_cross_fade) {
            LodFadeState& st = group_fade_states_[g.entity];
            if (std::exchange(st.levels, static_cast<std::uint32_t>(count)) != count) st.current = st.previous = cull::kNone;
            if (history() || st.current == 0xFFFFFFFFu) turn_fade(st, pick.level, !settings.impostor_cross_fade && g.impostor_height > 0 && (st.current >= count || pick.level >= count), settings);
            const float t = fade_part(st, settings);
            if (st.previous != 0xFFFFFFFFu && t >= 0.0f && t < 1.0f) std::tie(pick.level, pick.other, pick.fade) = animated_pair(st.current, st.previous, t);
        } else if (pick.level < count) {
            const bool to_impostor = g.impostor_height > 0 && g.impostor_height >= g.group.levels[pick.level].screen_height;
            const float low = to_impostor ? g.impostor_height : g.group.levels[pick.level].screen_height;
            const float high = pick.level == 0 ? std::max(1.0f, low * 2) : g.group.levels[pick.level - 1].screen_height;
            const float zone = low + std::clamp(g.group.levels[pick.level].fade_width, 0.0f, 1.0f) * (high - low);
            if (height < zone && zone > low && (settings.impostor_cross_fade || !to_impostor)) { pick.other = to_impostor ? static_cast<std::uint32_t>(count) : pick.level + 1; pick.fade = std::clamp((height - low) / (zone - low), 1.0f / 512, 1.0f); }
        }
    }
    if (!cull_->partial_groups.empty() && pick.other < count) {
        const auto it = cull_->partial_groups.find(g.entity);
        if (it != cull_->partial_groups.end() && it->second.ready[pick.other] != 1) {
            pick.other = cull::kNone;
            pick.fade = 0;
        }
    }
    return pick;
}

// The group's reference point at the render origin, rounded as a world matrix moved to the origin rounds it.
schema::Vec3 Renderer::group_point(const ExtractedLodGroup& g) const {
    Mat4 w = g.world;
    if (render_origin_.x != 0 || render_origin_.y != 0 || render_origin_.z != 0) { w.m[12] -= render_origin_.x; w.m[13] -= render_origin_.y; w.m[14] -= render_origin_.z; }
    return w.transform_point(g.group.reference_point);
}
float Renderer::group_scale(const ExtractedLodGroup& g) {
    float scale = 0;
    for (int col = 0; col < 3; ++col) scale = std::max(scale, std::sqrt(g.world.at(0, col) * g.world.at(0, col) + g.world.at(1, col) * g.world.at(1, col) + g.world.at(2, col) * g.world.at(2, col)));
    return scale;
}

bool Renderer::group_member(const ExtractedInstance& e, float& fade) const {
    fade = 0;
    if (!cull_) return true;
    const auto it = cull_->group_index.find(e.lod_group);
    if (it == cull_->group_index.end() || static_cast<std::size_t>(it->second) * 4 + 3 >= cull_->group_words.size()) return true;  // a member of no enabled group draws as a plain renderer
    const std::uint32_t* w = cull_->group_words.data() + static_cast<std::size_t>(it->second) * 4;
    if (w[3] == 0) return true;
    if (e.lod_level == w[0]) { fade = w[1] != 0xFFFFFFFFu ? std::bit_cast<float>(w[2]) : 0.0f; return true; }
    if (e.lod_level == w[1]) { fade = -std::bit_cast<float>(w[2]); return true; }
    return false;
}

// A world switch drops every cache keyed by entity ids (two worlds share ids).
void Renderer::reset_world_state() {
    triangle_frame_ = {};
    triangle_other_ = {};
    ++world_switches_;
    shown_sky_ = 0;
    shadow_fit_far_.clear();
    reset_store();
    sprite_material_warned_.clear();
    impostor_override_warned_.clear();
    lod_fade_states_.clear();
    group_fade_states_.clear();
    fade_stands_ = 0;
    fade_time_ = -1;
    has_prev_camera_ = false;
    reset_skin_history();  // entity ids repeat between worlds
    restart_exposure();    // the probes ask for it before the frame's exposure is resolved
    render_origin_set_ = false;
    shader_clock_ = {};
    origin_watch_.reset();
    origin_world_id_ = 0;
    for (HlodFrame& f : hlod_frames_) f.warned = false;
    hlod_frames_dirty_ = true;
    release_world_probes();
    drop_light_arrays();
    if (scene_clipmap_) scene_clipmap_->reset();
    occlusion_forget_cameras();
}

schema::Vec3 Renderer::next_render_origin(const schema::Vec3& now, const core::Vec3d& scene, const schema::Vec3& camera) noexcept {
    constexpr float g = kRenderOriginGrid;
    // the world's grid point next to a Flat world's origin, seen from it: what repeats over the ground stays put when that moves
    const auto rest = [](double at) { return static_cast<float>(0.0 - std::remainder(at, static_cast<double>(g))); };
    const schema::Vec3 b{rest(scene.x), 0, rest(scene.z)};
    const auto snap = [](float at, float from) { return from + std::round((at - from) / g) * g; };
    const schema::Vec3 kept{snap(now.x, b.x), snap(now.y, b.y), snap(now.z, b.z)};
    if (!std::isfinite(camera.x) || !std::isfinite(camera.y) || !std::isfinite(camera.z)) return kept;
    if (std::fabs(camera.x - kept.x) <= g && std::fabs(camera.y - kept.y) <= g && std::fabs(camera.z - kept.z) <= g) return kept;
    return {snap(camera.x, b.x), snap(camera.y, b.y), snap(camera.z, b.z)};
}

void Renderer::rebase_to_render_origin() {
    // the origin starts at the world's and moves to the camera's nearest grid point once the camera is more than a cell away from it
    if (!render_origin_set_) { render_origin_ = {0, 0, 0}; render_origin_set_ = true; }
    const schema::Vec3 next = next_render_origin(render_origin_, scene_origin_flat_, {camera_.world.m[12], camera_.world.m[13], camera_.world.m[14]});
    if (next.x != render_origin_.x || next.y != render_origin_.y || next.z != render_origin_.z) {
        // the last frame's matrices move with it, so a move of the origin changes no velocity
        const float dx = next.x - render_origin_.x, dy = next.y - render_origin_.y, dz = next.z - render_origin_.z;
        prev_view_projection_ = prev_view_projection_ * Mat4::translation(dx, dy, dz);
        render_origin_ = next;
    }
    frame_indirect_draws_ = indirect_draws_;
    if (awaits_now()) std::erase_if(frame_indirect_draws_, [this](const QueuedIndirect& d) { return draw_waits(d.params, d.world); });
    frame_indirect_slots_.assign(frame_indirect_draws_.size(), 0xFFFFFFFFu);
    frame_indirect_bounds_ = indirect_bounds_;
    const float ox = render_origin_.x, oy = render_origin_.y, oz = render_origin_.z;
    if (ox == 0 && oy == 0 && oz == 0) return;
    auto move = [&](Mat4& m) { m.m[12] -= ox; m.m[13] -= oy; m.m[14] -= oz; };
    auto move_point = [&](schema::Vec3& p) { p.x -= ox; p.y -= oy; p.z -= oz; };
    for (ExtractedInstance& e : extracted_) {
        move(e.world);
        if (e.has_bounds) { move_point(e.bounds_min); move_point(e.bounds_max); }
    }
    for (ExtractedLight& l : lights_) move_point(l.position);
    move(camera_.world);
    for (ExtractedCamera& c : extractor_.cameras) move(c.world);
    for (ExtractedAmbient& a : extractor_.ambient) move_point(a.center);
    for (ExtractedReflectionProbe& rp : extractor_.reflection_probes) { move_point(rp.position); move_point(rp.center); }
    for (ExtractedPlanarProbe& pp : extractor_.planar_probes) move_point(pp.position);
    for (ExtractedDecal& d : extractor_.decals) move(d.world);
    for (ExtractedSortingGroup& sg : extractor_.sorting_groups) move_point(sg.position);
    for (QueuedIndirect& d : frame_indirect_draws_) { move(d.world); if (d.params.has_bounds) { move_point(d.params.bounds_min); move_point(d.params.bounds_max); } }
    for (DrawBounds& b : frame_indirect_bounds_) { move_point(b.min); move_point(b.max); }
}

std::uint32_t Renderer::still_frames() const noexcept {
    std::uint32_t n = 1;
    for (const std::unique_ptr<RendererFeature>& f : features_) if (f->in_picture()) n = std::max(n, f->still_frames());
    if (stats_.final_gather != FinalGather::Off) n = std::max(n, stats_.final_gather == FinalGather::High ? 128u : 192u);
    if (contact_shadows_) n = std::max(n, contact_shadows_->still_frames());
    if (stats_.reflections.tier != ReflectionsTier::Off) n = std::max(n, 32u);
    // a metering camera's still includes its first histogram's readback, which it snaps to
    if (stats_.exposure_auto) n = std::max(n, static_cast<std::uint32_t>(device_.frames_in_flight()) + 1u);
    // the temporal method's still is one turn of its phases
    if (stats_.aa_method == static_cast<std::uint32_t>(AaMethod::Temporal)) n = std::max(n, prev_jitter_.phases);
    if (stats_.upscaler != UpscalerBackend::None) n = std::max(n, upscaler_status_.jitter_phases);
    return n;
}

ExtractedCamera Renderer::upcoming_camera(ecs::World& world, const RenderSettings& settings) const {
    if (settings.view != nullptr) return *settings.view;
    ecs::Query cameras(world, ecs::QueryDesc{{ecs::type_id<Camera>()}, {}, {}, {}, false});
    return upcoming_camera(world, settings, cameras);
}

ExtractedCamera Renderer::upcoming_camera(ecs::World& world, const RenderSettings& settings, ecs::Query& cameras) {
    if (settings.view) return *settings.view;
    ExtractedCamera screen;
    ecs::Entity winner{};
    for (auto& chunk : cameras.chunks()) {
        const auto entries = chunk.get_read<Camera>();
        const auto entities = chunk.entities();
        for (std::uint32_t row = 0; row < chunk.count; ++row) {
            if (!chunk.enabled(row)) continue;
            const auto& c = entries[row];
            const auto id = entities[row].id();
            if (id != settings.frame_camera && (c.target_texture.id || (screen.valid &&
                (screen.entity == settings.frame_camera || c.priority < screen.camera.priority ||
                 (c.priority == screen.camera.priority && id < screen.entity))))) continue;
            screen.camera = c;
            screen.entity = id;
            winner = entities[row];
            screen.valid = true;
        }
    }
    if (screen.valid) {
        screen.world = scene::transforms_scheduled(world) ? scene::world_of(world, winner) : Extractor::world_matrix(world, winner);
        if (const auto* grid = world.get_read<scene::Camera2D>(winner))
            (void)fit_camera_2d(*grid, settings.width, settings.height, screen.camera, screen.world);
    }
    return screen;
}

void Renderer::lower_cameras(const ExtractedCamera& frame_camera, const RenderSettings& settings, PixelRect frame_rect) {
    auto inside = [](const PixelRect& a, const PixelRect& b) { return a.x >= b.x && a.y >= b.y && a.x + a.width <= b.x + b.width && a.y + a.height <= b.y + b.height; };
    lower_.clear();
    if (frame_rect != PixelRect{0, 0, settings.width, settings.height}) {
        for (const ExtractedCamera& c : extractor_.cameras) {
            if (c.camera.target_texture.id != 0 || c.entity == frame_camera.entity) continue;
            const PixelRect r = camera_pixel_rect(c.camera, settings.width, settings.height);
            if (r.width == 0 || r.height == 0 || inside(r, frame_rect)) continue;
            std::erase_if(lower_, [&](const LowerCamera& l) { return inside(l.rect, r); });
            lower_.push_back(LowerCamera{c, r});
        }
    }
}

void Renderer::stream_camera_mips(ecs::World& world, const RenderSettings& settings) {
    mip_upload_ns_ = mip_copy_job_ns_ = 0;
    mip_views_.clear();
    collect_mip_view(world, settings, camera_);
    const auto rect = camera_pixel_rect(camera_.camera, settings.width, settings.height);
    if (rect.width && rect.height && rect != PixelRect{0, 0, settings.width, settings.height}) {
        lower_cameras(camera_, settings, rect);
        for (const auto& other : lower_) collect_mip_view(world, settings, other.camera);
    }
    if (!mip_views_.empty() || textures_->streaming_active()) textures_->stream_views(mip_views_);
}

void Renderer::collect_mip_view(ecs::World& world, const RenderSettings& settings, const ExtractedCamera& eye) {
    const auto* policy = eye.entity ? world.get_read<TextureStreaming>(ecs::Entity::from_id(eye.entity)) : nullptr;
    if (!policy || !policy->budget_mib) return;
    JAGE_PROFILE_ZONE("camera-mips", "renderer");
    const auto& cam = eye.camera;
    const auto rect = camera_pixel_rect(cam, unscaled_width(settings), unscaled_height(settings));
    const float height = static_cast<float>(std::max(1u, rect.height));
    const float aspect = cam.aspect > 0 ? cam.aspect : static_cast<float>(std::max(1u, rect.width)) / height;
    const Mat4 view = eye.world.inverse_rigid();
    const Mat4 projection = camera_projection(cam, aspect);
    const auto frustum = Frustum::from(projection * view);
    const bool prior_view = has_prev_camera_ && eye.entity == camera_.entity;
    const auto previous = prior_view ? Frustum::from(prev_view_projection_) : frustum;
    const float scale = height * mip_demand_ * std::abs(projection.m[5]) * std::clamp(policy->texels_per_pixel, 0.25f, 4.0f);
    constexpr auto unseen = 0xffffffffu;
    mip_materials_.clear();
    if (mip_demands_.size() == mip_views_.size()) mip_demands_.emplace_back();
    auto& demands = mip_demands_[mip_views_.size()];
    demands.clear();
    std::uint64_t last_mesh = 0;
    const GpuMesh* mesh = nullptr;
    for (const auto& e : extracted_) {
        if (materials_->texture_sources(e.material).empty()) continue;
        const auto slot = MaterialStore::gpu_index(e.material);
        if (slot >= mip_pixels_.size()) {
            mip_pixels_.resize(slot + 1, unseen);
            mip_priority_.resize(slot + 1);
        }
        auto& pixels = mip_pixels_[slot];
        if (pixels == unseen) {
            mip_materials_.push_back(e.material);
            mip_priority_[slot] = 0;
            pixels = 0;
        }
        if (!(cam.layers & e.layers)) continue;
        if (!mesh || e.mesh_key != last_mesh) {
            last_mesh = e.mesh_key;
            const auto mb = mesh_binding_.find(last_mesh);
            mesh = mb == mesh_binding_.end() ? nullptr : meshes_->mesh(mb->second);
        }
        if (!mesh) continue;
        const auto center = e.world.transform_point(mesh->bounds_center);
        const float radius = mesh->bounds_radius * max_scale(e.world);
        if (!(radius > 0)) continue;
        float outside = radius;
        for (const auto& p : frustum.planes) {
            outside = std::max(outside, -(p[0] * center.x + p[1] * center.y + p[2] * center.z + p[3]));
            if (outside > radius * 3.0f) break;
        }
        if (outside > radius * 3.0f) continue;
        if (outside > radius && prior_view) {
            const schema::Vec3 prior{center.x - render_origin_.x, center.y - render_origin_.y, center.z - render_origin_.z};
            if (previous.contains_sphere(prior, outside - radius * 0.001f)) continue;
        }
        const float gap = std::min(2.0f, (outside - radius) / radius);
        const auto priority = static_cast<std::uint8_t>(255 - core::saturate_cast<int>(std::ceil(127.0f * gap)));
        mip_priority_[slot] = std::max(mip_priority_[slot], priority);
        const float depth = cam.orthographic ? 1.0f : std::max(std::max(0.001f, cam.near_plane), -view.transform_point(center).z);
        const float diameter = radius * scale / depth;
        if (diameter > 0) pixels = std::max(pixels, core::saturate_cast<std::uint32_t>(std::ceil(std::min(65536.0f, diameter))));
    }
    for (auto material : mip_materials_) {
        const auto slot = MaterialStore::gpu_index(material);
        mip_cutouts_.clear();
        materials_->cutout_sources(material, mip_cutouts_);
        for (auto source : materials_->texture_sources(material)) {
            demands.push_back({source, mip_pixels_[slot], mip_priority_[slot]});
            for (const auto mask : mip_cutouts_) if (mask != source) demands.push_back({source, mip_pixels_[slot], mip_priority_[slot], mask});
        }
        mip_pixels_[slot] = unseen;
    }
    mip_views_.push_back({eye.entity, demands, std::uint64_t{std::min(policy->budget_mib, 16384u)} << 20, std::min(policy->keep_frames, 600u)});
}

ViewOverride Renderer::pose_secondary(ecs::World& world, ExtractedCamera& camera, std::uint32_t width, std::uint32_t height, bool consume) const {
    if (!presented_.view) return {};
    const float aspect = camera.camera.aspect > 0 ? camera.camera.aspect : static_cast<float>(width) / static_cast<float>(std::max(1u, height));
    // A view speaks world space, the frame's cameras are relative to the render origin.
    ExtractedCamera posed = camera;
    const auto shift = [&m = posed.world.m](float x, float y, float z) { m[12] += x; m[13] += y; m[14] += z; };
    shift(render_origin_.x, render_origin_.y, render_origin_.z);
    const auto result = presented_.view(world, posed, aspect, false, consume);
    if (result.active) {
        apply_view_2d(world, posed, result);
        shift(-render_origin_.x, -render_origin_.y, -render_origin_.z);
        camera = posed;
    }
    return result;
}

PixelRect Renderer::begin_frame(ecs::World& world, const RenderSettings& settings, std::uint64_t only_target) {
    JAGE_PROFILE_ZONE("begin-frame", "renderer");
    core::ZoneSequence part("assets-release", "renderer");
    ++frame_;
    if (!grading_strips_.empty()) trim_grading_strips(false);
    materials_->begin_water_changes(threaded_pipelines());
    water_unsettled_ = false;
    settle_assets();
    const AssetCounts live = asset_counts();
    if (!core::profile_stream_active()) lists_held_.set(0);
    else if (frame_ % 64 == 2 || lists_held_.bytes() == 0) count_memory();
    core::counter("live-meshes", "renderer", static_cast<std::int64_t>(live.meshes));
    core::counter("live-materials", "renderer", static_cast<std::int64_t>(live.materials));
    core::counter("live-textures", "renderer", static_cast<std::int64_t>(live.textures));
    part.next("frame-buffers-free");
    for (const r::BufferHandle& b : frame_buffers_[frame_ % 3]) device_.destroy(b);  // deferred by the device's frames in flight
    frame_buffers_[frame_ % 3].clear();
    reset_cluster_rings();
    if (texture_readbacks_active_.load(std::memory_order_acquire)) pump_texture_readbacks();
    part.next("uploads");
    for (std::size_t i = camera_graph_count_; i < camera_graphs_.size(); ++i) camera_graphs_[i]->rest();
    camera_graph_count_ = 0;
    further_cameras_ = 0;
    // a copy outside every graph (order_after) orders the next frame's graphs, and each one after until the queue passed it
    for (int q = 0; q < 3; ++q) {
        if (outside_submitted_[q] != 0 && !outside_fresh_[q] && device_.completed_value(static_cast<r::QueueType>(q)) >= outside_submitted_[q]) outside_submitted_[q] = 0;
        outside_fresh_[q] = false;
        camera_submitted_[q] = ordered_after_[q] = outside_submitted_[q];
    }
    // the sources that present the frame (the sky) see the world before its runtime uploads are submitted; they queue the frame's decals
    queued_decals_.clear();
    if (const scene::SceneOrigin* so = scene::find_scene_origin(world); so != nullptr && so->space == scene::WorldSpace::Flat) {
        scene_origin_flat_ = so->ecef;
    } else {
        scene_origin_flat_ = {};
    }
    terrain_sample_wanted_ = false;
    for (ProceduralSource* s : procedural_sources_) s->begin_frame(*this, world, settings);
    sync_runtime_assets();
    meshes_->pool_collect();
    submit_uploads();
    part.next("extract");
    extractor_.set_mesh_parts(&mesh_parts_, mesh_parts_version_);
    sync_runtime_sprites();
    ensure_sprite_assets();
    extractor_.set_sprite_bindings(&sprite_bindings_, sprite_version_, kSpriteQuadMeshId, kSpriteGridMeshId, kSpriteMaterialId, kSpriteMaskMaterialId);
    extractor_.set_sorting_layers(&sprite_settings_);
    extractor_.set_impostors(settings.impostors ? &impostor_spheres_ : nullptr, impostor_serial_, kImpostorQuadMeshId);
    presented_ = presentation_source_ ? presentation_source_(world) : PresentedFrame{};
    extractor_.set_presented_hidden(presented_.hidden);
    extractor_.set_presented_worlds(presented_.worlds);
    {
        extract_held_snapshot_.clear();
        const std::uint64_t hv = hold_version_.load(std::memory_order_acquire);
        if (held_count_.load(std::memory_order_acquire) != 0) {
            const std::lock_guard lock(held_mutex_);
            if (const auto it = held_by_world_.find(world.id()); it != held_by_world_.end()) extract_held_snapshot_ = it->second;
        }
        extractor_.set_held_entities(extract_held_snapshot_.empty() ? nullptr : &extract_held_snapshot_, hv);
        extractor_.set_held_parts(held_parts_world_ == world.id() ? std::span<const HeldPart>(held_parts_) : std::span<const HeldPart>());
    }
    const bool awaiting = awaits_now();
    extractor_.set_asset_gate(awaiting ? &await_gate_ : nullptr, binding_serial_ + await_version_.load(std::memory_order_acquire));
    stats_.extract = extractor_.extract(world, extracted_, lights_, camera_, false);
    extractor_.set_presented_worlds(nullptr);
    extract_rebuilt_ = extract_rebuilt_ || stats_.extract.rebuilt_chunks > 0;
    ask_unbound_sprites(awaiting);
    ask_unbound_scenery();
    hand_new_awaits();
    part.next("frame-draws");
    report_short_renderers(world);
    report_sprite_rows(world);
    apply_frame_override(settings);
    if (extractor_.world_changed()) reset_world_state();
    part.next("scene-origin");
    follow_scene_origin(world);
    part.next("draws-append");
    append_draws();
    part.next("instance-materials");
    resolve_instance_materials();
    part.next("hlod-proxies");
    const std::int64_t hlod_start = platform::monotonic_ns();
    apply_streamed_hlod();
    append_hlod_proxies();
    hlod_begin_ns_ = platform::monotonic_ns() - hlod_start;
    part.next("frame-camera");
    fit_views_2d(world, settings);
    if (settings.frame_camera != 0) for (const ExtractedCamera& c : extractor_.cameras) if (c.entity == settings.frame_camera) camera_ = c;
    if (settings.view != nullptr) camera_ = *settings.view;
    screen_camera_ = camera_.valid;
    if (!camera_.valid) { camera_.camera = Camera{}; camera_.world = Mat4::translation(0, 1, 5); camera_.valid = true; }
    view_override_ = {};
    if (!settings.view && presented_.view) {
        view_override_ = presented_.view(world, camera_, camera_aspect(camera_.camera, settings.width, settings.height),
                                         true, !settings.reference_offset);
        apply_view_2d(world, camera_, view_override_);
        if (view_override_.cut) cut_camera();
        screen_camera_ |= view_override_.active;
    }
    order_awaited();  // before the rebase: the rows it measures next frame stand in world space
    // presented worlds replace the transforms' in this frame's draws (and in its motion vectors' history)
    presented_index_.clear();
    if (presented_.worlds != nullptr && !presented_.worlds->empty())
        for (std::size_t i = 0; i < extracted_.size(); ++i)
            if (const auto it = presented_.worlds->find(extracted_[i].entity.id()); it != presented_.worlds->end()) {
                ExtractedInstance& e = extracted_[i];
                e.world = it->second;
                if (e.group_impostor) if (const auto sphere = impostor_spheres_.find(e.impostor_key); sphere != impostor_spheres_.end()) place_group_impostor(e, sphere->second);
                presented_index_.push_back(static_cast<std::uint32_t>(i));
            }
    stream_camera_mips(world, settings);
    if (!extractor_.fade_indices.empty())
        camera_fades(world, camera_.world.transform_point({}), extracted_, extractor_.fade_indices, presented_index_);
    // the scene clipmap reads the instances in world space, before they move to the render origin
    std::erase_if(retired_clipmaps_, [](const auto& clipmap) { return !clipmap->busy(); });
    const bool clipmap_active = settings.scene_clipmap != SceneClipmapTier::Off && dynamic_gi_on(settings);
    if (clipmap_active && !scene_clipmap_capable(device_.capabilities())) log_refusal("gi.scene_clipmap");
    std::vector<std::array<double, 6>> told;
    bool told_all = false;
    {
        const std::lock_guard lock(lighting_told_mutex_);
        told.swap(lighting_told_);
        told_all = std::exchange(lighting_told_all_, false);
    }
    if (clipmap_active) {
        if (!scene_clipmap_) scene_clipmap_ = std::make_unique<SceneClipmap>(device_);
        if (told_all) scene_clipmap_->owe_light_walks();
        else for (const std::array<double, 6>& box : told) scene_clipmap_->refresh_lighting(box);
        // it starts when no draw is left in the form without its lookup, so every draw shows its shade come in
        scene_clipmap_->observe(*this, extracted_, lights_, sun_entity_, camera_.world, extractor_.cameras, settings, pipeline_maker_ != nullptr && (passes_no_clipmap_ || kept_no_clipmap_));
    } else if (scene_clipmap_) {
        if (core::on_frame_thread() && scene_clipmap_->busy()) {
            scene_clipmap_->release_windows();
            retired_clipmaps_.push_back(std::move(scene_clipmap_));
        } else {
            scene_clipmap_.reset();
        }
        core::counter("clipmap-gpu-bytes", "renderer", 0);
    }
    stats_.scene_clipmap = scene_clipmap_ ? scene_clipmap_->tier() : SceneClipmapTier::Off;
    part.next("rebase");
    rebase_to_render_origin();
    part.next("portals");
    portals_extract(world, settings);
    part.next("sprites-2d");
    parallax_camera_2d_ = settings.parallax_camera_2d;
    gather_sprites_2d(world);
    apply_material_sampler_rule(settings);
    upload_terrain_sample(settings);
    part.next("instance-store");
    store_budget_ = settings.store_upload_budget;
    update_store(true);
    part.next("skinning-and-probes");
    PixelRect frame_rect = camera_pixel_rect(camera_.camera, settings.width, settings.height);
    if (frame_rect.width == 0 || frame_rect.height == 0) frame_rect = PixelRect{0, 0, settings.width, settings.height};
    // screen cameras below the frame camera, each into its rect of the target unless a later camera covers it
    lower_cameras(camera_, settings, frame_rect);
    prepare_skinning(world, settings, frame_rect, only_target);
    if (only_target != 0) lower_.clear();
    // probe captures render through `render` first (nested graphs), then the atlas update
    prepare_reflection_probes(world, settings);
    return frame_rect;
}

rg::TextureId Renderer::render_frame(ecs::World& world, rg::Graph& graph, const RenderSettings& settings) {
    frame_out_ = {};
    deferred_background_ = BackgroundDraw{};
    render(world, graph, rg::TextureId{}, settings);
    return frame_out_;
}

// render_frame composes several cameras into a texture of its own; a caller's target stays
rg::TextureId Renderer::frame_target(rg::Graph& graph, rg::TextureId target, const RenderSettings& settings) {
    if (target.valid()) return target;
    r::TextureDesc d;
    d.width = settings.width; d.height = settings.height;
    d.format = scene_hdr_active(settings) ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
    d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    d.name = "frame-composed";
    frame_out_ = graph.create_texture(d);
    return frame_out_;
}

namespace {
constexpr const char* upscale_entry(RenderScaleFilter filter) noexcept { return filter == RenderScaleFilter::Bicubic ? "fsUpscaleBicubic" : "fsUpscale"; }
}  // namespace

bool Renderer::scale_pipeline_ready(RenderScaleFilter filter, r::Format format) {
    std::string error;
    const PostProgram* program = fullscreen_program("present.slang", upscale_entry(filter), format, 1, Blend::None, error);
    return program != nullptr && program_ready_off_frame(*program);
}

// On a job of its own: the worker's line holds every pass the frames of a cold start ask for, and the change waits for this one alone.
void Renderer::make_scale_pass_beside(RenderScaleFilter filter) {
    std::string error;
    const PostProgram* program = fullscreen_program("present.slang", upscale_entry(filter), rhi::Format::RGBA16Float, 1, Blend::None, error);
    if (program == nullptr || !jobs::started() || (scale_job_ != nullptr && !scale_job_->done())) return;
    scale_job_ = std::make_shared<jobs::Counter>();
    jobs::JobDesc jd;
    jd.name = "scale-pass";
    jd.subsystem = "renderer";
    jd.signal = scale_job_.get();
    jd.top_level = jd.background = jd.ahead = true;  // off the thread that asks
    jd.fn = [program] { (void)pipeline_of(*program); };
    jobs::run(std::move(jd));
}

void Renderer::prepare_upscale(RenderScaleFilter filter) {
    for (const r::Format format : {r::Format::RGBA16Float, r::Format::RGBA8Srgb}) {
        if (!device_.supports_format(format, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled)) continue;
        std::string error;
        const PostProgram* program = fullscreen_program("present.slang", upscale_entry(filter), format, 1, Blend::None, error);
        if (program == nullptr) core::emit(core::Severity::Error, "renderer", "render scale: " + error);
        else (void)program->pipeline();
    }
}

// A frame into `out` at the rect's size: a scaled one through the settings' filter (present.slang fsUpscale, fsUpscaleBicubic), any other texel by texel
void Renderer::add_upscale_pass(rg::Graph& graph, rg::TextureId source, rg::TextureId out, const RenderSettings& settings, bool scaled) {
    std::string error;
    const r::Format out_fmt = graph.texture_desc(out).format;
    const PostProgram* program = fullscreen_program("present.slang", upscale_entry(scaled ? settings.render_scale_filter : RenderScaleFilter::Bilinear), out_fmt, 1, Blend::None, error);
    if (program == nullptr) { core::emit(core::Severity::Error, "renderer", "render scale: " + error); return; }
    post_pass_names_.emplace_back(scaled ? "frame-upscale" : "frame-convert");
    rg::PassDesc p;
    p.name = post_pass_names_.back();
    rg::PassAttachment a;
    a.texture = out;
    a.load = r::LoadOp::DontCare;
    a.store = r::StoreOp::Store;
    p.colors = {a};
    p.reads = {rg::ResourceUse{source, rg::Access::ShaderRead}};
    p.side_effects = true;
    const std::uint32_t w = unscaled_width(settings), h = unscaled_height(settings);
    const float size[2] = {static_cast<float>(settings.width), static_cast<float>(settings.height)};
    const r::PipelineHandle pipeline = program->pipeline();
    const std::uint32_t sampler = post_sampler_index_;
    p.execute = [this, source, w, h, size0 = size[0], size1 = size[1], pipeline, sampler](rg::PassContext& ctx) {
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, w, h});
        ctx.list.set_pipeline(pipeline);
        std::uint32_t push[4] = {device_.bindless_index(ctx.texture(source)), sampler, 0, 0};
        std::memcpy(&push[2], &size0, 4);
        std::memcpy(&push[3], &size1, 4);
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)graph.add_pass(std::move(p));
}

RenderSettings Renderer::frame_settings(ecs::World& world, const RenderSettings& asked) {
    const RenderSettings held = hold_settings(asked);
    if (held.upscaler != UpscalerBackend::None) return upscaled_settings(held, upcoming_camera(world, held).camera);
    upscaler_status_ = {};
    upscaler_status_.mode = held.upscaler_mode;
    return held;
}

void Renderer::render(ecs::World& world, rg::Graph& graph, rg::TextureId target, const RenderSettings& settings) {
    // draws.indirect's capabilities: a device without them, or whose draws carry no first instance, draws one direct draw a bucket
    if (const r::Capabilities& caps = device_.capabilities(); settings.indirect && (!caps.indirect_draws || !caps.base_instance)) {
        RenderSettings direct = settings;
        direct.indirect = false;
        render(world, graph, target, direct);
        return;
    }
    if (!ready_) return;
    if (!capturing_ && !secondary_ && !std::exchange(settings_held_, false)) {
        const RenderSettings held = frame_settings(world, settings);
        settings_held_ = true;
        render(world, graph, target, held);
        return;
    }
    JAGE_PROFILE_ZONE("render", "renderer");
    if (settings.occlusion != Occlusion::Off && !occlusion_capable(device_.capabilities())) log_refusal("culling.occlusion");
    if (settings.cull_stage == CullStage::Gpu && !gpu_cull_capable(device_.capabilities())) log_refusal("culling.stage");
    if (capturing_ || secondary_) {
        // The next group check uses the frame camera's last forward targets.
        const auto targets = std::make_tuple(forward_form_, forward_split_, frame_scene_hdr_, blended_motion_);
        record_frame(world, graph, target, settings);
        std::tie(forward_form_, forward_split_, frame_scene_hdr_, blended_motion_) = targets;
        return;
    }
    if (clear_only_gap_) {
        // the frames since the last scene frame drew none: none of its history carries over
        clear_only_gap_ = false;
        reset_history();
        has_prev_camera_ = false;
    }
    if (settings.reference_offset && has_prev_camera_ && camera_.valid) {
        // a reference frame draws the last frame camera's frame again under its offset: no extraction, no lower camera, no history advances
        reference_frame_ = true;
        env_in_frame_ = true;
        // at the frame camera's render size, as the frame it draws again
        RenderSettings rs = settings;
        if (const std::array<std::uint32_t, 2> scaled = render_scale_size(settings, settings.width, settings.height); scaled[0] != settings.width || scaled[1] != settings.height) {
            rs.display_width = settings.width; rs.display_height = settings.height;
            rs.width = scaled[0]; rs.height = scaled[1];
        }
        // the frame it draws again was the cut, not this one
        frame_cut_ = false;
        auto saved_triangles = std::exchange(triangle_frame_, TriangleFrame{});
        triangle_frame_.chosen = saved_triangles.chosen && rs.triangle_budget != 0;
        triangle_frame_.step = triangle_frame_.chosen ? saved_triangles.step : 0u;
        record_frame(world, graph, target, rs);
        triangle_frame_ = std::move(saved_triangles);
        env_in_frame_ = false;
        reference_frame_ = false;
        clear_draws();
        stats_.stale_material_lookups = materials_->stale_lookups() + decal_materials_->stale_lookups();
        stats_.stale_mesh_lookups = meshes_->stale_lookups();
        publish_frame();
        return;
    }
    // a reference frame before any frame camera frame draws as a first frame and leaves the renderer as it found it: fresh
    struct FirstReference {
        Renderer& r;
        bool on;
        ~FirstReference() { if (on) { r.reference_frame_ = false; r.reset_world_state(); r.reset_history(); r.reset_skin_history(); r.release_temporal(); } }
    } first_reference{*this, settings.reference_offset && !has_prev_camera_};
    if (first_reference.on) reference_frame_ = true;
    materials_->step_globals();
    ++env_frame_;
    begin_triangles(settings);
    env_in_frame_ = true;
    physical_waits_.store(false, std::memory_order_relaxed);
    // a bake spread over frames becomes the environment before the frame's first graph: every camera of the frame shades with the same one
    const bool fade_ends = env_fade_.left == 1 || env_fade_.stand || env_fade_.cuts != frame_override_.sky_cuts;
    const bool copied = !env_flight_whole_ || device_.completed_value(env_probe_queue_) >= env_probe_fence_;
    const bool delayed = settings.environment_amortised || settings.environment_beside || (env_flight_whole_ && env_fade_.flight_frames > 1);
    if (delayed && env_fade_.left != 0 && fade_ends) finish_environment_fade();
    if (delayed && env_fade_.left == 0 && env_stage_ == 2 && copied && env_frame_ - env_switch_frame_ < 0x80000000u) switch_environment();
    meet_first_environment(settings);
    const PixelRect frame_rect = begin_frame(world, settings);
    env_fade_.stand = false;
    // the frame's cut, read here once for every reader; a reference frame leaves it pending
    if (camera_.valid) {
        if (has_frame_epoch_ && camera_.camera.history_epoch != frame_epoch_) camera_cut_ = true;
        frame_epoch_ = camera_.camera.history_epoch;
        has_frame_epoch_ = true;
    }
    frame_cut_ = camera_cut_;
    triangle_frame_.reset = triangle_frame_.reset || frame_cut_;
    if (!settings.reference_offset) {
        camera_cut_ = false;
        if (frame_cut_ && camera_.valid) ++camera_cuts_;
    }
    // the frame's draws without entities end with it, whichever way this function returns
    struct DrawsEnd { Renderer& renderer; ~DrawsEnd() { renderer.clear_draws(); renderer.env_in_frame_ = false; } } draws_end{*this};
    const ExtractedCamera frame_camera = camera_;
    resolve_frame_exposure(world, settings);
    core::ZoneSequence part("other-cameras", "renderer");
    render_planar_probes(world, settings);
    std::uint32_t rendered = render_target_cameras(world, settings);
    render_picture(world, settings);
    if (!screen_camera_ && !extractor_.cameras.empty()) {
        // every camera renders into a texture: the screen stays black;
        // the black is cleared into a texture of its own and copied in, as the target may be a copy destination only
        target = frame_target(graph, target, settings);
        r::TextureDesc d;
        d.width = settings.width; d.height = settings.height;
        d.format = graph.texture_desc(target).format;
        d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        d.name = "frame-no-camera";
        const rg::TextureId black = graph.create_texture(d);
        rg::PassDesc p;
        p.name = "frame-no-camera";
        rg::PassAttachment a;
        a.texture = black;
        a.load = r::LoadOp::Clear;
        a.store = r::StoreOp::Store;
        a.clear[0] = a.clear[1] = a.clear[2] = 0;
        a.clear[3] = 1;
        p.colors = {a};
        p.execute = [](rg::PassContext&) {};
        (void)graph.add_pass(std::move(p));
        rg::PassDesc c;
        c.name = "frame-no-camera-copy";
        c.queue = r::QueueType::Copy;
        c.reads = {rg::ResourceUse{black, rg::Access::CopySource}};
        c.writes = {rg::ResourceUse{target, rg::Access::CopyDest}};
        c.side_effects = true;
        c.execute = [black, target](rg::PassContext& ctx) {
            r::TextureRegion all;
            ctx.list.copy_texture(ctx.texture(black), all, ctx.texture(target), all);
        };
        (void)graph.add_pass(std::move(c));
        wait_for_cameras(graph);
        stats_.cameras = rendered;
        stats_.stale_material_lookups = materials_->stale_lookups() + decal_materials_->stale_lookups();
        stats_.stale_mesh_lookups = meshes_->stale_lookups();
        publish_frame();
        return;
    }
    if (frame_camera.valid) {
        const std::scoped_lock lock(rendered_mutex_);
        if (rendered_cameras_.size() >= 1024) rendered_cameras_.erase(rendered_cameras_.begin(), rendered_cameras_.begin() + 512);  // nobody drains: keep the newest
        rendered_cameras_.push_back(frame_camera.entity);
    }
    const bool full = frame_rect == PixelRect{0, 0, settings.width, settings.height};
    lower_temporal_bytes_ = 0;
    gather_gate_ = {};
    if (low_profile_) gather_gate_ = "low shader profile";
    if (!lower_.empty() && !settings.final_gather_split) gather_gate_ = "split disabled";
    const auto exceeds = [&](const ExtractedCamera& c) { return forward_samples(settings, c.camera) > settings.final_gather_samples; };
    if (exceeds(frame_camera) || std::any_of(lower_.begin(), lower_.end(), [&](const LowerCamera& l) { return exceeds(l.camera); })) gather_gate_ = "sample limit";
    if (frame_camera.camera.orthographic || std::any_of(lower_.begin(), lower_.end(), [](const LowerCamera& l) { return l.camera.camera.orthographic; }))
        gather_gate_ = "orthographic camera";
    reserve_gather(settings, frame_rect);
    begin_reflections(settings);
    if (!full) target = frame_target(graph, target, settings);
    camera_pass_names_.clear();
    auto copy_into_target = [&](rg::TextureId src, const PixelRect& r, std::string name) {
        camera_pass_names_.push_back(std::move(name));
        rg::PassDesc p;
        p.name = camera_pass_names_.back();
        p.queue = r::QueueType::Copy;
        p.reads = {rg::ResourceUse{src, rg::Access::CopySource}};
        p.writes = {rg::ResourceUse{target, rg::Access::CopyDest}};
        p.side_effects = true;
        p.execute = [src, target, r](rg::PassContext& ctx) {
            r::TextureRegion all, dst;
            dst.x = r.x; dst.y = r.y; dst.width = r.width; dst.height = r.height;
            ctx.list.copy_texture(ctx.texture(src), all, ctx.texture(target), dst);
        };
        (void)graph.add_pass(std::move(p));
    };
    if (!full) {
        // what no camera covers reads transparent black
        r::TextureDesc d;
        d.width = settings.width; d.height = settings.height;
        d.format = graph.texture_desc(target).format;
        d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        d.name = "camera-clear";
        const rg::TextureId clear = graph.create_texture(d);
        rg::PassDesc p;
        p.name = "camera-clear";
        rg::PassAttachment a;
        a.texture = clear;
        a.load = r::LoadOp::Clear;
        a.store = r::StoreOp::Store;
        a.clear[0] = a.clear[1] = a.clear[2] = a.clear[3] = 0;
        p.colors = {a};
        p.execute = [](rg::PassContext&) {};
        (void)graph.add_pass(std::move(p));
        copy_into_target(clear, PixelRect{0, 0, settings.width, settings.height}, "camera-clear-copy");
    }
    for (const LowerCamera& l : lower_) {
        ScreenTarget& st = screen_targets_[l.camera.entity];
        const r::Format screen_fmt = graph.texture_desc(target).format;  // it is copied in; the camera's own pass converts
        if (st.width != l.rect.width || st.height != l.rect.height || !st.texture.valid() || device_.texture_desc(st.texture).format != screen_fmt) {
            if (st.texture.valid()) device_.destroy(st.texture);
            r::TextureDesc d;
            d.width = l.rect.width; d.height = l.rect.height;
            d.format = screen_fmt;
            d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
            d.name = "screen-camera";
            st = ScreenTarget{device_.create_texture(d), l.rect.width, l.rect.height, r::ResourceState::Common};
        }
        if (!st.texture.valid()) continue;
        if (render_camera_into(world, l.camera, st.texture, st.state, PixelRect{0, 0, l.rect.width, l.rect.height}, l.rect.width, l.rect.height, settings)) {
            ++rendered;
            camera_pass_names_.push_back("screen-camera-" + std::to_string(l.camera.entity));
            const rg::TextureId src = graph.import_texture(st.texture, st.state, camera_pass_names_.back());
            graph.export_resource(src, r::ResourceState::ShaderRead);
            st.state = r::ResourceState::ShaderRead;
            copy_into_target(src, l.rect, "screen-camera-copy-" + std::to_string(l.camera.entity));
        }
    }
    for (auto it = screen_targets_.begin(); it != screen_targets_.end();) {
        if (std::any_of(lower_.begin(), lower_.end(), [&](const LowerCamera& l) { return l.camera.entity == it->first; })) { ++it; continue; }
        if (it->second.texture.valid()) device_.destroy(it->second.texture);
        it = screen_targets_.erase(it);
    }
    for (auto it = lower_temporal_.begin(); it != lower_temporal_.end();) {
        if (temporal_method(settings) && std::any_of(lower_.begin(), lower_.end(), [&](const LowerCamera& l) { return l.camera.entity == it->first; })) { ++it; continue; }
        if (it->second.state) release_temporal(*it->second.state);
        it = lower_temporal_.erase(it);
    }
    wait_for_cameras(graph);  // the frame samples what the camera graphs wrote, on any queue
    camera_ = frame_camera;
    present_x_ = frame_rect.x; present_y_ = frame_rect.y; present_region_ = !full;
    RenderSettings fs = settings;
    fs.width = frame_rect.width; fs.height = frame_rect.height;
    if (const std::array<std::uint32_t, 2> scaled = render_scale_size(settings, frame_rect.width, frame_rect.height); !grids_2d_.contains(frame_camera.entity) && parallax_camera_2d_ == 0 && (scaled[0] != frame_rect.width || scaled[1] != frame_rect.height)) {
        fs.display_width = frame_rect.width; fs.display_height = frame_rect.height;
        fs.width = scaled[0]; fs.height = scaled[1];
    }
    part.next("record-frame");
    record_frame(world, graph, target, fs);
    present_x_ = present_y_ = 0; present_region_ = false;
    stats_.cameras = rendered + 1;
    stats_.stale_material_lookups = materials_->stale_lookups() + decal_materials_->stale_lookups();
    stats_.stale_mesh_lookups = meshes_->stale_lookups();
    publish_frame();
}

namespace {
// The colour a SolidColor clear leaves in the scene target: pre-exposed, and through the display transform in an LDR frame
std::array<float, 4> scene_clear_value(const schema::Color& c, float pre_exposure, bool hdr, TonemappingMode tonemap) noexcept {
    std::array<float, 4> cv{c.r * pre_exposure, c.g * pre_exposure, c.b * pre_exposure, c.a};
    if (!hdr) {
        float cr = std::max(cv[0], 0.0f), cg = std::max(cv[1], 0.0f), cb = std::max(cv[2], 0.0f);
        if (tonemap == TonemappingMode::Neutral) {
            const float x = std::min({cr, cg, cb});
            const float sub = x < 0.08f ? x - 6.25f * x * x : 0.04f;
            cr -= sub; cg -= sub; cb -= sub;
            const float peak = std::max({cr, cg, cb});
            if (peak >= 0.76f) {
                constexpr float d = 0.24f;
                const float np = 1.0f - d * d / (peak + d - 0.76f);
                cr *= np / peak; cg *= np / peak; cb *= np / peak;
                const float g = 1.0f - 1.0f / (0.15f * (peak - np) + 1.0f);
                cr += (np - cr) * g; cg += (np - cg) * g; cb += (np - cb) * g;
            }
        } else if (tonemap == TonemappingMode::Filmic) {
            auto hable = [](float v) { return ((v * (0.15f * v + 0.05f) + 0.004f) / (v * (0.15f * v + 0.50f) + 0.06f)) - 0.02f / 0.30f; };
            const float ws = 1.0f / hable(11.2f);
            cr = hable(cr * 2.0f) * ws; cg = hable(cg * 2.0f) * ws; cb = hable(cb * 2.0f) * ws;
        } else if (tonemap == TonemappingMode::AgX) {
            constexpr float in_m[3][3] = {{0.842364158f, 0.078422903f, 0.079212940f}, {0.042329808f, 0.878501136f, 0.079169056f}, {0.042377679f, 0.078437347f, 0.879184974f}};
            constexpr float out_m[3][3] = {{1.197042268f, -0.098017255f, -0.099025013f}, {-0.052904067f, 1.151860517f, -0.098956449f}, {-0.052978861f, -0.098039823f, 1.151018684f}};
            const float src[3] = {cr, cg, cb};
            float y[3];
            for (int k = 0; k < 3; ++k) {
                const float m = std::max(in_m[k][0] * src[0] + in_m[k][1] * src[1] + in_m[k][2] * src[2], 1e-10f);
                const float x = std::clamp((std::log2(m) + 12.473931188f) / 16.5f, 0.0f, 1.0f);
                const float d = x - 10.0f / 16.5f;
                const float u = d >= 0.0f ? 2.4f * d / (1.0f - 0.458656447f) : -2.4f * d / 0.458656447f;
                const float pw = d >= 0.0f ? 3.0f : 1.5f;
                const float s = u / std::pow(1.0f + std::pow(u, pw), 1.0f / pw);
                y[k] = std::pow(d >= 0.0f ? 0.458656447f + (1.0f - 0.458656447f) * s : 0.458656447f - 0.458656447f * s, 2.2f);
            }
            cr = out_m[0][0] * y[0] + out_m[0][1] * y[1] + out_m[0][2] * y[2];
            cg = out_m[1][0] * y[0] + out_m[1][1] * y[1] + out_m[1][2] * y[2];
            cb = out_m[2][0] * y[0] + out_m[2][1] * y[1] + out_m[2][2] * y[2];
        } else if (tonemap == TonemappingMode::ACES) {
            auto fit = [](float v) { return (v * (v + 0.0245786f) - 0.000090537f) / (v * (0.983729f * v + 0.4329510f) + 0.238081f); };
            const float r1 = std::max(0.59719f * cr + 0.35458f * cg + 0.04823f * cb, 0.0f);
            const float g1 = std::max(0.07600f * cr + 0.90834f * cg + 0.01566f * cb, 0.0f);
            const float b1 = std::max(0.02840f * cr + 0.13383f * cg + 0.83777f * cb, 0.0f);
            const float fr = fit(r1), fg = fit(g1), fb = fit(b1);
            cr = 1.60475f * fr - 0.53108f * fg - 0.07367f * fb;
            cg = -0.10208f * fr + 1.10813f * fg - 0.00605f * fb;
            cb = -0.00327f * fr - 0.07276f * fg + 1.07602f * fb;
        }
        cv[0] = std::clamp(cr, 0.0f, 1.0f); cv[1] = std::clamp(cg, 0.0f, 1.0f); cv[2] = std::clamp(cb, 0.0f, 1.0f);
    }
    return cv;
}
enum class SkyPlace : std::uint8_t { None, Forward, EndsOpaques, OwnPass, OpensTransparents };
struct SkyPlan { SkyPlace place = SkyPlace::None; std::uint8_t form = 0; };
// Where a frame draws its sky and in which form: `before_transparents` a pass before them needs it drawn, `between` something runs between the opaques and the sky
[[nodiscard]] constexpr SkyPlan sky_plan(bool sky, bool split, bool before_transparents, bool between, std::uint8_t frame_form, std::uint8_t colour_form, std::uint8_t motion_form, bool sky_matches_frame = true) noexcept {
    if (!sky) return {SkyPlace::None, colour_form};
    if (!split) return {SkyPlace::Forward, frame_form};
    if (!before_transparents) return {SkyPlace::OpensTransparents, colour_form};
    if (!between && sky_matches_frame) return {SkyPlace::EndsOpaques, frame_form};
    return {SkyPlace::OwnPass, (frame_form == motion_form && sky_matches_frame) ? motion_form : colour_form};
}

template <typename Drawn>
bool any_drawn_in(ecs::World& world, std::uint32_t layers) {
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Drawn>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const Drawn> rows = v.get_read<Drawn>();
        for (std::uint32_t row = 0; row < v.count; ++row) if (v.enabled(row) && (rows[row].layers & layers) != 0) return true;
    }
    return false;
}
}  // namespace

void Renderer::settle_assets() {
    drain_awaited();
    perform_release();
    drawn_assets_before_.swap(drawn_assets_);
    drawn_assets_.clear();
    retire_graph_programs();
    note_unbound_sources();
    rebind_missed();
}

void Renderer::publish_frame() {
    publish_world();
    // A worker can finish after the warm-up. The picture still uses the former program until the next frame.
    const std::uint64_t in_making = std::max<std::uint64_t>(off_frame_work().unfinished, materials_->water_pending_ ? 1u : 0u);
    {
        const std::lock_guard lock(published_mutex_);
        published_stats_ = stats_;
        published_programs_.swap(frame_programs_);
        published_in_making_ = in_making;
    }
    frame_programs_.clear();
}

void Renderer::note_programs(std::uint32_t material, MaterialPrograms programs) {
    const std::uint32_t slot = MaterialStore::gpu_index(material);
    if (slot >= frame_programs_.size()) {
        if (slot >= materials_->count()) return;
        frame_programs_.resize(materials_->count(), MaterialPrograms::NotDrawn);
    }
    frame_programs_[slot] = std::max(frame_programs_[slot], programs);
}

MaterialPrograms Renderer::material_programs(std::uint64_t asset_id) const {
    const std::lock_guard lock(published_mutex_);
    const auto it = published_materials_.find(asset_id);
    return it != published_materials_.end() && it->second < published_programs_.size() ? published_programs_[it->second] : MaterialPrograms::NotDrawn;
}

void Renderer::fresh_stats() {
    stats_ = RenderStats{};
    stats_.camera_cuts = camera_cuts_;
    stats_.refused_samplers = textures_->refused_samplers();
    stats_.stale_mesh_lookups = meshes_->stale_lookups();
    stats_.material_samplers = static_cast<std::uint32_t>(textures_->material_sampler_count());
}

bool Renderer::nothing_to_draw(ecs::World& world, const RenderSettings& settings) {
    if (!ready_ || settings.view != nullptr || settings.debug_view != 0 || settings.exposure_debug || queued_draws() != 0 || !hlod_cells_.empty() || vegetation_source_ != nullptr) return false;
    if (presentation_source_) {
        const auto frame = presentation_source_(world);
        if (frame.view || !frame.hidden.empty()) return false;
    }
    // streamed far-field states not applied yet may show proxies
    if (!streamed_pending_.empty() || streamed_changed_ || !streamed_shown_.empty()) return false;
    const std::vector<CameraEntry> cameras = cameras_in_render_order(world);
    if (cameras.empty()) return false;
    for (const CameraEntry& c : cameras) if (c.camera.target_texture.id != 0) return false;
    const ExtractedCamera frame = upcoming_camera(world, settings);
    if (!frame.valid) return false;
    const Camera& cam = frame.camera;
    if (cam.clear_flags != CameraClearFlags::SolidColor) return false;
    if (any_drawn_in<MeshRenderer>(world, cam.layers) || any_drawn_in<SpriteRenderer>(world, cam.layers) || camera_background_given(world, frame.entity)) return false;
    for (const ProceduralSource* s : procedural_sources_) if (!s->draws_nothing(world)) return false;
    for (const std::unique_ptr<RendererFeature>& f : features_) if (f->active && !f->needs_renderers()) return false;
    return true;
}

bool Renderer::clear_only_frame(ecs::World& world, const RenderSettings& settings, schema::Color& colour) {
    if (!nothing_to_draw(world, settings)) return false;
    const ExtractedCamera frame = upcoming_camera(world, settings);
    const Camera& cam = frame.camera;
    const bool hdr = scene_hdr_active(settings);
    // the clear passes no post-processing, metering or volume tonemapping: the display transform of the forward clear
    if ((settings.post && cam.post_processing) || (hdr && settings.auto_exposure && cam.exposure_mode == ExposureMode::Auto)) return false;
    PixelRect rect = camera_pixel_rect(cam, settings.width, settings.height);
    if (rect.width == 0 || rect.height == 0) rect = PixelRect{0, 0, settings.width, settings.height};
    if (rect != PixelRect{0, 0, settings.width, settings.height}) return false;
    const std::array<float, 4> v = scene_clear_value(cam.clear_color, unmetered_pre_exposure(cam), hdr, settings.display_transform);
    colour = schema::Color{std::clamp(v[0], 0.0f, 1.0f), std::clamp(v[1], 0.0f, 1.0f), std::clamp(v[2], 0.0f, 1.0f), 1.0f};
    clear_only_gap_ = true;
    physical_waits_.store(false, std::memory_order_relaxed);
    settle_assets();
    hand_new_awaits();
    release_camera_background();
    {
        const std::scoped_lock lock(rendered_mutex_);
        if (rendered_cameras_.size() >= 1024) rendered_cameras_.erase(rendered_cameras_.begin(), rendered_cameras_.begin() + 512);
        rendered_cameras_.push_back(frame.entity);
    }
    fresh_stats();
    stats_.cameras = 1;
    stats_.scene_hdr = hdr;
    if (next_settings_) { next_settings_->asked = true; next_settings_->missing = 0; }  // nothing drawn, nothing to wait for
    stats_.stale_material_lookups = materials_->stale_lookups() + decal_materials_->stale_lookups();
    publish_frame();
    return true;
}

void Renderer::apply_material_sampler_rule(const RenderSettings& settings) {
    // the quality rule over the material samplers: a change re-makes them and moves the records over
    MaterialSamplerRule rule;
    rule.filtering = settings.anisotropic_filtering;
    rule.mip0 = settings.material_samplers_mip0;
    rule.lod_bias = settings.material_samplers_lod_bias;
    if (rule != textures_->sampler_rule()) {
        // The sky's samplers and the decal materials' samplers stay in the cache.
        std::vector<std::uint32_t> in_use = materials_->sampler_indices();
        for (const GpuSkyParams* g : {&sky_gpu_, &sky_seen_gpu_, &reflection_gpu_, &sky_display_gpu_}) in_use.insert(in_use.end(), std::begin(g->sampler), std::end(g->sampler));
        const std::vector<std::uint32_t> decal_samplers = decal_materials_->sampler_indices();
        in_use.insert(in_use.end(), decal_samplers.begin(), decal_samplers.end());
        std::sort(in_use.begin(), in_use.end());
        in_use.erase(std::unique(in_use.begin(), in_use.end()), in_use.end());
        const std::vector<std::array<std::uint32_t, 2>> remap = textures_->set_sampler_rule(rule, in_use);
        materials_->remap_samplers(remap);
        decal_materials_->remap_samplers(remap);
    }
}

void Renderer::apply_metal_quad_guard(bool on) {
    if (device_.capabilities().backend != r::Backend::Metal || on == metal_quad_guard_) return;
    const bool threaded = pipeline_maker_ != nullptr;
    if (threaded) set_threaded_pipelines(false);
    device_.wait_idle();
    // Every plain fragment discards, so Metal's quad guard leaves its code unchanged.
    const auto plain = [](std::uint32_t p) { return p >= kStandInProgram && p < kMaterialPrograms; };
    const auto drop = [&](std::uint32_t program, r::PipelineHandle h) {
        if (plain(program)) return false;
        if (h.valid()) device_.destroy(h);
        return true;
    };
    std::erase_if(pipelines_, [&](const auto& entry) { return drop(entry.first.program, entry.second); });
    refused_casters_.clear();
    forward_skip_.clear();
    std::erase_if(depth_normals_pipelines_, [&](const auto& entry) { return drop(std::get<0>(entry.first), entry.second); });
    std::erase_if(depth_normals_stages_, [&](const auto& entry) { return !plain(std::get<0>(entry.first)); });
    std::erase_if(stage_shadow_pipelines_, [&](const auto& entry) { return drop(std::get<0>(entry.first), entry.second); });
    for (auto& [k, p] : shadow_pipelines_) if (p.valid()) device_.destroy(p);
    shadow_pipelines_.clear();
    for (auto& [k, p] : skybox_pipelines_) if (p.valid()) device_.destroy(p);
    skybox_pipelines_.clear();
    graph_programs_.clear();
    left_out_graphs_.clear();
    programs_.resize(kMaterialPrograms);
    for (std::uint32_t p = 0; p < kStandInProgram; ++p)
        if (programs_[p] != nullptr) { programs_[p]->variants.clear(); programs_[p]->shadow_variants.clear(); }
    if (stage_cache_ != nullptr) stage_cache_->map.clear();
    metal_quad_guard_ = on;
    const shaders::ScopedMetalQuadGuard guard_scope(metal_quad_guard_);
    for (std::uint32_t p = 0; p < 3; ++p) (void)material_stages(p, 0, start_group(p));
    if (threaded) restart_threaded_pipelines();
}

void Renderer::record_frame(ecs::World& world, rg::Graph& graph, rg::TextureId target, const RenderSettings& settings) {
    const bool want_guard = settings.metal_quad_guard || core::in_test_scene();
    apply_metal_quad_guard(want_guard);
    const shaders::ScopedMetalQuadGuard guard_scope(want_guard);
    // off the frame, post-processing and auto exposure first asked for in play wait out the frames the worker makes their pipelines in
    // an LDR frame binds only fxaa_ldr, which its pass asks for itself, and meters no exposure
    const bool scene_hdr = scene_hdr_active(settings);
    const bool post_wanted = scene_hdr && settings.post && camera_.camera.post_processing, exposure_wanted = scene_hdr && settings.auto_exposure && camera_.camera.exposure_mode == ExposureMode::Auto;
    const bool post_ok = capturing_ || !post_wanted || post_programs_ready({"lut", "uber"});
    const bool exposure_ok = capturing_ || !exposure_wanted || exposure_pipelines_ready(settings);
    // while the metering's pipelines are made the frame keeps the exposure it has; one that failed leaves automatic exposure out
    const bool comes = !exposure_ok && !exposure_pipelines_failed(settings), before = std::exchange(exposure_comes_, comes);
    RenderSettings without = capturing_ ? settings : settings_of_camera(settings, (secondary_ ? secondary_camera_ : camera_).camera.effects);
    if (!post_ok) without.post = false;
    if (!exposure_ok && !comes) without.auto_exposure = false;
    record_frame_ready(world, graph, target, without);
    exposure_comes_ = before;
}

bool Renderer::post_programs_ready(std::initializer_list<std::string_view> names) {
    bool ready = true;
    for (const std::string_view n : names) {
        const auto it = post_programs_.find(std::string(n));
        // each asked, so the worker makes all a feature needs at once; one that failed keeps only its own feature out
        if (it == post_programs_.end() || !it->second->ready_off_frame()) ready = false;
    }
    return ready;
}

void Renderer::record_frame_ready(ecs::World& world, rg::Graph& graph, rg::TextureId target, const RenderSettings& settings) {
    static_assert(sky_plan(false, true, true, false, kFormDepth, kFormColor, kFormMotion).place == SkyPlace::None && sky_plan(false, false, false, false, kFormDepth, kFormColor, kFormMotion).place == SkyPlace::None);
    static_assert(sky_plan(true, true, false, false, kFormDepth, kFormColor, kFormMotion).place == SkyPlace::OpensTransparents);
    static_assert(sky_plan(true, true, true, false, kFormColor, kFormColor, kFormMotion).place == SkyPlace::EndsOpaques && sky_plan(true, true, true, false, kFormColor, kFormColor, kFormMotion).form == kFormColor);
    static_assert(sky_plan(true, false, true, true, kFormDepth, kFormColor, kFormMotion).place == SkyPlace::Forward && sky_plan(true, false, true, true, kFormDepth, kFormColor, kFormMotion).form == kFormDepth);
    static_assert(sky_plan(true, true, false, true, kFormDepth, kFormColor, kFormMotion).place == SkyPlace::OpensTransparents && sky_plan(true, true, false, true, kFormDepth, kFormColor, kFormMotion).form == kFormColor);
    static_assert(sky_plan(true, true, true, false, kFormDepth, kFormColor, kFormMotion).place == SkyPlace::EndsOpaques && sky_plan(true, true, true, false, kFormDepth, kFormColor, kFormMotion).form == kFormDepth);
    static_assert(sky_plan(true, true, true, true, kFormDepth, kFormColor, kFormMotion).place == SkyPlace::OwnPass && sky_plan(true, true, true, true, kFormDepth, kFormColor, kFormMotion).form == kFormColor);
    static_assert(sky_plan(true, true, true, true, kFormMotion, kFormColor, kFormMotion).form == kFormMotion && sky_plan(true, true, true, false, kFormMotion, kFormColor, kFormMotion).form == kFormMotion);
    static_assert(sky_plan(true, true, true, false, kFormDepth, kFormColor, kFormMotion, false).place == SkyPlace::OwnPass && sky_plan(true, true, true, false, kFormDepth, kFormColor, kFormMotion, false).form == kFormColor);
    static_assert(sky_plan(true, true, true, false, kFormMotion, kFormColor, kFormMotion, false).place == SkyPlace::OwnPass && sky_plan(true, true, true, false, kFormMotion, kFormColor, kFormMotion, false).form == kFormColor);
    core::ZoneSequence part("frame-prepare", "renderer");
    frame_world_ = &world;
    procedural_reads_.clear();
    for (const std::unique_ptr<RendererFeature>& f : features_) f->left_out = !f->wanted_by(settings);
    apply_material_sampler_rule(settings);
    if (capturing_) camera_ = capture_camera_;
    else if (secondary_) {
        camera_ = secondary_camera_;
        view_override_ = planar_clip_ ? ViewOverride{} : pose_secondary(world, camera_, settings.width, settings.height, true);
    }
    const std::uint32_t asked_msaa = hold_view_samples(settings);
    passes_covered_ = covered_inputs(settings, forward_samples(settings, camera_.camera));
    passes_no_clipmap_ = no_clipmap(settings);
    if (!capturing_) kept_no_clipmap_ = false;
    passes_light_ = world_light_stages();
    settle_frame_forms(settings);
    if (!capturing_) place_sprites_2d(false);
    stats_.feature_passes = 0;
    ssao_texture_ = rg::TextureId{};
    ao_max_distance_ = 0.0f;
    cloud_shadow_ = CloudShadow{};
    frame_pyramid_ = DepthPyramid{};
    depth_pyramid_deferred_ = false;
    prepass_normals_ = rg::TextureId{};
    prepass_depth_ = rg::TextureId{};
    glass_normals_ = glass_depth_ = rg::TextureId{};
    prepass_layers_ = rg::TextureId{};
    prepass_zbuffer_ = rg::TextureId{};
    occlusion_zbuffer_ = rg::TextureId{};
    {
        const std::uint32_t keep[6] = {stats_.reflection_probes, stats_.reflection_probes_visible, stats_.probe_faces, stats_.probe_chains, stats_.probe_blits, stats_.probe_atlas_grew ? 1u : 0u};
        const std::uint32_t planar = stats_.planar_probes;
        prepare_light_scale(world);
        part.next("build-frame");
        build_frame(settings);  // resets the statistics: the probe counters of this frame stay
        stats_.planar_probes = planar;
        if (!capturing_) stats_.probe_filter_texels = probe_filter_texels_;
        if (!capturing_) { stats_.reflection_probes = keep[0]; stats_.reflection_probes_visible = keep[1]; stats_.probe_faces = keep[2]; stats_.probe_chains = keep[3]; stats_.probe_blits = keep[4]; stats_.probe_atlas_grew = keep[5] != 0; }
    }
    find_bare_camera(settings);
    part.next("features-prepare");
    // features that change what the scene shaders read set it up before the camera block (the decal buffers)
    reset_decal_frame();
    if (!capturing_) for (const std::unique_ptr<RendererFeature>& f : features_) if (f->in_picture()) f->prepare(*this, settings);
    if (shore_frame()) for (Bucket& b : buckets_) if (takes_shore(b.program, b.variant)) b.variant |= kLitShore;
    if (snow_frame()) for (Bucket& b : buckets_) if (const GpuMaterial* rec = materials_->record(b.material); rec != nullptr && takes_snow(b.program, *rec, b.transparent)) b.variant |= snow_bit(b.program);
    if (wet_frame()) {
        JAGE_PROFILE_ZONE("wet-forms", "renderer");
        const std::uint64_t banks = frame_override_.wet.any() ? 0 : water_frame_.banks_key;  // 0: it rains, every surface is wet
        for (Bucket& b : buckets_) if (const GpuMaterial* rec = materials_->record(b.material); rec != nullptr && takes_snow(b.program, *rec, b.transparent) && (banks == 0 || meets_bank(b, banks))) b.variant |= wet_bit(b.program);
    }
    if (terrain_sample_cells_) for (std::vector<Bucket>* drawn : {&buckets_, &ahead_buckets_}) for (Bucket& b : *drawn) b.variant |= cells_bit(b.program);
    sort_features();  // a feature's event can follow its settings (the Decal feature's Automatic technique)
    // what the prepass writes besides normals and depth: only what this frame's features ask for
    prepass_wants_layers_ = prepass_wants_zbuffer_ = false;
    if (!capturing_) for (const std::unique_ptr<RendererFeature>& f : features_) if (f->in_picture() && f->requires_depth_normals()) { prepass_wants_layers_ = prepass_wants_layers_ || f->requires_rendering_layers(); prepass_wants_zbuffer_ = prepass_wants_zbuffer_ || f->requires_prepass_depth(); }
    // shadow atlas (persistent): build_shadows packs the views and names the side, the texture follows it
    part.next("build-shadows");
    if (!reference_frame_) {
        if (local_shadow_cache_) local_shadow_cache_->recover_dropped_frame();
        take_ready_shadow_pipelines();
        build_shadows(settings, frame_view_);
        if (terrain_sample_cells_) for (Bucket& b : shadow_buckets_) b.variant |= cells_bit(b.program);
        if (local_shadow_cache_) graph.on_compile_failure([cache = local_shadow_cache_.get()] { cache->frame_dropped(); });
        if (history()) {
            frame_light_records_ = light_records_;
            sun_history_stale_ = stats_.portal_sun_skipped;
        }
    } else {
        // a reference frame plans and draws no shadow: the frame camera's last views, records and atlas tiles stand, its lights keep their folds
        if (has_prev_camera_ && frame_light_records_.size() == light_records_.size()) light_records_ = frame_light_records_;
        for (ShadowView& v : shadow_views_) { v.render = false; v.scroll = false; v.bucket_count = 0; }
        shadow_buckets_.clear();  // nothing draws a caster: no shadow pipeline warms and the GPU stage counts no run
        // without the frame camera's atlas (no shadowed frame before it) it draws without shadows and makes none
        if (!shadow_atlas_.valid()) shadow_views_.clear();
        sun_shadow_load_ = true;
        overhead_.drawn = false;
        if (shadow_records_.empty() || shadow_views_.empty()) shadow_records_.assign(kShadowRecordFloats, 0.0f);
    }
    const r::Format sfmt = shadow_atlas_format();
    if (!reference_frame_ && settings.shadows && (settings.effects.shadows || history()) && !stats_.portal_sun_skipped && (!shadow_atlas_.valid() || shadow_atlas_size_ != shadow_atlas_target_)) {
        if (shadow_atlas_.valid()) device_.destroy(shadow_atlas_);
        r::TextureDesc ad;
        ad.width = shadow_atlas_target_; ad.height = shadow_atlas_target_;
        ad.format = sfmt;
        ad.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopyDest | r::TextureUsage::CopySource | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        ad.name = "shadow-atlas";
        shadow_atlas_ = device_.create_texture(ad);
        shadow_atlas_size_ = shadow_atlas_target_;
        shadow_atlas_index_ = device_.bindless_index(shadow_atlas_);
        if (device_.capabilities().binding == r::BindingModel::TextureSlots) device_.set_table_sampler(shadow_atlas_index_, shadow_sampler_);  // its slot reads nearest
        shadow_atlas_state_ = r::ResourceState::Common;
        shadow_atlas_cleared_ = false;
        ++shadow_atlas_generation_;
    }
    stats_.shadow_atlas = shadow_atlas_size_;
    stats_.shadow_atlas_format = sfmt;
    // the local lights' atlas follows the cache's side; a new texture means every tile draws again (the cache knows)
    if (!reference_frame_ && settings.shadows && stats_.local_shadow_atlas != 0 && stats_.local_shadow_lights != 0 && (!local_shadow_atlas_.valid() || local_shadow_atlas_size_ != stats_.local_shadow_atlas)) {
        if (local_shadow_atlas_.valid()) device_.destroy(local_shadow_atlas_);
        r::TextureDesc ad;
        ad.width = stats_.local_shadow_atlas; ad.height = stats_.local_shadow_atlas;
        ad.format = sfmt;
        ad.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopyDest | r::TextureUsage::CopySource | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        ad.name = "local-shadow-atlas";
        local_shadow_atlas_ = device_.create_texture(ad);
        local_shadow_atlas_size_ = stats_.local_shadow_atlas;
        local_shadow_atlas_index_ = device_.bindless_index(local_shadow_atlas_);
        if (device_.capabilities().binding == r::BindingModel::TextureSlots) device_.set_table_sampler(local_shadow_atlas_index_, shadow_sampler_);
        local_shadow_atlas_state_ = r::ResourceState::Common;
        local_shadow_atlas_cleared_ = false;
    }
    part.next("environment");
    prepare_environment(settings);
    sky_buffer_ = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&sky_gpu_), sizeof sky_gpu_), r::BufferUsage::Constant, "sky-params");
    sky_seen_buffer_ = std::memcmp(&sky_seen_gpu_, &sky_gpu_, sizeof sky_gpu_) == 0 ? sky_buffer_ : frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&sky_seen_gpu_), sizeof sky_seen_gpu_), r::BufferUsage::Constant, "sky-seen-params");
    reflection_sky_buffer_ = env_custom_ ? frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&reflection_gpu_), sizeof reflection_gpu_), r::BufferUsage::Constant, "reflection-sky-params") : r::BufferHandle{};
    // the environment bake when an input changed (sky, reflection chain, ambient probe), before the camera block takes the probe
    bake_environment(settings);
    note_environment(settings);
    stats_.ambient_probe_pending = ambient_read_.buffer.valid();
    frame_scene_hdr_ = capturing_ || planar_clip_ ? (env_half_format_ == r::Format::RGBA16Float) : scene_hdr_active(settings);
    stats_.scene_hdr = frame_scene_hdr_;
    stats_.probe_atlas_format = probe_atlas_format_;
    post_ = (settings.post && camera_.camera.post_processing) || (settings.auto_exposure && camera_.camera.exposure_mode == ExposureMode::Auto) ? volumes_.evaluate(world, {camera_.world.m[12] + render_origin_.x, camera_.world.m[13] + render_origin_.y, camera_.world.m[14] + render_origin_.z}, &stats_.volumes, [this, &world](std::uint64_t e) { return extractor_.presented_hidden(e) || (held_count_.load(std::memory_order_acquire) != 0 && is_entity_held(world.id(), e)); }, &unbound_profiles_) : PostSettings{};
    if (!capturing_ && view_override_.active && view_override_.focus_distance > 0) {
        post_.depth_of_field.focus_distance.value = blended_focus(view_override_, post_.depth_of_field.focus_distance.value);
        post_.depth_of_field.focus_distance.override = true;
    }
    // a Volume code made names a project profile nothing bound: the asset binder binds it for the next frame
    for (const std::uint64_t id : unbound_profiles_) {
        if (documents_awaited() != 0) continue;  // on its way with its scene's document
        if (asset_binder_ && !core::is_script_local_id(id) && !unbindable_.contains(id)) note_missed(id, MissedAsset::VolumeProfile);
        else volumes_.warn_unbound(id);
    }
    unbound_profiles_.clear();
    frame_ldr_tonemap_ = capturing_ || planar_clip_ ? TonemappingMode::None : (settings.post && camera_.camera.post_processing && post_.tonemapping.mode.override) ? post_.tonemapping.mode.value : settings.display_transform;
    prepare_exposure(world, settings);
    prepare_gather(settings);
    if (camera_bare_ && settings.reflections != ReflectionsTier::Off) {
        RenderSettings none = settings;
        none.reflections = ReflectionsTier::Off;
        prepare_reflections(none);
    } else prepare_reflections(settings);
    const auto lighting2d = append_sprite_lights(world, render_origin_, light_records_);
    append_light_functions();
    fill_camera_block(settings, lighting2d.lights, lighting2d.edges);
    prepass_wants_plane_ = sun_visibility_this_camera();
    if (prepass_wants_plane_) for (Bucket& b : buckets_) {
        const GpuMaterial* rec = b.outline ? nullptr : materials_->record(b.material);
        if (rec != nullptr && takes_sun_read(b.program, b.variant, *rec, b.transparent, b.queue, materials_->depth_normals(b.material))) b.variant |= kLitSunRead;
    }
    prepare_sky_map();
    sky_display_gpu_.render_origin[3] = 1.0f / sky_map_scale_;
    sky_display_buffer_ = sky_map_active_ ? frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&sky_display_gpu_), sizeof sky_display_gpu_), r::BufferUsage::Constant, "sky-display-params") : r::BufferHandle{};
    const std::uint32_t samples = forward_samples(settings, camera_.camera);
    part.next("pipelines");
    std::size_t first_after_depth = buckets_.size();
    std::size_t first_transparent = buckets_.size();
    for (std::size_t i = 0; i < buckets_.size(); ++i) {
        if (buckets_[i].transparent) { first_transparent = i; break; }
        if (first_after_depth == buckets_.size() && material_is_after_depth_copy(false, buckets_[i].queue)) first_after_depth = i;
    }
    if (first_after_depth > first_transparent) first_after_depth = first_transparent;
    // The camera's depth and opaque textures when a transparent draw reads them.
    bool water_motion = false;
    const bool low_variant = low_profile_;
    struct Copies { bool depth = false, color = false; };
    const auto copies_of = [&](const RenderSettings& s) {
        Copies c;
        if (capturing_) return c;
        // a late opaque of the water reads the depth copied before it
        for (std::size_t i = first_after_depth; i < first_transparent; ++i) c.depth = c.depth || program_is_water(buckets_[i].program);
        for (std::size_t i = first_transparent; i < buckets_.size(); ++i) {
            const GpuMaterial* rec = materials_->record(buckets_[i].material);
            if (rec == nullptr) continue;
            // JAGE/Water reads both whatever the pipeline asks: absorption, shore fade and refraction are its look
            const bool water = program_is_water(buckets_[i].program), soft = !low_variant && (rec->flags & kSoftParticles) != 0, distorts = !low_variant && (rec->flags & kDistortion) != 0;
            // shader graphs with Scene Depth or Scene Color nodes (URP's _CameraDepthTexture, _CameraOpaqueTexture)
            const std::uint32_t needs = program_requirements(buckets_[i].program);
            c.depth = c.depth || water || (s.requires_depth_texture && (soft || (needs & shadergraph::kNeedsSceneDepth) != 0));
            c.color = c.color || water || (s.requires_opaque_texture && (distorts || (needs & shadergraph::kNeedsSceneColor) != 0));
        }
        if (!low_forms(s)) for (const ProceduralSource* src : procedural_sources_) { c.depth = c.depth || src->wants_scene_depth(); c.color = c.color || src->wants_scene_color(); }
        return c;
    };
    const Copies copies = copies_of(settings);
    bool wants_depth = copies.depth;
    const bool wants_opaque = copies.color;
    bool low_particle_without_copy = false;
    if (!capturing_) {
        for (std::size_t i = first_transparent; i < buckets_.size(); ++i) {
            const GpuMaterial* rec = materials_->record(buckets_[i].material);
            if (rec == nullptr) continue;
            if (low_variant && (((rec->flags & kSoftParticles) != 0 && settings.requires_depth_texture) ||
                                ((rec->flags & kDistortion) != 0 && settings.requires_opaque_texture)))
                low_particle_without_copy = true;
            if (program_is_water(buckets_[i].program)) {
                const auto response = temporal_response(*rec);
                if (!water_lens_form(buckets_[i].variant) && (response == TemporalResponse::Surface || response == TemporalResponse::SurfaceReactive))
                    water_motion = true;
            }
        }
    }
    if (low_particle_without_copy && !low_copies_warned_) {
        core::emit(core::Severity::Warning, "renderer", "the low-profile particle shaders omit soft particles and distortion even when camera copies are requested");
        low_copies_warned_ = true;
    }
    if (low_variant && !low_graph_copies_warned_) {
        for (const Bucket& b : buckets_) {
            const std::uint32_t needs = program_requirements(b.program);
            if (((needs & shadergraph::kNeedsSceneDepth) == 0 || wants_depth) &&
                ((needs & shadergraph::kNeedsSceneColor) == 0 || wants_opaque)) continue;
            core::emit(core::Severity::Warning, "renderer", "shader graph " + b.shader + ": a camera copy is unavailable, so its Scene Depth nodes read the far plane or its Scene Color nodes black");
            low_graph_copies_warned_ = true;
            break;
        }
    }
    // The targets beside the colour, for the passes that read them: velocity (with the depth) for motion blur and the features that ask for it, the
    // linear depth alone for depth of field, the scene depth copy, the other features and the procedural depth copies; else the colour alone.
    const auto views_motion = [&](const RenderSettings& s) { return (s.debug_view == kMotionDebugView || s.debug_view == kReactiveDebugView) && !capturing_; };
    blended_motion_ = frame_temporal_ || (views_motion(settings) && frame_scene_hdr_ && temporal_capable(device_.capabilities()));
    const bool procedural_depth = !capturing_ && std::ranges::any_of(procedural_sources_, [](const ProceduralSource* src) { return src->wants_opaque_depth(); });
    const auto targets_of = [&](const RenderSettings& s, const Copies& read) {
        const bool post_reads = s.post && s.post_effects && camera_.camera.post_processing;
        NextFrame t{.wants_depth = read.depth, .velocity = (post_reads && post_.motion_blur_active()) || s.forward_targets == ForwardTargets::Motion || views_motion(s) || overlay_keeps_motion(s)};
        t.depth = t.velocity || (post_reads && post_.dof_active()) || read.depth || s.forward_targets == ForwardTargets::Depth || exposure_wants_depth(s) || procedural_depth;
        if (!capturing_) for (const std::unique_ptr<RendererFeature>& f : features_) {
            if (!f->in_picture() || !(f->name() == DecalFeature::kName ? decals_read_depth(s) : f->requires_motion_depth())) continue;
            t.depth = true;
            t.velocity = t.velocity || f->requires_velocity();
        }
        // forward_split_ below, by what these settings put between the opaques and the transparents
        t.split = s.forward_split == ForwardSplit::Always || read.depth || read.color || first_after_depth < first_transparent || procedural_depth || decals_between(s) ||
                  ((s.final_gather != FinalGather::Off || reflections_wanted(s)) && first_transparent < buckets_.size()) || has_features(kSlotOpaques, kSlotTransparents, DecalFeature::kName);
        return t;
    };
    const NextFrame targets = targets_of(settings, copies);
    // what the change turns is read before the passes below sort the draws anew
    std::optional<RenderSettings> next_settings;
    NextFrame next_frame;
    if (asked_msaa != 0) { next_settings = next_frame_settings(settings); next_frame = targets_of(*next_settings, copies_of(*next_settings)); }
    bool reads_velocity = targets.velocity;
    motion_depth_ = targets.depth;
    reads_velocity = reads_velocity || frame_temporal_;
    motion_depth_ = motion_depth_ || frame_temporal_;
    forward_form_ = !frame_scene_hdr_ ? kFormColor : reads_velocity ? kFormMotion : motion_depth_ ? kFormDepth : kFormColor;
    if (!frame_scene_hdr_) { motion_depth_ = false; wants_depth = false; }
    auto partition_tail = [&](std::size_t end, std::size_t tail_count, auto&& move_to_tail) -> std::size_t {
        partition_buckets_.clear();
        partition_args_.clear();
        partition_buckets_.reserve(tail_count);
        partition_args_.reserve(tail_count * 5);
        std::size_t write = 0;
        for (std::size_t i = 0; i < end; ++i) {
            const std::uint32_t* a = indirect_args_.data() + i * 5;
            if (move_to_tail(buckets_[i])) {
                partition_buckets_.push_back(std::move(buckets_[i]));
                partition_args_.insert(partition_args_.end(), a, a + 5);
            } else {
                if (write != i) {
                    buckets_[write] = std::move(buckets_[i]);
                    std::memmove(indirect_args_.data() + write * 5, a, 20);
                }
                ++write;
            }
        }
        for (std::size_t i = 0; i < partition_buckets_.size(); ++i)
            buckets_[write + i] = std::move(partition_buckets_[i]);
        std::memcpy(indirect_args_.data() + write * 5, partition_args_.data(), partition_args_.size() * 4);
        return write;
    };
    // without independent blend, opaques that would mask or blend differently from target 0 split into a colour-only pass before copies
    const bool independent_blend = device_.capabilities().independent_blend;
    std::size_t first_color_only = first_after_depth;
    if (!independent_blend && frame_scene_hdr_ && forward_form_ != kFormColor && first_after_depth > 0) {
        const bool prev_warming = warming_;
        warming_ = true;
        std::size_t color_only_count = 0;
        for (std::size_t i = 0; i < first_after_depth; ++i) {
            bool co = bucket_needs_color_only(buckets_[i]);
            if (!co) {
                if (MaterialStages* st = material_stages(buckets_[i].program, buckets_[i].variant, buckets_[i].debug_group, forward_pass_of(forward_form_)); st != nullptr) {
                    if (fragment_ready(buckets_[i].program, *st, forward_pass_of(forward_form_)) &&
                        (forward_form_ == kFormMotion ? st->fs_motion : st->fs_depth) == nullptr) co = true;
                }
            }
            buckets_[i].color_only = co;
            if (co) ++color_only_count;
        }
        warming_ = prev_warming;
        if (color_only_count > 0)
            first_color_only = partition_tail(first_after_depth, color_only_count, [](Bucket& b) { return b.color_only; });
    }
    bool has_color_only_opaques = first_color_only < first_after_depth;
    const bool has_late_opaques = first_after_depth < first_transparent;
    stats_.skin_scatter = SkinScatterTier::Lookup;
    stats_.forward_skin_pass = false;
    stats_.skin_scatter_pass = false;
    stats_.skin_target_bytes = 0;
    std::size_t first_skin = first_color_only;
    if (frame_can_split_skin(settings, samples) && first_color_only > 0) {
        std::size_t skin_count = 0;
        for (std::size_t i = 0; i < first_color_only; ++i)
            if (bucket_skin_split_eligible(buckets_[i])) ++skin_count;
        if (skin_count > 0 && ensure_skin_scatter_gpu(samples, settings.debug_view == kSkinDebugView)) {
            first_skin = partition_tail(first_color_only, skin_count, [&](Bucket& b) {
                if (!bucket_skin_split_eligible(b)) return false;
                b.skin_split = true;
                b.variant |= kLitSkinSplit;
                return true;
            });
        }
    }
    bool has_skin_split = first_skin < first_color_only;
    if (has_skin_split) stats_.skin_scatter = settings.skin_scatter;
    const bool sky_matches_frame = independent_blend || !frame_scene_hdr_ || forward_form_ == kFormColor || !sky_visible_ || (forward_form_ == kFormMotion && ensure_sky_motion());
    const bool uniform_blend_split = !independent_blend && frame_scene_hdr_ && forward_form_ != kFormColor && (has_color_only_opaques || first_transparent < buckets_.size() || !sky_matches_frame);
    // the forward pass splits where a pass between the opaques and the transparents reads or draws (or late opaques or uniform blend need it)
    const bool gathering = stats_.final_gather != FinalGather::Off;
    const bool reflecting = stats_.reflections.tier != ReflectionsTier::Off;
    forward_split_ = ((gathering || reflecting) && first_transparent < buckets_.size()) || settings.forward_split == ForwardSplit::Always || wants_depth || wants_opaque || has_late_opaques || has_features(kSlotOpaques, kSlotTransparents) || decal_emissive_pass() || procedural_depth || has_skin_split || uniform_blend_split;
    stats_.motion_depth = motion_depth_;
    stats_.velocity = forward_form_ == kFormMotion;
    stats_.forward_split = forward_split_;
    // every pipeline the passes bind exists before recording: pass lambdas run on job threads and only read
    warming_ = true;
    std::optional<core::ZoneSequence> asked(std::in_place, "forward-pipelines", "renderer");
    const bool warm_low = low_forms(settings);
    const std::uint32_t warm_lit_frame = lit_frame_bits(settings, warm_low);
    const FeatureCensus warm_scene{stats_.dbuffer, prepass_wants_layers_, shore_frame(), snow_frame(), wet_frame(), terrain_sample_cells_};
    const bool warm_motion = forward_form_ == kFormMotion;
    const bool frame_ldr = !frame_scene_hdr_;
    std::vector<std::pair<CasterId, PipelineKey>> drawn_ids, pending_ids, refused_ids;
    std::vector<std::pair<float, PipelineKey>> waits;
    const std::uint8_t asked_forward_form = forward_form_;
    std::uint8_t widest_form = forward_form_;
    // a debug view's own programs: until they are made, or where one is refused, the prepass's surface stands for the opaque bucket
    const bool data_view = !capturing_ && shader_debug_view(settings) != 0, lit_shown = settings.debug_view != kWireframeDebugView && settings.debug_view != kOverdrawDebugView;
    bool plain_wanted = false, former_opaques = false;
    std::set<PipelineKey> view_waits;
    const bool stand_ins = stand_ins_ && !capturing_ && pipeline_maker_ != nullptr && settings.debug_view == 0;
    if (!capturing_) stats_.stand_in_draws = stats_.stand_in_waiting = 0;
    const auto ask_pipeline = [&](const PipelineKey& key) {
        if (!pipeline_maker_ || !program_is_water(key.program) || pipelines_.contains(key)) return pipeline(key);
        const std::int64_t left = exchange_frame_wait(0);
        const auto result = pipeline(key);
        (void)exchange_frame_wait(left);
        return result;
    };
    const auto ask_forward = [&](const Bucket& b, const PipelineKey& key) {
        const std::size_t known = pipelines_.size();
        const bool made = ask_pipeline(key).valid();
        if (pipelines_.size() != known) check_forward_key_in_census(b, settings, warm_lit_frame, warm_low, warm_scene, warm_motion, key);
        return made;
    };
    const auto ask_prepass = [&](const Bucket& b, const DepthNormalsKey& key) {
        const std::size_t known = depth_normals_pipelines_.size();
        (void)depth_normals_pipeline(key.program, key.variant, key.cull, key.layers, key.layout, key.flipped, key.plane);
        // the census names the bucket's own variant, which the lit frame's stands for in a debug view
        DepthNormalsKey listed = key;
        listed.variant = depth_normals_variant(b.program, b.variant);
        if (b.stands_for == 0xFFFFFFFFu && depth_normals_pipelines_.size() != known) check_depth_normals_key_in_census(b, settings, warm_lit_frame, warm_low, warm_scene, listed);
    };
    const auto caster_key = [&](const Bucket& b, const GpuMaterial* rec) { return generic_shadow_key(b, meshes_->mesh(b.mesh)->lods[b.lod], rec); };
    const bool shade_once = !capturing_ && cutouts_shade_once(settings, samples);
    ask_plain_water(samples, frame_ldr);
    make_fuller_first(samples, shade_once);
    if (makes_side_by_side()) {
        const auto lacks = [&](const Bucket& b) { return !pipelines_.contains(frame_forward_key(b, samples)); };
        const auto lacks_caster = [&](const Bucket& b) { return !program_has_shadow_stages(b.program) && !shadow_pipelines_.contains(caster_key(b, materials_->record(b.material))); };
        make_side_by_side(static_cast<std::size_t>(std::ranges::count_if(buckets_, lacks) + std::ranges::count_if(shadow_buckets_, lacks_caster)), [&] {
            for (std::size_t i = 0; i < buckets_.size(); ++i) {
                const Bucket& b = buckets_[i];
                PipelineKey key = frame_forward_key(b, samples);
                (void)ask_forward(b, key);
                if (b.sprite_stencil == 1 || b.sprite_stencil == 2) {
                    PipelineKey other = key;
                    other.stencil_state = sprite_mask_stencil(b.sprite_stencil == 1 ? 2 : 0);
                    (void)pipeline(other);
                }
                const bool prepass = !b.outline && material_takes_depth_normals(b.program, b.transparent, b.queue, materials_->depth_normals(b.material));
                if (prepass) ask_prepass(b, {b.program, prepass_variant(b), unpack_render_state(b.render_state).cull, prepass_wants_layers_, b.layout, b.flipped, prepass_wants_plane_});
                if (shade_once) (void)equal_programs(key, equal_pass(b, samples));
            }
            for (const Bucket& b : shadow_buckets_) {
                if (program_has_shadow_stages(b.program)) (void)stage_shadow_pipeline(b.program, b.variant, b.shadow_cull, b.layout, b.flipped);
                else (void)shadow_pipeline(caster_key(b, materials_->record(b.material)));
            }
        });
    }
    for (Bucket& b : buckets_) {
        PipelineKey fkey = frame_forward_key(b, samples);
        const auto pass = shade_once ? equal_pass(b, samples) : kEqualNone;
        asks_together_ = pass != kEqualNone;
        bool drawn = ask_forward(b, fkey), pair_making = false;
        const auto equal = equal_programs(fkey, pass);
        asks_together_ = false;
        b.solid_depth = pass == kEqualDepth;
        b.depth_equal = drawn && equal == MaterialPrograms::Made;
        std::optional<PipelineKey> waiting;
        if (drawn && equal == MaterialPrograms::Making) {
            pair_making = true;
            drawn = false;
            waiting = fkey;
            waiting->depth_equal = kEqualShade;
            if (samples > 1 && !forward_job(*waiting)) waiting->depth_pass(b.solid_depth);
        }
        if (b.sprite_stencil == 1 || b.sprite_stencil == 2) {
            PipelineKey other = fkey;
            other.stencil_state = sprite_mask_stencil(b.sprite_stencil == 1 ? 2 : 0);
            drawn = pipeline(other).valid() && drawn;
            pair_making = pending_pipelines_.contains(other);
        }
        if (drawn && !capturing_ && samples_terrain(b.program) && prepass_asked(settings) && material_takes_depth_normals(b.program, b.transparent, b.queue, materials_->depth_normals(b.material))) keep_ground_pair(b, fkey, samples);
        const auto in_making = [&] { return pair_making || pending_pipelines_.contains(fkey) || stages_in_making(fkey.program, fkey.variant, fkey.debug_group, forward_pass_of(fkey.aux, fkey.ldr)); };
        const std::uint8_t asked_form = fkey.aux;
        const bool asked_skin = b.skin_split;
        // the scatter reads the depth and normals of the pre-pass: split skin draws with both pipelines made
        bool without_split = false;
        if (b.skin_split && !capturing_) {
            const DepthNormalsKey dkey{b.program, depth_normals_variant(b.program, b.variant), unpack_render_state(b.render_state).cull, prepass_wants_layers_, b.layout, b.flipped, prepass_wants_plane_};
            without_split = !depth_normals_pipeline(dkey.program, dkey.variant, dkey.cull, dkey.layers, dkey.layout, dkey.flipped, dkey.plane).valid() && depth_normals_in_making(dkey);
        }
        // also one that stands in a former form; until each opaque writes what water and glass read, what is seen through keeps its place behind them
        if (!drawn && !b.outline && !(b.transparent && former_opaques) && !capture_waits() && in_making()) {
            const float size = bucket_view_size(b, waits.empty());
            const auto& job = waiting ? *waiting : fkey;
            if (!waits.empty() && waits.back().second == job) waits.back().first = std::max(waits.back().first, size);
            else waits.emplace_back(size, job);
        }
        if (!capturing_ && (without_split || (!drawn && in_making())) && keeps_former_form(b, fkey, without_split, shade_once)) {
            if (b.program == kWaterProgram) {
                materials_->water_pending_ = true;
                note_programs(b.material, MaterialPrograms::Making);
            }
            drawn = true;
            if (fkey.aux != asked_form || b.skin_split != asked_skin) ++stats_.kept_forms;
            former_opaques = former_opaques || (!b.transparent && fkey.aux != asked_form);
        }
        if (!capturing_ && b.program == kWaterProgram && pipeline_maker_ != nullptr && !water_lens_form(b.variant)) {
            const auto refused = [&](std::uint32_t variant) {
                const std::string cause = "water surface variant " + std::to_string(variant);
                if (drawn_stages(kWaterProgram, variant, b.debug_group) != nullptr && refusals_warned_.insert(cause).second)
                    core::emit(core::Severity::Error, "renderer", cause + " failed to build, keeping the available water surface");
                note_programs(b.material, MaterialPrograms::Failed);
            };
            if (const auto it = materials_->water_changes_.find(b.material); it != materials_->water_changes_.end()) {
                auto& change = it->second;
                Bucket next = b;
                next.variant = lit_bucket_variant(b.program, change.record.variant, warm_lit_frame, settings, change.record, false);
                if (fuller_first_) next.debug_group &= static_cast<StageGroup>(~kLightStages);
                const PipelineKey key = frame_forward_key(next, samples);
                // One frame to replace a moving choice. Every camera using the record must be able to switch.
                const bool ready = forward_made(next, key) || (change.seen && ask_pipeline(key).valid());
                change.ready = ready && (!change.asked || change.ready);
                change.asked = true;
                if (ready || !change.seen || pending_pipelines_.contains(key) || stages_in_making(key.program, key.variant, key.debug_group, forward_pass_of(key.aux, key.ldr))) {
                    materials_->water_pending_ = true;
                    note_programs(b.material, MaterialPrograms::Making);
                } else refused(next.variant);
            }
            if (!drawn) {
                if (in_making()) {
                    materials_->water_pending_ = true;
                    note_programs(b.material, MaterialPrograms::Making);
                } else refused(b.variant);
                Bucket plain = b;
                plain.variant = kPlainWaterVariant;
                plain.debug_group = low_profile_ ? StageGroup{0} : kBlendedStages;
                const PipelineKey key = pipeline_key(plain, samples, kFormColor, frame_ldr);
                if (asks_plain_water_ ? ask_drawn_water(key) : forward_made(plain, key)) {
                    b = std::move(plain);
                    fkey = key;
                    drawn = true;
                    ++stats_.stand_in_draws;
                    if (asked_form != kFormColor) ++stats_.kept_forms;
                }
            }
        }
        if (!capturing_) note_programs(b.material, drawn ? MaterialPrograms::Made : in_making() ? MaterialPrograms::Making : MaterialPrograms::Failed);
        if (stand_ins && !drawn && in_making()) {
            if (const std::uint32_t program = stand_in_program(b); program != kMaterialPrograms) {
                Bucket plain = b;
                take_stand_in(plain, program);
                const PipelineKey plain_key = frame_forward_key(plain, samples);
                asks_stand_in_ = true;
                const bool made = pipeline(plain_key).valid();
                asks_stand_in_ = false;
                // a refused stand-in leaves the bucket as it was: undrawn until its own program is made
                if (made || pending_pipelines_.contains(plain_key) || stages_in_making(program, plain.variant)) {
                    b = std::move(plain);
                    fkey = plain_key;
                    waiting.reset();
                    pair_making = false;
                    drawn = made;
                    ++(made ? stats_.stand_in_draws : stats_.stand_in_waiting);
                }
            }
        }
        b.undrawn = !capturing_ && !data_view && !drawn && in_making();
        b.form = fkey.aux;
        if (form_width(b.form) > form_width(widest_form)) widest_form = b.form;
        if (!b.outline) {
            const CasterId id{b.material, b.layout, b.flipped};
            const bool making = !drawn && in_making();
            const bool plain = data_view && !drawn && material_takes_depth_normals(b.program, b.transparent, b.queue, materials_->depth_normals(b.material));
            if (making && settings.debug_view != 0 && lit_shown) view_waits.insert(fkey);
            if (plain && !making) warn_view_refused(b, settings.debug_view, true);
            plain_wanted = plain_wanted || plain;
            if (drawn || plain) drawn_ids.emplace_back(id, fkey);
            else if (making) { if (!capture_waits()) pending_ids.emplace_back(id, waiting ? *waiting : fkey); }
            else refused_ids.emplace_back(id, fkey);
        }
    }
    // a frame that sees no water does not split: its draws ahead ask the pipeline of one that does
    asks_together_ = true;
    for (const Bucket& b : ahead_buckets_) {
        if (b.transparent) { (void)ask_pipeline(split_forward_key(b, samples, frame_ldr)); continue; }
        const auto held = std::ranges::find(ahead_made_, b.material);
        const bool made = ask_opaque_ahead(b, frame_forward_key(b, samples), prepass_asked(settings), shade_once);
        if (made && held == ahead_made_.end()) ahead_made_.push_back(b.material);
        else if (!made && held != ahead_made_.end()) ahead_made_.erase(held);
    }
    if (cull_ && !cull_->waiting_programs.empty() && !capturing_) {
        std::erase_if(cull_->waiting_programs, [&](const CasterId& id) {
            const auto* rec = materials_->record(id.material);
            if (!rec) return true;
            auto b = group_bucket(id, *rec, settings);
            const auto key = frame_forward_key(b, samples);
            const bool prepass = !b.transparent && prepass_asked(settings);
            bool ready = ask_opaque_ahead(b, key, prepass, shade_once);
            if (const std::uint32_t program = ready || !stand_ins ? kMaterialPrograms : stand_in_program(b); program != kMaterialPrograms) {
                Bucket plain = b;
                take_stand_in(plain, program);
                asks_stand_in_ = true;
                (void)pipeline(frame_forward_key(plain, samples));
                asks_stand_in_ = false;
            }
            if (settings.lod_arrival_fade && settings.lod_cross_fade) {
                b.fading = true;
                b.variant = bucket_variant(b.program, *rec, warm_lit_frame, settings, true);
                ready = ask_opaque_ahead(b, frame_forward_key(b, samples), prepass, shade_once) && ready;
            }
            return ready;
        });
    }
    if (!capturing_ && !ahead_materials_.empty()) warm_ahead_materials(settings, warm_lit_frame, samples);
    settle_bound_groups(settings, samples, stand_ins);
    ask_world(settings, samples, frame_ldr, shade_once);
    asks_together_ = false;
    make_largest_first(waits);
    asked->next("forward-casters");
    settle_forward_casters(drawn_ids, pending_ids, refused_ids);
    count_triangles(settings);
    bool kept = stats_.kept_forms != 0;
    if (!capturing_ && frame_scene_hdr_ && pipeline_maker_ != nullptr) {
        // the sky and the camera image keep their form too: one with fewer targets has its own pass, one with more widens the frame's
        const auto keeps = [&](const auto& pipelines, const auto& pending, auto&& key, auto&& ask) {
            const auto made = [&](std::uint8_t form) { const auto it = pipelines.find(key(form)); return it != pipelines.end() && it->second.valid(); };
            if (made(asked_forward_form) || (forward_split_ && made(kFormColor))) return;
            const auto form = std::find_if(kFormsByTargets.begin(), kFormsByTargets.end(), made);
            if (form == kFormsByTargets.end()) return;
            ask(asked_forward_form);
            if (made(asked_forward_form)) return;
            if (forward_split_ && asked_forward_form != kFormColor) ask(kFormColor);
            // one the device cannot make in the frame's form is never waited for
            if (!pending.contains(key(asked_forward_form)) && !pending.contains(key(kFormColor))) return;
            kept = true;
            if (form_width(*form) > form_width(widest_form)) widest_form = *form;
        };
        const bool image = background_.texture.valid() && !secondary_, lit_clear = !sky_visible_ && !image && fog_lights_this_frame();
        if (sky_visible_ || lit_clear) keeps(skybox_pipelines_, pending_skybox_, [&](std::uint8_t form) { return std::tuple{samples, form, false, lit_clear}; }, [&](std::uint8_t form) { (void)skybox_pipeline(samples, form, false, lit_clear); });
        if (image) keeps(background_pipelines_, pending_background_, [&](std::uint8_t form) { return std::tuple{samples, form, false}; }, [&](std::uint8_t form) { (void)background_pipeline(samples, form); });
    }
    if (kept) {
        // the frame's opaque pass draws the widest form, the passes after it the others: the opaques of its form come first, then the split skin
        forward_form_ = widest_form;
        motion_depth_ = motion_depth_ || forward_form_ != kFormColor;
        forward_split_ = true;
        const auto to_tail = [&](std::size_t end, auto&& moves) {
            const std::size_t n = static_cast<std::size_t>(std::count_if(buckets_.begin(), buckets_.begin() + static_cast<std::ptrdiff_t>(end), moves));
            return n == 0 ? end : partition_tail(end, n, moves);
        };
        first_color_only = to_tail(first_after_depth, [&](const Bucket& b) { return !b.skin_split && b.form != forward_form_; });
        first_skin = to_tail(first_color_only, [](const Bucket& b) { return b.skin_split; });
        // in a frame of the colour alone those are the opaques' pass itself
        if (forward_form_ != kFormColor) (void)to_tail(first_after_depth, [](const Bucket& b) { return !b.skin_split && b.form == kFormColor; });
        has_color_only_opaques = first_color_only < first_after_depth;
        has_skin_split = first_skin < first_color_only;
        stats_.motion_depth = motion_depth_;
        stats_.velocity = forward_form_ == kFormMotion;
        stats_.forward_split = true;
    }
    asked->next("shadow-pipelines");
    for (Bucket& b : shadow_buckets_) {
        const auto own_made = [&] { return stage_shadow_pipeline(b.program, b.variant, b.shadow_cull, b.layout, b.flipped).valid(); };
        bool own = program_has_shadow_stages(b.program);
        const std::uint32_t other_ground = b.variant ^ static_cast<std::uint32_t>(kLitGraphCells);
        // a form the pack lacks: the caster reads the ground plainly
        if (own && cells_bit(b.program) != 0u && !own_made() && !record_stage_shadow_pending(b.program, b.variant, b.shadow_cull, b.layout, b.flipped)) b.variant = other_ground;
        if (own && !own_made() && record_stage_shadow_pending(b.program, b.variant, b.shadow_cull, b.layout, b.flipped) && !capture_waits()) {
            // the views that skip it, or draw its stand-in, draw again once its own stages are made
            shadow_pipeline_skipped_ = true;
            skipped_by_shadow({b.material, b.layout, b.flipped});
            if (samples_terrain(b.program) && stage_shadow_made(b.program, other_ground, b.shadow_cull, b.layout, b.flipped)) b.variant = other_ground;
            else if (const std::uint32_t program = stand_ins ? stand_in_program(b, true) : kMaterialPrograms; program != kMaterialPrograms) {
                take_stand_in(b, program);
                own = program_has_shadow_stages(program);
                asks_stand_in_ = true;
                if (own && !own_made()) (void)record_stage_shadow_pending(b.program, b.variant, b.shadow_cull, b.layout, b.flipped);
                asks_stand_in_ = false;
            }
        }
        if (!own) {
            const GpuMaterial* rec = materials_->record(b.material);
            const ShadowCasterKey key = caster_key(b, rec);
            asks_stand_in_ = stand_ins;  // the engine's own caster stages: only the pipeline is made
            const std::uint32_t source = b.shared_graph_shadow ? cull_shadow_key(b.cull_key).program : b.program;
            if (b.stands_for == 0xFFFFFFFFu && rec != nullptr && !shadow_caster_keys_contain(source, *rec, key, allow_flipped_in_census_check(b.material))) {
                core::emit(core::Severity::Error, "renderer",
                           "shadow pass key not in shadow_caster_keys: clip=" + std::to_string(key.clip ? 1 : 0) +
                           " cull=" + std::to_string(key.cull) + " packed=" + std::to_string(key.packed ? 1 : 0) +
                           " layout=" + std::to_string(key.layout) + " flipped=" + std::to_string(key.flipped ? 1 : 0));
            }
            if (!shadow_pipeline(key).valid() && pending_shadow_.contains(key) && !capture_waits()) { shadow_pipeline_skipped_ = true; skipped_by_shadow({b.material, b.layout, b.flipped}); }
            asks_stand_in_ = false;
        }
    }
    asked->next("depth-normals-pipelines");
    for (Bucket& b : buckets_) {
        b.depth_normals = !b.outline && material_takes_depth_normals(b.program, b.transparent, b.queue, materials_->depth_normals(b.material));
        b.glass = !b.outline && b.vegetation == 0xFFFFFFFFu && !b.count_args.valid() && stats_.reflections.tier != ReflectionsTier::Off && settings.reflections_transparent && materials_->record(b.material) != nullptr &&
                  material_reflects_through(b.program, *materials_->record(b.material), b.transparent, materials_->depth_normals(b.material));
        if (b.glass) {
            b.prepass_variant = prepass_variant(b);
            const DepthNormalsKey gkey{b.program, b.prepass_variant, unpack_render_state(b.render_state).cull, false, b.layout, b.flipped};
            const std::size_t known = depth_normals_pipelines_.size();
            (void)depth_normals_pipeline(gkey.program, gkey.variant, gkey.cull, gkey.layers, gkey.layout, gkey.flipped);
            DepthNormalsKey listed = gkey;
            listed.variant = depth_normals_variant(b.program, b.variant);
            if (depth_normals_pipelines_.size() != known) check_depth_normals_key_in_census(b, settings, warm_lit_frame, warm_low, warm_scene, listed);
        }
        if (b.depth_normals) {
            b.prepass_variant = prepass_variant(b);
            const DepthNormalsKey dkey{b.program, b.prepass_variant, unpack_render_state(b.render_state).cull, prepass_wants_layers_, b.layout, b.flipped, prepass_wants_plane_};
            asks_stand_in_ = b.stands_for != 0xFFFFFFFFu;
            ask_prepass(b, dkey);
            asks_stand_in_ = false;
        }
    }
    settle_prepass_plane();
    // Only the first opaque pass draws coverage, never a kept form in a pass of its own.
    stats_.depth_equal_draws = stats_.coverage_draws = stats_.solid_depth_draws = 0;
    if (kept) for (std::size_t i = first_skin; i < first_after_depth; ++i) buckets_[i].depth_equal = false;
    stats_.held_settings = asked_msaa != 0;
    if (next_settings) ask_next_settings(settings, *next_settings, asked_msaa, samples, next_frame);
    warming_ = false;
    if (!capturing_) stats_.view_waiting = static_cast<std::uint32_t>(view_waits.size());
    asked->next("water-and-streams");
    prepare_water();
    prepare_zero_stream();
    asked.reset();
    occlusion_plan(settings, samples);  // the tested draws and their list space, before the store places the lists
    part.next("frame-buffers");
    const std::uint32_t clusters = settings.cluster_x * settings.cluster_y * settings.cluster_z;
    // without a motion target the graphs' vertex stages run once
    if (forward_form_ != kFormMotion) std::fill_n(camera_block_.begin() + offsetof(CameraBlock, prev_time) / 4, 12, 0.0f);
    camera_buffer_ = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(camera_block_.data()), camera_block_.size() * 4), r::BufferUsage::Constant, "camera");
    if (!submit_store(graph)) {
        if (!shadow_buckets_.empty()) owed_whole_ = true;
        occlusion_active_ = occlusion_dn_active_ = occlusion_shadows_active_ = false;
        stats_.occlusion = stats_.occlusion_depth_normals = stats_.occlusion_shadows = false;
        if (store_windows_.empty()) {
            cull_->gpu = false;
            stats_.gpu_cull = stats_.gpu_shadow_cull = false;
        }
    }
    cull_submit(graph);   // the GPU cull stage's lists and draw arguments after them
    if (!capturing_) for (ProceduralSource* s : procedural_sources_) s->record_ahead(*this, graph, procedural_reads_);
    const bool test_plants = occlusion_active_ && vegetation_source_ && vegetation_source_->feedback().active;
    if (!test_plants && (!capturing_ || capture_plants_) && vegetation_source_) vegetation_source_->record(*this, graph);
    core::counter("draws", "renderer", stats_.draws);  // the camera commands recorded, a draw run counted once
    stats_.store_records = store_live_;
    stats_.store_written = store_written_;
    stats_.store_built = store_built_;
    stats_.store_unreachable = store_unreachable_;
    stats_.store_bytes = store_bytes_;
    stats_.store_frame_records = transient_count_;
    stats_.store_bytes_peak = store_bytes_peak_;
    stats_.store_entered = store_entered_;
    stats_.store_left = store_left_;
    stats_.store_carried = store_carried_;
    stats_.store_remade = store_remade_;
    stats_.store_compacted = store_compacted_;
    std::uint32_t waiting = 0;
    for (const StoreBatch& b : store_batches_) for (const std::uint32_t s : b.slots) waiting += store_wait_[s] != 0 && store_wait_batch_[s] == b.id ? 1u : 0u;
    stats_.store_waiting = waiting;
    stats_.culling_frozen = frozen_;
    stats_.visible_bytes = static_cast<std::uint64_t>(visible_.size()) * 8;
    // Light records: a storage buffer, a 64 KiB constant buffer in the low profile; the slots profile reads them from record textures.
    const bool record_constants = low_profile_ && !slot_records_;
    record_kind_ = record_constants ? r::BindingKind::ConstantBuffer : r::BindingKind::StorageBuffer;
    auto record_table = [&](const std::vector<float>& rec, std::string_view name) {
        const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(rec.data()), rec.size() * 4);
        if (!record_constants) return frame_buffer(bytes, r::BufferUsage::Storage, name);
        std::vector<std::uint8_t> table(kRecordTableBytes, 0);
        std::memcpy(table.data(), bytes.data(), std::min<std::size_t>(bytes.size(), kRecordTableBytes));
        return frame_buffer(table, r::BufferUsage::Constant, name);
    };
    light_buffer_ = record_table(light_records_, "lights");
    indirect_buffer_ = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(indirect_args_.data()), indirect_args_.size() * 4), r::BufferUsage::Indirect | r::BufferUsage::Storage, "indirect");
    // the shadow-view records: a storage buffer in every profile, so every view has its record however many there are
    shadow_buffer_ = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(shadow_records_.data()), shadow_records_.size() * 4), r::BufferUsage::Storage, "shadow-views");
    r::BufferDesc cbd;
    cbd.size = static_cast<std::uint64_t>(clusters) * kClusterStride * 4;
    cbd.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
    cbd.memory = r::MemoryKind::Upload;
    cbd.name = "clusters";
    // the light culling is a compute pass: a frame whose lights reach every cluster alike (the sun, no probe) writes the lists here and records none
    const std::uint32_t light_count = stats_.lights;
    const std::uint32_t probe_total = capturing_ ? 0u : static_cast<std::uint32_t>(probe_records_.size());
    const std::uint32_t light_limit = std::clamp(settings.max_lights_per_cluster, 1u, kMaxLightsPerCluster) | (settings.additional_lights == AdditionalLights::Disabled ? 0x80000000u : 0u);
    std::vector<std::uint32_t> row;
    const bool uniform_ok = uniform_cluster_row(light_records_, light_count, main_light_, light_limit, settings.light_fold, row);
    // without a surface only the lamps in the fog and a feature that asks for them read the lists
    const bool unread = camera_bare_ && !bare_lists_ && !fog_lights_this_frame();
    if (unread && !uniform_ok) row.assign(kClusterStride, 0u);
    const bool cull_on_gpu = !unread && (probe_total != 0 || !uniform_ok);
    // the fold variant only where a light can drop: more lights than the cap, Disabled with another light, or a light without its atlas tile
    std::uint32_t others = 0;
    bool marked = false;
    for (std::uint32_t i = 0; i < light_count; ++i) {
        if (i + 1u == main_light_) continue;
        ++others;
        marked = marked || light_records_[static_cast<std::size_t>(i) * 16 + 15] < -0.5f;
    }
    const std::uint32_t cap = std::min(light_limit & 0xFFFFu, kMaxLightsPerCluster), room = main_light_ != 0u ? std::min(cap, kMaxLightsPerCluster - 1u) : cap;
    const bool fold = settings.light_fold && (marked || others > room || ((light_limit & 0x80000000u) != 0u && others > 0));
    const bool share = fold && others > room && settings.additional_lights != AdditionalLights::Disabled;
    // the compute pass's lists made on the job system instead: the same words into the same buffers (cluster_lists.cpp)
    const bool cull_on_cpu = cull_on_gpu && (cpu_cluster_lists_ || cs_ == nullptr || (!capture_waits() && !(fold ? cluster_fold_pipeline_ : cluster_pipeline_).ready_off_frame()));
    std::vector<std::uint32_t> cpu_lights, cpu_probes;
    stats_.cluster_cpu = cull_on_cpu;
    if (cull_on_cpu) {
        CameraBlock cb;
        std::memcpy(&cb, camera_block_.data(), sizeof cb);
        ClusterInputs in;
        in.view = cb.view;
        in.projection = cb.projection;
        std::memcpy(in.viewport, cb.viewport, sizeof in.viewport);
        std::memcpy(in.cluster, cb.cluster, sizeof in.cluster);
        std::memcpy(in.position, cb.position, sizeof in.position);
        in.main_light = cb.main_light;
        in.lights = light_records_;
        in.light_count = light_count;
        in.probes = probe_records_;
        in.probe_count = probe_total;
        in.rotation = settings.reflection_probe_rotation;
        in.light_limit = light_limit;
        in.fold = fold;
        cpu_lights.assign(static_cast<std::size_t>(clusters) * kClusterStride, 0u);
        cpu_probes.assign(static_cast<std::size_t>(clusters) * (kMaxVisibleReflectionProbes + 1), 0u);
        const std::size_t chunks = (clusters + 63) / 64;
        for (unsigned phase = 0; phase <= static_cast<unsigned>(share); ++phase) {
            in.share_pass = phase != 0;
            const auto run = [&](std::size_t begin, std::size_t end) {
                for (std::size_t k = begin; k < end; ++k) cluster_lists_cpu(in, cpu_lights, cpu_probes, static_cast<std::uint32_t>(k * 64), std::min(clusters, static_cast<std::uint32_t>(k * 64 + 64)));
            };
            if (jobs::started() && chunks > 1) {
                jobs::Counter done;
                jobs::ParallelForDesc pf;
                pf.name = "cluster-lists";
                pf.subsystem = "renderer";
                pf.count = chunks;
                pf.signal = &done;
                pf.fn = run;
                jobs::parallel_for(std::move(pf));
                jobs::wait(done);
            } else run(0, chunks);
        }
        stats_.cluster_fold = fold;
    }
    const auto write_upload = [&](r::BufferHandle b, std::span<const std::uint8_t> data) {
        if (!b.valid() || data.empty()) return;
        if (void* p = device_.map(b); p != nullptr) {
            std::memcpy(p, data.data(), data.size());
            device_.unmap(b);
        }
    };
    if (!cull_on_gpu) {
        if (row != uniform_row_ || uniform_clusters_.size() != cbd.size) {
            uniform_row_ = row;
            uniform_clusters_.resize(static_cast<std::size_t>(cbd.size));
            for (std::uint32_t c = 0; c < clusters; ++c) std::memcpy(uniform_clusters_.data() + static_cast<std::size_t>(c) * row.size() * 4, row.data(), row.size() * 4);
        }
        cluster_buffer_ = kept_buffer(kept_clusters_, kept_cluster_bytes_, cbd, uniform_clusters_);
    } else if (cull_on_cpu) {
        cluster_buffer_ = acquire_cluster_buffer(cluster_upload_ring_, cbd);
        write_upload(cluster_buffer_, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(cpu_lights.data()), cpu_lights.size() * 4));
    } else {
        cbd.memory = r::MemoryKind::Device;  // the cull pass overwrites every word in device memory (no upload heap write state on D3D12)
        cluster_buffer_ = acquire_cluster_buffer(cluster_device_ring_, cbd);
    }
    cluster_bytes_ = cbd.size;
    // reflection probes: the records (zeros when there are none) and the per-cluster probe lists
    {
        const std::uint32_t probe_count = capturing_ ? 0u : static_cast<std::uint32_t>(probe_records_.size());
        // The ambient records and then the wet banks follow the probes in the same table, outside the clusters' count.
        static_assert(sizeof(WaterBank) == sizeof(GpuReflectionProbe));
        const std::size_t banks = wet_frame() ? water_frame_.banks.size() : 0, first_bank = probe_count + extractor_.ambient.size();
        const std::size_t index_bytes = banks != 0 && water_frame_.bank_index ? water_frame_.bank_index->size() : 0;
        const std::size_t field_bytes = banks != 0 && water_frame_.bank_fields ? water_frame_.bank_fields->size() : 0;
        const std::size_t dry_records = (index_bytes + field_bytes + sizeof(WaterBank) - 1) / sizeof(WaterBank);
        probe_upload_.assign(std::max<std::size_t>(1, first_bank + banks + dry_records), GpuReflectionProbe{});
        if (banks != 0) std::memcpy(static_cast<void*>(probe_upload_.data() + first_bank), water_frame_.banks.data(), banks * sizeof(WaterBank));
        if (index_bytes != 0) {
            auto* index = reinterpret_cast<std::uint8_t*>(probe_upload_.data() + first_bank + banks);
            std::memcpy(index, water_frame_.bank_index->data(), index_bytes);
            if (field_bytes != 0) std::memcpy(index + index_bytes, water_frame_.bank_fields->data(), field_bytes);
        }
        for (std::uint32_t i = 0; i < probe_count; ++i) {
            probe_upload_[i] = probe_records_[i];
            probe_upload_[i].box_min[3] = probe_inverse_scales_[i];
        }
        // Only the reflection prefix enters the clusters. The ambient suffix shares its binding.
        for (std::size_t i = 0; i < extractor_.ambient.size(); ++i) {
            const auto& a = extractor_.ambient[i];
            auto& record = probe_upload_[probe_count + i];
            static_assert(sizeof record.mip_scale_offset == sizeof a.sh);
            std::memcpy(record.mip_scale_offset, a.sh, sizeof a.sh);
        }
        probe_buffer_ = frame_buffer({reinterpret_cast<const std::uint8_t*>(probe_upload_.data()), probe_upload_.size() * sizeof(GpuReflectionProbe)}, r::BufferUsage::Storage, "reflection-probes");
        r::BufferDesc pbd = cbd;
        pbd.size = static_cast<std::uint64_t>(clusters) * (kMaxVisibleReflectionProbes + 1) * 4;
        pbd.name = "cluster-probes";
        if (cull_on_cpu) {
            cluster_probe_buffer_ = acquire_cluster_buffer(cluster_probe_upload_ring_, pbd);
            write_upload(cluster_probe_buffer_, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(cpu_probes.data()), cpu_probes.size() * 4));
        } else if (!cull_on_gpu) {
            // no pass writes the lists: zeros, kept while their size repeats
            const std::vector<std::uint8_t> probe_zero(static_cast<std::size_t>(pbd.size), 0);
            cluster_probe_buffer_ = kept_buffer(kept_cluster_probes_, kept_cluster_probe_bytes_, pbd, probe_zero);
        } else {
            cluster_probe_buffer_ = acquire_cluster_buffer(cluster_probe_device_ring_, pbd);
        }
    }
    materials_->sync_skin_lookup(*textures_);  // before submit_uploads: lookup bands from loaded profiles
    materials_->compose_form_globals();  // before the records upload: the world grade writes into them
    prepare_basemap_bakes();
    const r::BufferHandle materials = materials_->buffer();
    material_constants_ = low_profile_ ? materials_->constant_buffer() : r::BufferHandle{};
    (void)materials_->terrain_layer_buffer();  // uploaded before recording: the passes bind it from job threads
    (void)materials_->extension_buffer();
    graph_property_buffer_ = prepare_graph_property_buffer();      // shader graph material blocks plus per-instance overrides
    graph_global_buffer_ = materials_->graph_global_buffer();      // and their global properties
    if (history()) materials_->keep_globals();
    if (textures_->only_streaming_upload() && uploads_in_flight_.empty() &&
        uploads_requested_ == uploads_completed_.load(std::memory_order_relaxed)) {
        graph.prepend_graphics([this, caller = platform::current_thread_id()](rhi::CommandList& list) -> rg::Graph::GraphicsReceipt {
            if (!textures_->only_streaming_upload()) return {};
            const auto start = platform::thread_cpu_ns();
            std::vector<rhi::BufferHandle> staging;
            textures_->record_uploads(list, staging);
            const auto elapsed = platform::thread_cpu_ns() - start;
            const bool local = platform::current_thread_id() == caller;
            return [this, buffers = std::move(staging), elapsed, local](std::uint64_t fence) {
                if (local) mip_upload_ns_ += elapsed;
                else mip_copy_job_ns_ += elapsed;
                const auto finish = platform::thread_cpu_ns();
                textures_->uploads_submitted(fence, fence != 0);
                for (const auto buffer : buffers) device_.destroy(buffer);
                mip_upload_ns_ += platform::thread_cpu_ns() - finish;
                core::counter("mip.upload_ns", "renderer", mip_upload_ns_);
            };
        });
    } else {
        submit_uploads();
    }
    wait_for_cameras(graph);
    part.next("declare-passes");
    add_light_layer_passes(graph);
    const rg::BufferId clusters_id = graph.import_buffer(cluster_buffer_, r::ResourceState::Common, "cluster-lights");
    const rg::BufferId cluster_probes_id = graph.import_buffer(cluster_probe_buffer_, r::ResourceState::Common, "cluster-probes");
    if (cull_on_gpu && !cull_on_cpu) {
        graph.export_resource(clusters_id, r::ResourceState::Common);
        graph.export_resource(cluster_probes_id, r::ResourceState::Common);
    }
    const rg::BufferId indirect_id = graph.import_buffer(indirect_buffer_, r::ResourceState::Common, "indirect-args");
    r::TextureDesc color_desc;
    color_desc.width = settings.width; color_desc.height = settings.height;
    color_desc.format = frame_scene_hdr_ ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
    color_desc.samples = samples;
    color_desc.usage = samples > 1 ? r::TextureUsage::RenderTarget : (r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless);
    color_desc.name = "scene-color-msaa";
    r::TextureDesc resolved_desc = color_desc;
    resolved_desc.samples = 1;
    resolved_desc.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    resolved_desc.name = "scene-color";
    r::TextureDesc depth_desc;
    depth_desc.width = settings.width; depth_desc.height = settings.height;
    depth_desc.format = scene_depth_format();
    depth_desc.samples = samples;
    depth_desc.usage = r::TextureUsage::DepthStencil;
    depth_desc.name = "scene-depth";
    const rg::TextureId color = graph.create_texture(color_desc);
    const rg::TextureId depth = graph.create_texture(depth_desc);
    const rg::TextureId scene = samples > 1 ? graph.create_texture(resolved_desc) : color;
    // the linear depth target exists for a frame whose passes read it (motion_depth_), the velocity target for one that reads it too (kFormMotion)
    rg::TextureId velocity_ms, lineardepth_ms, velocity, lineardepth;
    const std::uint32_t depth_samples_slot = linear_depth_resolve_program_ != nullptr && linear_depth_resolve_program_->fs != nullptr ? linear_depth_resolve_program_->fs->slot("gDepthSamples") : r::kNoParameterSlot;
    const bool depth_samples_named = depth_samples_slot != r::kNoParameterSlot;  // a device of texture slots, which has no hardware resolve to take instead
    if (forward_form_ == kFormMotion) {
        r::TextureDesc velocity_desc = color_desc;
        velocity_desc.format = motion_format(samples);
        velocity_desc.name = "scene-velocity-msaa";
        velocity_ms = graph.create_texture(velocity_desc);
        r::TextureDesc velocity_res = resolved_desc; velocity_res.format = r::Format::RG16Float; velocity_res.name = "scene-velocity";
        velocity = samples > 1 ? graph.create_texture(velocity_res) : velocity_ms;
    }
    // a frame of the method draws into the camera's own motion and depth targets, which the next frame's resolve reads
    const bool temporal_targets = frame_temporal_ && frame_upscaler_ == UpscalerBackend::None && temporal_ && temporal_->prepared && samples == 1 && forward_form_ == kFormMotion;
    rg::TextureId temporal_depth;
    if (temporal_targets) { import_temporal_targets(graph, velocity, temporal_depth); velocity_ms = velocity; }
    if (motion_depth_) {
        r::TextureDesc lineardepth_desc = color_desc;
        lineardepth_desc.format = r::Format::R32Float;
        if (samples > 1 && msaa_depth_resolve_supported()) lineardepth_desc.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | (depth_samples_named ? 0u : r::TextureUsage::Bindless);
        lineardepth_desc.name = "scene-linear-depth-msaa";
        lineardepth_ms = graph.create_texture(lineardepth_desc);
        r::TextureDesc lineardepth_res = resolved_desc; lineardepth_res.format = r::Format::R32Float; lineardepth_res.name = "scene-linear-depth";
        lineardepth = samples > 1 ? graph.create_texture(lineardepth_res) : lineardepth_ms;
        if (temporal_depth.valid()) lineardepth = lineardepth_ms = temporal_depth;
    }
    rg::TextureId skin_diffuse_ms, skin_coverage_ms, skin_diffuse, skin_coverage;
    if (has_skin_split) {
        const r::Format sfmt_diff = skin_diffuse_format();
        r::TextureDesc diff_desc = color_desc;
        diff_desc.format = sfmt_diff;
        diff_desc.name = samples > 1 ? "skin-diffuse-msaa" : "skin-diffuse";
        skin_diffuse_ms = graph.create_texture(diff_desc);
        r::TextureDesc diff_res = resolved_desc;
        diff_res.format = sfmt_diff;
        diff_res.name = "skin-diffuse";
        skin_diffuse = samples > 1 ? graph.create_texture(diff_res) : skin_diffuse_ms;
        r::TextureDesc cov_desc = color_desc;
        cov_desc.format = r::Format::RGBA8Unorm;
        cov_desc.name = samples > 1 ? "skin-coverage-msaa" : "skin-coverage";
        skin_coverage_ms = graph.create_texture(cov_desc);
        r::TextureDesc cov_res = resolved_desc;
        cov_res.format = r::Format::RGBA8Unorm;
        cov_res.name = "skin-coverage";
        skin_coverage = samples > 1 ? graph.create_texture(cov_res) : skin_coverage_ms;
        const std::uint64_t px = static_cast<std::uint64_t>(settings.width) * settings.height;
        const std::uint64_t diff_bpp = sfmt_diff == r::Format::RG11B10Float ? 4ull : 8ull;
        stats_.skin_target_bytes = px * (diff_bpp + 4ull) * (samples > 1 ? static_cast<std::uint64_t>(samples) + 1ull : 1ull);
    }
    {
        FeatureFrame early{*this, graph, world, settings, RenderPassEvent::BeforeRendering, frame_view_, raster_projection_, settings.width, settings.height, samples, color, depth, velocity, lineardepth, prepass_normals_, prepass_depth_, &post_, frame_, camera_, prepass_layers_, prepass_zbuffer_};
        early.prev_view_projection = frame_prev_view_projection_; early.history = reads_history();
        set_temporal_view(early);
        run_features(early, -1000000, kSlotShadows);
    }
    // the reflection probe atlas update (growth, copies); the forward pass reads the atlas
    const rg::TextureId probe_atlas_id = add_probe_atlas_passes(graph);
    // terrain base maps not baked yet; the forward passes read them
    std::vector<rg::TextureId> basemaps_baked;
    add_basemap_bakes(graph, basemaps_baked);
    // the shadow views' occlusion test reads the camera's pyramid: the chain before the views that draw its lists
    if (occlusion_before_shadows()) occlusion_submit(graph, samples, materials_->buffer());
    struct AtlasWork {
        bool present = false, draw = false, keep = false;
        void count(const ShadowView& v) {
            present = true;
            draw |= v.render;
            keep |= !v.strip && !v.render;
        }
    };
    AtlasWork sun, local;
    for (const ShadowView& v : shadow_views_) {
        if (v.kind == 0) sun.count(v);
        else if (v.local()) local.count(v);
    }
    // Another camera can draw its own tiles while the frame camera still owns the others.
    const bool preserve = !history() && shadow_reset_.made();
    const auto add_shadows = [&](rg::TextureId atlas, bool lamps, bool load) {
        r::TextureDesc sd;
        sd.width = sd.height = lamps ? local_shadow_atlas_size_ : shadow_atlas_size_;
        sd.format = r::Format::D32Float;
        sd.usage = r::TextureUsage::DepthStencil;
        sd.name = lamps ? "local-shadow-depth" : "shadow-depth";
        rg::PassDesc p;
        p.name = lamps ? "local-shadows" : "shadows";
        rg::PassAttachment a;
        a.texture = atlas;
        a.load = load ? r::LoadOp::Load : r::LoadOp::Clear;
        a.store = r::StoreOp::Store;
        a.clear[0] = a.clear[1] = a.clear[2] = a.clear[3] = 1;
        p.colors = {a};
        p.depth.texture = graph.create_texture(sd);
        p.depth.load = r::LoadOp::Clear;
        p.depth.store = r::StoreOp::DontCare;
        p.reads = {rg::ResourceUse{indirect_id, rg::Access::IndirectArgument}};
        p.reads.insert(p.reads.end(), procedural_reads_.begin(), procedural_reads_.end());
        p.execute = [this, settings, materials, lamps, load](rg::PassContext& ctx) {
            (lamps ? local_shadow_atlas_cleared_ : shadow_atlas_cleared_) = true;
            const auto draws = [lamps](const ShadowView& v) { return v.render && (lamps ? v.local() : v.kind == 0); };
            // A dirty rectangle can overlap a strip. Reset both before either writes depth.
            if (load) {
                ctx.list.set_pipeline(shadow_reset_.get());
                for (const ShadowView& v : shadow_views_) if (draws(v)) {
                    const std::uint32_t x = v.x + v.clip_x, y = v.y + v.clip_y;
                    const std::uint32_t w = v.clip_w ? v.clip_w : v.size, h = v.clip_w ? v.clip_h : v.size;
                    ctx.list.set_viewport(r::Viewport{static_cast<float>(x), static_cast<float>(y), static_cast<float>(w), static_cast<float>(h), 0, 1});
                    ctx.list.set_scissor(r::Rect{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), w, h});
                    ctx.list.draw(3, 1, 0, 0);
                }
            }
            for (std::size_t vi = 0; vi < shadow_views_.size(); ++vi) {
                const ShadowView& v = shadow_views_[vi];
                if (draws(v)) draw_shadow_view(ctx, vi, v.x, v.y, settings, materials);
            }
        };
        (void)graph.add_pass(std::move(p));
    };
    rg::TextureId atlas_id, near_id;
    if (!stats_.portal_sun_skipped && !shadow_views_.empty()) {
        atlas_id = graph.import_texture(shadow_atlas_, shadow_atlas_state_, "shadow-atlas");
        const bool load = sun_shadow_load_ && shadow_atlas_cleared_ && (sun.keep || preserve);
        // scrolled levels: the kept overlap out into the corner of a scratch texture and back moved by whole texels, on the graphics queue, so the graph puts a barrier between each copy and the next
        if (load) {
            std::uint32_t scratch_side = 0;
            for (const ShadowView& v : shadow_views_) if (v.kind == 0 && !v.strip) scratch_side = std::max(scratch_side, v.size);
            rg::TextureId scratch;
            for (std::size_t vi = 0; vi < shadow_views_.size(); ++vi) {
                const ShadowView& v = shadow_views_[vi];
                if (v.kind != 0 || !v.scroll || v.render) continue;
                const std::uint32_t sx = static_cast<std::uint32_t>(std::abs(v.scroll_x)), sy = static_cast<std::uint32_t>(std::abs(v.scroll_y));
                if (sx >= v.size || sy >= v.size) continue;
                const std::uint32_t w = v.size - sx, h = v.size - sy;
                if (!scratch.valid()) {
                    // one texture of the largest tile for every level and every frame: the graph's heap keeps one physical texture for it
                    r::TextureDesc td;
                    td.width = td.height = scratch_side;
                    td.format = sfmt;
                    td.usage = r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
                    td.name = "shadow-scroll";
                    scratch = graph.create_texture(td);
                }
                const std::uint32_t from_x = v.x + (v.scroll_x > 0 ? sx : 0u), from_y = v.y + (v.scroll_y > 0 ? sy : 0u);
                const std::uint32_t to_x = v.x + (v.scroll_x < 0 ? sx : 0u), to_y = v.y + (v.scroll_y < 0 ? sy : 0u);
                for (int leg = 0; leg < 2; ++leg) {
                    rg::PassDesc p;
                    p.name = leg == 0 ? "shadow-scroll-out" : "shadow-scroll-back";
                    p.reads = {rg::ResourceUse{leg == 0 ? atlas_id : scratch, rg::Access::CopySource}};
                    p.writes = {rg::ResourceUse{leg == 0 ? scratch : atlas_id, rg::Access::CopyDest}};
                    p.execute = [=](rg::PassContext& ctx) {
                        r::TextureRegion a, b;
                        a.x = from_x; a.y = from_y; a.width = w; a.height = h;
                        b.width = w; b.height = h;
                        if (leg == 0) ctx.list.copy_texture(ctx.texture(atlas_id), a, ctx.texture(scratch), b);
                        else { a.x = to_x; a.y = to_y; ctx.list.copy_texture(ctx.texture(scratch), b, ctx.texture(atlas_id), a); }
                    };
                    (void)graph.add_pass(std::move(p));
                }
            }
        }
        if (sun.draw) add_shadows(atlas_id, false, load);
        near_id = shadow_near_record(graph, atlas_id);
        graph.export_resource(atlas_id, r::ResourceState::ShaderRead, shadow_atlas_state_);
    }
    rg::TextureId local_atlas_id;
    if (local_shadow_atlas_.valid() && local.present) {
        local_atlas_id = graph.import_texture(local_shadow_atlas_, local_shadow_atlas_state_, "local-shadow-atlas");
        if (local.draw || (!local_shadow_atlas_cleared_ && !reference_frame_))
            add_shadows(local_atlas_id, true, local_shadow_atlas_cleared_ && (local.keep || preserve || (settings.local_shadow_cache && local_shadow_cache_ && local_shadow_cache_->keeps_unlisted())));
        graph.export_resource(local_atlas_id, r::ResourceState::ShaderRead, local_shadow_atlas_state_);
    }
    // 0c. the map from above into its own texture, when its place or a cover changed
    overhead_id_ = add_overhead_pass(graph, indirect_id, settings, materials);
    if (!occlusion_before_shadows()) occlusion_submit(graph, samples, materials_->buffer());  // after the shadow views, which then overlap the previous frame's forward pass
    {
        FeatureFrame early{*this, graph, world, settings, RenderPassEvent::AfterRenderingShadows, frame_view_, raster_projection_, settings.width, settings.height, samples, color, depth, velocity, lineardepth, prepass_normals_, prepass_depth_, &post_, frame_, camera_, prepass_layers_, prepass_zbuffer_};
        early.prev_view_projection = frame_prev_view_projection_; early.history = reads_history();
        set_temporal_view(early);
        run_features(early, kSlotShadows, kSlotPrePasses);
    }
    // the procedural sources' passes (particle simulation and expansion) before the prepass and the forward passes draw their vertices
    if (!capturing_ && !procedural_sources_.empty()) {
        const ProceduralView pv{world, settings, camera_, frame_view_, raster_projection_, settings.width, settings.height, frame_, history(), &graph, cull_projection_};
        for (ProceduralSource* s : procedural_sources_) s->record(*this, pv, procedural_reads_);
    }
    // the depth-normals prepass (URP's DepthNormals at BeforeRenderingPrePasses) when enabled by tier, contact shadows or a feature
    const bool wants_contact = contact_shadows_ && contact_shadows_->active();
    const r::Format prepass_depth_fmt = depth_pyramid_texture_format();
    const bool wants_prepass = prepass_asked(settings) || ((has_skin_split || plain_wanted) && !capturing_ && prepass_capable());
    stats_.depth_normals = wants_prepass;
    stats_.prepass_layers = wants_prepass && prepass_wants_layers_;
    stats_.prepass_plane = wants_prepass && prepass_wants_plane_;
    stats_.prepass_zbuffer = wants_prepass && prepass_wants_zbuffer_;
    // the prepass writes the scene's depth and the forward passes test against it, so a hidden fragment is never shaded (manual 15, "Depth")
    bool prepass_fills_depth = false;
    if (wants_prepass && settings.prepass_depth && samples == 1 && scene_depth_format() == r::Format::D32Float && prepass_depth_proven(device_.capabilities().backend)) {
        prepass_fills_depth = true;
        for (const Bucket& b : buckets_) {
            if (b.transparent) break;
            const RenderState rs = unpack_render_state(b.render_state);
            // LessEqual is 1 + Unity's CompareFunction 4: a bucket that tests another way, or one of the prepass that does not write as it does, keeps the buffers apart
            const bool tests_as_written = rs.ztest == 0 || rs.ztest == 5;
            if (!tests_as_written || (b.depth_normals && !rs.depth_write)) { prepass_fills_depth = false; break; }
        }
    }
    stats_.prepass_fills_depth = prepass_fills_depth;
    if (!wants_prepass) occlusion_dn_active_ = false;
    const VegetationOcclusion plant_depth = test_plants ? vegetation_occlusion() : VegetationOcclusion{};
    const bool separate_plants = plant_depth.frame.valid() && wants_prepass && (samples != 1 || !occlusion_dn_active_);
    if (test_plants) vegetation_source_->record_camera(*this, graph, separate_plants ? VegetationOcclusion{} : plant_depth, separate_plants);
    stats_.occlusion_depth_normals = occlusion_dn_active_;
    const r::PipelineHandle plain_surfaces = plain_wanted && wants_prepass ? plain_surfaces_pipeline(samples, frame_scene_hdr_, forward_form_ != kFormColor, !prepass_fills_depth) : r::PipelineHandle{};
    stats_.plain_surfaces = plain_surfaces.valid();
    rg::TextureId prepass_plane{};
    std::vector<rg::ResourceUse> screen_shadow_reads;  // the resolved sun shadow and the contact shadows
    if (wants_prepass) {
        occlusion_depth_normals_submit(graph, materials_->buffer());
        stats_.occlusion_depth_normals = occlusion_dn_active_;
        r::TextureDesc nd;
        nd.width = settings.width; nd.height = settings.height;
        nd.format = r::Format::RGBA16Float;
        nd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        nd.name = "prepass-normals";
        prepass_normals_ = graph.create_texture(nd);
        r::TextureDesc ld = nd;
        ld.format = prepass_depth_fmt;
        ld.name = "prepass-depth";
        prepass_depth_ = graph.create_texture(ld);
        const bool with_layers = prepass_wants_layers_, with_zbuffer = prepass_wants_zbuffer_;
        if (with_layers) {
            r::TextureDesc yd = nd;
            yd.format = r::Format::RGBA8Unorm;  // the layer mask's four bytes, exact through unorm (layers_target in common.slang)
            yd.name = "prepass-layers";
            prepass_layers_ = graph.create_texture(yd);
        }
        const bool with_plane = prepass_wants_plane_;
        if (with_plane) {
            r::TextureDesc gd = nd;
            gd.format = r::Format::RGBA8Unorm;
            gd.name = "prepass-plane";
            prepass_plane = graph.create_texture(gd);
        }
        r::TextureDesc zd = nd;
        zd.format = r::Format::D32Float;
        zd.usage = r::TextureUsage::DepthStencil;
        zd.name = "prepass-zbuffer";
        const rg::TextureId zbuffer = prepass_fills_depth ? depth : graph.create_texture(zd);
        if (with_zbuffer) prepass_zbuffer_ = zbuffer;
        std::size_t opaque_end = buckets_.size();
        for (std::size_t i = 0; i < buckets_.size(); ++i) if (buckets_[i].transparent) { opaque_end = i; break; }
        for (std::size_t i = 0; i < opaque_end; ++i) if (buckets_[i].depth_normals) ++stats_.depth_normals_draws;
        rg::PassDesc p;
        p.name = "depth-normals";
        rg::PassAttachment an;
        an.texture = prepass_normals_;
        an.load = r::LoadOp::Clear;
        an.store = r::StoreOp::Store;
        an.clear[0] = an.clear[1] = an.clear[2] = 0; an.clear[3] = 1;
        rg::PassAttachment ad = an;
        ad.texture = prepass_depth_;
        ad.clear[0] = ad.clear[1] = ad.clear[2] = ad.clear[3] = camera_.camera.far_plane;
        p.colors = {an, ad};
        if (with_layers) {
            rg::PassAttachment ay = an;  // the rendering layers of each pixel (decal layers): none where nothing drew
            ay.texture = prepass_layers_;
            ay.clear[0] = ay.clear[1] = ay.clear[2] = ay.clear[3] = 0;
            p.colors.push_back(ay);
        }
        if (prepass_plane.valid()) {
            rg::PassAttachment ap = an;
            ap.texture = prepass_plane;
            ap.clear[0] = ap.clear[1] = ap.clear[2] = ap.clear[3] = 0;
            ap.store = sun_visibility_this_camera() ? r::StoreOp::Store : r::StoreOp::DontCare;
            p.colors.push_back(ap);
        }
        p.depth.texture = zbuffer;
        p.depth.clear_depth = camera_depth(device_).clear();
        p.depth.store = with_zbuffer || prepass_fills_depth ? r::StoreOp::Store : r::StoreOp::DontCare;  // decal meshes test against it in the decal buffer pass
        p.reads = {rg::ResourceUse{indirect_id, rg::Access::IndirectArgument}};
        for (const rg::ResourceUse& u : procedural_reads_) p.reads.push_back(u);  // this frame's procedural vertices and draw arguments
        const r::BufferHandle materials_buffer = materials;
        const auto draw_prepass = [this, settings, opaque_end, materials_buffer, holes_show = prepass_fills_depth && !plain_surfaces.valid(), samples](rg::PassContext& ctx, bool glass, bool with_layers, bool with_plane) {
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(settings.width), static_cast<float>(settings.height), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, settings.width, settings.height});
            std::int64_t bound = -1;
            std::uint64_t bound_store = ~0ull;
            std::uint32_t bound_material = 0xFFFFFFFFu;
            BindlessWindowTracker windows(ctx.list, &window_switches_);
            DrawNames names(ctx.list, device_, *materials_, *meshes_);
            std::size_t run_end = 0;
            const std::size_t first = glass ? opaque_end : 0, last = glass ? buckets_.size() : opaque_end;
            for (std::size_t i = first; i < last; ++i) {
                const Bucket& b = buckets_[i];
                if (b.undrawn || (glass ? !b.glass : !b.depth_normals) || b.store_first == kRunNone) continue;
                const std::uint32_t run = run_of(camera_runs_, i);
                if (run == kRunMember && i < run_end) continue;
                const bool as_run = !glass && run < kRunMember && i + draw_runs_[run].count <= opaque_end;
                const std::uint32_t cull = unpack_render_state(b.render_state).cull;
                const MaterialPass pass = depth_normals_pass(with_layers, with_plane);
                const r::PipelineHandle pipe = depth_normals_pipeline(b.program, b.prepass_variant, cull, with_layers, b.layout, b.flipped, with_plane);
                if (!pipe.valid()) continue;
                const auto [variant, group] = depth_normals_stages(b, with_layers, with_plane);
                // in the scene's depth a bucket without its forward pipeline would be a hole: both ready, or neither pass draws it
                if (!glass && holes_show && !pipeline(pipeline_key(b, samples, b.form, !frame_scene_hdr_, blended_motion_)).valid()) continue;
                names.open(b, as_run ? draw_runs_[run].count : 1u);
                windows.use(b.window);
                const std::int64_t key = (static_cast<std::int64_t>(b.layout) << 52) | (static_cast<std::int64_t>(b.program) << 40) | (static_cast<std::int64_t>(variant) << 4) | (static_cast<std::int64_t>(b.flipped ? 1 : 0) << 2) | cull;
                if (key != bound) {
                    ctx.list.set_pipeline(pipe);
                    bind_material_program(ctx.list, b.program, variant, pass, materials_buffer, group, b.store_offset);
                    track_store_binding(bound_store, b.store_offset);
                    bound = key;
                    bound_material = 0xFFFFFFFFu;
                } else if (b.store_offset != bound_store) {
                    bind_material_program(ctx.list, b.program, variant, pass, materials_buffer, group, b.store_offset, true);
                    track_store_binding(bound_store, b.store_offset);
                }
                if (b.material != bound_material) { bind_material_record(ctx.list, b.program, variant, pass, b.material, group); bound_material = b.material; }
                const GpuLod& lod = meshes_->mesh(b.mesh)->lods[b.lod];
                if (as_run) bind_run_streams(ctx.list, b);
                else bind_mesh_streams(ctx.list, b, lod);
                if (b.draw_buffer.valid()) bind_draw_buffer(ctx.list, b, pass);
                const bool water = program_is_water(b.program);
                // DrawPush of lit.slang, WaterPush of water.slang, SGPush of the shader graphs (no scene textures in the prepass)
                const bool no_scene_textures = water || b.program >= kMaterialPrograms;
                const GpuDrawPush push{as_run ? 0u : glass ? camera_draw_base(b, i) : depth_normals_draw_base(b, i), 0xFFFFFFFFu, 0, impostor_options(settings, b.program), water ? b.record : MaterialStore::gpu_index(b.material), no_scene_textures ? 0xFFFFFFFFu : 0u, no_scene_textures ? 0xFFFFFFFFu : 0u, 0, b.draw_base, b.draw_stride, graph_instance_base_};
                ctx.list.push_constants(push_bytes(push));
                if (b.vegetation != 0xFFFFFFFFu) { draw_vegetation(ctx.list, b, push); continue; }
                if (as_run) { draw_depth_normals_run(ctx.list, run); run_end = i + draw_runs_[run].count; continue; }
                if (glass) draw_camera_bucket(ctx.list, b, i, lod, settings);
                else draw_depth_normals_bucket(ctx.list, b, i, lod, settings);
            }
        };
        p.execute = [draw_prepass, with_layers, with_plane](rg::PassContext& ctx) { draw_prepass(ctx, false, with_layers, with_plane); };
        (void)graph.add_pass(std::move(p));
        // the transparents' own prepass, the nearest surface a pixel, for the traced reflections; every frame that kept their textures clears it
        if (reflecting && glass_traced()) {
            rg::PassDesc gp;
            gp.name = "reflections-glass-prepass";
            nd.name = "glass-normals"; ld.name = "glass-depth"; zd.name = "glass-zbuffer";
            glass_normals_ = graph.create_texture(nd);
            glass_depth_ = graph.create_texture(ld);
            an.texture = glass_normals_; ad.texture = glass_depth_;
            gp.colors = {an, ad};
            gp.depth.texture = graph.create_texture(zd);
            gp.depth.clear_depth = camera_depth(device_).clear();
            gp.depth.store = r::StoreOp::DontCare;
            gp.reads = {rg::ResourceUse{indirect_id, rg::Access::IndirectArgument}};
            for (const rg::ResourceUse& u : procedural_reads_) gp.reads.push_back(u);
            gp.execute = [draw_prepass](rg::PassContext& ctx) { draw_prepass(ctx, true, false, false); };
            (void)graph.add_pass(std::move(gp));
        }
        bool wants_pyramid = gathering || reflecting;
        for (const std::unique_ptr<RendererFeature>& f : features_) if (f->in_picture() && f->requires_depth_normals() && f->requires_depth_pyramid()) wants_pyramid = true;
        if (wants_pyramid) frame_pyramid_ = add_depth_pyramid(graph, prepass_depth_, settings.width, settings.height);
    }
    if (separate_plants) vegetation_source_->record_camera(*this, graph, plant_depth, false);
    if (wants_contact && prepass_depth_.valid() && prepass_normals_.valid()) {
        contact_shadows_->record(*this, graph, prepass_depth_, prepass_normals_, screen_shadow_reads);
        stats_.contact_shadows = contact_shadows_->tier();
        stats_.sun_contact = contact_shadows_->sun_contact();
        stats_.contact_shadow_lights = contact_shadows_->local_light_count();
    }
    // 1. cluster light assignment (compute), where a local light or a probe needs it
    if (cull_on_gpu && !cull_on_cpu) {
        rg::PassDesc p;
        p.name = "cluster-cull";
        p.queue = r::QueueType::Graphics;  // a compute pass in the frame's queue order; the forward pass reads its lists
        p.writes = {rg::ResourceUse{clusters_id, rg::Access::ShaderWrite}, rg::ResourceUse{cluster_probes_id, rg::Access::ShaderWrite}};
        p.side_effects = true;
        stats_.cluster_cull = true;
        const std::uint32_t probe_count = probe_total;
        const std::uint32_t rotation = settings.reflection_probe_rotation ? 1u : 0u;
        stats_.cluster_fold = fold;
        p.execute = [this, light_count, probe_count, rotation, light_limit, clusters, fold, share](rg::PassContext& ctx) {
            for (unsigned phase = 0; phase <= static_cast<unsigned>(share); ++phase) {
                if (phase != 0) {
                    const r::BufferBarrier between[] = {{cluster_buffer_, r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite}};
                    ctx.list.barrier({}, between);
                }
                ctx.list.set_pipeline((fold ? cluster_fold_pipeline_ : cluster_pipeline_).get());
                ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, slot_cull_camera_, camera_buffer_, 0);
                ctx.list.set_parameter_buffer(record_kind_, slot_cull_lights_, light_buffer_, 0);
                ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, slot_cluster_out_, cluster_buffer_, 0);
                ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, slot_cull_probes_, probe_buffer_, 0);
                ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, slot_cluster_probes_out_, cluster_probe_buffer_, 0);
                const std::uint32_t push[4] = {light_count, probe_count, rotation, light_limit | (phase << 30u)};
                ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
                ctx.list.dispatch((clusters + 63) / 64, 1, 1);
            }
        };
        (void)graph.add_pass(std::move(p));
    }
    // the scene clipmap's update (manual 15, "Scene clipmap"), once per frame outside probe captures
    std::vector<rg::ResourceUse> clipmap_reads;
    if (scene_clipmap_ && !capturing_) scene_clipmap_->record(*this, graph, clipmap_reads);
    if (near_id.valid()) clipmap_reads.push_back(rg::ResourceUse{near_id, rg::Access::ShaderRead});
    if (prepass_plane.valid()) sun_visibility_record(graph, prepass_plane, atlas_id, local_atlas_id, clusters_id, clipmap_reads, screen_shadow_reads);
    procedural_reads_.insert(procedural_reads_.end(), clipmap_reads.begin(), clipmap_reads.end());
    procedural_reads_.insert(procedural_reads_.end(), screen_shadow_reads.begin(), screen_shadow_reads.end());
    std::vector<rg::ResourceUse> shaft_reads;
    FeatureFrame frame{*this, graph, world, settings, RenderPassEvent::BeforeRenderingOpaques, frame_view_, raster_projection_, settings.width, settings.height, samples, color, depth, velocity, lineardepth, prepass_normals_, prepass_depth_, &post_, frame_, camera_, prepass_layers_, prepass_zbuffer_};
    frame.sun_levels = SunLevels{camera_buffer_, shadow_buffer_, atlas_id, 0, false};
    frame.blended_reads = &procedural_reads_;
    light_shafts_record(graph, atlas_id, frame, shaft_reads);
    fog_lights_record(graph, clusters_id, local_atlas_id, frame, shaft_reads);
    shaft_reads.insert(shaft_reads.end(), light_layer_reads_.begin(), light_layer_reads_.end());
    procedural_reads_.insert(procedural_reads_.end(), shaft_reads.begin(), shaft_reads.end());
    stats_.scene_clipmap = scene_clipmap_ ? scene_clipmap_->tier() : SceneClipmapTier::Off;
    // what lighting a surface reads: the forward passes, and the screen space decals that shade themselves
    scene_reads_ = {rg::ResourceUse{clusters_id, rg::Access::ShaderRead}, rg::ResourceUse{cluster_probes_id, rg::Access::ShaderRead}, rg::ResourceUse{probe_atlas_id, rg::Access::ShaderRead}};
    if (atlas_id.valid()) scene_reads_.push_back(rg::ResourceUse{atlas_id, rg::Access::ShaderRead});
    if (local_atlas_id.valid()) scene_reads_.push_back(rg::ResourceUse{local_atlas_id, rg::Access::ShaderRead});
    if (covers_frame() && overhead_id_.valid()) scene_reads_.push_back(rg::ResourceUse{overhead_id_, rg::Access::ShaderRead});
    scene_reads_.insert(scene_reads_.end(), clipmap_reads.begin(), clipmap_reads.end());
    scene_reads_.insert(scene_reads_.end(), screen_shadow_reads.begin(), screen_shadow_reads.end());
    scene_reads_.insert(scene_reads_.end(), shaft_reads.begin(), shaft_reads.end());
    if (cloud_shadow_.id.valid() && cloud_shadow_.lights) {
        procedural_reads_.push_back(rg::ResourceUse{cloud_shadow_.id, rg::Access::ShaderRead});
        scene_reads_.push_back(rg::ResourceUse{cloud_shadow_.id, rg::Access::ShaderRead});
        if (cloud_shadow_.last_id.valid()) {
            procedural_reads_.push_back(rg::ResourceUse{cloud_shadow_.last_id, rg::Access::ShaderRead});
            scene_reads_.push_back(rg::ResourceUse{cloud_shadow_.last_id, rg::Access::ShaderRead});
        }
    }
    // 2. forward pass; renderer features between the opaques and the transparents split it in two.
    frame.prev_view_projection = frame_prev_view_projection_; frame.history = reads_history();
    set_temporal_view(frame);
    frame.occlusion_zbuffer = occlusion_zbuffer_;
    frame.depth_pyramid = frame_pyramid_.valid() ? &frame_pyramid_ : nullptr;
    bool pre_clear = plain_surfaces.valid();
    for (const std::unique_ptr<RendererFeature>& f : features_) { const int v = static_cast<int>(f->event()) + f->event_offset(); if (!capturing_ && f->in_picture() && v > kSlotPrePasses && v <= kSlotOpaques && f->writes_camera_color()) pre_clear = true; }
    const bool scene_copies = wants_depth || wants_opaque;
    const bool split = forward_split_;
    // a feature that will draw over the water draws inside forward-transparent right after its last water draw (manual 15, "Drawing over the water")
    std::size_t after_water = first_transparent;
    std::vector<RendererFeature*> over_water_features;
    // the draw reads the camera depth texture, as every transparent does, never forward-transparent's own linear depth target
    if (split && !capturing_ && wants_depth && frame.linear_depth.valid() && depth_pyramid_texture_format() != r::Format::Unknown) {
        for (std::size_t i = first_transparent; i < buckets_.size(); ++i) if (program_is_water(buckets_[i].program)) after_water = i + 1;
        if (after_water > first_transparent)
            for (ProceduralSource* src : procedural_sources_)
                if (const rg::TextureId id = src->water_depth(graph); id.valid() && graph.texture_desc(id).width == settings.width && graph.texture_desc(id).height == settings.height) { frame.water_depth = id; break; }
        if (frame.water_depth.valid())
            for (const std::unique_ptr<RendererFeature>& f : features_) {
                if (!f->in_picture()) continue;
                frame.event = f->event();
                if (f->composites_over_water(frame)) over_water_features.push_back(f.get());
            }
        if (over_water_features.empty()) { frame.water_depth = {}; after_water = first_transparent; }
    }
    stats_.over_water = 0;
    const bool view_mode_overlay = !capturing_ && is_view_mode_overlay(settings.debug_view);
    const bool keep_depth_for_overlay = view_mode_overlay && settings.debug_view != kOverdrawDebugView;
    const bool late = has_features(kSlotTransparents, kSlotLate) || view_mode_overlay;
    SceneTextures scene_textures;
    rg::TextureId opaque_motion;
    // The sky after the opaques: inside the forward pass before the first transparent bucket, or its own pass when features sit between
    // the camera image behind the scene, in place of the sky: the first forward pass loads the colour it drew instead of clearing it
    BackgroundDraw background_draw = !capturing_ && !secondary_ ? prepare_camera_background(world, graph, samples) : BackgroundDraw{};
    const bool background = background_draw.on;
    // a scaled frame render_frame hands back: the caller draws the camera image at the frame's size under the scene, whose alpha is its coverage
    bool alpha_is_coverage = !pre_clear && !wants_opaque && !has_features(kSlotTransparents, 1000000);
    for (const std::unique_ptr<RendererFeature>& f : features_) alpha_is_coverage = alpha_is_coverage && !(f->in_picture() && f->writes_camera_color());
    for (const Bucket& b : buckets_) {
        const RenderState rs = unpack_render_state(b.render_state);
        // an alpha-to-coverage cutout writes its edge's alpha below 1 into covered samples
        alpha_is_coverage = alpha_is_coverage && !(rs.alpha_to_coverage && samples > 1) && (!rs.blend || (rs.src_alpha == r::BlendFactor::One && rs.dst_alpha == r::BlendFactor::OneMinusSrcAlpha));
    }
    const bool defer_background = background && alpha_is_coverage && !target.valid() && settings.display_width != 0
                                  && !settings.encoded_float_target && !(settings.post && camera_.camera.post_processing);
    if (defer_background) { deferred_background_ = background_draw; background_draw = BackgroundDraw{}; }
    const bool sky = sky_visible_ && !background;
    stats_.skybox = sky;
    // without a sky the clear colour takes the lamps' light in the fog as the sky would
    const bool lit_clear = !sky && !background && fog_lights_this_frame();
    if (lit_clear) fog_clear_ = scene_clear_value(camera_.camera.clear_color, frame_pre_exposure_, frame_scene_hdr_, frame_ldr_tonemap_);
    // the reflections keep the opaques' picture for the next frame: a silhouette's samples beside them hold the sky, not the clear colour
    const bool sky_before_transparents = forward_form_ == kFormMotion || scene_copies || stats_.reflections.tier != ReflectionsTier::Off || has_late_opaques || has_features(kSlotSkybox, kSlotTransparents);
    const bool sky_after_between = decal_emissive_pass() || has_skin_split || has_features(kSlotOpaques, kSlotSkybox) || procedural_depth;
    SkyPlan sky_where = sky_plan(sky || lit_clear, split, sky_before_transparents, sky_after_between, forward_form_, kFormColor, kFormMotion, sky_matches_frame);
    // the sky's pipeline in the form its pass draws, made before recording as the buckets' are
    if (sky_where.place != SkyPlace::None) {
        const bool warming = warming_;
        warming_ = true;
        const bool made = skybox_pipeline(samples, sky_where.form, frame_ldr, lit_clear).valid();
        warming_ = warming;
        if (!made && split && !frame_ldr) {
            for (const std::uint8_t form : kFormsByTargets) {
                const auto it = skybox_pipelines_.find({samples, form, false, lit_clear});
                if (form_width(form) > form_width(forward_form_) || it == skybox_pipelines_.end() || !it->second.valid()) continue;
                sky_where = {SkyPlace::OwnPass, form};
                break;
            }
        }
        if (sky_where.place == SkyPlace::OpensTransparents && first_transparent < buckets_.size() && buckets_[first_transparent].form != sky_where.form) sky_where.place = SkyPlace::OwnPass;
    }
    stats_.sky_with_opaques = sky_where.place == SkyPlace::EndsOpaques;
    // the low tier's sky map, baked before the pass that draws the sky when its inputs changed
    rg::TextureId sky_map_id;
    stats_.sky_map_baked = false;
    if (sky && sky_map_active_) {
        sky_map_id = graph.import_texture(sky_map_, sky_map_state_, "sky-map");
        if (sky_map_pending_ != sky_map_key_) {
            post_pass_names_.push_back("sky-map");
            rg::PassDesc mp;
            mp.name = post_pass_names_.back();
            rg::PassAttachment ma;
            ma.texture = sky_map_id;
            ma.load = r::LoadOp::DontCare;
            ma.store = r::StoreOp::Store;
            mp.colors = {ma};
            const PostProgram* prog = sky_map_program_;
            const r::BufferHandle sky_params = sky_seen_buffer_, camera = camera_buffer_;
            const float map_scale = sky_map_scale_;
            const GpuSkyParams sky_block = sky_seen_gpu_;
            mp.execute = [this, prog, sky_params, camera, map_scale, sky_block](rg::PassContext& ctx) {
                ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(kSkyMapWidth), static_cast<float>(kSkyMapHeight), 0, 1});
                ctx.list.set_scissor(r::Rect{0, 0, kSkyMapWidth, kSkyMapHeight});
                ctx.list.set_pipeline(prog->pipeline());
                bind_sky_block(ctx.list, slot_map_sky_, sky_params, sky_block);
                ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, slot_map_camera_, camera, 0);
                bind_pass_textures(ctx.list, *prog->fs);
                std::uint32_t push[4] = {kSkyMapWidth, kSkyMapHeight, 0, 0};
                std::memcpy(&push[2], &map_scale, sizeof map_scale);
                ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
                ctx.list.draw(3, 1, 0, 0);
            };
            (void)graph.add_pass(std::move(mp));
            graph.export_resource(sky_map_id, r::ResourceState::ShaderRead, sky_map_state_, [this, key = sky_map_pending_] { sky_map_key_ = key; });
            stats_.sky_map_baked = true;
        } else graph.export_resource(sky_map_id, r::ResourceState::ShaderRead, sky_map_state_);
    }
    const bool bg_split = background_draw.on && ((!independent_blend && !frame_ldr && forward_form_ != kFormColor) || background_draw.colour_only);
    // `form`: the targets beside the colour this pass writes; `keep`: a later pass loads them, else only their resolve outlives the pass
    rg::TextureId resolve_into;  // the opaques' pass resolves its colour here when it is the scene copies' opaque texture
    // the linear depth resolves after the split skin that writes it, else after the opaques
    const bool skin_resolves = std::any_of(buckets_.begin() + static_cast<std::ptrdiff_t>(first_skin), buckets_.begin() + static_cast<std::ptrdiff_t>(first_color_only), [](const Bucket& b) { return b.form != kFormColor; });
    bool skin_opens = true, skin_ends = true;  // the skin's passes share their targets: the first clears them, the last leaves their resolve
    auto forward = [&](std::string_view name, std::size_t from, std::size_t to, bool clear, bool final, bool resolve_color, bool with_sky, std::uint8_t form, bool keep, bool with_skin = false,
                       std::size_t draws_at = static_cast<std::size_t>(-1), std::vector<PassDraw> draws = {}) {
        // the sky takes the form the plan warmed; the pass that draws it writes the same targets
        if (with_sky && form != sky_where.form) core::emit(core::Severity::Error, "renderer", std::string(name) + ": the pass's targets are not the form of the sky it draws");
        const std::uint8_t sky_form = sky_where.form;
        rg::PassDesc p;
        forward_pass_names_.emplace_back(name);
        p.name = forward_pass_names_.back();
        rg::PassAttachment a;
        a.texture = color;
        if (samples > 1 && resolve_color) a.resolve = scene;
        else if (samples > 1 && resolve_into.valid()) a.resolve = resolve_into;
        a.load = clear && !bg_split ? r::LoadOp::Clear : r::LoadOp::Load;
        a.store = (samples > 1 && final && resolve_color) ? r::StoreOp::DontCare : r::StoreOp::Store;
        const std::array<float, 4> clear_value = scene_clear_value(camera_.camera.clear_color, frame_pre_exposure_, frame_scene_hdr_, frame_ldr_tonemap_);
        for (int i = 0; i < 4; ++i) a.clear[i] = clear_value[static_cast<std::size_t>(i)];
        if (defer_background) a.clear[0] = a.clear[1] = a.clear[2] = a.clear[3] = 0;
        p.colors = {a};
        const bool custom_depth_resolve = form != kFormColor && samples > 1 && msaa_depth_resolve_supported() &&
                                          linear_depth_resolve_program_ != nullptr &&
                                          (capture_waits() || depth_samples_named || linear_depth_resolve_program_->ready_off_frame());
        if (form != kFormColor) {
            rg::PassAttachment av = a;
            av.load = clear ? r::LoadOp::Clear : r::LoadOp::Load;
            av.texture = velocity_ms;
            av.resolve = samples > 1 ? velocity : rg::TextureId{};  // velocity resolves with every forward pass that writes it: features read it
            av.store = samples > 1 && !keep ? r::StoreOp::DontCare : r::StoreOp::Store;
            av.clear[0] = av.clear[1] = av.clear[2] = av.clear[3] = 0;
            rg::PassAttachment ad = av;
            ad.texture = lineardepth_ms;
            ad.resolve = (samples > 1 && !custom_depth_resolve) ? lineardepth : rg::TextureId{};
            ad.store = (samples > 1 && !keep && !custom_depth_resolve) ? r::StoreOp::DontCare : r::StoreOp::Store;
            ad.clear[0] = ad.clear[1] = ad.clear[2] = ad.clear[3] = camera_.camera.far_plane;
            if (form == kFormMotion) p.colors.push_back(av);
            p.colors.push_back(ad);
        }
        if (with_skin) {
            rg::PassAttachment asd;
            asd.texture = skin_diffuse_ms;
            asd.resolve = samples > 1 ? skin_diffuse : rg::TextureId{};
            asd.load = skin_opens ? r::LoadOp::Clear : r::LoadOp::Load;
            asd.store = samples > 1 && skin_ends ? r::StoreOp::DontCare : r::StoreOp::Store;
            asd.clear[0] = asd.clear[1] = asd.clear[2] = asd.clear[3] = 0;
            rg::PassAttachment asc = asd;
            asc.texture = skin_coverage_ms;
            asc.resolve = samples > 1 ? skin_coverage : rg::TextureId{};
            p.colors.push_back(asd);
            p.colors.push_back(asc);
        }
        p.depth.texture = depth;
        p.depth.clear_depth = camera_depth(device_).clear();
        p.depth.load = clear && !prepass_fills_depth ? r::LoadOp::Clear : r::LoadOp::Load;
        p.depth.store = (final && !keep_depth_for_overlay) ? r::StoreOp::DontCare : r::StoreOp::Store;
        p.reads = {rg::ResourceUse{clusters_id, rg::Access::ShaderRead}, rg::ResourceUse{indirect_id, rg::Access::IndirectArgument}, rg::ResourceUse{cluster_probes_id, rg::Access::ShaderRead}, rg::ResourceUse{probe_atlas_id, rg::Access::ShaderRead}};
        if (atlas_id.valid()) p.reads.push_back(rg::ResourceUse{atlas_id, rg::Access::ShaderRead});
        if (local_atlas_id.valid()) p.reads.push_back(rg::ResourceUse{local_atlas_id, rg::Access::ShaderRead});
        if (covers_frame() && overhead_id_.valid()) p.reads.push_back(rg::ResourceUse{overhead_id_, rg::Access::ShaderRead});
        if (with_sky && sky_map_id.valid()) p.reads.push_back(rg::ResourceUse{sky_map_id, rg::Access::ShaderRead});
        const rg::TextureId ssao = ssao_texture_;
        const std::uint32_t ssao_sampler = sampler_index(false, false);
        if (ssao.valid()) p.reads.push_back(rg::ResourceUse{ssao, rg::Access::ShaderRead});
        for (const rg::TextureId t : basemaps_baked) p.reads.push_back(rg::ResourceUse{t, rg::Access::ShaderRead});
        for (const rg::TextureId t : decal_reads_) p.reads.push_back(rg::ResourceUse{t, rg::Access::ShaderRead});  // the decal buffers Lit reads
        for (const rg::ResourceUse& u : procedural_reads_) p.reads.push_back(u);  // vertices the procedural passes wrote
        for (const PassDraw& d : draws) for (const rg::ResourceUse& u : d.reads) p.reads.push_back(u);
        const bool late_water = from < first_transparent && std::any_of(buckets_.begin() + static_cast<std::ptrdiff_t>(from), buckets_.begin() + static_cast<std::ptrdiff_t>(std::max(from, to)), [](const Bucket& b) { return program_is_water(b.program); });
        const rg::TextureId depth_tex = from >= first_transparent || late_water ? scene_textures.depth : rg::TextureId{};
        const rg::TextureId opaque_tex = from >= first_transparent ? scene_textures.opaque : rg::TextureId{};
        bool has_impostor_in_pass = false;
        if (from < first_transparent && samples == 1 && prepass_depth_.valid() && prepass_depth_fmt == r::Format::R32Float && device_.capabilities().binding != r::BindingModel::TextureSlots) {
            const std::size_t imp_end = std::min(to, first_transparent);
            for (std::size_t bi = from; bi < imp_end; ++bi) {
                if (buckets_[bi].program == kImpostorProgram) {
                    has_impostor_in_pass = true;
                    ++stats_.impostor_prepass_reuse_draws;
                }
            }
        }
        const rg::TextureId imp_prepass_depth = has_impostor_in_pass ? prepass_depth_ : rg::TextureId{};
        const rg::TextureId motion_tex = from >= first_transparent ? opaque_motion : rg::TextureId{};
        if (motion_tex.valid()) p.reads.push_back(rg::ResourceUse{motion_tex, rg::Access::ShaderRead});
        if (depth_tex.valid()) p.reads.push_back(rg::ResourceUse{depth_tex, rg::Access::ShaderRead});
        if (imp_prepass_depth.valid()) p.reads.push_back(rg::ResourceUse{imp_prepass_depth, rg::Access::ShaderRead});
        if (opaque_tex.valid()) p.reads.push_back(rg::ResourceUse{opaque_tex, rg::Access::ShaderRead});
        // a camera in the water draws the opaques again through it, from the full copy
        const rg::TextureId full_tex = opaque_tex.valid() && water_frame_.under.lens != WaterLens::Air ? scene_textures.opaque_full : rg::TextureId{};
        if (full_tex.valid() && full_tex.index != opaque_tex.index) p.reads.push_back(rg::ResourceUse{full_tex, rg::Access::ShaderRead});
        const std::uint32_t scene_sampler = sampler_index(true, false);
        const std::size_t sky_at = with_sky ? std::clamp(first_transparent, from, to) : static_cast<std::size_t>(-1);
        const std::uint32_t water_depth = water_frame_.front_depth != 0 ? water_frame_.front_depth : 0xFFFFFFFFu, water_sampler = water_frame_.front_sampler;
        const std::uint32_t particle_program = program_of("ParticlesUnlit");
        // the camera image is the first draw of the pass that clears; an imported camera buffer is the camera's outside the pass
        const BackgroundDraw bg = clear && background_draw.on ? background_draw : BackgroundDraw{};
        if (bg.target.valid()) p.reads.push_back(rg::ResourceUse{bg.target, rg::Access::ShaderRead});
        if (bg.external.valid()) {
            const r::TextureHandle image = bg.external;
            p.prologue = [image](rg::PassContext& ctx) { (void)ctx.list.acquire_external_image(image); };
            p.epilogue = [image](rg::PassContext& ctx) { ctx.list.release_external_image(image); };
        }
        // a texture slots device binds only declared global textures: the camera block's that live outside the graph
        const std::vector<r::TextureHandle> slot_reads = camera_slot_reads(settings.lod_dither_blue_noise ? "jage/blue-noise-64" : "jage/bayer-8");
        const bool temporal = blended_motion_;
        const bool coverage = samples > 1 && from == 0 && to > 0, equal_from_prepass = samples == 1 && prepass_fills_depth;
        if (auto* capture_work = view_work()) {
            capture_work->forward_pass.resize(buckets_.size());
            for (std::size_t i = from; i < to; ++i) capture_work->forward_pass[i] = name;
            if (coverage) capture_work->coverage_end = to;
        }
        for (std::size_t i = from; i < std::min(to, first_transparent); ++i)
            if (buckets_[i].depth_equal && buckets_[i].solid_depth) stats_.solid_depth_draws += coverage ? 1u : 0u;
            else if (buckets_[i].depth_equal && (coverage || equal_from_prepass)) { ++stats_.depth_equal_draws; stats_.coverage_draws += coverage ? 1u : 0u; }
        p.execute = [this, settings, samples, coverage, equal_from_prepass, materials, from, to, ssao, ssao_sampler, sky_at, lit_clear, depth_tex, imp_prepass_depth, opaque_tex, motion_tex, full_tex, scene_sampler, water_depth, water_sampler, particle_program, bg, form, sky_form, frame_ldr, slot_reads, temporal,
                     draws_at, draws = std::move(draws)](rg::PassContext& ctx) {
            if (!slot_reads.empty()) ctx.list.use_resources(slot_reads, {});
            const std::uint32_t ssao_index = ssao.valid() ? device_.bindless_index(ctx.texture(ssao)) : 0xFFFFFFFFu;
            if (!slot_reads.empty() && ssao_index != 0xFFFFFFFFu) device_.set_table_sampler(ssao_index, samplers_.at(0));  // the SSAO texture's point clamp
            const std::uint32_t depth_index = depth_tex.valid() ? device_.bindless_index(ctx.texture(depth_tex)) : 0xFFFFFFFFu;
            const std::uint32_t motion_index = motion_tex.valid() ? device_.bindless_index(ctx.texture(motion_tex)) : 0xFFFFFFFFu;
            const std::uint32_t imp_depth_index = imp_prepass_depth.valid() ? device_.bindless_index(ctx.texture(imp_prepass_depth)) : 0xFFFFFFFFu;
            const std::uint32_t opaque_index = opaque_tex.valid() ? device_.bindless_index(ctx.texture(opaque_tex)) : 0xFFFFFFFFu;
            const std::uint32_t full_index = full_tex.valid() ? device_.bindless_index(ctx.texture(full_tex)) : opaque_index;
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(settings.width), static_cast<float>(settings.height), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, settings.width, settings.height});
            r::PipelineHandle current;
            PipelineKey last_key{};
            std::uint64_t bound_store = ~0ull;
            bool first = true;
            std::uint32_t bound_material = 0xFFFFFFFFu;
            std::uint8_t bound_stencil_ref = 0;
            bool stencil_ref_set = false;
            if (bg.on) draw_camera_background(ctx, bg);
            BindlessWindowTracker windows(ctx.list, &window_switches_);
            DrawNames names(ctx.list, device_, *materials_, *meshes_);
            std::size_t run_end = 0;
            const auto draw_depth = [&](std::size_t i) {
                const Bucket& b = buckets_[i];
                if (b.store_first == kRunNone) return;
                const std::uint32_t run = run_of(camera_runs_, i);
                if (run == kRunMember && i < run_end) return;
                const bool as_run = run < kRunMember && i + draw_runs_[run].count <= to;
                names.open(b, as_run ? draw_runs_[run].count : 1u);
                PipelineKey key = pipeline_key(b, samples, form, frame_ldr, temporal);
                key.depth_pass(b.solid_depth);
                const MaterialPass pass = b.solid_depth ? MaterialPass::ForwardVertices : MaterialPass::ForwardCoverage;
                if (first || !(key == last_key)) {
                    windows.use(b.window);
                    ctx.list.set_pipeline(pipeline(key));
                    bind_material_program(ctx.list, b.program, b.variant, pass, materials, b.debug_group, b.store_offset);
                    track_store_binding(bound_store, b.store_offset);
                    last_key = key;
                    first = false;
                    bound_material = 0xFFFFFFFFu;
                } else if (b.store_offset != bound_store) {
                    bind_material_program(ctx.list, b.program, b.variant, pass, materials, b.debug_group, b.store_offset, true);
                    track_store_binding(bound_store, b.store_offset);
                }
                if (b.material != bound_material) { bind_material_record(ctx.list, b.program, b.variant, pass, b.material, b.debug_group); bound_material = b.material; }
                windows.use(b.window);
                const GpuLod& lod = meshes_->mesh(b.mesh)->lods[b.lod];
                if (as_run) bind_run_streams(ctx.list, b);
                else bind_mesh_streams(ctx.list, b, lod);
                if (b.draw_buffer.valid()) bind_draw_buffer(ctx.list, b, pass);
                const GpuDrawPush push{as_run ? 0u : camera_draw_base(b, i), 0xFFFFFFFFu, ssao_sampler, 0u, MaterialStore::gpu_index(b.material), 0xFFFFFFFFu, 0xFFFFFFFFu, scene_sampler, b.draw_base, b.draw_stride, graph_instance_base_, samples};
                ctx.list.push_constants(push_bytes(push));
                if (b.vegetation != 0xFFFFFFFFu) { draw_vegetation(ctx.list, b, push); return; }
                if (as_run) { draw_camera_run(ctx.list, run); run_end = i + draw_runs_[run].count; return; }
                draw_camera_bucket(ctx.list, b, i, lod, settings);
            };
            // the solids' depth first, so the cutouts' clips run where no solid hides them
            for (const bool solid : {true, false}) {
                run_end = 0;
                for (std::size_t i = from; coverage && i < to; ++i) if (buckets_[i].depth_equal && buckets_[i].solid_depth == solid) draw_depth(i);
            }
            const auto draws_whole = [&](std::size_t i, std::uint32_t run) {
                return run < kRunMember && i + draw_runs_[run].count <= to && !(sky_at > i && sky_at < i + draw_runs_[run].count) && !(draws_at > i && draws_at < i + draw_runs_[run].count);
            };
            const auto shade = [&](std::size_t i) {
                const Bucket& b = buckets_[i];
                if (b.undrawn || b.store_first == kRunNone) return;
                const std::uint32_t run = run_of(camera_runs_, i);
                if (run == kRunMember && i < run_end) return;
                const bool as_run = draws_whole(i, run);
                names.open(b, as_run ? draw_runs_[run].count : 1u);
                PipelineKey key = pipeline_key(b, samples, form, frame_ldr, temporal);
                if (b.depth_equal && (coverage || equal_from_prepass)) key.depth_equal = kEqualShade;
                // a mask's push draws only with its pop and the pop only with its push: both pipelines ready, or neither event draws
                if (b.sprite_stencil == 1 || b.sprite_stencil == 2) {
                    PipelineKey other = key;
                    other.stencil_state = sprite_mask_stencil(b.sprite_stencil == 1 ? 2 : 0);
                    if (!pipeline(key).valid() || !pipeline(other).valid()) return;
                }
                if (first || !(key == last_key)) {
                    current = pipeline(key);
                    if (!current.valid()) return;  // a variant that did not compile (reported once)
                    windows.use(b.window);
                    ctx.list.set_pipeline(current);
                    bind_material_program(ctx.list, b.program, b.variant, forward_pass_of(key.aux, key.ldr), materials, b.debug_group, b.store_offset);
                    track_store_binding(bound_store, b.store_offset);
                    last_key = key;
                    first = false;
                    bound_material = 0xFFFFFFFFu;
                    if (b.stencil_state == 0u) stencil_ref_set = false;
                } else if (b.store_offset != bound_store) {
                    bind_material_program(ctx.list, b.program, b.variant, forward_pass_of(key.aux, key.ldr), materials, b.debug_group, b.store_offset, true);
                    track_store_binding(bound_store, b.store_offset);
                }
                if (b.stencil_state != 0u && (!stencil_ref_set || b.stencil_ref != bound_stencil_ref)) {
                    ctx.list.set_stencil_reference(b.stencil_ref);
                    bound_stencil_ref = b.stencil_ref;
                    stencil_ref_set = true;
                }
                if (b.material != bound_material) { bind_material_record(ctx.list, b.program, b.variant, forward_pass_of(last_key.aux, last_key.ldr), b.material, b.debug_group); bound_material = b.material; }
                windows.use(b.window);
                const GpuLod& lod = meshes_->mesh(b.mesh)->lods[b.lod];
                if (as_run) bind_run_streams(ctx.list, b);
                else bind_mesh_streams(ctx.list, b, lod);
                if (b.draw_buffer.valid()) bind_draw_buffer(ctx.list, b, forward_pass_of(last_key.aux, last_key.ldr));
                const bool water = program_is_water(b.program);
                // a transparent particle draw reads no occlusion: its two slots carry the water's front depth and sampler, where its soft fade ends too
                const bool sprite = b.transparent && b.program == particle_program;
                // after-depth-copy opaques have no depth-normals entry, so they must not sample the floor's SSAO
                const bool no_ssao = material_is_after_depth_copy(b.transparent, b.queue);
                // DrawPush of lit.slang, particles.slang, terrain_lit.slang; WaterPush (the record's offset); SGPush with the draw's buffer range last
                const std::uint32_t auxiliary = water ? motion_index : sprite ? water_depth : no_ssao ? 0xFFFFFFFFu : ssao_index;
                const GpuDrawPush push{as_run ? 0u : camera_draw_base(b, i), auxiliary, sprite ? water_sampler : ssao_sampler, impostor_options(settings, b.program, samples) | (settings.debug_view == kLodDebugView ? b.lod << (b.program == kImpostorProgram ? 9u : 0u) : 0u), water ? b.record : MaterialStore::gpu_index(b.material), b.program == kImpostorProgram ? imp_depth_index : depth_index, water && water_lens_form(b.variant) ? full_index : opaque_index, scene_sampler, b.draw_base, b.draw_stride, graph_instance_base_, samples};
                ctx.list.push_constants(push_bytes(push));
                if (b.vegetation != 0xFFFFFFFFu) { draw_vegetation(ctx.list, b, push); return; }
                if (as_run) { draw_camera_run(ctx.list, run); run_end = i + draw_runs_[run].count; return; }
                draw_camera_bucket(ctx.list, b, i, lod, settings);
            };
            // of solids at one depth the first in draw order shows: against a written depth the last drawn does, so they shade in reverse
            const auto in_reverse = [&](const Bucket& b) { return coverage && b.depth_equal && b.solid_depth && unpack_render_state(b.render_state).ztest == 0; };
            std::vector<std::size_t> solids;
            std::size_t solids_at = to;
            for (std::size_t i = from, end = 0; coverage && i < to; ++i) {
                if (buckets_[i].depth_equal) solids_at = std::min(solids_at, i);
                if (!in_reverse(buckets_[i])) continue;
                const std::uint32_t run = run_of(camera_runs_, i);
                if (run == kRunMember && i < end) continue;
                solids.push_back(i);
                if (draws_whole(i, run)) end = i + draw_runs_[run].count;
            }
            run_end = 0;
            for (std::size_t i = from; i <= to; ++i) {
                names.close();
                if (i == sky_at) {
                    // The preceding material may have taken the only cube unit.
                    if (device_.capabilities().binding == r::BindingModel::TextureSlots) windows.use(0);
                    draw_skybox(ctx.list, samples, settings.width, settings.height, sky_form, frame_ldr, lit_clear);
                    first = true;
                }
                if (i == draws_at && !draws.empty()) {
                    for (const PassDraw& d : draws) d.draw(ctx);
                    ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(settings.width), static_cast<float>(settings.height), 0, 1});
                    ctx.list.set_scissor(r::Rect{0, 0, settings.width, settings.height});
                    first = true;
                }
                if (i == to) break;
                if (i == solids_at) {
                    for (std::size_t n = solids.size(); n-- > 0;) { run_end = 0; shade(solids[n]); }
                    run_end = 0;
                }
                if (!in_reverse(buckets_[i])) shade(i);
            }
        };
        (void)graph.add_pass(std::move(p));
        if (custom_depth_resolve && !(skin_resolves && name == "forward-opaque")) {
            rg::PassDesc rp;
            rp.name = "resolve-linear-depth";
            rg::PassAttachment ra;
            ra.texture = lineardepth;
            ra.load = r::LoadOp::DontCare;
            ra.store = r::StoreOp::Store;
            rp.colors = {ra};
            rp.reads = {rg::ResourceUse{lineardepth_ms, rg::Access::ShaderRead}};
            const PostProgram* prog = linear_depth_resolve_program_;
            const std::uint32_t mode = static_cast<std::uint32_t>(settings.linear_depth_resolve);
            rp.execute = [this, prog, lineardepth_ms, depth_samples_slot, depth_samples_named, samples, mode, w = settings.width, h = settings.height](rg::PassContext& ctx) {
                const std::uint32_t src_idx = depth_samples_named ? 0u : device_.bindless_index(ctx.texture(lineardepth_ms));
                BindlessWindowTracker windows(ctx.list, &window_switches_);
                const std::uint32_t win = depth_samples_named ? r::kBindlessGlobalWindow : r::bindless_window(src_idx, device_.capabilities());
                if (win != r::kBindlessGlobalWindow) windows.use(win);
                ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
                ctx.list.set_scissor(r::Rect{0, 0, w, h});
                ctx.list.set_pipeline(prog->pipeline());
                if (depth_samples_named) ctx.list.set_parameter_texture(r::BindingKind::Texture, depth_samples_slot, ctx.texture(lineardepth_ms), r::TextureRange{});
                const std::uint32_t push[4] = {src_idx, samples, mode, 0u};
                ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
                ctx.list.draw(3, 1, 0, 0);
            };
            (void)graph.add_pass(std::move(rp));
        }
    };
    forward_pass_names_.clear();
    if (bg_split) {
        rg::PassDesc p;
        forward_pass_names_.emplace_back("camera-background");
        p.name = forward_pass_names_.back();
        rg::PassAttachment a;
        a.texture = color;
        a.load = r::LoadOp::DontCare;
        a.store = r::StoreOp::Store;
        p.colors = {a};
        p.depth.texture = depth;
        p.depth.load = prepass_fills_depth ? r::LoadOp::Load : r::LoadOp::DontCare;
        p.depth.store = prepass_fills_depth ? r::StoreOp::Store : r::StoreOp::DontCare;
        const BackgroundDraw bg = background_draw;
        if (bg.target.valid()) p.reads.push_back(rg::ResourceUse{bg.target, rg::Access::ShaderRead});
        if (bg.external.valid()) {
            const r::TextureHandle image = bg.external;
            p.prologue = [image](rg::PassContext& ctx) { (void)ctx.list.acquire_external_image(image); };
            p.epilogue = [image](rg::PassContext& ctx) { ctx.list.release_external_image(image); };
        }
        p.execute = [this, settings, bg](rg::PassContext& ctx) {
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(settings.width), static_cast<float>(settings.height), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, settings.width, settings.height});
            draw_camera_background(ctx, bg);
        };
        (void)graph.add_pass(std::move(p));
        background_draw = BackgroundDraw{};
    }
    if (pre_clear) {
        forward("forward-clear", 0, 0, true, false, false, false, forward_form_, true);
    }
    if (plain_surfaces.valid()) add_plain_surfaces_pass(graph, color, depth, lineardepth_ms, plain_surfaces, settings);
    run_features(frame, kSlotPrePasses, kSlotOpaques);
    if (gathering) gather_passes(graph, settings);
    if (reflecting) record_reflections(graph, settings, std::vector<rg::ResourceUse>(scene_reads_));
    if (split) {
        // the sky opens the transparents' pass, ends the opaques' pass or has its own (sky_plan); its depth is the clear value
        const bool sky_with_opaques = sky_where.place == SkyPlace::EndsOpaques, sky_own_pass = sky_where.place == SkyPlace::OwnPass;
        constexpr int kSlotSceneCopies = 400;
        // with nothing between the opaques' pass and the copies the opaque copy is that pass's resolve: no empty pass loads the samples again
        const bool resolve_opaques = (gathering || reflecting || wants_opaque) && samples > 1 && !has_late_opaques && !has_color_only_opaques && (sky_where.place == SkyPlace::None || sky_with_opaques) && !decal_emissive_pass() && !has_skin_split && !procedural_depth && !has_features(kSlotOpaques, kSlotSceneCopies);
        const bool resolve_late_opaques = (gathering || reflecting || wants_opaque) && samples > 1 && has_late_opaques;
        rg::TextureId opaque_resolved;
        if (resolve_opaques || resolve_late_opaques) {
            r::TextureDesc td;
            td.width = frame.width; td.height = frame.height;
            td.format = frame_scene_hdr_ ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
            td.name = "camera-opaque-resolve";
            opaque_resolved = graph.create_texture(td);
            if (resolve_opaques) resolve_into = opaque_resolved;
        }
        stats_.opaque_resolved_in_pass = resolve_opaques || resolve_late_opaques;
        // the passes after the opaques draw the colour alone, and where blended surfaces write their motion the frame's form
        const std::uint8_t split_form = blended_motion_ ? forward_form_ : kFormColor;
        const bool split_loads = split_form != kFormColor;
        if (frame.water_depth.valid()) frame.water_targets = transparent_targets(samples, split_form, frame_ldr);
        // a pass of each form for the draws of a range, in their order
        const auto run_end = [&](std::size_t i, std::size_t to) { const std::uint8_t form = buckets_[i].form; while (i < to && buckets_[i].form == form) ++i; return i; };
        const auto targets_after = [&](std::size_t i, bool sky_follows = true) { return (sky_follows && sky_own_pass && sky_where.form != kFormColor) || std::any_of(buckets_.begin() + static_cast<std::ptrdiff_t>(i), buckets_.end(), [](const Bucket& b) { return b.form != kFormColor; }); };
        forward("forward-opaque", 0, first_skin, !pre_clear, false, false, sky_with_opaques, forward_form_, split_loads || targets_after(first_skin));
        resolve_into = {};
        if (has_skin_split) {
            for (std::size_t i = first_skin, end; i < first_color_only; i = end) {
                end = run_end(i, first_color_only);
                skin_opens = i == first_skin;
                skin_ends = end == first_color_only;
                forward("forward-skin", i, end, false, false, false, false, buckets_[i].form, split_loads || targets_after(end), true);
            }
            stats_.forward_skin_pass = true;
            add_skin_scatter_pass(graph, color, prepass_depth_, prepass_normals_, skin_diffuse, skin_coverage, samples, first_skin, first_color_only, settings);
            stats_.skin_scatter_pass = true;
        }
        for (std::size_t i = first_color_only, end; i < first_after_depth; i = end) {
            end = run_end(i, first_after_depth);
            forward(buckets_[i].form == kFormColor ? "forward-opaque-color" : "forward-opaque-kept", i, end, false, false, false, false, buckets_[i].form, targets_after(end));
        }
        if (decal_emissive_pass()) add_decal_emissive_pass(frame);  // the DBuffer decals' emission onto the opaques
        run_features(frame, kSlotOpaques, kSlotSkybox);
        if (procedural_depth) { frame.event = RenderPassEvent::AfterRenderingOpaques; for (ProceduralSource* src : procedural_sources_) src->after_opaques(frame); }
        if (sky_own_pass) forward("skybox", first_after_depth, first_after_depth, false, false, false, true, sky_where.form, split_loads || targets_after(first_after_depth, false));
        // linear depth before the late opaques, the colour copy after them, so water refracts them
        run_features(frame, kSlotSkybox, kSlotSceneCopies);
        if (wants_depth) scene_textures.depth = add_scene_copies(frame, true, false, settings).depth;
        if (has_late_opaques) {
            for (std::size_t i = first_after_depth, end; i < first_transparent; i = end) {
                end = run_end(i, first_transparent);
                if (resolve_late_opaques && end == first_transparent) resolve_into = opaque_resolved;
                forward("forward-opaque-late", i, end, false, false, false, false, buckets_[i].form, split_loads || targets_after(end));
            }
            resolve_into = {};
        }
        if (wants_opaque) {
            const SceneTextures col = add_scene_copies(frame, false, true, settings, opaque_resolved);
            scene_textures.opaque = col.opaque;
            scene_textures.opaque_full = col.opaque_full;
        }
        if (water_motion && split_form == kFormMotion && samples == 1 && velocity.valid()) {
            // Snapshot after late opaques, before any blended draw replaces motion.
            FeatureFrame source = frame;
            source.color = velocity;
            opaque_motion = copy_color(source, "water-opaque-motion");
        }
        if (gathering || reflecting) {
            if (!scene_textures.opaque_full.valid()) {
                scene_textures.opaque_full = samples == 1 ? color : opaque_resolved.valid() ? opaque_resolved : copy_color(frame, "camera-opaque-resolve");
            }
            if (gathering) gather_capture(graph, scene_textures.opaque_full);
            if (reflecting) capture_lit(graph, scene_textures.opaque_full);
        }
        frame.scene_depth = scene_textures.depth;
        frame.scene_opaque = scene_textures.opaque;
        frame.scene_opaque_full = scene_textures.opaque_full;
        run_features(frame, kSlotSceneCopies, kSlotTransparents);
        if (!capturing_ && scene_copies) {
            frame.event = RenderPassEvent::BeforeRenderingTransparents;
            if (water_frame_.reflection != 0) {
                if (sky && env_presented_ && frame_override_.sky_clouds && settings.effects.clouds) frame.reflected_sky = env_intensity_;
                frame.trace_water = prepare_water_trace(graph);
            }
            for (ProceduralSource* src : procedural_sources_) src->before_transparents(frame, procedural_reads_);
        }
        std::vector<PassDraw> over_water = after_water > first_transparent ? run_features_over_water(frame, over_water_features) : std::vector<PassDraw>{};
        stats_.over_water = static_cast<std::uint32_t>(over_water.size());
        bool opens = true;
        for (std::size_t i = first_transparent, end; opens || i < buckets_.size() || !over_water.empty(); i = end, opens = false) {
            end = i < buckets_.size() ? run_end(i, buckets_.size()) : i;
            std::uint8_t form = i < end ? buckets_[i].form : split_form;
            std::vector<PassDraw> draws;
            if (!over_water.empty() && i <= after_water && after_water <= end) {
                // the draws over the water have the transparents' own targets
                if (form != split_form) { end = after_water; if (i == end) form = split_form; }
                if (form == split_form) { draws = std::move(over_water); over_water.clear(); }
            }
            const bool final = end == buckets_.size() && over_water.empty();
            forward("forward-transparent", i, end, false, final, final && !late, opens && sky_where.place == SkyPlace::OpensTransparents, form, !final && targets_after(end), false, after_water, std::move(draws));
        }
    } else {
        forward("forward", 0, buckets_.size(), !pre_clear, true, !late, sky_where.place == SkyPlace::Forward, forward_form_, false);
    }
    if (settings.opaque_overdraw && view_work()) add_overdraw_counts(graph, indirect_id, settings, impostor_options(settings, kImpostorProgram));
    stats_.forward_passes = static_cast<std::uint32_t>(forward_pass_names_.size());
    if (motion() && forward_form_ == kFormMotion) add_skinned_velocity(graph, velocity, lineardepth, settings);
    if (late) {
        run_features(frame, kSlotTransparents, kSlotLate);
        if (view_mode_overlay) add_view_mode_pass(graph, color, depth, indirect_id, samples, settings);
        if (samples > 1) {
            // the colour resolve the forward pass left out
            rg::PassDesc p;
            p.name = "forward-resolve";
            rg::PassAttachment a;
            a.texture = color;
            a.resolve = scene;
            a.load = r::LoadOp::Load;
            a.store = r::StoreOp::DontCare;
            p.colors = {a};
            p.resolve_only = true;
            p.execute = [](rg::PassContext&) {};
            (void)graph.add_pass(std::move(p));
        }
    }
    if (reflecting && !split) capture_lit(graph, scene);
    if (history()) set_view_prepares(stats_.view_waiting != 0);
    if (settings.debug_view == kClipmapLightDebugView) clipmap_view(graph, scene, settings);
    if (gathering && !split) gather_capture(graph, scene);
    if (gathering && settings.debug_view >= 42 && settings.debug_view <= 44) gather_view(graph, scene, settings);
    if (is_reflection_view(settings.debug_view)) reflections_view(graph, scene, settings);
    if (settings.debug_view == 18 || settings.debug_view == 19) occlusion_view(graph, scene, settings);
    if (settings.debug_view == kPortalsDebugView) portals_view(graph, scene, settings);
    if (settings.debug_view == kSkinDebugView && has_skin_split) add_skin_debug_pass(graph, scene, prepass_depth_, prepass_normals_, skin_diffuse, skin_coverage, settings);
    // 3. the post-processing volume stack, then the copy into the target
    frame.color = scene;
    frame.samples = 1;
    run_features(frame, kSlotLate, kSlotPost);
    rg::TextureId post_color = add_post_passes(frame, velocity, lineardepth, settings);
    bool at_display = frame_upscaled_;  // an upscaler wrote the display size: no frame upscale follows
    if (temporal_view_.valid()) post_color = temporal_view_;
    if ((settings.debug_view == kMotionDebugView || settings.debug_view == kReactiveDebugView) && velocity.valid()) {
        const bool reactive = settings.debug_view == kReactiveDebugView;
        const rg::TextureId view = post_texture(graph, settings.width, settings.height, reactive ? "aa-reactive-view" : "aa-motion-view", r::Format::RGBA16Float);
        const float size[3] = {static_cast<float>(settings.width), static_cast<float>(settings.height), graph.texture_desc(velocity).format == motion_format(1) ? 1.0f : 0.0f};
        fullscreen_pass(graph, reactive ? "aa-reactive-view" : "aa-motion-view", reactive ? "reactive_view" : "motion_view", {velocity}, view, settings.width, settings.height, [size](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) {
            struct Q { std::uint32_t velocity, sampler, pad0, pad1; float size[4]; } q{};
            q.velocity = idx[0]; q.sampler = sampler; q.size[0] = size[0]; q.size[1] = size[1]; q.size[2] = size[2];
            std::memcpy(out, &q, sizeof q);
            return sizeof q;
        });
        post_color = view;
        at_display = false;
    }
    frame.color = post_color;
    if (at_display) { frame.width = unscaled_width(settings); frame.height = unscaled_height(settings); }
    run_features(frame, kSlotReconstructed, 1000000);
    rg::TextureId final_color = frame.color;
    const std::uint32_t out_w = unscaled_width(settings), out_h = unscaled_height(settings);
    const r::Format scene_fmt = frame_scene_hdr_ ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
    const bool scaled = settings.display_width != 0 && !at_display;
    // no copy goes between half floats and bytes: a frame without HDR reaches a camera's float texture through a pass
    const auto converts = [to = target.valid() ? graph.texture_desc(target).format : r::Format::Unknown](r::Format from) {
        return texture_format_channels(to) < 4 ? to != from : (to == r::Format::RGBA16Float) != (from == r::Format::RGBA16Float);
    };
    if (target.valid() && (scaled || converts(graph.texture_desc(final_color).format))) {
        // drawn into the camera's rect: straight into a render target, else into a texture of the rect the copy takes
        const r::TextureDesc td = graph.texture_desc(target);
        const r::Format out_fmt = converts(scene_fmt) ? td.format : scene_fmt;
        const bool region = present_x_ != 0 || present_y_ != 0 || present_region_;
        const bool direct = !region && !capturing_ && (td.usage & r::TextureUsage::RenderTarget) != 0 && td.format == out_fmt && td.samples <= 1;
        rg::TextureId out = target;
        if (!direct) {
            r::TextureDesc ud;
            ud.width = out_w; ud.height = out_h;
            ud.format = out_fmt;
            ud.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopySource;
            ud.name = "frame-upscaled";
            out = graph.create_texture(ud);
        }
        add_upscale_pass(graph, final_color, out, settings, scaled);
        if (direct) return;
        final_color = out;
    }
    if (!target.valid()) {
        // render_frame: the caller samples the final colour itself, a copy only where a feature left it unsampled
        const r::TextureDesc fd = graph.texture_desc(final_color);
        if ((fd.usage & r::TextureUsage::Sampled) != 0 && (fd.usage & r::TextureUsage::Bindless) != 0 && fd.samples <= 1) { frame_out_ = final_color; return; }
        if (at_display) {
            RenderSettings shown = settings;
            shown.width = out_w; shown.height = out_h;
            shown.display_width = shown.display_height = 0;
            target = frame_target(graph, target, shown);
        } else {
            target = frame_target(graph, target, settings);
        }
    }
    {
        rg::PassDesc p;
        p.name = "present-copy";
        p.queue = r::QueueType::Copy;
        p.reads = {rg::ResourceUse{final_color, rg::Access::CopySource}};
        p.writes = {rg::ResourceUse{target, rg::Access::CopyDest}};
        p.side_effects = true;
        const std::uint32_t dst_x = capturing_ ? capture_x_ : present_x_, dst_y = capturing_ ? 0u : present_y_;
        const bool region = dst_x != 0 || dst_y != 0 || (!capturing_ && present_region_);
        p.execute = [final_color, target, out_w, out_h, dst_x, dst_y, region](rg::PassContext& ctx) {
            // A blit through copy_texture needs matching formats: the pass above converted where they differ.
            r::TextureRegion all;
            r::TextureRegion dst;
            dst.x = dst_x; dst.y = dst_y;
            dst.width = out_w; dst.height = out_h;
            ctx.list.copy_texture(ctx.texture(final_color), all, ctx.texture(target), region ? dst : all);
        };
        (void)graph.add_pass(std::move(p));
    }
}

bool Renderer::render_to_half(ecs::World& world, const RenderSettings& settings, std::vector<std::uint16_t>& half, std::string& error) {
    if (!ready_) { error = "renderer not initialised"; return false; }
    // the final target: RGBA16Float scene copy, converted to RGBA8 on the CPU after readback
    const std::uint32_t width = unscaled_width(settings), height = unscaled_height(settings);
    r::TextureDesc td;
    td.width = width; td.height = height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "render-target";
    const r::TextureHandle target = device_.create_texture(td);
    r::BufferDesc rb;
    const std::uint32_t row = width * 8, pitch = r::texture_copy_pitch(row);
    rb.size = static_cast<std::uint64_t>(pitch) * height;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "render-readback";
    const r::BufferHandle readback = device_.create_buffer(rb);
    device_.begin_frame();
    // texture uploads become shader readable
    {
        const std::vector<r::TextureBarrier> fresh = textures_->pending_barriers();
        if (!fresh.empty()) { r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "texture-uploads"); cl->begin(); cl->barrier(fresh, {}); cl->end(); r::CommandList* lists[] = {cl}; const std::uint64_t f = device_.submit(r::QueueType::Graphics, lists); device_.wait(r::QueueType::Graphics, f); device_.destroy_command_list(cl); }
    }
    rg::Graph graph(device_);
    graph.set_fold_resolves(fold_resolves_);
    graph.begin();
    const rg::TextureId target_id = graph.import_texture(target, r::ResourceState::Common, "render-target");
    render(world, graph, target_id, settings);
    graph.export_resource(target_id, r::ResourceState::CopySource);
    if (!store_mismatch_.empty()) { error = store_mismatch_; device_.end_frame(); device_.destroy(target); device_.destroy(readback); return false; }
    if (!graph.compile()) { error = "render graph did not compile"; device_.end_frame(); device_.destroy(target); device_.destroy(readback); return false; }
    stats_.folded_resolves = graph.frame_data().folded_count;
    stats_.dropped_loads = graph.frame_data().dropped_loads;
    graph.execute();
    device_.wait_idle();  // the present copy runs on the copy queue; the readback follows it
    stats_.run_commands = run_commands_.load();
    stats_.vegetation_commands = vegetation_commands_.load(std::memory_order_relaxed);
    settle_triangles();
    occlusion_settle();
    r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "render-readback");
    cl->begin();
    r::TextureRegion all;
    cl->copy_texture_to_buffer(target, all, readback, 0, pitch);
    cl->end();
    r::CommandList* lists[] = {cl};
    const std::uint64_t fence = device_.submit(r::QueueType::Graphics, lists);
    device_.wait(r::QueueType::Graphics, fence);
    const void* p = nullptr;
    if (image_run_ != nullptr) {
        *image_run_ = ImageRun{readback, device_.request_readback(readback), width, height, pitch, true};
        p = image_run_->ticket.valid() ? &image_run_->ticket : nullptr;
    } else if (!device_.readback_ready(device_.request_readback(readback))) {
        error = "render_to_half: the device reads back asynchronously; start_render_to_image and finish_render_to_image carry the frame across its answer";
    } else {
        half.assign(static_cast<std::size_t>(width) * height * 4, 0);
        p = device_.map(readback);
        if (p != nullptr) for (std::uint32_t y = 0; y < height; ++y) std::memcpy(half.data() + static_cast<std::size_t>(y) * width * 4, static_cast<const std::uint8_t*>(p) + static_cast<std::size_t>(y) * pitch, row);
        device_.unmap(readback);
    }
    device_.end_frame();
    device_.wait_idle();
    settle_binding_counts();
    graph.release();
    device_.destroy_command_list(cl);
    device_.destroy(target);
    if (image_run_ == nullptr) device_.destroy(readback);
    return p != nullptr;
}

namespace {
float half_to_float(std::uint16_t h) noexcept {
    const std::uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 31, mant = h & 1023;
    float v;
    if (exp == 0) v = std::ldexp(static_cast<float>(mant), -24);
    else if (exp == 31) v = mant ? 0.0f : 1e30f;
    else v = std::ldexp(static_cast<float>(mant | 1024), static_cast<int>(exp) - 25);
    return sign ? -v : v;
}
// The frame's settings are held until it is drawn, or lost to an error before that.
struct HeldFrame {
    explicit HeldFrame(bool& held) noexcept : flag(held) { flag = true; }
    ~HeldFrame() { flag = false; }
    HeldFrame(const HeldFrame&) = delete;
    HeldFrame& operator=(const HeldFrame&) = delete;
    bool& flag;
};
}  // namespace

bool Renderer::render_to_float(ecs::World& world, const RenderSettings& asked, std::vector<float>& out, std::string& error) {
    if (!ready_) { error = "renderer not initialised"; return false; }
    const RenderSettings settings = settings_held_ ? asked : frame_settings(world, asked);
    const HeldFrame held(settings_held_);
    if (!scene_hdr_active(settings)) {
        std::vector<std::uint8_t> rgba;
        if (!render_to_image(world, settings, rgba, error)) return false;
        out.resize(rgba.size());
        for (std::size_t i = 0; i < rgba.size(); ++i) {
            const float v = static_cast<float>(rgba[i]) / 255.0f;
            out[i] = (i & 3u) != 3u ? assets::srgb_to_linear(v) : v;
        }
        return true;
    }
    std::vector<std::uint16_t> half;
    if (!render_to_half(world, settings, half, error)) return false;
    out.resize(half.size());
    // every value as the target holds it, NaN and infinities included
    for (std::size_t i = 0; i < half.size(); ++i) {
        const std::uint16_t h = half[i];
        const bool special = ((h >> 10) & 31u) == 31u;
        out[i] = !special ? half_to_float(h) : (h & 1023u) != 0 ? std::numeric_limits<float>::quiet_NaN() : ((h >> 15) != 0 ? -std::numeric_limits<float>::infinity() : std::numeric_limits<float>::infinity());
    }
    return true;
}

bool Renderer::render_to_image(ecs::World& world, const RenderSettings& asked, std::vector<std::uint8_t>& out, std::string& error) {
    if (!ready_) { error = "renderer not initialised"; return false; }
    // the format read back is that of the settings the frame draws with
    const RenderSettings settings = settings_held_ ? asked : frame_settings(world, asked);
    const HeldFrame held(settings_held_);
    const std::uint32_t width = unscaled_width(settings), height = unscaled_height(settings);
    if (!scene_hdr_active(settings)) {
        r::TextureDesc td;
        td.width = width; td.height = height;
        td.format = r::Format::RGBA8Srgb;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "render-target-ldr";
        const r::TextureHandle target = device_.create_texture(td);
        r::BufferDesc rb;
        const std::uint32_t row = width * 4, pitch = r::texture_copy_pitch(row);
        rb.size = static_cast<std::uint64_t>(pitch) * height;
        rb.memory = r::MemoryKind::Readback;
        rb.usage = r::BufferUsage::CopyDest;
        rb.name = "render-readback-ldr";
        const r::BufferHandle readback = device_.create_buffer(rb);
        device_.begin_frame();
        {
            const std::vector<r::TextureBarrier> fresh = textures_->pending_barriers();
            if (!fresh.empty()) { r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "texture-uploads"); cl->begin(); cl->barrier(fresh, {}); cl->end(); r::CommandList* lists[] = {cl}; const std::uint64_t f = device_.submit(r::QueueType::Graphics, lists); device_.wait(r::QueueType::Graphics, f); device_.destroy_command_list(cl); }
        }
        rg::Graph graph(device_);
        graph.set_fold_resolves(fold_resolves_);
        graph.begin();
        const rg::TextureId target_id = graph.import_texture(target, r::ResourceState::Common, "render-target-ldr");
        render(world, graph, target_id, settings);
        graph.export_resource(target_id, r::ResourceState::CopySource);
        if (!store_mismatch_.empty()) { error = store_mismatch_; device_.end_frame(); device_.destroy(target); device_.destroy(readback); return false; }
        if (!graph.compile()) { error = "render graph did not compile"; device_.end_frame(); device_.destroy(target); device_.destroy(readback); return false; }
        stats_.folded_resolves = graph.frame_data().folded_count;
        stats_.dropped_loads = graph.frame_data().dropped_loads;
        graph.execute();
        device_.wait_idle();
        stats_.run_commands = run_commands_.load();
        stats_.vegetation_commands = vegetation_commands_.load(std::memory_order_relaxed);
        settle_triangles();
        occlusion_settle();
        r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "render-readback-ldr");
        cl->begin();
        r::TextureRegion all;
        cl->copy_texture_to_buffer(target, all, readback, 0, pitch);
        cl->end();
        r::CommandList* lists[] = {cl};
        const std::uint64_t fence = device_.submit(r::QueueType::Graphics, lists);
        device_.wait(r::QueueType::Graphics, fence);
        const void* p = nullptr;
        if (image_run_ != nullptr) {
            *image_run_ = ImageRun{readback, device_.request_readback(readback), width, height, pitch, false};
            p = image_run_->ticket.valid() ? &image_run_->ticket : nullptr;
        } else if (!device_.readback_ready(device_.request_readback(readback))) {
            error = "render_to_image: the device reads back asynchronously; start_render_to_image and finish_render_to_image carry the frame across its answer";
        } else {
            out.assign(static_cast<std::size_t>(width) * height * 4, 0);
            const auto* bytes = static_cast<const std::uint8_t*>(device_.map(readback));
            if (bytes != nullptr) for (std::uint32_t y = 0; y < height; ++y) std::memcpy(out.data() + static_cast<std::size_t>(y) * row, bytes + static_cast<std::size_t>(y) * pitch, row);
            device_.unmap(readback);
            p = bytes;
        }
        device_.end_frame();
        device_.wait_idle();
        settle_binding_counts();  // render_to_image waits: the frame's own counts
        graph.release();
        device_.destroy_command_list(cl);
        device_.destroy(target);
        if (image_run_ == nullptr) device_.destroy(readback);
        return p != nullptr;
    }
    std::vector<std::uint16_t> half;
    if (!render_to_half(world, settings, half, error)) return false;
    if (image_run_ != nullptr) return true;
    // half float to sRGB8
    out.resize(half.size());
    for (std::size_t i = 0; i < half.size(); ++i) {
        float v = half_to_float(half[i]);
        if ((i & 3) != 3) { v = std::clamp(v, 0.0f, 1.0f); v = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f; } else v = 1.0f;
        out[i] = static_cast<std::uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
    }
    return true;
}

bool Renderer::start_render_to_image(ecs::World& world, const RenderSettings& settings, ImageRun& run, std::string& error) {
    run = ImageRun{};
    image_run_ = &run;
    std::vector<std::uint8_t> unused;
    const bool ok = render_to_image(world, settings, unused, error);
    image_run_ = nullptr;
    if (ok && !run.readback.valid()) { error = "start_render_to_image: the frame asked for no read-back"; return false; }
    return ok;
}

bool Renderer::finish_render_to_image(ImageRun& run, std::vector<std::uint8_t>& out, std::string& error) {
    if (!run.readback.valid() || !device_.readback_ready(run.ticket)) { error = "finish_render_to_image: the read-back is not ready"; return false; }
    const auto* p = static_cast<const std::uint8_t*>(device_.map(run.readback));
    out.assign(static_cast<std::size_t>(run.width) * run.height * 4, 0);
    if (p != nullptr) {
        for (std::uint32_t y = 0; y < run.height; ++y) {
            const std::uint8_t* src = p + static_cast<std::size_t>(y) * run.pitch;
            std::uint8_t* dst = out.data() + static_cast<std::size_t>(y) * run.width * 4;
            if (!run.half) { std::memcpy(dst, src, static_cast<std::size_t>(run.width) * 4); continue; }
            // half float to sRGB8, as render_to_image converts it
            for (std::uint32_t i = 0; i < run.width * 4; ++i) {
                std::uint16_t h = 0;
                std::memcpy(&h, src + std::size_t{i} * 2, 2);
                float v = half_to_float(h);
                if ((i & 3) != 3) { v = std::clamp(v, 0.0f, 1.0f); v = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f; } else v = 1.0f;
                dst[i] = static_cast<std::uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
            }
        }
    }
    device_.unmap(run.readback);
    device_.destroy(run.readback);
    run.readback = {};
    return p != nullptr;
}

bool Renderer::read_clusters(std::vector<std::uint32_t>& out) {
    if (!cluster_buffer_.valid() || cluster_bytes_ == 0) return false;
    r::BufferDesc rb;
    rb.size = cluster_bytes_;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "cluster-readback";
    const r::BufferHandle readback = device_.create_buffer(rb);
    r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "cluster-readback");
    cl->begin();
    const r::BufferBarrier bb[] = {{cluster_buffer_, r::ResourceState::Common, r::ResourceState::CopySource}};
    cl->barrier({}, bb);
    cl->copy_buffer(cluster_buffer_, 0, readback, 0, cluster_bytes_);
    const r::BufferBarrier back[] = {{cluster_buffer_, r::ResourceState::CopySource, r::ResourceState::Common}};
    cl->barrier({}, back);
    cl->end();
    r::CommandList* lists[] = {cl};
    const std::uint64_t fence = device_.submit(r::QueueType::Graphics, lists);
    device_.wait(r::QueueType::Graphics, fence);
    out.resize(static_cast<std::size_t>(cluster_bytes_ / 4));
    const void* p = device_.map(readback);
    if (p != nullptr) std::memcpy(out.data(), p, static_cast<std::size_t>(cluster_bytes_));
    device_.unmap(readback);
    device_.destroy_command_list(cl);
    device_.destroy(readback);
    return p != nullptr;
}

void Renderer::draw_shadow_view(rg::PassContext& ctx, std::size_t vi, std::uint32_t x, std::uint32_t y, const RenderSettings& settings, r::BufferHandle materials) {
    const ShadowView& v = shadow_views_[vi];
    // Keep the checker on the light's grid across tile moves, scrolls and the moving layer.
    const std::uint32_t parity = (static_cast<std::uint32_t>(v.grid_x) ^ static_cast<std::uint32_t>(v.grid_y) ^ x ^ y) & 1u;
    const std::uint32_t coverage = sun_cutout_coverage(v, settings) ? (2u | parity) : 0u;
    ctx.list.set_viewport(r::Viewport{static_cast<float>(x), static_cast<float>(y), static_cast<float>(v.size), static_cast<float>(v.size), 0, 1});
    // a strip of a scrolled level draws inside its clip only
    if (v.clip_w != 0) ctx.list.set_scissor(r::Rect{static_cast<std::int32_t>(x + v.clip_x), static_cast<std::int32_t>(y + v.clip_y), v.clip_w, v.clip_h});
    else ctx.list.set_scissor(r::Rect{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), v.size, v.size});
    bool first = true;
    ShadowCasterKey last{};
    std::int64_t last_stages = -1;
    std::uint64_t bound_store = ~0ull;
    BindlessWindowTracker windows(ctx.list, &window_switches_);
    DrawNames names(ctx.list, device_, *materials_, *meshes_);
    std::uint32_t run_end = 0;
    for (std::uint32_t bi = v.first_bucket; bi < v.first_bucket + v.bucket_count; ++bi) {
        const Bucket& b = shadow_buckets_[bi];
        if (b.store_first == kRunNone) continue;
        const std::uint32_t run = run_of(shadow_runs_, bi);
        if (run == kRunMember && bi < run_end) continue;
        const bool as_run = run < kRunMember && bi + draw_runs_[run].count <= v.first_bucket + v.bucket_count;
        if (forward_skipped(b)) { if (as_run) run_end = bi + draw_runs_[run].count; continue; }  // a run holds one material
        names.open(b, as_run ? draw_runs_[run].count : 1u);
        windows.use(b.window);
        if (program_has_shadow_stages(b.program)) {
            // a ShadowCaster pass with the shader's own stages: the impostors', the world terrain's, the shader graphs'
            const std::uint32_t cull = b.shadow_cull;
            const std::int64_t ekey = (static_cast<std::int64_t>(b.program) << 40) | (static_cast<std::int64_t>(b.variant) << 4) | (static_cast<std::int64_t>(b.flipped ? 1 : 0) << 2) | cull;
            const r::PipelineHandle pipe = stage_shadow_pipeline(b.program, b.variant, cull, b.layout, b.flipped);
            if (!pipe.valid()) continue;
            const std::int64_t lkey = ekey | (static_cast<std::int64_t>(b.layout) << 52);
            if (lkey != last_stages) {
                ctx.list.set_pipeline(pipe);
                bind_material_program(ctx.list, b.program, b.variant, MaterialPass::Shadow, materials, 0, b.store_offset);
                track_store_binding(bound_store, b.store_offset);
                last_stages = lkey;
                first = true;
            } else if (b.store_offset != bound_store) {
                bind_material_program(ctx.list, b.program, b.variant, MaterialPass::Shadow, materials, 0, b.store_offset, true);
                track_store_binding(bound_store, b.store_offset);
            }
            const GpuLod& elod = meshes_->mesh(b.mesh)->lods[b.lod];
            if (as_run) bind_run_streams(ctx.list, b);
            else bind_mesh_streams(ctx.list, b, elod);
            if (b.draw_buffer.valid()) bind_draw_buffer(ctx.list, b, MaterialPass::Shadow);
            // ImpostorPush of impostor.slang carries the view last, SGPush of shadergraph.slang in its ssao field
            const bool graph = b.program >= kMaterialPrograms || b.program == kStandInPlantsProgram;
            // Leaves read their mask once: no regular bars for the texels to beat against.
            const GpuMaterial* mask = graph && coverage != 0 && b.vegetation == 0xFFFFFFFFu ? materials_->record(b.material) : nullptr;
            const std::uint32_t phase = mask && (mask->flags & kAlphaClip) != 0 && (mask->features & GpuMaterial::kFeatureLeaf) == 0 ? coverage : 0u;
            const GpuDrawPush epush{as_run ? 0u : shadow_draw_base(b, bi), graph ? static_cast<std::uint32_t>(vi) : 0xFFFFFFFFu, phase, impostor_options(settings, b.program), MaterialStore::gpu_index(b.material), 0xFFFFFFFFu, 0xFFFFFFFFu, graph ? 0u : static_cast<std::uint32_t>(vi), b.draw_base, b.draw_stride, graph_instance_base_};
            ctx.list.push_constants(push_bytes(epush));
            if (b.vegetation != 0xFFFFFFFFu) { draw_vegetation(ctx.list, b, epush); continue; }
            if (as_run) { draw_shadow_run(ctx.list, run); run_end = bi + draw_runs_[run].count; continue; }
            if (draw_shadow_tested(ctx.list, bi)) continue;
            if (settings.indirect) { if (b.gpu_arg != 0xFFFFFFFFu) ctx.list.draw_indexed_indirect(cull_args(), static_cast<std::uint64_t>(b.gpu_arg) * 20, 1, 20); else ctx.list.draw_indexed_indirect(indirect_buffer_, static_cast<std::uint64_t>(v.first_arg + (bi - v.first_bucket)) * 20, 1, 20); }
            else ctx.list.draw_indexed(b.index_count != 0 ? b.index_count : elod.index_count, b.instance_count, b.first_index, static_cast<std::int32_t>(b.base_vertex), 0);
            continue;
        }
        last_stages = -1;
        const GpuLod& lod = meshes_->mesh(b.mesh)->lods[b.lod];
        // the packed stream where the mesh has one; the particles read colour and flipbook from the full vertex
        const GpuMaterial* brec = materials_->record(b.material);
        const ShadowCasterKey key = generic_shadow_key(b, lod, brec);
        const bool packed = key.packed;
        if (first || key != last) {
            const r::PipelineHandle pipe = shadow_pipeline(key);
            if (!pipe.valid()) { if (as_run) run_end = bi + draw_runs_[run].count; continue; }
            ctx.list.set_pipeline(pipe);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, packed ? slot_packed_views_ : slot_shadow_views_, shadow_buffer_, 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, packed ? slot_packed_instances_ : slot_shadow_instances_, instance_buffer_, b.store_offset);
            track_store_binding(bound_store, b.store_offset);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, packed ? slot_packed_materials_ : slot_shadow_materials_, materials, 0);
            if (key.clip && packed && slot_packed_materials_ != slot_shadow_materials_) ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, slot_shadow_materials_, materials, 0);
            const std::uint32_t vs_camera = packed ? slot_packed_camera_ : slot_shadow_vs_camera_;  // the wind sway's clock and wind
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, vs_camera, camera_buffer_, 0);
            if (key.clip && slot_shadow_camera_ != vs_camera) ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, slot_shadow_camera_, camera_buffer_, 0);  // the LOD cross-fade dither
            last = key;
            first = false;
        } else if (b.store_offset != bound_store) {
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, packed ? slot_packed_instances_ : slot_shadow_instances_, instance_buffer_, b.store_offset);
            track_store_binding(bound_store, b.store_offset);
        }
        if (as_run && !packed) bind_run_streams(ctx.list, b);
        else {
            ctx.list.set_vertex_buffer(0, packed ? lod.shadow : lod.vertices, packed ? 0 : lod.vertex_offset);
            if (b.layout != 0) ctx.list.set_vertex_buffer(1, default_vertex_, 0);
            ctx.list.set_index_buffer(lod.indices, lod.index_type, lod.index_offset);
        }
        const std::uint32_t push[4] = {as_run && !packed ? 0u : shadow_draw_base(b, bi), static_cast<std::uint32_t>(vi), MaterialStore::gpu_index(b.material), coverage};  // ShadowPush of shadow.slang
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
        if (as_run && !packed) { draw_shadow_run(ctx.list, run); run_end = bi + draw_runs_[run].count; continue; }
        if (draw_shadow_tested(ctx.list, bi)) continue;
        if (settings.indirect) { if (b.gpu_arg != 0xFFFFFFFFu) ctx.list.draw_indexed_indirect(cull_args(), static_cast<std::uint64_t>(b.gpu_arg) * 20, 1, 20); else ctx.list.draw_indexed_indirect(indirect_buffer_, static_cast<std::uint64_t>(v.first_arg + (bi - v.first_bucket)) * 20, 1, 20); }
        else ctx.list.draw_indexed(lod.index_count, b.instance_count, 0, 0, 0);
    }
}

}  // namespace jage::renderer
