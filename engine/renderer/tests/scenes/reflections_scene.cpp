#include "jage/renderer/scene_clipmap_scene.hpp"
// source: own, manual 15 "Traced reflections"

// The traced reflections' scenes, `jage reflections` and the test-scene probe (manual 15, "Traced reflections").
#include "jage/renderer/reflections_scene.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <span>

#include "probe_failure.hpp"
#include "jage/test/rhi.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
ecs::Entity place(ecs::World& w, const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::span<const ecs::TypeId> extra) {
    std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>()};
    types.insert(types.end(), extra.begin(), extra.end());
    const ecs::Entity e = w.create(types);
    scene::Transform* t = w.get<scene::Transform>(e);
    t->position = pos; t->rotation = rot; t->scale = scale;
    return e;
}
double median_of(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}
}  // namespace

bool parse_reflection_scene_kind(std::string_view name, ReflectionSceneKind& out) noexcept {
    if (name == "hall") out = ReflectionSceneKind::Hall;
    else if (name == "room") out = ReflectionSceneKind::Room;
    else if (name == "street") out = ReflectionSceneKind::Street;
    else return false;
    return true;
}

RenderSettings reflection_scene_settings() {
    RenderSettings s = test_scene_settings();
    s.width = 480; s.height = 270; s.msaa = 1;
    s.scene_clipmap = SceneClipmapTier::High;
    s.ambient_occlusion = AmbientOcclusionForm::Off;
    s.reflections = ReflectionsTier::Full;
    return s;
}

