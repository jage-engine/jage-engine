// source: eastlake2026, own, manual 15 "Lights in the fog"

// The local lights in the fog (manual 15, "Lights in the fog"): one compute pass per camera after the lamps' shadow atlas, read with the fog.
#include "jage/renderer/fog_lights.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/light_functions.hpp"
#include "jage/renderer/renderer.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
const char* const kShader = "fog_lights.slang";
const char* const kKernel = "csFogLights";
constexpr r::Format kFormat = r::Format::RGBA16Float;
constexpr std::uint32_t kGroup = 8;
constexpr float kLeastDistance = 0.5f;       // metres: a lamp in the hand does not white out the view
constexpr float kHistoryKept = 0.85f;        // of the last frame's lamps at rest
constexpr std::uint32_t kRestFrames = 8;     // unchanged frames until a lamp counts as standing

// FogLightParams in fog_lights.slang
struct Params {
    float prev_view_projection[16];
    float prev_eye[4], range[4];
    std::uint32_t grid[4], history[4];
};
static_assert(sizeof(Params) == 128, "Params mirrors FogLightParams");

std::uint64_t mix(std::uint64_t h, const void* data, std::size_t bytes) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < bytes; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}
}  // namespace

FogLightsGrid fog_lights_grid(std::uint32_t tier) noexcept {
    if (tier >= 2) return FogLightsGrid{128, 72, 64};
    if (tier == 1) return FogLightsGrid{80, 45, 32};
    return FogLightsGrid{};
}

std::uint32_t fog_lights_limit(std::uint32_t tier) noexcept { return tier >= 2 ? 8u : tier == 1 ? 4u : 0u; }

bool fog_lights_capable(const r::Device& device) noexcept {
    const r::Capabilities& caps = device.capabilities();
    return caps.compute && caps.compute_buffers && caps.storage_textures && caps.binding != r::BindingModel::TextureSlots &&
           device.supports_format(kFormat, r::TextureUsage::Storage | r::TextureUsage::Sampled | r::TextureUsage::SampledLinear);
}

bool Renderer::fog_lights_pipeline() {
    if (!fog_lights_) fog_lights_ = std::make_unique<FogLights>();
    FogLights& s = *fog_lights_;
    if (s.build.done()) return s.ok;
    const bool ready = s.build.ready(device_, [this] {
        FogLights& f = *fog_lights_;
        if (!fog_lights_capable(device_)) return;
        std::string err;
        if (!build_shader(device_, kShader, kKernel, r::ShaderStage::Compute, light_shafts_defines(), f.kernel, err)) {
            core::emit(core::Severity::Error, "renderer", "the fog lights' kernel did not build: " + err);
            return;
        }
        f.slot_camera = f.kernel.slot("gCamera"); f.slot_lights = f.kernel.slot("gLights"); f.slot_shadows = f.kernel.slot("gShadows"); f.slot_clusters = f.kernel.slot("gClusterLights");
        f.slot_params = f.kernel.slot("gParams"); f.slot_fog = f.kernel.slot("gLightFog"); f.slot_out = f.kernel.slot("gFogOut"); f.slot_rest = f.kernel.slot("gRestOut");
        r::ComputePipelineDesc cd;
        cd.compute = f.kernel.object.get();
        cd.name = "renderer-fog-lights";
        f.pipeline = device_.create_compute_pipeline(cd);
        if (!f.pipeline.valid()) { core::emit(core::Severity::Error, "renderer", "the fog lights' pipeline did not build"); return; }
        f.ok = true;
    });
    if (!ready) {
        if (!capture_waits() && !census_running_) return false;
        s.build.wait();
    }
    return s.ok;
}

void Renderer::fog_lights_drop() {
    if (!fog_lights_) return;
    for (r::TextureHandle* t : {&fog_lights_->atlas, &fog_lights_->rest[0], &fog_lights_->rest[1]})
        if (t->valid()) { device_.destroy(*t); *t = r::TextureHandle{}; }
    fog_lights_->made = FogLightsGrid{};
    fog_lights_->history = false;
}

void Renderer::fog_lights_release() {
    if (!fog_lights_) return;
    fog_lights_->build.reset();
    fog_lights_drop();
    if (fog_lights_->pipeline.valid()) device_.destroy(fog_lights_->pipeline);
    fog_lights_.reset();
}

