#include "jage/renderer/shadow_penumbra_scene.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "probe_failure.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {

Mat4 look_at_world(const schema::Vec3& eye, const schema::Vec3& target) noexcept {
    const schema::Vec3 f = normalize({target.x - eye.x, target.y - eye.y, target.z - eye.z});
    const schema::Vec3 right = normalize(cross(f, {0.0f, 1.0f, 0.0f}));
    const schema::Vec3 up = cross(right, f);
    Mat4 m;
    m.at(0, 0) = right.x; m.at(1, 0) = right.y; m.at(2, 0) = right.z;
    m.at(0, 1) = up.x; m.at(1, 1) = up.y; m.at(2, 1) = up.z;
    m.at(0, 2) = -f.x; m.at(1, 2) = -f.y; m.at(2, 2) = -f.z;
    m.at(0, 3) = eye.x; m.at(1, 3) = eye.y; m.at(2, 3) = eye.z;
    return m;
}

schema::Quat quat_from_basis(const Mat4& m) noexcept {
    const float tr = m.at(0, 0) + m.at(1, 1) + m.at(2, 2);
    schema::Quat q{};
    if (tr > 0.0f) {
        const float s = std::sqrt(tr + 1.0f) * 2.0f;
        q.w = 0.25f * s;
        q.x = (m.at(2, 1) - m.at(1, 2)) / s;
        q.y = (m.at(0, 2) - m.at(2, 0)) / s;
        q.z = (m.at(1, 0) - m.at(0, 1)) / s;
    } else if (m.at(0, 0) > m.at(1, 1) && m.at(0, 0) > m.at(2, 2)) {
        const float s = std::sqrt(1.0f + m.at(0, 0) - m.at(1, 1) - m.at(2, 2)) * 2.0f;
        q.w = (m.at(2, 1) - m.at(1, 2)) / s;
        q.x = 0.25f * s;
        q.y = (m.at(0, 1) + m.at(1, 0)) / s;
        q.z = (m.at(0, 2) + m.at(2, 0)) / s;
    } else if (m.at(1, 1) > m.at(2, 2)) {
        const float s = std::sqrt(1.0f + m.at(1, 1) - m.at(0, 0) - m.at(2, 2)) * 2.0f;
        q.w = (m.at(0, 2) - m.at(2, 0)) / s;
        q.x = (m.at(0, 1) + m.at(1, 0)) / s;
        q.y = 0.25f * s;
        q.z = (m.at(1, 2) + m.at(2, 1)) / s;
    } else {
        const float s = std::sqrt(1.0f + m.at(2, 2) - m.at(0, 0) - m.at(1, 1)) * 2.0f;
        q.w = (m.at(1, 0) - m.at(0, 1)) / s;
        q.x = (m.at(0, 2) + m.at(2, 0)) / s;
        q.y = (m.at(1, 2) + m.at(2, 1)) / s;
        q.z = 0.25f * s;
    }
    return q;
}

ecs::Entity spawn_entity(ecs::World& world, const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::span<const ecs::TypeId> extra) {
    std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>(), ecs::type_id<scene::LocalToWorld>()};
    types.insert(types.end(), extra.begin(), extra.end());
    const ecs::Entity e = world.create(types);
    scene::Transform* t = world.get<scene::Transform>(e);
    t->position = pos; t->rotation = rot; t->scale = scale;
    return e;
}

double median_of(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const std::size_t n = v.size();
    return (n & 1u) != 0 ? v[n / 2u] : 0.5 * (v[n / 2u - 1u] + v[n / 2u]);
}

