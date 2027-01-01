// source: own, manual 15 "Sun visibility"

// The main light's shadow resolved once per pixel of the depth-normals prepass (manual 15, "Sun visibility").
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/contact_shadows.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "camera_block.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

bool Renderer::prepass_capable() const {
    return device_.supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled) && depth_pyramid_texture_format() != r::Format::Unknown;
}

bool Renderer::prepass_asked(const RenderSettings& settings) const {
    if (capturing_ || !prepass_capable()) return false;
    const bool feature = std::any_of(features_.begin(), features_.end(), [](const auto& f) { return f->in_picture() && f->requires_depth_normals(); });
    if (feature || camera_bare_) return feature;
    if (sun_visibility_this_camera() || settings.depth_normals_prepass || (settings.debug_view >= 42 && settings.debug_view <= 44) || stats_.reflections.tier != ReflectionsTier::Off || (contact_shadows_ && contact_shadows_->active())) return true;
    if (settings.debug_view == kClipmapLightDebugView && scene_clipmap_ != nullptr && scene_clipmap_->tier() != SceneClipmapTier::Off) return true;
    return false;
}

// The low profile's shaders write no plane, a 16-bit depth is too coarse to tell a fragment from the one behind it, and a tile-memory GPU of Vulkan pays the full-screen pass dearest.
bool Renderer::sun_visibility_capable() const {
    return !low_profile_ && !device_.capabilities().transient_attachments && device_.capabilities().binding != r::BindingModel::TextureSlots && depth_pyramid_texture_format() == r::Format::R32Float;
}

// A frame of the low forms reads one block of texels where the pass filters in full; one that evaluates the ambient probe per vertex holds one of the two bits the read is named by.
bool Renderer::sun_visibility_asked(const RenderSettings& settings) const {
    const bool asked = (settings.shadows && settings.effects.shadows && (settings.sun_visibility || settings.local_visibility)) || settings.sky_visibility;
    return asked && sun_visibility_capable() && !low_forms(settings) && (lit_frame_bits(settings, false) & kLitSunRead) == 0u;
}

bool Renderer::takes_sun_read(std::uint32_t program, std::uint32_t variant, const GpuMaterial& rec, bool transparent, std::uint32_t queue, bool depth_normals_flag) noexcept {
    return material_takes_depth_normals(program, transparent, queue, depth_normals_flag) && (variant & kLitSunRead) == 0u && (rec.flags & (kUnlit | kBakedLit | kReceiveShadowsOff)) == 0u;
}

// A pipeline in the making would leave a hole in the prepass: the camera keeps the form it has more pipelines of, and without the plane no pass runs.
void Renderer::settle_prepass_plane() {
    if (capturing_ || !sun_visibility_capable()) return;
    const bool wanted = prepass_wants_plane_;
    const auto key_of = [&](const Bucket& b, bool plane) { return DepthNormalsKey{b.program, b.prepass_variant, unpack_render_state(b.render_state).cull, prepass_wants_layers_, b.layout, b.flipped, plane}; };
    const auto made = [&](const DepthNormalsKey& k) { const auto it = depth_normals_pipelines_.find(depth_normals_form_of(k)); return it != depth_normals_pipelines_.end() && it->second.valid(); };
    std::size_t missing = 0, other_missing = 0;
    bool refused = false;
    for (const Bucket& b : buckets_) {
        if (!b.depth_normals || made(key_of(b, wanted))) continue;
        ++missing;
        refused = refused || !depth_normals_in_making(key_of(b, wanted));
    }
    if (missing == 0) return;
    for (const Bucket& b : buckets_) {
        if (!b.depth_normals) continue;
        const DepthNormalsKey k = key_of(b, !wanted);
        // the plane's stage the pack lacks: the plain form is asked in its place
        if (wanted && refused) (void)depth_normals_pipeline(k.program, k.variant, k.cull, k.layers, k.layout, k.flipped, k.plane);
        if (!made(k)) ++other_missing;
    }
    if (other_missing >= missing) return;
    prepass_wants_plane_ = !wanted;
    if (!wanted) return;
    sun_visibility_->program = nullptr;
    constexpr std::uint32_t none = 0xFFFFFFFFu;
    std::memset(camera_block_.data() + offsetof(CameraBlock, visibility) / sizeof(float), 0, sizeof(CameraBlock::visibility));
    std::memcpy(camera_block_.data() + offsetof(CameraBlock, sun_visibility) / sizeof(float), &none, sizeof none);
}

