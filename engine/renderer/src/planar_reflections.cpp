// source: own, manual 15 "Planar reflection probes"

// Placed mirrors (manual 15, "Planar reflection probes"): the scene drawn from the camera's mirror image into the probe atlas.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#include "shader_internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/planar_reflections.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
schema::Vec3 rotated(const schema::Quat& q, const schema::Vec3& v) noexcept {
    const schema::Vec3 t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + q.y * t.z - q.z * t.y, v.y + q.w * t.y + q.z * t.x - q.x * t.z, v.z + q.w * t.z + q.x * t.y - q.y * t.x};
}
float dot3(const schema::Vec3& a, const schema::Vec3& b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
constexpr float kWiden = 1.1f;  // the picture's margin around the camera's own, for bumpy surfaces at its edge

struct PlanarPush {
    std::uint32_t source = 0, sampler = 0;
    float texel[2] = {0, 0};   // one texel of the source in uv
    float origin[2] = {0, 0};  // the written square's corner in the target
    float side = 1, gain = 1;
};
static_assert(sizeof(PlanarPush) == 32);
}  // namespace

std::optional<MirrorPlane> mirror_plane(const ExtractedPlanarProbe& p) noexcept {
    const schema::Vec3 n = rotated(p.rotation, {0, 1, 0});
    const float l = std::sqrt(dot3(n, n));
    if (!(l > 1e-6f)) return std::nullopt;
    return MirrorPlane{{n.x / l, n.y / l, n.z / l}, p.position};
}

ExtractedCamera mirrored_camera(const ExtractedCamera& camera, const MirrorPlane& plane) noexcept {
    ExtractedCamera m = camera;
    const schema::Vec3& n = plane.normal;
    auto flip = [&n](schema::Vec3 v) { const float d = 2 * dot3(v, n); return schema::Vec3{v.x - d * n.x, v.y - d * n.y, v.z - d * n.z}; };
    for (int c = 0; c < 3; ++c) {
        const schema::Vec3 a = flip({camera.world.m[c * 4], camera.world.m[c * 4 + 1], camera.world.m[c * 4 + 2]});
        const float s = c == 0 ? -1.0f : 1.0f;  // the right axis turned round keeps a rotation: the picture is the mirror's own, flipped along x
        m.world.m[c * 4] = s * a.x; m.world.m[c * 4 + 1] = s * a.y; m.world.m[c * 4 + 2] = s * a.z;
    }
    const schema::Vec3 at = flip({camera.world.m[12] - plane.point.x, camera.world.m[13] - plane.point.y, camera.world.m[14] - plane.point.z});
    m.world.m[12] = plane.point.x + at.x; m.world.m[13] = plane.point.y + at.y; m.world.m[14] = plane.point.z + at.z;
    m.camera.lens_offset.x = -camera.camera.lens_offset.x;
    return m;
}

Mat4 oblique_projection(const Mat4& projection, const schema::Vec4& plane) noexcept {
    // clip z becomes the distance to the plane, scaled so that the far corner it reaches highest over stays the far end
    float scale = 0;
    const float far = projection.m[14] / (projection.m[10] + 1.0f);
    for (int i = 0; i < 4; ++i) {
        const float x = (i & 1) != 0 ? 1.0f : -1.0f, y = (i & 2) != 0 ? 1.0f : -1.0f;
        const schema::Vec3 q{(x + projection.m[8]) * far / projection.m[0], (y + projection.m[9]) * far / projection.m[5], -far};
        const float d = plane.x * q.x + plane.y * q.y + plane.z * q.z + plane.w;
        if (d > 0) scale = std::max(scale, d / far);
    }
    if (!(scale > 0)) return projection;
    Mat4 o = projection;
    o.m[2] = plane.x / scale; o.m[6] = plane.y / scale; o.m[10] = plane.z / scale; o.m[14] = plane.w / scale;
    return o;
}

std::array<std::array<float, 4>, 3> mirror_lookup(const Mat4& view, const Mat4& projection) noexcept {
    std::array<std::array<float, 4>, 3> rows{};
    for (std::size_t c = 0; c < 3; ++c) {
        const float vx = view.m[c * 4], vy = view.m[c * 4 + 1], vz = view.m[c * 4 + 2];
        const float x = projection.m[0] * vx + projection.m[8] * vz, y = projection.m[5] * vy + projection.m[9] * vz, w = -vz;
        rows[0][c] = 0.5f * (w + x); rows[1][c] = 0.5f * (w - y); rows[2][c] = w;
    }
    return rows;
}