std::vector<std::uint8_t> float_to_srgb_rgba(const std::vector<float>& px, bool tonemap) {
    std::vector<std::uint8_t> out(px.size(), 255);
    for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
        for (int c = 0; c < 3; ++c) {
            float v = std::max(0.0f, px[i + static_cast<std::size_t>(c)]);
            if (tonemap) v = v / (1.0f + v);
            const float s = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
            out[i + static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(std::clamp(s, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    }
    return out;
}

int cmd_penumbra(std::span<const std::string_view> args) {
    if (args.empty()) {
        std::printf("usage: jage penumbra <sun-pole|sun-canopy|sun-low|local-lamp> [--tier off|medium|high] [--size WxH] [--frames N] [--angle deg] [--radius m] [--debug] [--timing] [--out <png>]\n");
        return 2;
    }
    PenumbraSceneKind kind = PenumbraSceneKind::SunPole;
    if (!parse_penumbra_scene_kind(args[0], kind)) {
        std::printf("unknown penumbra scene %s (expected sun-pole, sun-canopy, sun-low or local-lamp)\n", std::string(args[0]).c_str());
        return 2;
    }
    RenderSettings s = test_scene_settings();
    s.width = 640; s.height = 360; s.msaa = 1; s.post = false;
    s.ambient_occlusion = AmbientOcclusionForm::Off;
    s.contact_shadows = ContactShadowsTier::Off;
    s.depth_normals_prepass = false;
    s.shadow_penumbra = ShadowPenumbraTier::High;
    std::uint32_t frames = 20;
    float angle_override = -1.0f;
    float radius_override = -1.0f;
    bool timing = false, debug = false;
    std::string out_png;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--tier" && has) {
            if (!parse_shadow_penumbra_tier(next, s.shadow_penumbra)) { std::printf("unknown tier %s\n", next.c_str()); return 2; }
            ++i;
        } else if (args[i] == "--size" && has) {
            unsigned w = 0, h = 0;
            if (std::sscanf(next.c_str(), "%ux%u", &w, &h) == 2 && w > 0 && h > 0 && w <= 16384 && h <= 16384) { s.width = w; s.height = h; }
            else { std::printf("--size takes WxH up to 16384x16384\n"); return 2; }
            ++i;
        } else if (args[i] == "--frames" && has) {
            frames = std::max(1u, static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10)));
            ++i;
        } else if (args[i] == "--angle" && has) {
            angle_override = std::clamp(static_cast<float>(std::strtod(next.c_str(), nullptr)), 0.0f, kMaxLightSourceAngle);
            ++i;
        } else if (args[i] == "--radius" && has) {
            radius_override = std::clamp(static_cast<float>(std::strtod(next.c_str(), nullptr)), 0.0f, kMaxLightSourceRadius);
            ++i;
        } else if (args[i] == "--debug") {
            debug = true;
        } else if (args[i] == "--timing") {
            timing = true;
        } else if (args[i] == "--out" && has) {
            out_png = next;
            ++i;
        } else {
            std::printf("unknown option %s\n", std::string(args[i]).c_str());
            return 2;
        }
    }
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("penumbra: no GPU device\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { std::printf("penumbra: %s\n", error.c_str()); return 1; }
    ecs::World world;
    PenumbraScene scene;
    if (!build_penumbra_scene(renderer, world, kind, scene, error)) { std::printf("penumbra: %s\n", error.c_str()); return 1; }
    if (Light* lc = world.get<Light>(scene.light)) {
        if (angle_override >= 0.0f) lc->source_angle = angle_override;
        if (radius_override >= 0.0f) lc->source_radius = radius_override;
    }
    if (timing) {
        r::TextureDesc td;
        td.width = s.width; td.height = s.height;
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "penumbra-timing-target";
        const r::TextureHandle target = dev->create_texture(td);
        rg::Graph graph(*dev);
        graph.set_gpu_timing(rg::GpuTiming::On);
        std::vector<double> forward_ms, shadow_ms, frame_ms;
        const std::uint32_t warmup = 6;
        const std::uint32_t total = std::max(frames, warmup + 8u);
        for (std::uint32_t k = 0; k < total; ++k) {
            world.advance_tick();
            dev->begin_frame();
            graph.begin();
            const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "penumbra-timing-target");
            renderer.render(world, graph, id, s);
            graph.export_resource(id, r::ResourceState::Common);
            if (!graph.compile()) { std::printf("penumbra: render graph did not compile\n"); dev->end_frame(); return 1; }
            graph.execute();
            dev->end_frame();
            std::uint64_t fw = 0, sh = 0, all = 0;
            for (const rg::PassStats& p : graph.frame_data().passes) {
                all += p.gpu_ns;
                if (p.name == "forward") fw += p.gpu_ns;
                else if (p.name == "shadows" || p.name == "local-shadows") sh += p.gpu_ns;
            }
            if (k >= warmup) {
                forward_ms.push_back(static_cast<double>(fw) / 1e6);
                shadow_ms.push_back(static_cast<double>(sh) / 1e6);
                frame_ms.push_back(static_cast<double>(all) / 1e6);
            }
        }
        dev->wait_idle();
        graph.release();
        dev->destroy(target);
        std::printf("penumbra %s %ux%u tier %s: median over %zu frames GPU ms: forward %.4f, shadows %.4f, frame %.4f\n",
                    std::string(args[0]).c_str(), s.width, s.height, std::string(shadow_penumbra_tier_name(s.shadow_penumbra)).c_str(),
                    frame_ms.size(), median_of(forward_ms), median_of(shadow_ms), median_of(frame_ms));
        return 0;
    }
    if (debug) s.debug_view = kShadowPenumbraDebugView;
    std::vector<float> px;
    if (!renderer.render_to_float(world, s, px, error)) { std::printf("penumbra: %s\n", error.c_str()); return 1; }
    std::size_t active = 0;
    if (debug) {
        for (std::size_t i = 0; i + 2 < px.size(); i += 4) if (px[i] > 0.01f || px[i + 1] > 0.01f || px[i + 2] > 0.01f) ++active;
    }
    std::printf("penumbra %s %ux%u tier %s: shadow_views=%u%s\n",
                std::string(args[0]).c_str(), s.width, s.height, std::string(shadow_penumbra_tier_name(s.shadow_penumbra)).c_str(),
                renderer.stats().shadow_views,
                debug ? (" active_pixels=" + std::to_string(active)).c_str() : "");
    if (!out_png.empty()) {
        assets::Image img;
        img.width = s.width; img.height = s.height;
        img.pixels = float_to_srgb_rgba(px, !debug);
        if (!platform::write_file(out_png, assets::encode_png(img))) { std::printf("cannot write %s\n", out_png.c_str()); return 1; }
        std::printf("wrote %s\n", out_png.c_str());
    }
    return 0;
}

