#include "jage/renderer/contact_shadows_scene.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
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
    const schema::Vec3 r = normalize(cross(f, {0.0f, 1.0f, 0.0f}));
    const schema::Vec3 u = cross(r, f);
    Mat4 m;
    m.at(0, 0) = r.x; m.at(1, 0) = r.y; m.at(2, 0) = r.z;
    m.at(0, 1) = u.x; m.at(1, 1) = u.y; m.at(2, 1) = u.z;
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

ecs::Entity spawn_entity(ecs::World& w, const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::span<const ecs::TypeId> extra) {
    std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>()};
    types.insert(types.end(), extra.begin(), extra.end());
    const ecs::Entity e = w.create(types);
    scene::Transform* t = w.get<scene::Transform>(e);
    t->position = pos; t->rotation = rot; t->scale = scale;
    return e;
}

double median_of(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

std::vector<std::uint8_t> float_to_srgb_rgba(const std::vector<float>& px, bool srgb) {
    std::vector<std::uint8_t> out(px.size(), 255);
    for (std::size_t i = 0; i < px.size(); ++i) {
        if ((i & 3u) == 3u) { out[i] = 255; continue; }
        float v = std::clamp(px[i], 0.0f, 1.0f);
        if (srgb) v = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
        out[i] = static_cast<std::uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
    }
    return out;
}

// the targets every tier draws: the main history, the local history and both still sums
}  // namespace

bool parse_contact_shadow_scene_kind(std::string_view name, ContactShadowSceneKind& out) noexcept {
    if (name == "contact") out = ContactShadowSceneKind::Contact;
    else if (name == "thin-fin") out = ContactShadowSceneKind::ThinFin;
    else if (name == "local-lights") out = ContactShadowSceneKind::LocalLights;
    else return false;
    return true;
}

std::string_view contact_shadow_scene_kind_name(ContactShadowSceneKind kind) noexcept {
    switch (kind) {
        case ContactShadowSceneKind::Contact: return "contact";
        case ContactShadowSceneKind::ThinFin: return "thin-fin";
        case ContactShadowSceneKind::LocalLights: return "local-lights";
    }
    return "contact";
}

void place_contact_shadow_camera(ecs::World& world, const ContactShadowScene& scene, float orbit_rad) {
    const schema::Vec3 offset{scene.eye.x - scene.target.x, scene.eye.y - scene.target.y, scene.eye.z - scene.target.z};
    const float c = std::cos(orbit_rad), s = std::sin(orbit_rad);
    const schema::Vec3 eye{scene.target.x + offset.x * c + offset.z * s, scene.eye.y, scene.target.z - offset.x * s + offset.z * c};
    scene::Transform* t = world.get<scene::Transform>(scene.camera);
    if (t == nullptr) return;
    t->position = eye;
    t->rotation = quat_from_basis(look_at_world(eye, scene.target));
}