bool build_reflection_scene(Renderer& renderer, ecs::World& world, ReflectionSceneKind kind, ReflectionScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    out = {};
    out.kind = kind;
    const std::uint32_t cube = renderer.meshes().add_primitive("reflections/cube", make_cube(1));
    const std::uint32_t ball = renderer.meshes().add_primitive("reflections/ball", make_sphere(0.5f, 48, 32));
    if (cube == 0 || ball == 0) { error = "the reflection scene's meshes did not upload"; return false; }
    auto material = [&](const std::string& key, float r_, float g_, float b_, float smoothness, float metallic = 0, float glow = 0) {
        GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = r_; m.base_color[1] = g_; m.base_color[2] = b_;
        m.smoothness = smoothness;
        m.metallic = metallic;
        m.emission_color[0] = r_ * glow; m.emission_color[1] = g_ * glow; m.emission_color[2] = b_ * glow;
        return renderer.materials().add("reflections/" + key, m, "Lit", false, false);
    };
    const std::uint32_t plaster = material("plaster", 0.62f, 0.60f, 0.55f, 0.1f), brick = material("brick", 0.45f, 0.22f, 0.15f, 0.15f);
    const std::uint32_t teal = material("teal", 0.08f, 0.45f, 0.48f, 0.3f), ochre = material("ochre", 0.75f, 0.48f, 0.08f, 0.3f);
    const std::uint32_t steel = material("steel", 0.75f, 0.76f, 0.78f, 0.97f, 1);
    GpuMaterial clear;
    clear.sampler = renderer.textures().sampler();
    clear.base_color[0] = clear.base_color[1] = clear.base_color[2] = 0.02f; clear.base_color[3] = 0.35f;
    clear.smoothness = 0.98f;
    const std::uint32_t glass = renderer.materials().add("reflections/glass", clear, "Lit", true, false);
    std::uint64_t next_id = 587000;
    auto shape = [&](const schema::Vec3& pos, const schema::Vec3& scale, std::uint32_t mat, std::uint32_t mesh) {
        const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = place(world, pos, {}, scale, extra);
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, mat);
        return e;
    };
    auto box = [&](const schema::Vec3& pos, const schema::Vec3& scale, std::uint32_t mat) { return shape(pos, scale, mat, cube); };
    auto lamp = [&](const schema::Vec3& pos, float lumen, float range) {
        const ecs::TypeId extra[] = {ecs::type_id<Light>()};
        const ecs::Entity e = place(world, pos, {}, {1, 1, 1}, extra);
        Light* l = world.get<Light>(e);
        l->kind = LightKind::Point; l->intensity = lumen; l->range = range; l->color = {1, 0.82f, 0.6f, 1};
    };
    float ev100 = 10, sun = 6000;
    switch (kind) {
        case ReflectionSceneKind::Hall: {
            const float smooth[4] = {1.0f, 0.85f, 0.7f, 0.5f};
            for (int i = 0; i < 4; ++i) box({-4.5f + 3.0f * static_cast<float>(i), -0.1f, 0}, {3, 0.2f, 24}, material("floor" + std::to_string(i), 0.12f, 0.12f, 0.13f, smooth[i]));
            box({0, 2, -8.15f}, {12, 4, 0.3f}, steel);
            box({-6.15f, 2, 0}, {0.3f, 4, 24}, plaster);
            box({6.15f, 2, 0}, {0.3f, 4, 24}, brick);
            for (int i = 0; i < 4; ++i) box({-4.5f + 3.0f * static_cast<float>(i), 0.75f, -5}, {0.8f, 1.5f, 0.8f}, i % 2 == 0 ? teal : ochre);
            // behind the camera at +5, over the metal wall's middle
            out.glow = box({0, 1.5f, 9}, {2, 2, 0.6f}, material("glow", 1.0f, 0.12f, 0.08f, 0.2f, 0, 0.12f));
            out.eye = {0, 1.6f, 5}; out.pitch = -8;
            break;
        }
        case ReflectionSceneKind::Room: {
            box({0, -0.1f, 0}, {6.5f, 0.2f, 5.5f}, material("room-floor", 0.2f, 0.19f, 0.18f, 0.95f));
            box({0, 3.125f, 0}, {6.5f, 0.25f, 5.5f}, plaster);
            box({-3.125f, 1.5f, 0}, {0.25f, 3, 5.5f}, plaster); box({3.125f, 1.5f, 0}, {0.25f, 3, 5.5f}, brick);
            box({0, 1.5f, -2.625f}, {6, 3, 0.25f}, plaster); box({0, 1.5f, 2.625f}, {6, 3, 0.25f}, plaster);
            (void)shape({-1, 0.6f, -1}, {1.2f, 1.2f, 1.2f}, steel, ball);
            (void)shape({1, 0.6f, -1}, {1.2f, 1.2f, 1.2f}, material("brushed", 0.75f, 0.76f, 0.78f, 0.6f, 1), ball);
            lamp({0, 2.5f, 0.5f}, 1800, 8);
            out.eye = {0, 1.5f, 2.2f}; out.pitch = -14;
            ev100 = 5; sun = 100000;
            break;
        }
        case ReflectionSceneKind::Street: {
            box({0, -0.1f, 0}, {80, 0.2f, 120}, material("wet", 0.05f, 0.05f, 0.055f, 0.93f));
            for (int i = 0; i < 6; ++i) {
                const float z = -34.0f + 11.0f * static_cast<float>(i), height = 7.0f + static_cast<float>((i * 5) % 4) * 2.5f;
                box({-9, height / 2, z}, {8, height, 9}, i % 2 == 0 ? brick : plaster);
                box({9, (height + 2) / 2, z + 3}, {8, height + 2, 9}, i % 2 == 0 ? plaster : brick);
                box({-4.6f, 1.6f, z}, {0.35f, 3.2f, 0.35f}, plaster);
                box({3.6f, 3.4f, z + 4}, {0.5f, 0.35f, 0.5f}, material("lantern", 1.0f, 0.72f, 0.4f, 0.2f, 0, 0.05f));
                box({3.6f, 1.6f, z + 4}, {0.1f, 3.2f, 0.1f}, steel);
                lamp({3.2f, 3.0f, z + 4}, 9000, 14);
            }
            box({0.8f, 0.75f, -6}, {1.8f, 1.1f, 4.2f}, teal);
            // a helmet with a visor beside the camera
            (void)shape({-1.7f, 1.55f, 12.2f}, {0.5f, 0.5f, 0.5f}, plaster, ball);
            (void)shape({-1.7f, 1.55f, 12.26f}, {0.56f, 0.5f, 0.56f}, glass, ball);
            out.eye = {-0.6f, 1.6f, 14}; out.pitch = -7;
            ev100 = 6; sun = 60;
            break;
        }
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<PlanarReflectionProbe>()};
        out.mirror = place(world, {0, 0, 0}, {}, {1, 1, 1}, extra);
        PlanarReflectionProbe* p = world.get<PlanarReflectionProbe>(out.mirror);
        p->size = kind == ReflectionSceneKind::Street ? schema::Vec3{12, 0.2f, 110} : kind == ReflectionSceneKind::Hall ? schema::Vec3{12, 0.2f, 24} : schema::Vec3{6.5f, 0.2f, 5.5f};
        p->blend_distance = 0.05f;
        p->intensity = 0;
        p->resolution = 2048;
    }
    out.pane = box({44, 1.4f, 40}, {1.6f, 1.6f, 0.05f}, glass);
    out.mover = box({40, 0.75f, 40}, {0.9f, 1.5f, 0.9f}, ochre);
    {
        const ecs::TypeId extra[] = {ecs::type_id<Light>()};
        out.sun = place(world, {0, 20, 0}, quat_from_euler_degrees(-52, 30, 0), {1, 1, 1}, extra);
        Light* l = world.get<Light>(out.sun);
        l->kind = LightKind::Directional; l->intensity = sun; l->shadows = true;
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<Environment>()};
        out.environment = place(world, {}, {}, {1, 1, 1}, extra);
        Environment* env = world.get<Environment>(out.environment);
        const std::uint64_t sky_id = next_id++;
        renderer.bind_skybox(sky_id, default_sky());
        env->skybox.id = sky_id;
        env->sun.id = out.sun.id();
        env->ambient_mode = AmbientMode::Skybox;
        env->ambient_intensity = env->reflection_intensity = kind == ReflectionSceneKind::Street ? 0.05f : 1.0f;
        env->dynamic_gi = true;
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<Camera>()};
        out.camera = place(world, out.eye, quat_from_euler_degrees(out.pitch, out.yaw, 0), {1, 1, 1}, extra);
        Camera* cam = world.get<Camera>(out.camera);
        cam->fov = 65; cam->near_plane = 0.05f; cam->far_plane = 400; cam->msaa = 1; cam->main = true;
        cam->post_processing = true;
        cam->exposure_mode = ExposureMode::Fixed;
        cam->ev100 = ev100;
    }
    world.advance_tick();
    return true;
}

