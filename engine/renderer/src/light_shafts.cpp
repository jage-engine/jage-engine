// source: own, manual 38 "Light shafts"

// The light shafts' froxel volume (manual 38, "Light shafts"): cloud visibility and scene shadows in the medium's fog.
#include "jage/renderer/light_shafts.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/renderer.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
const char* const kShader = "light_shafts.slang";
const char* const kKernel = "csShafts";
constexpr r::Format kFormat = r::Format::RGBA16Float;
constexpr std::uint32_t kGroup = 8;
}  // namespace

LightShaftsGrid light_shafts_grid(std::uint32_t tier) noexcept {
    if (tier >= 2) return LightShaftsGrid{160, 90, 64, 8};
    if (tier == 1) return LightShaftsGrid{80, 45, 32, 8};
    return LightShaftsGrid{};
}

std::uint32_t light_shafts_taps(std::uint32_t tier) noexcept { return tier == 0 ? 0u : 2u; }

float light_shafts_near(float over, float shadow_distance) noexcept { return std::clamp(over - shadow_distance, kLightShaftsNear, 16000.0f); }

std::vector<std::string> Renderer::light_shafts_defines() const {
    const r::Format sfmt = shadow_atlas_format();
    return sfmt == r::Format::RGBA8Unorm ? std::vector<std::string>{"JAGE_SHADOW_PACKED=1"} : std::vector<std::string>{};
}

bool light_shafts_capable(const r::Device& device) noexcept {
    const r::Capabilities& caps = device.capabilities();
    return caps.compute && caps.compute_buffers && caps.storage_textures && caps.binding != r::BindingModel::TextureSlots &&
           device.supports_format(kFormat, r::TextureUsage::Storage | r::TextureUsage::Sampled | r::TextureUsage::SampledLinear);
}

bool Renderer::light_shafts_pipeline() {
    if (!shafts_) shafts_ = std::make_unique<LightShafts>();
    LightShafts& s = *shafts_;
    if (s.build.done()) return s.ok;
    const bool ready = s.build.ready(device_, [this] {
        LightShafts& ls = *shafts_;
        if (!light_shafts_capable(device_)) return;
        std::string err;
        if (!build_shader(device_, kShader, kKernel, r::ShaderStage::Compute, light_shafts_defines(), ls.kernel, err)) {
            core::emit(core::Severity::Error, "renderer", "the light shafts' kernel did not build: " + err);
            return;
        }
        ls.slot_camera = ls.kernel.slot("gCamera"); ls.slot_shadows = ls.kernel.slot("gShadows"); ls.slot_out = ls.kernel.slot("gShaftsOut");
        r::ComputePipelineDesc cd;
        cd.compute = ls.kernel.object.get();
        cd.name = "renderer-light-shafts";
        ls.pipeline = device_.create_compute_pipeline(cd);
        if (!ls.pipeline.valid()) { core::emit(core::Severity::Error, "renderer", "the light shafts' pipeline did not build"); return; }
        if (!build_shader(device_, kShader, "csJageCloudVisibility", r::ShaderStage::Compute, {}, ls.visibility, err)) {
            core::emit(core::Severity::Error, "renderer", "the cloud visibility kernel did not build: " + err);
            return;
        }
        ls.visibility_camera = ls.visibility.slot("gCamera");
        ls.visibility_land = ls.visibility.slot("gLand");
        ls.visibility_out = ls.visibility.slot("gShaftsOut");
        cd.compute = ls.visibility.object.get();
        cd.name = "jage-cloud-visibility";
        ls.visibility_pipeline = device_.create_compute_pipeline(cd);
        if (!ls.visibility_pipeline.valid()) { core::emit(core::Severity::Error, "renderer", "the cloud visibility pipeline did not build"); return; }
        if (!build_shader(device_, kShader, "csShaftsSmooth", r::ShaderStage::Compute, {}, ls.smooth, err)) {
            core::emit(core::Severity::Error, "renderer", "the light shafts' smoothing did not build: " + err);
            return;
        }
        ls.smooth_camera = ls.smooth.slot("gCamera");
        ls.smooth_out = ls.smooth.slot("gShaftsOut");
        cd.compute = ls.smooth.object.get();
        cd.name = "light-shafts-smooth";
        ls.smooth_pipeline = device_.create_compute_pipeline(cd);
        if (!ls.smooth_pipeline.valid()) { core::emit(core::Severity::Error, "renderer", "the light shafts' smoothing pipeline did not build"); return; }
        ls.ok = true;
    });
    if (!ready) {
        if (!capturing_ && !census_running_) return false;
        s.build.wait();
    }
    return s.ok;
}

void Renderer::light_shafts_release() {
    if (!shafts_) return;
    shafts_->build.reset();
    if (shafts_->atlas.valid()) device_.destroy(shafts_->atlas);
    if (shafts_->pipeline.valid()) device_.destroy(shafts_->pipeline);
    if (shafts_->visibility_pipeline.valid()) device_.destroy(shafts_->visibility_pipeline);
    if (shafts_->smooth_pipeline.valid()) device_.destroy(shafts_->smooth_pipeline);
    shafts_.reset();
}