bool build_contact_shadow_scene(Renderer& renderer, ecs::World& world, ContactShadowSceneKind kind, ContactShadowScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    out = ContactShadowScene{};
    out.kind = kind;
    const std::uint32_t cube = renderer.meshes().add_primitive("contact-shadows/cube", make_cube(1.0f));
    const std::uint32_t plane = renderer.meshes().add_primitive("contact-shadows/plane", make_plane(80.0f, 4));
    if (cube == 0 || plane == 0) { error = "contact shadow meshes did not upload"; return false; }
    GpuMaterial gm;
    gm.sampler = renderer.textures().sampler();
    gm.base_color[0] = gm.base_color[1] = gm.base_color[2] = 0.58f;
    gm.smoothness = 0.15f;
    const std::uint32_t mat_ground = renderer.materials().add("contact-shadows/ground", gm, "Lit", false, false);
    GpuMaterial cm = gm;
    cm.base_color[0] = 0.55f; cm.base_color[1] = 0.32f; cm.base_color[2] = 0.24f;
    cm.smoothness = 0.25f;
    const std::uint32_t mat_caster = renderer.materials().add("contact-shadows/caster", cm, "Lit", false, false);

    std::uint64_t next_id = 91000;
    auto add_mesh = [&](const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::uint32_t mesh, std::uint32_t mat) {
        const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = spawn_entity(world, pos, rot, scale, extra);
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++; mr->layers = 1;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, mat);
        return e;
    };

    // Neutral dark ambient environment so shadow contrast reads cleanly.
    {
        const ecs::TypeId extra[] = {ecs::type_id<Environment>()};
        out.environment = spawn_entity(world, {0, 0, 0}, {}, {1, 1, 1}, extra);
        Environment* env = world.get<Environment>(out.environment);
        env->ambient_mode = AmbientMode::Flat;
        env->ambient_sky_color = {0.06f, 0.06f, 0.07f, 1.0f};
        env->reflection_intensity = 0.0f;
    }

    const ecs::TypeId light_type[] = {ecs::type_id<Light>()};
    if (kind == ContactShadowSceneKind::Contact) {
        (void)add_mesh({0.0f, 0.0f, 0.0f}, {}, {1.0f, 1.0f, 1.0f}, plane, mat_ground);
        // Small ground-contact props (4 to 8 cm) where shadow map bias leaves a Peter-Panning gap at the foot.
        out.caster = add_mesh({0.0f, 0.04f, 0.0f}, {}, {0.06f, 0.08f, 0.06f}, cube, mat_caster);
        (void)add_mesh({-0.32f, 0.025f, 0.04f}, {}, {0.05f, 0.05f, 0.05f}, cube, mat_caster);
        (void)add_mesh({0.32f, 0.06f, -0.04f}, {}, {0.05f, 0.12f, 0.05f}, cube, mat_caster);
        (void)add_mesh({0.0f, 0.02f, -0.30f}, {}, {0.42f, 0.04f, 0.04f}, cube, mat_caster);
        (void)add_mesh({-0.75f, 0.12f, -0.35f}, {}, {0.24f, 0.24f, 0.24f}, cube, mat_caster);
        // Oblique sun from the left-back-up casting shadows toward +X/+Z.
        out.sun = spawn_entity(world, {0.0f, 5.0f, 0.0f}, quat_from_euler_degrees(-24.0f, -68.0f, 0.0f), {1.0f, 1.0f, 1.0f}, light_type);
        Light* sun = world.get<Light>(out.sun);
        sun->kind = LightKind::Directional;
        set_reference_intensity(*sun, 3.0f);
        sun->color = {1.0f, 0.96f, 0.88f, 1.0f};
        sun->shadows = true;
        out.eye = {0.0f, 0.48f, 1.15f};
        out.target = {0.0f, 0.04f, -0.04f};
    } else if (kind == ContactShadowSceneKind::ThinFin) {
        // Backdrop wall at z = -0.60 with a 1.5 cm thick vertical fin 0.60 m in front of it.
        (void)add_mesh({0.0f, 0.8f, -0.65f}, {}, {4.0f, 3.0f, 0.10f}, cube, mat_ground);
        out.caster = add_mesh({0.0f, 0.8f, 0.0f}, {}, {0.22f, 0.55f, 0.015f}, cube, mat_caster);
        // Shadow-casting directional light from front-left onto the wall; debug view 21 isolates contact shadows from the shadow map.
        out.sun = spawn_entity(world, {0.0f, 5.0f, 0.0f}, quat_from_euler_degrees(-8.0f, -72.0f, 0.0f), {1.0f, 1.0f, 1.0f}, light_type);
        Light* sun = world.get<Light>(out.sun);
        sun->kind = LightKind::Directional;
        set_reference_intensity(*sun, 2.5f);
        sun->color = {1.0f, 1.0f, 1.0f, 1.0f};
        sun->shadows = true;
        out.eye = {0.0f, 0.8f, 1.5f};
        out.target = {0.0f, 0.8f, -0.6f};
    } else {
        // Four small casters each illuminated obliquely by its own shadow-casting point light, plus a dimmer fifth point light.
        (void)add_mesh({0.0f, 0.0f, 0.0f}, {}, {1.0f, 1.0f, 1.0f}, plane, mat_ground);
        const float xs[4] = {-0.75f, -0.25f, 0.25f, 0.75f};
        for (int k = 0; k < 4; ++k) {
            (void)add_mesh({xs[k], 0.04f, 0.0f}, {}, {0.06f, 0.08f, 0.06f}, cube, mat_caster);
            const ecs::Entity l = spawn_entity(world, {xs[k] - 0.30f, 0.20f, 0.10f}, {}, {1.0f, 1.0f, 1.0f}, light_type);
            Light* lp = world.get<Light>(l);
            lp->kind = LightKind::Point;
            set_reference_intensity(*lp, 0.06f);
            lp->range = 1.6f;
            lp->color = {1.0f, 0.95f, 0.9f, 1.0f};
            lp->shadows = true;
            out.local_lights.push_back(l);
        }
        const ecs::Entity extra = spawn_entity(world, {0.0f, 1.8f, 0.8f}, {}, {1.0f, 1.0f, 1.0f}, light_type);
        Light* ep = world.get<Light>(extra);
        ep->kind = LightKind::Point;
        set_reference_intensity(*ep, 0.01f);
        ep->range = 2.0f;
        ep->shadows = true;
        out.local_lights.push_back(extra);
        out.sun = spawn_entity(world, {0.0f, 5.0f, 0.0f}, quat_from_euler_degrees(-80.0f, 0.0f, 0.0f), {1.0f, 1.0f, 1.0f}, light_type);
        Light* sun = world.get<Light>(out.sun);
        sun->kind = LightKind::Directional;
        set_reference_intensity(*sun, 0.05f);
        sun->shadows = true;
        out.eye = {0.0f, 0.75f, 1.65f};
        out.target = {0.0f, 0.04f, 0.0f};
    }

    {
        const ecs::TypeId cam_type[] = {ecs::type_id<Camera>()};
        out.camera = spawn_entity(world, out.eye, {}, {1.0f, 1.0f, 1.0f}, cam_type);
        Camera* cam = world.get<Camera>(out.camera);
        cam->fov = 40.0f; cam->near_plane = 0.05f; cam->far_plane = 50.0f;
        cam->layers = 1; cam->msaa = 1;
        cam->exposure_mode = ExposureMode::Fixed;
        cam->ev100 = 15.0f;
        cam->post_processing = false;
        cam->clear_color = {0.08f, 0.10f, 0.14f, 1.0f};
    }
    place_contact_shadow_camera(world, out, 0.0f);
    world.advance_tick();
    return true;
}