bool probe_penumbra() {
    constexpr std::string_view kProbe = "penumbra";
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == r::Backend::Null) return true;
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    PenumbraScene scene;
    if (!build_penumbra_scene(renderer, world, PenumbraSceneKind::SunPole, scene, error)) return probe_failed(kProbe, "build scene: " + error);
    RenderSettings s = test_scene_settings();
    s.width = 256; s.height = 144; s.msaa = 1; s.post = false;
    s.ambient_occlusion = AmbientOcclusionForm::Off;
    s.contact_shadows = ContactShadowsTier::Off;
    s.depth_normals_prepass = false;
    s.debug_view = kShadowPenumbraDebugView;
    s.shadow_penumbra = ShadowPenumbraTier::High;
    std::vector<float> px_on, px_off;
    if (!renderer.render_to_float(world, s, px_on, error)) return probe_failed(kProbe, "high frame: " + error);
    std::size_t active_on = 0;
    for (std::size_t i = 0; i + 2 < px_on.size(); i += 4) if (px_on[i] > 0.01f || px_on[i + 1] > 0.01f || px_on[i + 2] > 0.01f) ++active_on;
    s.shadow_penumbra = ShadowPenumbraTier::Off;
    if (!renderer.render_to_float(world, s, px_off, error)) return probe_failed(kProbe, "off frame: " + error);
    std::size_t active_off = 0;
    for (std::size_t i = 0; i + 2 < px_off.size(); i += 4) if (px_off[i] > 0.01f || px_off[i + 1] > 0.01f || px_off[i + 2] > 0.01f) ++active_off;
    if (active_on <= 20) return probe_failed(kProbe, "high penumbra produced only " + std::to_string(active_on) + " active pixels (expected > 20)");
    if (active_off != 0) return probe_failed(kProbe, "off penumbra produced " + std::to_string(active_off) + " active pixels (expected 0)");
    return true;
}
}  // namespace