void place_reflection_camera(ecs::World& world, const ReflectionScene& scene, float t) {
    scene::Transform* at = world.get<scene::Transform>(scene.camera);
    at->position = {scene.eye.x + 0.35f * t, scene.eye.y, scene.eye.z - t};
    at->rotation = quat_from_euler_degrees(scene.pitch, scene.yaw + 6.0f * t, 0);
    world.advance_tick();
}

void place_floor_mirror(ecs::World& world, const ReflectionScene& scene, RenderSettings& settings) {
    world.get<PlanarReflectionProbe>(scene.mirror)->intensity = 1;
    settings.reflection_probe_blending = settings.reflection_probe_box_projection = true;
    world.advance_tick();
}

bool measure_reflections(Renderer& renderer, ecs::World& world, const ReflectionScene& scene, const RenderSettings& settings, std::uint32_t frames, ReflectionCost& out, std::string& error) {
    r::Device& device = renderer.device();
    r::TextureDesc td;
    td.width = settings.width; td.height = settings.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "reflections-timing-target";
    const r::TextureHandle target = device.create_texture(td);
    if (!target.valid()) { error = "no timing target"; return false; }
    rg::Graph graph(device);
    graph.set_gpu_timing(rg::GpuTiming::On);
    graph.set_frame_timer(true);
    constexpr std::size_t kParts = 10;
    std::vector<double> parts[kParts];
    bool ok = true;
    const auto collect = [&](std::uint64_t frame, std::uint64_t ns) {
        if (ns && frame >= 40 && frame < frames + 40) parts[9].push_back(static_cast<double>(ns) / 1e6);
    };
    for (std::uint32_t k = 0; k < frames + 40 + device.frames_in_flight() && ok; ++k) {
        place_reflection_camera(world, scene, 0.02f * static_cast<float>(k));
        device.begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "reflections-timing-target");
        renderer.render(world, graph, id, settings);
        graph.export_resource(id, r::ResourceState::Common);
        ok = graph.compile();
        if (ok) graph.execute(); else error = "the render graph did not compile";
        device.end_frame();
        if (!ok) break;
        const auto& data = graph.frame_data();
        collect(data.gpu_frame, data.gpu_frame_ns);
        if (data.timed.empty() || data.timed_frame < 40 || data.timed_frame >= frames + 40) continue;
        double sums[kParts] = {};
        for (const rg::PassTime& p : data.timed) {
            const double ms = static_cast<double>(p.gpu_ns) / 1e6;
            sums[7] += ms;
            if (p.name == "reflections-trace") sums[0] += ms;
            else if (p.name == "reflections-reuse") sums[1] += ms;
            else if (p.name == "reflections-history") sums[2] += ms;
            else if (p.name.starts_with("lit-history")) sums[3] += ms;
            else if (p.name == "depth-normals") sums[4] += ms;
            else if (p.name.starts_with("depth-pyramid")) sums[5] += ms;
            else if (p.name.starts_with("forward")) sums[6] += ms;
            else if (p.name.starts_with("clipmap") || p.name.starts_with("scene-clipmap")) sums[8] += ms;
        }
        for (std::size_t i = 0; i < 9; ++i) parts[i].push_back(sums[i]);
    }
    device.wait_idle();
    for (const auto& t : graph.drain_frame_times()) collect(t.frame, t.ns);
    graph.release();
    device.destroy(target);
    const ReflectionStats& st = renderer.stats().reflections;
    out = {median_of(parts[0]), median_of(parts[1]), median_of(parts[2]), median_of(parts[3]), median_of(parts[4]), median_of(parts[5]), median_of(parts[8]), median_of(parts[6]), median_of(parts[7]), median_of(parts[9]), st.gpu_bytes, st.width, st.height, std::string(st.reason)};
    return ok;
}