void planar_record(GpuReflectionProbe& g, const std::array<std::array<float, 4>, 3>& rows) noexcept {
    g.box_min[3] = kPlanarProbeRecord;
    g.position[3] = static_cast<float>(kPlanarProbeMips);
    for (std::size_t k = 0; k < 3; ++k) std::copy(rows[k].begin(), rows[k].end(), g.mip_scale_offset[kPlanarProbeMips + k]);
}

// the frame's placed mirrors, the nearest before others of the same importance; their records come first in every cluster's list
void Renderer::choose_planar_probes(const RenderSettings& s) {
    planar_frame_.clear();
    std::erase_if(planar_gpu_, [&](const auto& it) { return std::none_of(extractor_.planar_probes.begin(), extractor_.planar_probes.end(), [&](const ExtractedPlanarProbe& p) { return p.entity == it.first; }); });
    if (s.planar_probes != 0 && !s.reflection_probe_blending && !unblended_mirror_warned_ &&
        std::any_of(extractor_.planar_probes.begin(), extractor_.planar_probes.end(), [](const ExtractedPlanarProbe& p) { return p.probe.intensity > 0; })) {
        unblended_mirror_warned_ = true;
        core::emit(core::Severity::Warning, "renderer", "a PlanarReflectionProbe shows no mirror image without blended probes: name a quality tier (settings.quality.default) or set settings.renderer.reflection_probe_blending");
    }
    if (s.planar_probes == 0 || !s.reflection_probe_blending || !camera_.valid || camera_.camera.orthographic || camera_.camera.target_texture.id != 0 || extractor_.planar_probes.empty()) return;
    const float aspect = camera_.camera.aspect > 0 ? camera_.camera.aspect : static_cast<float>(unscaled_width(s)) / static_cast<float>(std::max(1u, unscaled_height(s)));
    const Frustum frustum = Frustum::from(camera_projection(camera_.camera, aspect) * camera_.world.inverse_rigid());
    const schema::Vec3 eye = camera_.world.transform_point({0, 0, 0});
    struct Seen { PlanarFrame frame; float distance; };
    std::vector<Seen> seen;
    for (const ExtractedPlanarProbe& p : extractor_.planar_probes) {
        if (!(p.probe.intensity > 0)) continue;
        const std::optional<MirrorPlane> plane = mirror_plane(p);
        if (!plane) continue;
        const schema::Vec3 to{eye.x - p.position.x, eye.y - p.position.y, eye.z - p.position.z};
        if (!(dot3(to, plane->normal) > 0.01f)) continue;  // behind the mirror
        PlanarFrame f;
        f.probe = p;
        f.plane = *plane;
        f.box.entity = p.entity | kPlanarProbeId;
        f.box.position = f.box.center = p.position;
        f.box.rotation = p.rotation;
        f.box.extents = {std::fabs(p.probe.size.x) * 0.5f, std::fabs(p.probe.size.y) * 0.5f, std::fabs(p.probe.size.z) * 0.5f};
        f.box.probe.blend_distance = p.probe.blend_distance;
        f.box.probe.importance = p.probe.importance;
        f.box.probe.intensity = p.probe.intensity;
        schema::Vec3 lo, hi;
        probe_world_bounds(f.box, true, lo, hi);
        if (!frustum.intersects_box(lo, hi)) continue;
        f.side = std::clamp(std::bit_floor(std::max(std::min(p.probe.resolution, s.planar_probe_max_resolution), 64u)), 64u, 2048u);
        seen.push_back({f, dot3(to, to)});
    }
    std::stable_sort(seen.begin(), seen.end(), [](const Seen& a, const Seen& b) {
        return a.frame.probe.probe.importance != b.frame.probe.probe.importance ? a.frame.probe.probe.importance > b.frame.probe.probe.importance : a.distance < b.distance;
    });
    if (seen.size() > s.planar_probes) seen.resize(s.planar_probes);
    for (Seen& v : seen) {
        PlanarGpu& g = planar_gpu_[v.frame.probe.entity];
        const std::uint32_t every = std::max(1u, v.frame.probe.probe.update_interval);
        v.frame.due = !g.drawn || g.side != v.frame.side || frame_cut_ || frame_ - g.frame >= every;
        planar_frame_.push_back(std::move(v.frame));
    }
}

const Renderer::PostProgram* Renderer::planar_program(std::string_view entry, r::Format format) {
    std::string error;
    const PostProgram* p = fullscreen_program("planar_probe.slang", entry, format, 1, Blend::None, error);
    if (p == nullptr) core::emit(core::Severity::Error, "renderer", "planar reflection probes: " + error);
    return p;
}