namespace {
int cmd_contact_shadows(std::span<const std::string_view> args) {
    if (args.empty()) {
        std::printf("usage: jage contact-shadows <contact|thin-fin|local-lights> [--tier off|medium|high] [--size WxH] [--frames N] [--debug] [--no-temporal] [--timing] [--out <png>]\n");
        return args.empty() ? 2 : 0;
    }
    ContactShadowSceneKind kind;
    if (!parse_contact_shadow_scene_kind(args[0], kind)) { std::printf("unknown scene %s\n", std::string(args[0]).c_str()); return 2; }
    RenderSettings s = test_scene_settings();
    s.width = 640; s.height = 360; s.msaa = 1; s.post = false;
    s.depth_normals_prepass = true;
    s.contact_shadows = ContactShadowsTier::High;
    std::uint32_t frames = 24;
    bool timing = false, debug = false;
    std::string out_png;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--tier" && has) {
            if (!parse_contact_shadows_tier(next, s.contact_shadows)) { std::printf("unknown tier %s\n", next.c_str()); return 2; }
            s.depth_normals_prepass = s.contact_shadows != ContactShadowsTier::Off;
            ++i;
        } else if (args[i] == "--size" && has) {
            unsigned w = 0, h = 0;
            if (std::sscanf(next.c_str(), "%ux%u", &w, &h) == 2 && w > 0 && h > 0 && w <= 16384 && h <= 16384) { s.width = w; s.height = h; }
            else { std::printf("--size takes WxH up to 16384x16384\n"); return 2; }
            ++i;
        } else if (args[i] == "--frames" && has) {
            frames = std::max(1u, static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10)));
            ++i;
        } else if (args[i] == "--debug") {
            debug = true;
        } else if (args[i] == "--no-temporal") {
            s.contact_shadows_temporal = false;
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
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("contact-shadows: a native graphics device is required\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { std::printf("contact-shadows: %s\n", error.c_str()); return 1; }
    ecs::World world;
    ContactShadowScene scene;
    if (!build_contact_shadow_scene(renderer, world, kind, scene, error)) { std::printf("contact-shadows: %s\n", error.c_str()); return 1; }
    if (timing) {
        r::TextureDesc td;
        td.width = s.width; td.height = s.height;
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "contact-shadows-timing-target";
        const r::TextureHandle target = dev->create_texture(td);
        rg::Graph graph(*dev);
        graph.set_gpu_timing(rg::GpuTiming::On);
        std::vector<double> cs_main, cs_local, prepass, frame_all;
        const std::uint32_t warmup = 8;
        const std::uint32_t total = std::max(frames, warmup + 8u);
        for (std::uint32_t k = 0; k < total; ++k) {
            place_contact_shadow_camera(world, scene, static_cast<float>(k) * 0.002f);
            world.advance_tick();
            dev->begin_frame();
            graph.begin();
            const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "contact-shadows-timing-target");
            renderer.render(world, graph, id, s);
            graph.export_resource(id, r::ResourceState::Common);
            if (!graph.compile()) { std::printf("contact-shadows: render graph did not compile\n"); dev->end_frame(); return 1; }
            graph.execute();
            dev->end_frame();
            std::uint64_t cm = 0, cl = 0, pp = 0, all = 0;
            for (const rg::PassStats& p : graph.frame_data().passes) {
                all += p.gpu_ns;
                if (p.name.starts_with("contact-shadows-main")) cm += p.gpu_ns;
                else if (p.name.starts_with("contact-shadows-local")) cl += p.gpu_ns;
                else if (p.name == "depth-normals") pp += p.gpu_ns;
            }
            if (k >= warmup) {
                cs_main.push_back(static_cast<double>(cm) / 1e6);
                cs_local.push_back(static_cast<double>(cl) / 1e6);
                prepass.push_back(static_cast<double>(pp) / 1e6);
                frame_all.push_back(static_cast<double>(all) / 1e6);
            }
        }
        dev->wait_idle();
        graph.release();
        dev->destroy(target);
        std::printf("contact-shadows %s %ux%u tier %s: median over %zu frames GPU ms: main %.4f, local %.4f, total contact %.4f, depth-normals %.4f, frame %.4f (local lights %u)\n",
                    std::string(args[0]).c_str(), s.width, s.height, std::string(contact_shadows_tier_name(s.contact_shadows)).c_str(),
                    frame_all.size(), median_of(cs_main), median_of(cs_local), median_of(cs_main) + median_of(cs_local),
                    median_of(prepass), median_of(frame_all), renderer.stats().contact_shadow_lights);
        return 0;
    }
    if (debug) s.debug_view = 21;
    const std::uint32_t settle = s.contact_shadows != ContactShadowsTier::Off && s.contact_shadows_temporal ? frames : 1u;
    std::vector<float> px;
    for (std::uint32_t k = 0; k < settle; ++k) {
        if (!renderer.render_to_float(world, s, px, error)) { std::printf("contact-shadows: %s\n", error.c_str()); return 1; }
    }
    const RenderStats& st = renderer.stats();
    std::size_t shadowed = 0;
    if (debug) {
        for (std::size_t i = 0; i < px.size(); i += 4) if (px[i] < 0.85f || px[i + 1] < 0.85f || px[i + 2] < 0.85f) ++shadowed;
    }
    std::printf("contact-shadows %s %ux%u tier %s: depth_normals=%s contact_lights=%u%s\n",
                std::string(args[0]).c_str(), s.width, s.height, std::string(contact_shadows_tier_name(st.contact_shadows)).c_str(),
                st.depth_normals ? "on" : "off", st.contact_shadow_lights,
                debug ? (" shadowed_pixels=" + std::to_string(shadowed)).c_str() : "");
    if (!out_png.empty()) {
        assets::Image img;
        img.width = s.width; img.height = s.height;
        img.pixels = float_to_srgb_rgba(px, !debug);
        if (!platform::write_file(out_png, assets::encode_png(img))) { std::printf("cannot write %s\n", out_png.c_str()); return 1; }
        std::printf("wrote %s\n", out_png.c_str());
    }
    return 0;
}