void Renderer::fog_lights_prepare(const RenderSettings& settings, LightShaftsBlock& block) {
    block.volume[2] = block.volume[3] = 0;
    if (fog_lights_) fog_lights_->frame = FogLightsGrid{};
    if (capturing_ || planar_clip_) return;
    // Auto leaves a scene's own linear, exponential and height fog as it is
    const bool wanted = settings.fog_lights == FogLightsMode::Auto ? env_fog_mode_ == 4 : settings.fog_lights == FogLightsMode::On;
    const std::uint32_t tier = wanted ? static_cast<std::uint32_t>(resolve_water_weather_tier(WaterWeatherTier::Auto, settings)) - 1u : 0u;
    const FogLightsGrid grid = fog_lights_grid(tier);
    // the memory goes when no camera of this frame or the last read it
    if (grid.slices == 0 || low_profile_ || env_fog_mode_ == 0 || !fog_lights_capable(device_)) { if (!fog_lights_ || frame_ - fog_lights_->used > 1u) fog_lights_drop(); return; }
    if (camera_.camera.orthographic) return;
    const std::size_t count = std::min(lights_.size(), light_records_.size() / 16);
    bool any = false;
    for (std::size_t i = 0; i < count && !any; ++i) any = lights_[i].light.kind != LightKind::Directional && lights_[i].light.fog_scatter > 0 && light_records_[i * 16 + 15] >= 0.0f;
    if (!any || !fog_lights_pipeline()) return;
    FogLights& s = *fog_lights_;
    if (s.made.froxels() != grid.froxels()) {
        fog_lights_drop();
        r::TextureDesc td;
        td.width = grid.width * kFogLightsTiles; td.height = grid.height * ((grid.slices + kFogLightsTiles - 1) / kFogLightsTiles);
        td.format = kFormat;
        td.usage = r::TextureUsage::Storage | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        const char* const names[3] = {"fog-lights", "fog-lights-rest-a", "fog-lights-rest-b"};
        r::TextureHandle* const made[3] = {&s.atlas, &s.rest[0], &s.rest[1]};
        for (std::size_t i = 0; i < 3; ++i) {
            td.name = names[i];
            *made[i] = device_.create_texture(td);
            if (!made[i]->valid()) { fog_lights_drop(); return; }
        }
        s.state = s.rest_state[0] = s.rest_state[1] = r::ResourceState::Undefined;
        s.made = grid;
    }
    // a lamp that moves or changes stays out of the history, and a change of the standing ones starts it again
    s.lamps.assign(count * 4, 0.0f);
    std::uint64_t standing = 0xCBF29CE484222325ull;
    const bool frame_camera = history();
    for (std::size_t i = 0; i < count; ++i) {
        const ExtractedLight& l = lights_[i];
        if (l.light.kind == LightKind::Directional) continue;
        s.lamps[i * 4] = std::isfinite(l.light.fog_scatter) ? std::max(l.light.fog_scatter, 0.0f) : 0.0f;
        s.lamps[i * 4 + 1] = std::max(kLeastDistance, l.light.source_radius);
        if (!frame_camera) continue;
        std::uint64_t digest = mix(mix(0xCBF29CE484222325ull, light_records_.data() + i * 16, 14 * sizeof(float)), &s.lamps[i * 4], 2 * sizeof(float));
        // a cookie that turns or changes moves the beam as the lamp's own record does
        if (const std::size_t second = light_function_record(light_records_[i * 16 + 7]); second != 0 && (second + 1) * 16 <= light_records_.size()) digest = mix(digest, light_records_.data() + second * 16, 16 * sizeof(float));
        FogLights::Lamp& lamp = s.seen[l.entity];
        lamp.rest = lamp.frame + 1u == frame_ && lamp.digest == digest ? std::min(lamp.rest + 1u, kRestFrames) : 0u;
        lamp.digest = digest;
        lamp.frame = frame_;
        if (lamp.rest < kRestFrames) continue;
        s.lamps[i * 4 + 2] = 1.0f;
        standing = mix(mix(standing, &l.entity, sizeof l.entity), &digest, sizeof digest);
    }
    const float exposure = frame_pre_exposure_;
    s.write_history = frame_camera;
    if (frame_camera) {
        std::erase_if(s.seen, [this](const auto& kv) { return kv.second.frame != frame_; });
        s.weight = s.history && !frame_cut_ && s.last_frame + 1u == frame_ && s.standing == standing && s.exposure > 0 ? kHistoryKept : 0.0f;
        s.gain = s.exposure > 0 ? exposure / s.exposure : 1.0f;
        s.prev_eye = s.eye;
        s.eye = {camera_.world.m[12], camera_.world.m[13], camera_.world.m[14]};
        s.standing = standing; s.exposure = exposure; s.last_frame = frame_;
        s.current ^= 1u;
    } else {
        s.weight = 0.0f;
    }
    s.limit = fog_lights_limit(tier);
    s.frame = grid;
    s.used = frame_;
    block.volume[1] = sampler_index(true, false);
    block.volume[2] = device_.bindless_index(s.atlas);
    block.volume[3] = grid.width | grid.height << 8u | grid.slices << 16u;
    s.block[0] = block.volume[1]; s.block[1] = block.volume[2]; s.block[2] = block.volume[3];
}