std::vector<std::string> Renderer::sun_visibility_defines(bool straight_edges, unsigned extra) const {
    std::vector<std::string> out;
    if (shadow_atlas_format() == r::Format::RGBA8Unorm) out.emplace_back("JAGE_SHADOW_PACKED=1");
    if (straight_edges) out.emplace_back("JAGE_STRAIGHT_EDGES=1");
    if (extra & 1u) out.emplace_back("JAGE_RESOLVE_SKY=1");
    if (extra & 2u) out.emplace_back("JAGE_RESOLVE_LOCAL=1");
    return out;
}

Renderer::PostProgram* Renderer::visibility_program(bool straight_edges, unsigned extra) {
    std::string error;
    const auto defs = sun_visibility_defines(straight_edges, extra);
    if (!extra) return fullscreen_program_defined(kSunVisibilityShader, kSunVisibilityEntry, defs, r::Format::RGBA8Unorm, 1, Blend::None, error);
    std::string key(kSunVisibilityShader);
    for (const std::string& d : defs) key += "|D:" + d;
    std::vector<r::Format> formats{r::Format::RGBA8Unorm};
    if (extra & 1u) formats.push_back(r::Format::RGBA16Float);
    if (extra & 2u) formats.push_back(r::Format::RGBA8Unorm);
    return keep_post_program(key, kSunVisibilityShader, kSunVisibilityEntry, defs, formats, 1, Blend::None, error, std::source_location::current());
}

bool Renderer::main_light_shadowed() const noexcept {
    if (main_light_ == 0 || shadow_views_.empty()) return false;
    const std::size_t light = (main_light_ - 1u) * std::size_t{16};
    return light + 16 <= light_records_.size() && light_records_[light + 15] >= 0.5f;
}

// A frame without shadows places no views: there the lights that cast say what the next one has.
bool Renderer::next_reads_visibility(const RenderSettings& settings, const RenderSettings& next, std::uint32_t samples, std::uint32_t& missing) {
    if (capturing_ || camera_bare_ || !sun_visibility_asked(next) || !prepass_capable()) return false;
    const auto casts = [](const ExtractedLight& l) { return l.light.kind == LightKind::Directional && l.light.shadows; };
    const bool sun = next.sun_visibility && next.shadows && next.effects.shadows && (settings.shadows ? main_light_shadowed() : std::ranges::any_of(lights_, casts));
    std::uint32_t clipmap = 0;
    std::memcpy(&clipmap, camera_block_.data() + offsetof(CameraBlock, clipmap) / sizeof(float), sizeof clipmap);
    const bool sky = samples == 1 && next.sky_visibility && clipmap != 0 && next.gi_bounce == GiBounce::Off;
    const bool local = samples == 1 && next.local_visibility && next.shadows && local_shadow_atlas_.valid() && std::ranges::any_of(shadow_views_, [](const ShadowView& v) { return v.local(); });
    const unsigned extra = (sky ? 1u : 0u) | (local ? 2u : 0u);
    if (!sun && extra == 0) return false;
    const PostProgram* program = visibility_program(next.shadow_straight_edges, extra);
    if (program == nullptr || program->lazy.failed() || !program->error.empty()) return false;
    if (!program_ready_off_frame(*program)) ++missing;
    return true;
}

