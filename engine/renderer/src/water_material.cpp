// source: own, manual 37 "The water material"
#include "jage/renderer/water_material.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage/core/saturate.hpp"
#include "jage/renderer/gpu.hpp"

namespace jage::renderer {
namespace {
void put4(float* out, const schema::Vec4& v) { out[0] = v.x; out[1] = v.y; out[2] = v.z; out[3] = v.w; }
void put4(float* out, const schema::Color& c) { out[0] = c.r; out[1] = c.g; out[2] = c.b; out[3] = c.a; }
}  // namespace

std::int32_t water_render_queue(const WaterSurfaceProperties& p) noexcept {
    if (p.render_queue >= 0) return p.render_queue;
    // the medium before every blended draw, the line after them
    switch (static_cast<WaterView>(p.view)) {
        case WaterView::Medium: return 2501;
        case WaterView::Line: return 4990;
        case WaterView::Below: case WaterView::Surface: break;
    }
    return 2990;
}

std::uint32_t water_variant(const WaterSurfaceProperties& p) noexcept {
    const bool low = p.surface_detail == 1;
    switch (static_cast<WaterView>(p.view)) {
        case WaterView::Medium: return kWaterMediumVariant + (low ? 1u : 0u);
        case WaterView::Below: return kWaterBelowVariant + (low ? 1u : 0u);
        case WaterView::Line: return kWaterLineVariant;
        case WaterView::Surface: break;
    }
    if (p.dry_volumes == 2) {
        const std::uint32_t wake = p.wake_field != 0 ? 1u : 0u, surf = p.surf_height > 0.0f ? 1u : 0u;
        if (p.caustics > 0.0f && !low) return kWaterHullVariant + 8u + wake + 2u * surf;
        return kWaterHullVariant + wake + (low ? 2u : 0u) + 4u * surf;
    }
    if (p.caustics > 0.0f && !low) {
        const std::uint32_t wake = p.wake_field != 0 ? 1u : 0u, surf = p.surf_height > 0.0f ? 1u : 0u;
        if (p.dry_volumes != 0 && p.kind == WaterSurfaceKind::Ocean) return kWaterCausticVariant + 8u + (wake | surf << 1);
        return kWaterCausticVariant + ((p.flow_field != 0 ? 1u : 0u) | wake << 1 | surf << 2);
    }
    if (p.dry_volumes != 0 && p.kind == WaterSurfaceKind::Ocean) return 16u | (p.wake_field != 0 ? 1u : 0u) | (p.surface_detail == 1 ? 2u : 0u) | (p.surf_height > 0.0f ? 4u : 0u);
    return (p.flow_field != 0 ? 1u : 0u) | (p.wake_field != 0 ? 2u : 0u) | (p.surface_detail == 1 ? 4u : 0u) | (p.surf_height > 0.0f ? 8u : 0u);
}

std::uint32_t surf_look_code(float variation, float breakup, float channels, float drying) noexcept {
    const auto part = [](float v, float hi, float missing) { return core::saturate_cast<std::uint32_t>(std::floor((std::isfinite(v) ? std::clamp(v / hi, 0.0f, 1.0f) : missing) * 63.0f + 0.5f)); };
    // 63 quarters of a second
    return part(variation, 1.0f, 1.0f) | part(breakup, 1.0f, 1.0f) << 6 | part(channels, 1.0f, 1.0f) << 12 | part(drying, 15.75f, 5.0f / 15.75f) << 18;
}

MaterialRecord water_record(const WaterSurfaceProperties& w) {
    GpuWaterSurface g{};
    put4(g.deep_color, w.deep_color); put4(g.scatter_color, w.scatter_color); put4(g.shallow_color, w.shallow_color); put4(g.foam_color, w.foam_color);
    g.roughness = w.roughness; g.clarity = w.clarity; g.refraction = w.refraction; g.shore_fade = w.shore_fade;
    g.kind = static_cast<float>(static_cast<int>(w.kind)); g.flow_speed = w.flow_speed; g.flow_cycle = w.flow_cycle; g.normal_strength = w.normal_strength;
    g.flow[0] = w.flow.x; g.flow[1] = w.flow.y; g.foam = w.foam; g.scatter = w.scatter;
    put4(g.flow_rect, w.flow_rect);
    put4(g.flow_rotation, w.flow_rotation);
    g.flow_field = static_cast<float>(w.flow_field); g.flow_texel[0] = w.flow_texel.x; g.flow_texel[1] = w.flow_texel.y; g.flow_foam = w.flow_foam; g.flow_streaks = w.flow_streaks; g.detail = w.detail;
    g.wake_slope = w.wake_slope; g.wake_foam = w.wake_foam;
    g.ripple_scale = std::round(std::clamp(w.ripple_scale, 1.0f, 8.0f));
    g.ripple_edge = w.ripple_edge; g.ripple_half[0] = w.ripple_half.x; g.ripple_half[1] = w.ripple_half.y;
    put4(g.ripple_sides, w.ripple_sides);
    put4(g.flow_drift, w.flow_drift);
    g.flow_drift_active = static_cast<float>(w.flow_drift_active); g.flow_drift_blend = w.flow_drift_blend; g.lake_drift_state = w.lake_drift_state;
    put4(g.lake_drift, w.lake_drift);
    g.ripple_part[0] = w.ripple_part.x; g.ripple_part[1] = w.ripple_part.y;
    g.ripple_map = static_cast<float>(w.ripple_map);
    const auto bound = [](float v, float lo, float hi, float d) { return std::isfinite(v) ? std::clamp(v, lo, hi) : d; };
    g.surf[0] = bound(w.surf_height, 0.0f, 10.0f, 0.0f); g.surf[1] = bound(w.surf_wavelength, 2.0f, 500.0f, 24.0f); g.surf[2] = bound(w.surf_speed, 0.5f, 40.0f, 6.0f); g.surf[3] = bound(w.surf_band, 0.5f, 500.0f, 16.0f);
    g.surf2[0] = bound(w.surf_reach, 0.0f, 200.0f, 8.0f); g.surf2[1] = bound(w.surf_foam, 0.0f, 4.0f, 1.0f);
    g.surf2[2] = static_cast<float>(surf_look_code(w.surf_variation, w.surf_breakup, w.surf_channels, w.surf_drying));
    g.under[3] = static_cast<float>(w.flow_impact);
    g.under[0] = bound(w.caustics, 0.0f, 1.0f, 0.0f); g.under[1] = bound(w.shafts, 0.0f, 1.0f, 0.0f); g.under[2] = bound(w.distortion, 0.0f, 1.0f, 0.0f);
    MaterialRecord r;
    r.bytes.resize(sizeof g);
    std::memcpy(r.bytes.data(), &g, sizeof g);
    return r;
}

// Blended at the shore, writing depth for what draws after it; both faces (the ocean grid and river sweeps).
RenderState water_render_state(const WaterSurfaceProperties& p) noexcept {
    using F = rhi::BlendFactor;
    RenderState r;
    r.src_color = r.src_alpha = F::SrcAlpha;
    r.dst_color = r.dst_alpha = F::OneMinusSrcAlpha;
    r.blend = true;
    const auto view = static_cast<WaterView>(p.view);
    // a full-screen draw leaves the depth and, by its response (MaterialAsset::record), the motion to what it lies over
    r.depth_write = view == WaterView::Surface || view == WaterView::Below;
    r.cull = 0;
    return r;
}

std::uint32_t add_water_fall(MaterialStore& materials, std::string_view key, WaterFallPart part, bool low, GpuWaterFall record, std::uint32_t sampler, std::uint32_t lit,
                             std::uint32_t shaded) {
    using F = rhi::BlendFactor;
    record.part = static_cast<float>(static_cast<int>(part));
    record.lit = lit;
    record.shaded = shaded;
    record.sampler = sampler;
    RenderState state;
    state.blend = true;
    state.src_color = state.src_alpha = part == WaterFallPart::Wet ? F::One : F::SrcAlpha;
    state.dst_color = state.dst_alpha = F::OneMinusSrcAlpha;
    // the sheet's layers lie one before the other and cross at the rock: none hides what is behind it by its depth
    state.depth_write = false;
    // the boxes round the pool and the rock: their far sides, whatever stands before them, so a camera inside sees them
    const bool box = part == WaterFallPart::Pool || part == WaterFallPart::Wet;
    state.cull = box ? 1 : 0;
    state.ztest = box ? 1 : 0;
    GpuMaterial m;
    m.render_state = make_render_state(state);
    m.variant = 2u * static_cast<std::uint32_t>(part) + (low ? 1u : 0u);
    // the wet rock with the late opaques, so the river shows it; the foam under the sheet, the spray over both
    constexpr std::uint32_t kQueues[kWaterFallParts] = {2992, 2991, 2995, 2600};
    m.queue = kQueues[static_cast<std::size_t>(part)];
    m.sampler = sampler;
    m.flags = kWater;
    // the sheet moves as its water does; what is laid over other surfaces leaves their motion alone
    set_temporal_response(m, part == WaterFallPart::Sheet ? TemporalResponse::SurfaceReactive : part == WaterFallPart::Spray ? TemporalResponse::Reactive : TemporalResponse::None,
                          part == WaterFallPart::Sheet ? 0.5f : 1.0f);
    MaterialRecord own;
    own.bytes.resize(sizeof record);
    std::memcpy(own.bytes.data(), &record, sizeof record);
    if (part == WaterFallPart::Spray) {
        own.textures = {offsetof(GpuWaterFall, lit), offsetof(GpuWaterFall, shaded)};
        own.properties = {"_SprayLit", "_SprayShaded"};
        own.samplers = {offsetof(GpuWaterFall, sampler), MaterialRecord::kNoSampler};
    }
    return materials.add(key, m, kWaterFallShader, part != WaterFallPart::Wet, !box, MaterialStore::kAnyWindow, {}, 0, &own);
}

}  // namespace jage::renderer