bool parse_penumbra_scene_kind(std::string_view name, PenumbraSceneKind& out) noexcept {
    if (name == "sun-pole") { out = PenumbraSceneKind::SunPole; return true; }
    if (name == "sun-canopy") { out = PenumbraSceneKind::SunCanopy; return true; }
    if (name == "sun-low") { out = PenumbraSceneKind::SunLow; return true; }
    if (name == "local-lamp") { out = PenumbraSceneKind::LocalLamp; return true; }
    return false;
}

std::string_view penumbra_scene_kind_name(PenumbraSceneKind kind) noexcept {
    switch (kind) {
        case PenumbraSceneKind::SunPole: return "sun-pole";
        case PenumbraSceneKind::SunCanopy: return "sun-canopy";
        case PenumbraSceneKind::SunLow: return "sun-low";
        case PenumbraSceneKind::LocalLamp: return "local-lamp";
    }
    return "sun-pole";
}

bool build_penumbra_scene(Renderer& renderer, ecs::World& world, PenumbraSceneKind kind, PenumbraScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    out = PenumbraScene{};
    out.kind = kind;
    const std::uint32_t cube = renderer.meshes().add_primitive("penumbra/cube", make_cube(1.0f));
    const std::uint32_t plane = renderer.meshes().add_primitive("penumbra/plane", make_plane(80.0f, 4));
    if (cube == 0 || plane == 0) { error = "penumbra meshes did not upload"; return false; }
    GpuMaterial gm;
    gm.sampler = renderer.textures().sampler();
    gm.base_color[0] = gm.base_color[1] = gm.base_color[2] = 0.72f;
    gm.smoothness = 0.10f;
    const std::uint32_t mat_ground = renderer.materials().add("penumbra/ground", gm, "Lit", false, false);
    GpuMaterial cm = gm;
    cm.base_color[0] = 0.45f; cm.base_color[1] = 0.34f; cm.base_color[2] = 0.28f;
    cm.smoothness = 0.20f;
    const std::uint32_t mat_caster = renderer.materials().add("penumbra/caster", cm, "Lit", false, false);

    std::uint64_t next_id = 92000;
    auto add_mesh = [&](const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::uint32_t mesh, std::uint32_t mat) {
        const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = spawn_entity(world, pos, rot, scale, extra);
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++; mr->layers = 1;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, mat);
        return e;
    };

    {
        const ecs::TypeId extra[] = {ecs::type_id<Environment>()};
        out.environment = spawn_entity(world, {0.0f, 0.0f, 0.0f}, {}, {1.0f, 1.0f, 1.0f}, extra);
        Environment* env = world.get<Environment>(out.environment);
        env->ambient_mode = AmbientMode::Flat;
        env->ambient_sky_color = {0.02f, 0.02f, 0.025f, 1.0f};
        env->reflection_intensity = 0.0f;
    }

    (void)add_mesh({0.0f, 0.0f, 0.0f}, {}, {1.0f, 1.0f, 1.0f}, plane, mat_ground);
    const ecs::TypeId light_type[] = {ecs::type_id<Light>()};
    if (kind == PenumbraSceneKind::SunPole) {
        out.caster = add_mesh({-1.8f, 1.8f, 0.0f}, {}, {0.22f, 3.6f, 0.22f}, cube, mat_caster);
        out.light = spawn_entity(world, {0.0f, 6.0f, 0.0f}, quat_from_euler_degrees(-34.0f, -90.0f, 0.0f), {1.0f, 1.0f, 1.0f}, light_type);
        Light* sun = world.get<Light>(out.light);
        sun->kind = LightKind::Directional;
        set_reference_intensity(*sun, 3.2f);
        sun->color = {1.0f, 0.96f, 0.90f, 1.0f};
        sun->shadows = true;
        sun->source_angle = 3.0f;
        out.eye = {0.8f, 3.8f, 4.4f};
        out.target = {0.6f, 0.0f, 0.0f};
    } else if (kind == PenumbraSceneKind::SunCanopy) {
        // Large canopy overhead shading most of the ground in view so PCF cost is measured directly without early-out.
        out.caster = add_mesh({-3.0f, 5.0f, 0.0f}, {}, {10.0f, 0.2f, 12.0f}, cube, mat_caster);
        out.light = spawn_entity(world, {0.0f, 8.0f, 0.0f}, quat_from_euler_degrees(-55.0f, -90.0f, 0.0f), {1.0f, 1.0f, 1.0f}, light_type);
        Light* sun = world.get<Light>(out.light);
        sun->kind = LightKind::Directional;
        set_reference_intensity(*sun, 3.2f);
        sun->color = {1.0f, 0.96f, 0.90f, 1.0f};
        sun->shadows = true;
        sun->source_angle = 3.0f;
        out.eye = {0.0f, 2.6f, 4.5f};
        out.target = {0.0f, 0.0f, 0.0f};
    } else if (kind == PenumbraSceneKind::SunLow) {
        // Low 15-degree sun across open ground and a pole (exercises texel-centre blocker search on sloped light rays).
        out.caster = add_mesh({-3.0f, 0.9f, 0.0f}, {}, {0.25f, 1.8f, 0.25f}, cube, mat_caster);
        out.light = spawn_entity(world, {0.0f, 4.0f, 0.0f}, quat_from_euler_degrees(-15.0f, -90.0f, 0.0f), {1.0f, 1.0f, 1.0f}, light_type);
        Light* sun = world.get<Light>(out.light);
        sun->kind = LightKind::Directional;
        set_reference_intensity(*sun, 4.0f);
        sun->color = {1.0f, 0.92f, 0.82f, 1.0f};
        sun->shadows = true;
        sun->source_angle = 2.0f;
        out.eye = {0.5f, 3.4f, 4.8f};
        out.target = {0.5f, 0.0f, 0.0f};
    } else {
        out.caster = add_mesh({-1.0f, 1.1f, 0.0f}, {}, {0.18f, 2.2f, 0.18f}, cube, mat_caster);
        const schema::Vec3 lamp_pos{-3.4f, 3.2f, 0.0f};
        const schema::Vec3 lamp_aim{0.8f, 0.0f, 0.0f};
        out.light = spawn_entity(world, lamp_pos, quat_from_basis(look_at_world(lamp_pos, lamp_aim)), {1.0f, 1.0f, 1.0f}, light_type);
        Light* lamp = world.get<Light>(out.light);
        lamp->kind = LightKind::Spot;
        set_reference_intensity(*lamp, 40.0f);
        lamp->range = 14.0f;
        lamp->spot_angle = 70.0f;
        lamp->spot_blend = 0.3f;
        lamp->color = {1.0f, 0.95f, 0.88f, 1.0f};
        lamp->shadows = true;
        lamp->source_radius = 0.25f;
        out.eye = {0.6f, 3.6f, 4.0f};
        out.target = {0.4f, 0.0f, 0.0f};
    }

    const ecs::TypeId cam_type[] = {ecs::type_id<Camera>()};
    out.camera = spawn_entity(world, out.eye, quat_from_basis(look_at_world(out.eye, out.target)), {1.0f, 1.0f, 1.0f}, cam_type);
    Camera* cam = world.get<Camera>(out.camera);
    cam->fov = 44.0f;
    cam->near_plane = 0.1f;
    cam->far_plane = 80.0f;
    cam->layers = 1;
    cam->msaa = 1;
    cam->exposure_mode = ExposureMode::Fixed;
    cam->ev100 = 15.0f;
    cam->post_processing = false;
    cam->clear_color = {0.08f, 0.10f, 0.14f, 1.0f};
    world.advance_tick();
    return true;
}

}  // namespace jage::renderer

JAGE_COMMAND("penumbra", "renderer", "variable shadow penumbra acceptance scenes (directional source angle, shadowed canopy, 15-degree low sun and local source radius): renders stills, debug view 28, or measures 1080p GPU pass time per tier", "sun-pole|sun-canopy|sun-low|local-lamp [--tier off|medium|high] [--size WxH] [--frames N] [--angle deg] [--radius m] [--debug] [--timing] [--out <png>]", &jage::renderer::cmd_penumbra, None,
             {.values = "tier size frames angle radius", .paths = "out", .flags = "debug timing"});
JAGE_TEST_SCENE_PROBE("penumbra", "renderer", &jage::renderer::probe_penumbra);