void Renderer::render_planar_probes(ecs::World& world, const RenderSettings& settings) {
    stats_.planar_probes = 0;
    std::erase_if(planar_images_, [this](auto& item) {
        if (std::any_of(planar_frame_.begin(), planar_frame_.end(), [&](const PlanarFrame& f) { return f.side == item.first; })) return false;
        device_.destroy(item.second.handle);
        return true;
    });
    if (planar_frame_.empty()) return;
    JAGE_PROFILE_ZONE("planar-probes", "renderer");
    bool automatic = false, metered = false;
    const int stops = probe_atlas_format_ != r::Format::RGBA8Srgb ? probe_capture_stops(settings, automatic, metered) : 0;
    for (PlanarFrame& f : planar_frame_) {
        PlanarGpu& g = planar_gpu_[f.probe.entity];
        const auto record = std::find(probe_record_ids_.begin(), probe_record_ids_.end(), f.box.entity);
        if (record == probe_record_ids_.end()) continue;
        GpuReflectionProbe& gpu = probe_records_[static_cast<std::size_t>(record - probe_record_ids_.begin())];
        if (f.moved) { g.lookup = {}; planar_record(gpu, g.lookup); }  // new squares of the atlas show nothing until a picture is in them
        if (!f.due && !f.moved) { planar_record(gpu, g.lookup); ++stats_.planar_probes; continue; }
        ExtractedCamera cam = mirrored_camera(camera_, f.plane);
        Camera& c = cam.camera;
        c.aspect = camera_.camera.aspect > 0 ? camera_.camera.aspect : static_cast<float>(unscaled_width(settings)) / static_cast<float>(std::max(1u, unscaled_height(settings)));
        c.fov = std::min(2.0f * std::atan(std::tan(c.fov * 3.14159265f / 360.0f) * kWiden) * 180.0f / 3.14159265f, 170.0f);
        c.lens_offset.x /= kWiden; c.lens_offset.y /= kWiden;
        c.layers = f.probe.probe.culling_mask;
        c.msaa = 1;
        c.exposure_mode = ExposureMode::Fixed; c.ev100 = static_cast<float>(kReferenceEv100 - stops); c.exposure_compensation = 0;
        c.post_processing = false;
        c.occlusion_culling = false;  // the pyramid's depth is the oblique one
        RenderSettings cs = settings;
        cs.msaa = temporal_asked(settings) ? 1u : settings.msaa;  // the screen's, for the form of its programs; the mirror's camera has one sample
        cs.post = false; cs.auto_exposure = false; cs.aa_method = AaMethod::None; cs.debug_view = 0;
        cs.reflections = ReflectionsTier::Off;
        cs.contact_shadows = ContactShadowsTier::Off;
        cs.light_shafts = false;
        cs.freeze_culling = false;
        cs.display_width = cs.display_height = 0;
        cs.shadow_distance = std::min(settings.shadow_distance, f.probe.probe.shadow_distance);
        cs.shadows = settings.shadows && cs.shadow_distance > 0;
        const r::Format format = env_half_format_;
        PlanarImage& image = planar_images_[f.side];
        if (!image.handle.valid()) {
            r::TextureDesc d;
            d.width = d.height = f.side;
            d.format = format;
            d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
            d.name = "planar-probe";
            image.handle = device_.create_texture(d);
            if (!image.handle.valid()) { planar_images_.erase(f.side); return; }
        }
        const Mat4 view = cam.world.inverse_rigid();
        // the plane in the mirrored camera's space: what lies behind the mirror never shows in it
        const schema::Vec3 at = view.transform_point(f.plane.point);
        const schema::Vec3 tip = view.transform_point({f.plane.point.x + f.plane.normal.x, f.plane.point.y + f.plane.normal.y, f.plane.point.z + f.plane.normal.z});
        const schema::Vec3 n{tip.x - at.x, tip.y - at.y, tip.z - at.z};
        planar_clip_ = schema::Vec4{n.x, n.y, n.z, -dot3(n, at) - 0.001f};
        planar_fog_ = schema::Vec4{f.plane.normal.x, f.plane.normal.y, f.plane.normal.z, -dot3(f.plane.normal, f.plane.point)};
        planar_camera_ = f.box.entity;
        g.drawn = false;  // a picture that fails is drawn in the next frame
        const bool ok = render_camera_into(world, cam, image.handle, image.state, PixelRect{0, 0, f.side, f.side}, f.side, f.side, cs);
        planar_clip_.reset();
        if (!ok) continue;
        if (!write_planar_probe(f, gpu)) continue;
        g.lookup = mirror_lookup(view, camera_projection(c, c.aspect));
        g.drawn = true; g.frame = frame_; g.side = f.side;  // only a written picture counts for the interval
        g.inverse_scale = std::ldexp(1.0f, -stops);
        probe_inverse_scales_[static_cast<std::size_t>(record - probe_record_ids_.begin())] = -g.inverse_scale;
        planar_record(gpu, g.lookup);
        ++stats_.planar_probes;
        ++planar_pictures_;
    }
}