bool Renderer::fog_lights_this_frame() const noexcept { return fog_lights_ && fog_lights_->frame.slices != 0; }

void Renderer::fog_lights_record(rg::Graph& graph, rg::BufferId clusters, rg::TextureId local_atlas, FeatureFrame& frame, std::vector<rg::ResourceUse>& reads) {
    stats_.fog_lights = FogLightsGrid{};
    stats_.fog_lights_standing = 0;
    if (!fog_lights_this_frame()) return;
    JAGE_PROFILE_ZONE("renderer.fog_lights", "renderer");
    FogLights* s = fog_lights_.get();
    const std::uint32_t now = s->current, then = now ^ 1u;
    const rg::TextureId out = graph.import_texture(s->atlas, s->state, "fog-lights");
    const rg::TextureId rest = graph.import_texture(s->rest[now], s->rest_state[now], "fog-lights-rest");
    const rg::TextureId last = s->weight > 0 ? graph.import_texture(s->rest[then], s->rest_state[then], "fog-lights-last-rest") : rg::TextureId{};
    frame.shafts.volume[1] = s->block[0]; frame.shafts.volume[2] = s->block[1]; frame.shafts.volume[3] = s->block[2];
    frame.fog_light_atlas = out;
    Params p{};
    std::memcpy(p.prev_view_projection, frame_prev_view_projection_.m, sizeof p.prev_view_projection);
    p.prev_eye[0] = s->prev_eye.x; p.prev_eye[1] = s->prev_eye.y; p.prev_eye[2] = s->prev_eye.z; p.prev_eye[3] = s->weight;
    p.range[0] = kFogLightsNear; p.range[1] = kFogLightsFar; p.range[2] = s->gain;
    p.range[3] = static_cast<float>(std::fmod(static_cast<double>(frame_) * 0.6180339887498949, 1.0));
    p.grid[0] = s->frame.width; p.grid[1] = s->frame.height; p.grid[2] = s->frame.slices; p.grid[3] = s->limit;
    p.history[0] = last.valid() ? device_.bindless_index(s->rest[then]) : 0u; p.history[1] = s->block[0]; p.history[2] = s->write_history ? 1u : 0u;
    const r::BufferHandle params = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&p), sizeof p), r::BufferUsage::Constant, "fog-lights");
    const r::BufferHandle lamps = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s->lamps.data()), s->lamps.size() * 4), r::BufferUsage::Storage, "fog-lamps");
    rg::PassDesc pass;
    pass.name = "fog-lights";
    pass.queue = r::QueueType::Graphics;
    pass.reads = {rg::ResourceUse{clusters, rg::Access::ShaderRead}};
    if (local_atlas.valid()) pass.reads.push_back({local_atlas, rg::Access::ShaderRead});
    if (last.valid()) pass.reads.push_back({last, rg::Access::ShaderRead});
    pass.reads.insert(pass.reads.end(), light_layer_reads_.begin(), light_layer_reads_.end());
    pass.writes = {rg::ResourceUse{out, rg::Access::ShaderWrite}, rg::ResourceUse{rest, rg::Access::ShaderWrite}};
    pass.side_effects = true;
    pass.execute = [this, s, out, rest, params, lamps, grid = s->frame](rg::PassContext& ctx) {
        ctx.list.set_pipeline(s->pipeline);
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s->slot_camera, camera_buffer_, 0);
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s->slot_params, params, 0);
        ctx.list.set_parameter_buffer(record_kind_, s->slot_lights, light_buffer_, 0);
        ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s->slot_shadows, shadow_buffer_, 0);
        ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s->slot_clusters, cluster_buffer_, 0);
        ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s->slot_fog, lamps, 0);
        ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s->slot_out, ctx.texture(out), r::TextureRange{});
        ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s->slot_rest, ctx.texture(rest), r::TextureRange{});
        ctx.list.dispatch((grid.width + kGroup - 1) / kGroup, (grid.height + kGroup - 1) / kGroup, 1);
    };
    (void)graph.add_pass(std::move(pass));
    graph.export_resource(out, r::ResourceState::ShaderRead);
    graph.export_resource(rest, r::ResourceState::ShaderRead);
    s->state = s->rest_state[now] = r::ResourceState::ShaderRead;
    if (last.valid()) { graph.export_resource(last, r::ResourceState::ShaderRead); s->rest_state[then] = r::ResourceState::ShaderRead; }
    if (s->write_history) s->history = true;
    reads.push_back(rg::ResourceUse{out, rg::Access::ShaderRead});
    stats_.fog_lights = s->frame;
    for (std::size_t i = 2; i < s->lamps.size(); i += 4) stats_.fog_lights_standing += s->lamps[i] > 0.5f ? 1u : 0u;
}

}  // namespace jage::renderer