void Renderer::light_shafts_rest() noexcept {
    if (!shafts_ || !shafts_->atlas.valid()) return;
    device_.destroy(shafts_->atlas);
    shafts_->atlas = r::TextureHandle{};
    shafts_->made = LightShaftsGrid{};
}

void Renderer::light_shafts_prepare(const RenderSettings& settings, LightShaftsBlock& block) {
    block = LightShaftsBlock{};
    if (shafts_) shafts_->frame = LightShaftsGrid{};
    // the volumetric clouds shade the air through their shadow map; until it is drawn the air keeps the deck's mean light
    const std::uint32_t form = frame_override_.shaft_clouds.form;
    const bool clouds = form == 2 ? cloud_shadow_.texture.valid() : form != 0;
    const std::uint32_t tier = settings.light_shafts && !settings.neutral_light && !low_profile_ && ((settings.shadows && settings.effects.shadows) || clouds) && env_fog_mode_ == 4 ? env_fog_shafts_ : 0u;
    const LightShaftsGrid grid = light_shafts_grid(tier);
    if (capturing_ || planar_clip_) return;  // a mirror's fog starts at its plane, not at its camera
    // the atlas goes when no camera of this frame or the last read it: a camera without froxels leaves it to the others
    if (grid.slices == 0) {
        if (shafts_ && shafts_->atlas.valid() && frame_ - shafts_->used > 1u) { device_.destroy(shafts_->atlas); shafts_->atlas = r::TextureHandle{}; shafts_->made = LightShaftsGrid{}; }
        return;
    }
    if (camera_.camera.orthographic) return;
    const std::size_t light = main_light_ == 0 ? 0 : static_cast<std::size_t>(main_light_ - 1) * 16;
    const bool levels = settings.shadows && main_light_ != 0 && !shadow_views_.empty() && light + 16 <= light_records_.size() && light_records_[light + 15] >= 0.5f;
    if (!levels && !clouds) return;
    // from above the clouds the volume begins towards their tops, and ends beyond the ground
    const float altitude = static_cast<float>(static_cast<double>(camera_.world.m[13]) + world_origin_double().y), high = std::min(2.0f * altitude, 32000.0f);
    const float over = clouds ? altitude - frame_override_.shaft_clouds.slab[0] - frame_override_.shaft_clouds.slab[1] : 0.0f;
    const float nearest = light_shafts_near(over, settings.shadow_distance);
    const float reach = std::min(camera_.camera.far_plane, clouds ? std::max({settings.shadow_distance, 8000.0f, high}) : settings.shadow_distance);
    if (!light_shafts_pipeline()) return;
    LightShafts& s = *shafts_;
    if (!s.atlas.valid() || s.made.width != grid.width || s.made.height != grid.height || s.made.slices != grid.slices) {
        if (s.atlas.valid()) device_.destroy(s.atlas);
        r::TextureDesc td;
        td.width = grid.width * grid.tiles; td.height = grid.height * grid.rows();
        td.format = kFormat;
        td.usage = r::TextureUsage::Storage | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        td.name = "light-shafts";
        s.atlas = device_.create_texture(td);
        s.state = r::ResourceState::Undefined;
        s.made = grid;
        if (!s.atlas.valid()) { s.made = LightShaftsGrid{}; return; }
        ++s.atlases;
    }
    s.frame = grid;
    s.used = frame_;
    s.push = {};
    if (levels) {
        s.push.entry = static_cast<std::uint32_t>(light_records_[light + 15]) - 1u;
        s.push.shadowed = 1;
    }
    for (unsigned i = 0; i < 3; ++i) s.push.sun[i] = levels ? -light_records_[light + 4 + i] : -frame_override_.light_direction[i];
    s.push.sun[3] = clouds ? 1.0f : static_cast<float>(light_shafts_taps(tier));
    if (clouds) {
        s.push.side = tier >= 2 ? 48u : 40u;
        s.push.clouds = frame_override_.shaft_clouds;
        if (form == 1) s.push.map = frame_override_.shaft_layer_map;
        if (form == 2) s.push.map = device_.bindless_index(cloud_shadow_.texture);
    }
    block.range[0] = static_cast<float>(grid.slices);
    block.range[1] = nearest;
    block.range[2] = 1.0f / std::log(std::max(reach, nearest * 2.0f) / nearest);
    block.grid[0] = static_cast<float>(grid.width); block.grid[1] = static_cast<float>(grid.height);
    block.grid[2] = static_cast<float>(grid.tiles); block.grid[3] = static_cast<float>(grid.rows());
    block.volume[0] = device_.bindless_index(s.atlas);
    block.volume[1] = sampler_index(true, false);
    std::memcpy(block.sun_share, env_fog_sun_share_, sizeof block.sun_share);
    s.block = block;
}

bool Renderer::light_shafts_this_frame() const noexcept { return shafts_ && shafts_->frame.slices != 0 && shafts_->push.shadowed != 0; }

