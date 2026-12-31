// source: own, manual 37 "Rendering"

// The water shader's frame state: the gWater globals, the zero vertex stream.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage/renderer/renderer.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;

void Renderer::prepare_water() {
    GpuWaterGlobals g{};
    g.scene_samplers[0] = sampler_index(false, false);  // the camera depth texture: point, clamp
    g.scene_samplers[1] = sampler_index(true, false);   // the camera opaque texture: linear, clamp
    const WaterFrame& w = water_frame_;
    for (int i = 0; i < 3; ++i) { g.water_displacement[i] = w.displacement[i]; g.water_derivatives[i] = w.derivatives[i]; g.water_tiles[i] = w.tiles[i]; }
    g.water_displacement[3] = w.sampler; g.water_derivatives[3] = w.cascades;
    g.water_targets[0] = w.front_depth; g.water_targets[1] = w.front_sampler; g.water_targets[2] = w.size; g.water_targets[3] = w.small_size;
    g.water_tiles[3] = w.grid_snap;
    g.water_ocean[0] = w.level; g.water_ocean[1] = w.render_distance; g.water_ocean[2] = w.choppiness; g.water_ocean[3] = w.foam_bias;
    g.water_wind[0] = w.wind[0]; g.water_wind[1] = w.wind[1]; g.water_wind[2] = w.wind_speed; g.water_wind[3] = 0;
    g.water_zone_info[0] = std::min(w.zone_count, kWeatherZones);
    g.water_zone_info[1] = std::min(w.sea_sets, kZoneSeaSets);
    g.water_zone_info[2] = g.water_zone_info[3] = 0;
    for (std::uint32_t k = 0; k < kZoneSeaSets; ++k) {
        for (int c = 0; c < 3; ++c) { g.water_sea_displacement[k][c] = w.sea_displacement[k][c]; g.water_sea_derivatives[k][c] = w.sea_derivatives[k][c]; }
        g.water_sea_displacement[k][3] = g.water_sea_derivatives[k][3] = 0;
    }
    std::memcpy(g.water_zones, w.zones, sizeof g.water_zones);
    for (WeatherZoneGpu& z : g.water_zones) { z.centre[0] -= render_origin_.x; z.centre[2] -= render_origin_.z; }  // as the rest positions; heights the world's
    const core::Vec3d world_origin = world_origin_double();
    water_wraps(w.tiles, w.phase_origin, g.water_wrap);
    if (w.grid_snap > 1e-3f) {
        const double gs = static_cast<double>(w.grid_snap);
        g.water_wrap[1][2] = static_cast<float>(world_origin.x - gs * std::floor(world_origin.x / gs));
        g.water_wrap[1][3] = static_cast<float>(world_origin.z - gs * std::floor(world_origin.z / gs));
    }
    std::memcpy(g.water_phase, w.phase_rotation, sizeof g.water_phase);
    g.water_reflection[0] = w.reflection; g.water_reflection[1] = w.reflection_sampler;
    g.water_reflection[2] = static_cast<std::uint32_t>(w.reflection_mode); g.water_reflection[3] = std::max(1u, w.reflection_span);
    g.water_surface[0] = static_cast<float>(w.front_normal_before); g.water_surface[1] = 0; g.water_surface[2] = static_cast<float>(w.tier); g.water_surface[3] = std::clamp(w.flow_step, 0.0f, 0.1f);
    for (int c = 0; c < 3; ++c) g.water_slope_variance[c] = w.slope_variance[c];
    g.water_slope_variance[3] = static_cast<float>(w.near_ripples);
    g.water_detail[0] = static_cast<float>(w.surface_detail); g.water_detail[1] = 0; g.water_detail[2] = 0; g.water_detail[3] = 0;
    shader_clock_split(w.flow_time, g.water_clock);
    for (int i = 0; i < 4; ++i) g.water_wake[i] = w.wake[i];
    for (int l = 0; l < 2 && w.wake[0] != 0; ++l) {
        g.water_wake_rect[l][0] = static_cast<float>(w.wake_centre[l][0] - world_origin.x);
        g.water_wake_rect[l][1] = static_cast<float>(w.wake_centre[l][1] - world_origin.z);
        g.water_wake_rect[l][2] = w.wake_extent[l] > 0 ? 1.0f / w.wake_extent[l] : 0.0f;
        g.water_wake_rect[l][3] = w.wake_texel[l];
    }
    for (int i = 0; i < 4; ++i) g.water_dry[i] = w.dry.at[i];
    w.dry.place(render_origin_, g.water_dry_place);
    water_buffer_ = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&g), sizeof g), r::BufferUsage::Constant, "water-globals");
}