namespace {
int cmd_reflections(std::span<const std::string_view> args) {
    ReflectionSceneKind kind;
    if (args.empty() || !parse_reflection_scene_kind(args[0], kind)) {
        std::printf("usage: jage reflections hall|room|street [--size WxH] [--tier off|half|full] [--no-world] [--planar] [--planar-size N] [--roughness R] [--view light|source|history] [--frames N] [--walk METRES] [--msaa N] [--cost] [--out <png>]\n");
        return 2;
    }
    RenderSettings s = reflection_scene_settings();
    std::uint32_t frames = 64;
    float walk = 0;
    bool cost = false, planar = false;
    std::string sheet;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--size" && has) { unsigned w = 0, h = 0; if (std::sscanf(next.c_str(), "%ux%u", &w, &h) != 2 || w == 0 || h == 0 || w > 16384 || h > 16384) { std::printf("--size takes WxH up to 16384x16384\n"); return 2; } s.width = w; s.height = h; ++i; }
        else if (args[i] == "--tier" && has) { if (!parse_reflections_tier(next, s.reflections)) { std::printf("unknown tier %s\n", next.c_str()); return 2; } ++i; }
        else if (args[i] == "--no-world") s.reflections_world = false;
        else if (args[i] == "--planar") planar = true;
        else if (args[i] == "--planar-size" && has) { planar = true; s.planar_probe_max_resolution = static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10)); ++i; }
        else if (args[i] == "--roughness" && has) { s.reflections_roughness = std::clamp(static_cast<float>(std::atof(next.c_str())), 0.0f, 1.0f); ++i; }
        else if (args[i] == "--view" && has) { s.debug_view = next == "light" ? kReflectionLightDebugView : next == "source" ? kReflectionSourceDebugView : next == "history" ? kReflectionHistoryDebugView : 0; if (s.debug_view == 0) { std::printf("--view takes light, source or history\n"); return 2; } ++i; }
        else if (args[i] == "--frames" && has) { frames = std::max(1u, static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10))); ++i; }
        else if (args[i] == "--walk" && has) { walk = static_cast<float>(std::atof(next.c_str())); ++i; }
        else if (args[i] == "--msaa" && has) { s.msaa = static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10)); ++i; }
        else if (args[i] == "--cost") cost = true;
        else if (args[i] == "--out" && has) { sheet = next; ++i; }
        else { std::printf("unknown option %s\n", std::string(args[i]).c_str()); return 2; }
    }
    std::unique_ptr<r::Device> dev = r::create_device({});
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("reflections: a native graphics device is required\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    std::string error;
    Renderer renderer(*dev);
    ecs::World world;
    ReflectionScene scene;
    std::uint32_t settled = 0;
    if (!renderer.init(error) || !build_reflection_scene(renderer, world, kind, scene, error) || !settle_clipmap(renderer, world, s, 900, settled, error)) { std::printf("reflections: %s\n", error.c_str()); return 1; }
    if (planar) place_floor_mirror(world, scene, s);
    if (cost) {
        ReflectionCost c;
        if (!measure_reflections(renderer, world, scene, s, frames, c, error)) { std::printf("reflections: %s\n", error.c_str()); return 1; }
        std::printf("reflections %s %ux%u %s (%s), a trace of %ux%u: median GPU ms over %u moving frames: trace %.3f, reuse %.3f, history %.3f, lit history %.3f, depth-normals %.3f, depth pyramid %.3f, clipmap %.3f, forward %.3f, passes %.3f, GPU frame %.3f; %llu bytes kept\n",
                    std::string(args[0]).c_str(), s.width, s.height, std::string(reflections_tier_name(s.reflections)).c_str(), c.reason.c_str(), c.width, c.height, frames, c.trace, c.reuse, c.history, c.capture, c.prepass, c.pyramid, c.cells,
                    c.forward, c.frame, c.span, static_cast<unsigned long long>(c.bytes));
        return 0;
    }
    std::vector<std::uint8_t> pixels;
    for (std::uint32_t k = 0; k < frames; ++k) {
        place_reflection_camera(world, scene, walk * static_cast<float>(k) / static_cast<float>(frames));
        if (!renderer.render_to_image(world, s, pixels, error)) { std::printf("reflections: %s\n", error.c_str()); return 1; }
    }
    const ReflectionStats& st = renderer.stats().reflections;
    std::printf("reflections %s %ux%u %s (%s): %u frames, a trace of %ux%u, history %s, %llu bytes kept\n", std::string(args[0]).c_str(), s.width, s.height, std::string(reflections_tier_name(st.tier)).c_str(),
                std::string(st.reason).c_str(), frames, st.width, st.height, st.history ? "read" : "none", static_cast<unsigned long long>(st.gpu_bytes));
    if (sheet.empty()) return 0;
    assets::Image img;
    img.width = s.width; img.height = s.height;
    img.pixels = std::move(pixels);
    if (!platform::write_file(sheet, assets::encode_png(img))) { std::printf("cannot write %s\n", sheet.c_str()); return 1; }
    std::printf("%s\n", sheet.c_str());
    return 0;
}