void Renderer::light_shafts_record(rg::Graph& graph, rg::TextureId atlas, FeatureFrame& frame, std::vector<rg::ResourceUse>& reads) {
    stats_.light_shafts = LightShaftsGrid{};
    stats_.light_shafts_atlases = shafts_ ? shafts_->atlases : 0u;
    if (!shafts_ || shafts_->frame.slices == 0) return;
    JAGE_PROFILE_ZONE("renderer.light_shafts", "renderer");
    LightShafts* s = shafts_.get();
    const rg::TextureId out = graph.import_texture(s->atlas, s->state, "light-shafts");
    frame.shafts = s->block;
    frame.shaft_atlas = out;
    if (s->push.shadowed != 0) frame.sun_levels = SunLevels{camera_buffer_, shadow_buffer_, atlas, s->push.entry, true};
    rg::TextureId visibility{};
    if (s->push.side != 0 && s->push.clouds.form != 2) {
        r::TextureDesc td;
        td.width = td.height = s->push.side;
        td.format = kFormat;
        td.usage = r::TextureUsage::Storage | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        td.name = "jage-cloud-visibility";
        visibility = graph.create_texture(td);
        const FrameOverride::ShaftLand& over = frame_override_.shaft_land;
        static_assert(sizeof over == 128);
        const r::BufferHandle land = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&over), sizeof over), r::BufferUsage::Constant, "jage-cloud-visibility-land");
        rg::PassDesc map;
        map.name = td.name;
        map.queue = r::QueueType::Graphics;
        map.writes = {rg::ResourceUse{visibility, rg::Access::ShaderWrite}};
        map.execute = [this, s, visibility, land](rg::PassContext& ctx) {
            ctx.list.set_pipeline(s->visibility_pipeline);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s->visibility_camera, camera_buffer_, 0);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s->visibility_land, land, 0);
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s->visibility_out, ctx.texture(visibility), r::TextureRange{});
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&s->push), sizeof s->push));
            ctx.list.dispatch(s->push.side / kGroup, s->push.side / kGroup, 1);
        };
        (void)graph.add_pass(std::move(map));
    }
    const LightShaftsGrid grid = s->frame;
    // scene shadows jitter their lookups from column to column: those go to a texture of the frame, the smoothing pass writes the atlas
    rg::TextureId raw = out;
    if (s->push.shadowed != 0) {
        r::TextureDesc td;
        td.width = grid.width * grid.tiles; td.height = grid.height * grid.rows();
        td.format = kFormat;
        td.usage = r::TextureUsage::Storage | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        td.name = "light-shafts-columns";
        raw = graph.create_texture(td);
    }
    rg::PassDesc p;
    p.name = "light-shafts";
    p.queue = r::QueueType::Graphics;
    if (s->push.shadowed != 0) p.reads.push_back({atlas, rg::Access::ShaderRead});
    if (visibility.valid()) p.reads.push_back({visibility, rg::Access::ShaderRead});
    if (s->push.side != 0 && s->push.clouds.form == 2) for (const rg::TextureId map : {cloud_shadow_.id, cloud_shadow_.last_id}) if (map.valid()) p.reads.push_back({map, rg::Access::ShaderRead});
    p.writes = {rg::ResourceUse{raw, rg::Access::ShaderWrite}};
    p.side_effects = true;
    p.execute = [this, s, raw, grid, visibility](rg::PassContext& ctx) {
        ctx.list.set_pipeline(s->pipeline);
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s->slot_camera, camera_buffer_, 0);
        ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s->slot_shadows, shadow_buffer_, 0);
        ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s->slot_out, ctx.texture(raw), r::TextureRange{});
        LightShafts::Push push = s->push;
        if (visibility.valid()) push.map = device_.bindless_index(ctx.texture(visibility));
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        ctx.list.dispatch((grid.width + kGroup - 1) / kGroup, (grid.height + kGroup - 1) / kGroup, 1);
    };
    (void)graph.add_pass(std::move(p));
    if (s->push.shadowed != 0) {
        rg::PassDesc smooth;
        smooth.name = "light-shafts-smooth";
        smooth.queue = r::QueueType::Graphics;
        smooth.reads = {rg::ResourceUse{raw, rg::Access::ShaderRead}};
        smooth.writes = {rg::ResourceUse{out, rg::Access::ShaderWrite}};
        smooth.side_effects = true;
        smooth.execute = [this, s, raw, out, grid](rg::PassContext& ctx) {
            ctx.list.set_pipeline(s->smooth_pipeline);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s->smooth_camera, camera_buffer_, 0);
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, s->smooth_out, ctx.texture(out), r::TextureRange{});
            LightShafts::Push push = s->push;
            push.map = device_.bindless_index(ctx.texture(raw));
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.dispatch((grid.width * grid.tiles + kGroup - 1) / kGroup, (grid.height * grid.rows() + kGroup - 1) / kGroup, 1);
        };
        (void)graph.add_pass(std::move(smooth));
    }
    graph.export_resource(out, r::ResourceState::ShaderRead);
    s->state = r::ResourceState::ShaderRead;
    reads.push_back(rg::ResourceUse{out, rg::Access::ShaderRead});
    if (!capturing_) stats_.light_shafts = grid;
}

}  // namespace jage::renderer