// the zero stream: the largest LOD times the widest second stream (splat weights, UV2 and UV3)
void Renderer::prepare_zero_stream() {
    const std::uint64_t need = std::max<std::uint64_t>(static_cast<std::uint64_t>(meshes_->max_vertex_count()) * sizeof(GpuUv23), 256);
    if (need > zero_stream_bytes_ || !zero_stream_.valid()) {
        if (zero_stream_.valid()) frame_buffers_[frame_ % 3].push_back(zero_stream_);
        r::BufferDesc bd;
        bd.size = need;
        bd.usage = r::BufferUsage::Vertex;
        bd.name = "zero-vertex-stream";
        const std::vector<std::uint8_t> zeros(static_cast<std::size_t>(need), 0);
        zero_stream_ = r::create_drawn_buffer(device_, bd, zeros);
        zero_stream_bytes_ = need;
    }
}

void water_wraps(const float (&tiles)[3], const double (&origin)[3], float (&out)[2][4]) noexcept {
    const auto wrap = [](double x, float tile) {
        const double t = static_cast<double>(tile);
        return t > 0 ? static_cast<float>(x - t * std::floor(x / t)) : 0.0f;
    };
    out[0][0] = wrap(origin[0], tiles[0]); out[0][1] = wrap(origin[2], tiles[0]); out[0][2] = wrap(origin[0], tiles[1]); out[0][3] = wrap(origin[2], tiles[1]);
    out[1][0] = wrap(origin[0], tiles[2]); out[1][1] = wrap(origin[2], tiles[2]); out[1][2] = 0; out[1][3] = 0;
}

core::Vec3d water_phase_position(const WaterFrame& frame, core::Vec3d relative) noexcept {
    core::Vec3d out{frame.phase_origin[0], frame.phase_origin[1], frame.phase_origin[2]};
    const double v[3] = {relative.x, relative.y, relative.z};
    double* p[3] = {&out.x, &out.y, &out.z};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) *p[r] += static_cast<double>(frame.phase_rotation[r][c]) * v[c];
    const double height = relative.y + static_cast<double>(frame.phase_rotation[1][3]);
    out.x += static_cast<double>(frame.phase_rotation[0][3]) * height;
    out.z += static_cast<double>(frame.phase_rotation[2][3]) * height;
    return out;
}

void shore_surf_place(const WaterFrame& frame, float (&phase)[4], float (&place)[4]) noexcept {
    const float(&m)[3][4] = frame.phase_rotation;
    phase[0] = m[0][0]; phase[1] = m[0][2]; phase[2] = m[2][0]; phase[3] = m[2][2];
    const double height = frame.shore.sea ? 0.0 : static_cast<double>(frame.shore.level);
    place[0] = static_cast<float>(frame.phase_origin[0] + static_cast<double>(m[0][3]) * height);
    place[1] = static_cast<float>(frame.phase_origin[2] + static_cast<double>(m[2][3]) * height);
    place[2] = place[3] = 0;
}

core::Vec3d water_phase_direction_to_current(const WaterFrame& frame, core::Vec3d phase) noexcept {
    const double v[3] = {phase.x, phase.y, phase.z};
    core::Vec3d out{};
    double* p[3] = {&out.x, &out.y, &out.z};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) *p[r] += static_cast<double>(frame.phase_rotation[c][r]) * v[c];
    return out;
}

}  // namespace jage::renderer