bool Renderer::sun_visibility_this_camera() const noexcept { return sun_visibility_ && sun_visibility_->program != nullptr; }

void Renderer::sun_visibility_prepare(const RenderSettings& settings, std::uint32_t (&block)[4], std::uint32_t (&extra)[4], bool has_sky) {
    if (capturing_) { if (sun_visibility_) sun_visibility_->program = nullptr; return; }
    if (!sun_visibility_) sun_visibility_ = std::make_unique<SunVisibility>();
    SunVisibility& s = *sun_visibility_;
    s.program = nullptr;
    std::erase_if(s.targets, [&](const SunVisibility::Target& t) {
        if (frame_ - t.frame <= s.kept) return false;
        t.release(device_);
        return true;
    });
    if (camera_bare_ || !settings.width || !settings.height || !sun_visibility_asked(settings) || !prepass_capable()) return;
    s.sun = settings.sun_visibility && settings.shadows && main_light_shadowed();
    const bool sky = block[3] == 1 && settings.sky_visibility && has_sky && settings.gi_bounce == GiBounce::Off;
    const bool local = block[3] == 1 && settings.local_visibility && settings.shadows && local_shadow_atlas_.valid() &&
                       std::any_of(shadow_views_.begin(), shadow_views_.end(), [](const ShadowView& v) { return v.local(); });
    s.extra = (sky ? 1u : 0u) | (local ? 2u : 0u);
    if (!s.sun && !s.extra) return;
    PostProgram* program = visibility_program(settings.shadow_straight_edges, s.extra);
    if (program == nullptr || !program_ready_off_frame(*program)) return;  // every fragment searches the atlas as without the pass
    auto t = std::find_if(s.targets.begin(), s.targets.end(), [&](const SunVisibility::Target& x) { return x.secondary == secondary_ && x.width == settings.width && x.height == settings.height; });
    if (t == s.targets.end()) {
        SunVisibility::Target made;
        made.width = settings.width; made.height = settings.height;
        made.secondary = secondary_;
        t = s.targets.insert(s.targets.end(), made);
    }
    t->frame = frame_;
    for (unsigned i = 0; i < 3; ++i) {
        if ((i == 1 && !sky) || (i == 2 && !local)) {
            if (t->texture[i].valid() && frame_ - t->used[i] > s.kept) {
                device_.destroy(t->texture[i]);
                t->texture[i] = {};
                t->state[i] = r::ResourceState::Undefined;
            }
            continue;
        }
        t->used[i] = frame_;
        if (t->texture[i].valid()) continue;
        r::TextureDesc td;
        td.width = settings.width; td.height = settings.height;
        td.format = i == 1 ? r::Format::RGBA16Float : r::Format::RGBA8Unorm;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        td.name = i == 0 ? "sun-visibility" : i == 1 ? "sky-visibility" : "local-visibility";
        t->texture[i] = device_.create_texture(td);
        if (!t->texture[i].valid()) return;
    }
    s.target = static_cast<std::size_t>(t - s.targets.begin());
    s.program = program;
    extra[0] = sky ? device_.bindless_index(t->texture[1]) + 1u : 0u;
    extra[1] = local ? device_.bindless_index(t->texture[2]) + 1u : 0u;
    extra[2] = s.sun ? 1u : 0u;
    block[0] = device_.bindless_index(t->texture[0]);
    block[1] = s.sun ? std::bit_cast<std::uint32_t>(light_records_[(main_light_ - 1u) * std::size_t{16} + 15]) : 0u;
    block[2] = std::bit_cast<std::uint32_t>(1.0f / std::log2(1.0f + 10.0f * camera_.camera.far_plane));
}