// The hall at 160x90: the traced frame runs its passes and differs from the frame without, which runs none.
bool probe_reflections() {
    constexpr const char* kProbe = "reflections";
    auto dev = test::try_create_native_device();
    if (!dev) {
        if (test::graphics_device_declared()) return probe_failed(kProbe, "could not start the declared graphics device");
        std::printf("%s: no graphics device declared, skipped\n", kProbe);
        return true;
    }
    const bool jobs_here = !jobs::started();
    if (jobs_here) jobs::start();
    struct JobsStop { bool on; ~JobsStop() { if (on) jobs::stop(); } } jobs_stop{jobs_here};
    std::string error;
    Renderer renderer(*dev);
    ecs::World world;
    ReflectionScene scene;
    if (!renderer.init(error) || !build_reflection_scene(renderer, world, ReflectionSceneKind::Hall, scene, error)) return probe_failed(kProbe, error);
    RenderSettings s = reflection_scene_settings();
    s.width = 160; s.height = 90; s.scene_clipmap = SceneClipmapTier::Low;
    std::vector<std::uint8_t> on, off;
    for (int k = 0; k < 4; ++k) if (!renderer.render_to_image(world, s, on, error)) return probe_failed(kProbe, error);
    const ReflectionStats st = renderer.stats().reflections;
    s.reflections = ReflectionsTier::Off;
    if (!renderer.render_to_image(world, s, off, error)) return probe_failed(kProbe, error);
    if (renderer.stats().depth_normals || renderer.stats().depth_pyramid) return probe_failed(kProbe, "the frame with the reflections off still ran the prepass or the depth pyramid");
    if (st.tier == ReflectionsTier::Off) { std::printf("%s: not on this device (%s)\n", kProbe, std::string(st.reason).c_str()); return on == off || probe_failed(kProbe, "the pictures differ without the method"); }
    return (st.history && on != off) || probe_failed(kProbe, "the traced frame is the frame without");
}
}  // namespace
}  // namespace jage::renderer

JAGE_COMMAND("reflections", "renderer", "the traced reflections' acceptance scenes (a hall of floor strips before a metal wall, a closed room with metal, a wet street): renders a still or a walk, the light, source and history views, or the GPU cost of each pass",
             "hall|room|street [--size WxH] [--tier off|half|full] [--no-world] [--planar] [--planar-size N] [--roughness R] [--view light|source|history] [--frames N] [--walk METRES] [--msaa N] [--cost] [--out <png>]", &jage::renderer::cmd_reflections, None,
             {.values = "size tier planar-size roughness view frames walk msaa", .paths = "out", .flags = "no-world planar cost"});
JAGE_TEST_SCENE_PROBE("reflections", "renderer", &jage::renderer::probe_reflections);