bool probe_contact_shadows() {
    constexpr std::string_view kProbe = "contact-shadows";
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
    ContactShadowScene scene;
    if (!build_contact_shadow_scene(renderer, world, ContactShadowSceneKind::Contact, scene, error)) return probe_failed(kProbe, "scene: " + error);
    RenderSettings s = test_scene_settings();
    s.width = 240; s.height = 135; s.msaa = 1; s.post = false;
    s.debug_view = 21;
    s.depth_normals_prepass = true;
    s.contact_shadows = ContactShadowsTier::Medium;
    s.contact_shadows_temporal = false;
    std::vector<float> px;
    if (!renderer.render_to_float(world, s, px, error)) return probe_failed(kProbe, "medium frame: " + error);
    std::size_t dark = 0;
    for (std::size_t i = 0; i < px.size(); i += 4) if (px[i] < 0.5f) ++dark;
    const bool medium_ok = renderer.stats().depth_normals && renderer.stats().contact_shadows == ContactShadowsTier::Medium && dark > 10;
    s.depth_normals_prepass = false;
    s.contact_shadows = ContactShadowsTier::Off;
    if (!renderer.render_to_float(world, s, px, error)) return probe_failed(kProbe, "frame with contact shadows off: " + error);
    std::size_t dark_off = 0;
    for (std::uint32_t y = s.height / 2u; y < s.height; ++y)
        for (std::uint32_t x = 0; x < s.width; ++x)
            if (px[(static_cast<std::size_t>(y) * s.width + x) * 4u] < 0.99f) ++dark_off;
    const RenderStats& st = renderer.stats();
    if (!medium_ok) return probe_failed(kProbe, "the medium tier shaded " + std::to_string(dark) + " dark pixels (more than 10 expected) or ran without depth normals or its tier");
    if (dark_off != 0) return probe_failed(kProbe, std::to_string(dark_off) + " dark pixels in the lower half with contact shadows off");
    if (st.depth_normals || st.contact_shadows != ContactShadowsTier::Off || st.contact_shadow_lights != 0) return probe_failed(kProbe, "the frame with contact shadows off still ran depth normals, the pass or its lights");
    return true;
}
}  // namespace
}  // namespace jage::renderer

JAGE_COMMAND("contact-shadows", "renderer", "screen-space contact shadows acceptance scenes (ground foot contact, thin fin thickness rejection, local lights): renders stills, debug view 21, or measures 1080p GPU pass time per tier", "contact|thin-fin|local-lights [--tier off|medium|high] [--size WxH] [--frames N] [--debug] [--no-temporal] [--timing] [--out <png>]", &jage::renderer::cmd_contact_shadows, None,
             {.values = "tier size frames", .paths = "out", .flags = "debug no-temporal timing"});
JAGE_TEST_SCENE_PROBE("contact-shadows", "renderer", &jage::renderer::probe_contact_shadows);