void Renderer::sun_visibility_record(rg::Graph& graph, rg::TextureId plane, rg::TextureId atlas, rg::TextureId local, rg::BufferId clusters,
                                     const std::vector<rg::ResourceUse>& clipmap, std::vector<rg::ResourceUse>& reads) {
    if (!sun_visibility_this_camera()) return;
    JAGE_PROFILE_ZONE("renderer.sun_visibility", "renderer");
    SunVisibility& s = *sun_visibility_;
    SunVisibility::Target& t = s.targets[s.target];
    s.kept = graph.idle_frames();
    const bool sky = (s.extra & 1u) != 0, lamps = (s.extra & 2u) != 0;
    const rg::TextureId depth = prepass_depth_, normal = prepass_normals_;
    rg::PassDesc p;
    p.name = "sun-visibility";
    rg::TextureId outputs[3]{};
    for (unsigned i = 0; i < 3; ++i) {
        if ((i == 1 && !sky) || (i == 2 && !lamps)) continue;
        outputs[i] = graph.import_texture(t.texture[i], t.state[i], i == 0 ? "sun-visibility" : i == 1 ? "sky-visibility" : "local-visibility");
        rg::PassAttachment a;
        a.texture = outputs[i];
        a.load = r::LoadOp::DontCare;
        a.store = r::StoreOp::Store;
        p.colors.push_back(a);
    }
    p.reads = {rg::ResourceUse{depth, rg::Access::ShaderRead}, rg::ResourceUse{plane, rg::Access::ShaderRead}};
    if (s.sun) p.reads.push_back(rg::ResourceUse{atlas, rg::Access::ShaderRead});
    if (sky) {
        p.reads.push_back(rg::ResourceUse{normal, rg::Access::ShaderRead});
        p.reads.insert(p.reads.end(), clipmap.begin(), clipmap.end());
    }
    if (lamps) {
        p.reads.push_back(rg::ResourceUse{local, rg::Access::ShaderRead});
        p.reads.push_back(rg::ResourceUse{clusters, rg::Access::ShaderRead});
    }
    p.execute = [this, program = s.program, depth, plane, normal, sky, lamps, width = t.width, height = t.height](rg::PassContext& ctx) {
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, width, height});
        ctx.list.set_pipeline(program->pipeline());
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, program->fs->slot("gCamera"), camera_buffer_, 0);
        ctx.list.set_parameter_buffer(record_kind_, program->fs->slot("gLights"), light_buffer_, 0);
        ctx.list.set_parameter_buffer(record_kind_, program->fs->slot("gShadows"), shadow_buffer_, 0);
        if (lamps) ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, program->fs->slot("gClusterLights"), cluster_buffer_, 0);
        const std::uint32_t push[4] = {device_.bindless_index(ctx.texture(depth)), device_.bindless_index(ctx.texture(plane)), sky ? device_.bindless_index(ctx.texture(normal)) : 0u, 0u};
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)graph.add_pass(std::move(p));
    for (unsigned i = 0; i < 3; ++i) if (outputs[i].valid()) {
        graph.export_resource(outputs[i], r::ResourceState::ShaderRead);
        t.state[i] = r::ResourceState::ShaderRead;
        reads.push_back(rg::ResourceUse{outputs[i], rg::Access::ShaderRead});
    }
    stats_.sun_visibility = s.sun;
    stats_.sky_visibility = sky;
    stats_.local_visibility = lamps;
    stats_.visibility_bytes = static_cast<std::uint64_t>(t.width) * t.height * (4u + (sky ? 8u : 0u) + (lamps ? 4u : 0u));
}

void Renderer::sun_visibility_release_idle() noexcept {
    if (!sun_visibility_) return;
    sun_visibility_->program = nullptr;
    std::erase_if(sun_visibility_->targets, [this](const SunVisibility::Target& t) {
        if (t.frame == frame_) return false;
        t.release(device_);
        return true;
    });
}

void Renderer::sun_visibility_release() {
    if (!sun_visibility_) return;
    for (const SunVisibility::Target& t : sun_visibility_->targets) t.release(device_);
    sun_visibility_->targets.clear();
    sun_visibility_->program = nullptr;
}

}  // namespace jage::renderer