// the picture into the probe's squares of the atlas, each level blurred to its roughness from the level before
bool Renderer::write_planar_probe(const PlanarFrame& f, const GpuReflectionProbe& record) {
    const r::Format atlas_format = device_.texture_desc(probe_atlas_tex_).format;
    const PostProgram* copy = planar_program("fsPlanarCopy", atlas_format);
    const PostProgram* blur = planar_program("fsPlanarBlur", env_half_format_);
    if (copy == nullptr || blur == nullptr || !program_ready_off_frame(*copy) || !program_ready_off_frame(*blur)) return false;
    rg::Graph& graph = next_camera_graph();
    wait_for_cameras(graph);
    static constexpr const char* kCopy[] = {"planar-atlas-0", "planar-atlas-1", "planar-atlas-2", "planar-atlas-3"};
    static constexpr const char* kBlur[] = {"", "planar-blur-1", "planar-blur-2", "planar-blur-3"};
    PlanarImage& target = planar_images_[f.side];
    rg::TextureId level = graph.import_texture(target.handle, target.state, "planar-probe");
    const rg::TextureId image = level;
    const rg::TextureId atlas = graph.import_texture(probe_atlas_tex_, probe_atlas_state_, "reflection-probe-atlas");
    const float aw = static_cast<float>(device_.texture_desc(probe_atlas_tex_).width), ah = static_cast<float>(device_.texture_desc(probe_atlas_tex_).height);
    const std::uint32_t sampler = post_sampler_index_;
    auto draw = [&](const char* name, const PostProgram* program, rg::TextureId from, float from_side, rg::TextureId to, r::LoadOp load, float x, float y, float side, float gain) {
        rg::PassDesc p;
        p.name = name;
        rg::PassAttachment a;
        a.texture = to;
        a.load = load;
        a.store = r::StoreOp::Store;
        p.colors = {a};
        p.reads = {rg::ResourceUse{from, rg::Access::ShaderRead}};
        p.execute = [this, program, from, from_side, x, y, side, gain, sampler](rg::PassContext& ctx) {
            ctx.list.set_viewport(r::Viewport{x, y, side, side, 0, 1});
            ctx.list.set_scissor(r::Rect{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), static_cast<std::uint32_t>(side), static_cast<std::uint32_t>(side)});
            ctx.list.set_pipeline(program->pipeline());
            const PlanarPush push{device_.bindless_index(ctx.texture(from)), sampler, {1.0f / from_side, 1.0f / from_side}, {x, y}, side, gain};
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.draw(3, 1, 0, 0);
        };
        (void)graph.add_pass(std::move(p));
    };
    std::uint32_t side = f.side;
    for (std::uint32_t m = 0; m < kPlanarProbeMips; ++m) {
        if (m != 0) {
            r::TextureDesc d;
            d.width = d.height = std::max(side / 2, 4u);
            d.format = env_half_format_;
            d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            d.name = "planar-level";
            const rg::TextureId next = graph.create_texture(d);
            draw(kBlur[m], blur, level, static_cast<float>(side), next, r::LoadOp::DontCare, 0, 0, static_cast<float>(d.width), 1);
            level = next;
            side = d.width;
        }
        // the record's square leaves the border texel out
        const float* so = record.mip_scale_offset[m];
        const float x = std::round(so[2] * aw) - 1, y = std::round(so[3] * ah) - 1, square = std::round(so[0] * aw) + 2;
        draw(kCopy[m], copy, level, static_cast<float>(side), atlas, r::LoadOp::Load, x, y, square, f.probe.probe.intensity);
    }
    graph.export_resource(atlas, r::ResourceState::ShaderRead);
    graph.export_resource(image, r::ResourceState::ShaderRead);
    if (!graph.compile()) { core::emit(core::Severity::Error, "renderer", "planar reflection probe " + std::to_string(f.probe.entity) + ": render graph did not compile"); return false; }
    graph.execute();
    target.state = probe_atlas_state_ = r::ResourceState::ShaderRead;
    for (int q = 0; q < 3; ++q) camera_submitted_[q] = std::max(camera_submitted_[q], graph.submitted(static_cast<r::QueueType>(q)));
    return true;
}

}  // namespace jage::renderer
