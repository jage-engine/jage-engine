// source: own, manual 15 "Lights in the fog"

// The lamps in the fog: acceptance scenes, `jage fog-lights` and the probe (manual 15, "Lights in the fog").
#include "fog_lights_scene.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <span>
#include <vector>

#include "probe_failure.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

bool build_fog_light_scene(Renderer& renderer, ecs::World& world, FogLightScene kind, FogLightStage& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    const std::uint32_t cube = renderer.meshes().add_primitive("fog-lights/cube", make_cube(1));
    if (cube == 0) { error = "the scene's cube did not upload"; return false; }
    GpuMaterial m;
    m.sampler = renderer.textures().sampler();
    m.base_color[0] = 0.42f; m.base_color[1] = 0.41f; m.base_color[2] = 0.40f;
    m.smoothness = 0.2f;
    const std::uint32_t stone = renderer.materials().add("fog-lights/stone", m, "Lit", false, false);
    std::uint64_t next_id = 3270500;
    const auto place = [&](const schema::Vec3& at, const schema::Quat& turn, ecs::TypeId type) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), type};
        const ecs::Entity e = world.create(types);
        scene::Transform* t = world.get<scene::Transform>(e);
        t->position = at; t->rotation = turn;
        return e;
    };
    const auto box = [&](const schema::Vec3& at, const schema::Vec3& size) {
        const ecs::Entity e = place(at, {}, ecs::type_id<MeshRenderer>());
        world.get<scene::Transform>(e)->scale = size;
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, cube);
        renderer.bind_material(mr->material.id, stone);
        return e;
    };
    const auto lamp = [&](LightKind what, const schema::Vec3& at, const schema::Quat& turn, float lumen, float range, float kelvin) {
        const ecs::Entity e = place(at, turn, ecs::type_id<Light>());
        Light* l = world.get<Light>(e);
        l->kind = what; l->unit = LightUnit::Lumen; l->intensity = lumen; l->range = range; l->color_temperature = kelvin; l->shadows = true;
        return e;
    };
    out.environment = place({}, {}, ecs::type_id<Environment>());
    Environment* env = world.get<Environment>(out.environment);
    env->ambient_mode = AmbientMode::Flat;
    env->ambient_sky_color = {0, 0, 0, 1};
    env->reflection_intensity = 0;
    env->fog = true;
    env->fog_mode = FogMode::Exponential;
    env->fog_color = {0, 0, 0, 1};
    env->fog_density = 0.05f;
    out.camera = place(kind == FogLightScene::Wall ? schema::Vec3{0, 0, 0} : schema::Vec3{0, 1.7f, 0}, {}, ecs::type_id<Camera>());
    Camera* cam = world.get<Camera>(out.camera);
    cam->fov = 60; cam->near_plane = 0.1f; cam->far_plane = 300; cam->msaa = 1; cam->main = true;
    cam->clear_flags = CameraClearFlags::SolidColor; cam->clear_color = {0, 0, 0, 1};
    cam->post_processing = kind != FogLightScene::Wall;
    cam->exposure_mode = ExposureMode::Fixed;
    cam->ev100 = kind == FogLightScene::Wall ? 5.0f : 2.5f;
    if (kind == FogLightScene::Wall) {
        out.lamp = lamp(LightKind::Spot, {-6, 0, -10}, quat_from_euler_degrees(0, -90, 0), 4000, 16, 0);
        world.get<Light>(out.lamp)->spot_angle = 24;
        out.wall = box({0, 0, -10}, {0.4f, 5, 5});
    } else if (kind == FogLightScene::Street) {
        // dusk: a cold sky at the street's end, thirty small warm lamps between the houses, eight of them with shadows
        const float dusk = 1.0f / 5800.0f;  // the daylight colours at the camera's night exposure
        cam->clear_color = {0.30f * dusk, 0.42f * dusk, 0.55f * dusk, 1};
        env->ambient_sky_color = {0.05f * dusk, 0.07f * dusk, 0.10f * dusk, 1};
        env->fog_color = {0.10f * dusk, 0.14f * dusk, 0.19f * dusk, 1};
        env->fog_density = 0.03f;
        (void)box({0, -0.1f, -40}, {30, 0.2f, 100});
        for (int i = 0; i < 6; ++i) for (const float side : {-1.0f, 1.0f}) (void)box({side * 9.5f, 6, -6.0f - 14.0f * static_cast<float>(i)}, {6, 12.0f + static_cast<float>(i % 3) * 2.0f, 13});
        for (int i = 0; i < 8; ++i) {
            // over a door or on a post by turns, a crate or a car in the light
            const float side = i % 2 == 0 ? -1.0f : 1.0f, z = -6.0f - 6.0f * static_cast<float>(i);
            const ecs::Entity e = i % 4 < 2 ? lamp(LightKind::Point, {side * 5.6f, 2.4f, z}, {}, 900, 9, 2100) : lamp(LightKind::Spot, {side * 4.2f, 4.6f, z}, quat_from_euler_degrees(-90, 0, 0), 2600, 12, 2300);
            if (i % 4 >= 2) world.get<Light>(e)->spot_angle = 100;
            const ecs::Entity stands = box({side * 4.1f, 0.6f, z - 1.2f}, i % 3 == 0 ? schema::Vec3{1.9f, 1.2f, 4.2f} : schema::Vec3{1, 1.2f, 1});
            if (i == 0) { out.lamp = e; out.wall = stands; }
        }
        // the strings of small lamps across the street
        for (int i = 0; i < 22; ++i) {
            const float along = static_cast<float>(i % 11) / 10.0f * 2.0f - 1.0f;
            const ecs::Entity e = lamp(LightKind::Point, {along * 6.0f, 5.2f + 1.6f * along * along, i < 11 ? -12.0f : -26.0f}, {}, 130, 5, 2000);
            world.get<Light>(e)->shadows = false;
        }
    } else {
        // the flashlight in the hand: below and beside the eye, along the view
        out.lamp = lamp(LightKind::Spot, {0.25f, 1.45f, -0.1f}, {}, 12000, 40, 5600);
        world.get<Light>(out.lamp)->spot_angle = 38;
        world.get<Light>(out.lamp)->spot_blend = 0.6f;
        (void)box({0, -0.1f, -40}, {60, 0.2f, 100});
        if (kind == FogLightScene::Corridor) {
            (void)box({-2.2f, 1.6f, -40}, {0.4f, 3.4f, 90});
            (void)box({2.2f, 1.6f, -3}, {0.4f, 3.4f, 12});
            (void)box({2.2f, 1.6f, -48}, {0.4f, 3.4f, 74});
            (void)box({0, 3.3f, -40}, {4.8f, 0.2f, 90});
            out.wall = box({-1.2f, 1.6f, -14}, {1.8f, 3.4f, 0.3f});
            for (int i = 0; i < 10; ++i) (void)lamp(LightKind::Point, {i % 2 == 0 ? -1.2f : 1.2f, 2.9f, -4.0f - 6.0f * static_cast<float>(i)}, {}, 500, 7, 4000);
            // a lamp outside shines in through the gap of the right wall, -9 to -11
            const ecs::Entity outside = lamp(LightKind::Spot, {8, 3.0f, -10}, quat_from_euler_degrees(-14, 90, 0), 30000, 24, 7500);
            world.get<Light>(outside)->spot_angle = 30;
        } else {
            for (int i = 0; i < 6; ++i) {
                const float x = i % 2 == 0 ? -5.0f : 5.0f, z = -8.0f - 7.0f * static_cast<float>(i);
                (void)box({x, 2.0f, z}, {0.15f, 4, 0.15f});
                const ecs::Entity e = lamp(LightKind::Spot, {x * 0.9f, 4.1f, z}, quat_from_euler_degrees(-90, 0, 0), 3000, 14, 2900);
                world.get<Light>(e)->spot_angle = 95;
            }
            out.wall = box({1.8f, 1, -12}, {1.6f, 2, 1.6f});
        }
    }
    world.advance_tick();
    return true;
}

namespace {
double median_of(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

struct FogCost { double pass = 0, opaque = 0, frame = 0; };
// The GPU medians of `frames` frames after 16: the fog lights' pass, the forward passes that read them and the frame.
bool measure(r::Device& dev, const RenderSettings& s, FogLightScene kind, bool walk, std::uint32_t frames, FogCost& out, std::string& error) {
    Renderer renderer(dev);
    if (!renderer.init(error)) return false;
    ecs::World world;
    FogLightStage stage;
    if (!build_fog_light_scene(renderer, world, kind, stage, error)) return false;
    r::TextureDesc td;
    td.width = s.width; td.height = s.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "fog-lights-timing-target";
    const r::TextureHandle target = dev.create_texture(td);
    rg::Graph graph(dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    std::vector<double> pass, opaque, frame;
    bool ok = true;
    for (std::uint32_t k = 0; pass.size() < frames && k < frames + 80 && ok; ++k) {
        if (walk) {
            const float z = -0.03f * static_cast<float>(k % 300);
            world.get<scene::Transform>(stage.camera)->position.z = z;
            world.get<scene::Transform>(stage.lamp)->position.z = z - 0.1f;
            world.advance_tick();
        }
        dev.begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "fog-lights-timing-target");
        renderer.render(world, graph, id, s);
        graph.export_resource(id, r::ResourceState::Common);
        if (!graph.compile()) { error = "render graph did not compile"; ok = false; dev.end_frame(); break; }
        graph.execute();
        dev.end_frame();
        dev.wait_idle();
        const rg::FrameData& fd = graph.frame_data();
        if (k < 16 || fd.timed.empty()) continue;
        std::uint64_t fog = 0, forward = 0, all = 0;
        for (const rg::PassTime& p : fd.timed) {
            all += p.gpu_ns;
            if (p.name == "fog-lights") fog += p.gpu_ns;
            if (p.name.starts_with("forward")) forward += p.gpu_ns;
        }
        pass.push_back(static_cast<double>(fog) / 1e6);
        opaque.push_back(static_cast<double>(forward) / 1e6);
        frame.push_back(static_cast<double>(all) / 1e6);
    }
    dev.wait_idle();
    graph.release();
    dev.destroy(target);
    if (ok && pass.size() < frames) { error = "the GPU timed " + std::to_string(pass.size()) + " of " + std::to_string(frames) + " frames"; ok = false; }
    out = {median_of(pass), median_of(opaque), median_of(frame)};
    return ok;
}

int cmd_fog_lights(std::span<const std::string_view> args) {
    const auto usage = [] { std::printf("usage: jage fog-lights still|cost [--scene wall|corridor|yard|street] [--size WxH] [--tier low|medium|high] [--frames N] [--walk] [--off] [--out <png>]\n"); return 2; };
    if (args.empty() || (args[0] != "still" && args[0] != "cost")) return usage();
    const bool still = args[0] == "still";
    std::uint32_t width = still ? 1280 : 1920, height = still ? 720 : 1080, frames = still ? 24 : 120;
    std::string tier, out;
    FogLightScene kind = FogLightScene::Corridor;
    bool walk = false, off = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--size" && has) { if (std::sscanf(next.c_str(), "%ux%u", &width, &height) != 2 || width == 0 || height == 0) return usage(); ++i; }
        else if (args[i] == "--scene" && has) {
            if (next != "wall" && next != "corridor" && next != "yard" && next != "street") return usage();
            kind = next == "wall" ? FogLightScene::Wall : next == "yard" ? FogLightScene::Yard : next == "street" ? FogLightScene::Street : FogLightScene::Corridor;
            ++i;
        }
        else if (args[i] == "--tier" && has) { if (next != "low" && next != "medium" && next != "high") return usage(); tier = next; ++i; }
        else if (args[i] == "--frames" && has) { frames = static_cast<std::uint32_t>(std::max(1, std::atoi(next.c_str()))); ++i; }
        else if (args[i] == "--walk" && !still) walk = true;
        else if (args[i] == "--off" && still) off = true;
        else if (args[i] == "--out" && has && still) { out = next; ++i; }
        else return usage();
    }
    const auto fail = [](const std::string& why) { std::printf("fog-lights: %s\n", why.c_str()); return 1; };
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return fail("a native graphics device is required");
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    const auto settings_of = [&](std::string_view name) {
        RenderSettings s;
        std::vector<std::string> issues;
        render_settings_from_json(quality_preset(name), s, issues);
        s.width = width; s.height = height;
        s.render_scale = 1;
        return s;
    };
    std::string error;
    if (still) {
        RenderSettings s = settings_of(tier.empty() ? "high" : tier);
        s.fog_lights = off ? FogLightsMode::Off : FogLightsMode::On;
        Renderer renderer(*dev);
        if (!renderer.init(error)) return fail(error);
        ecs::World world;
        FogLightStage stage;
        if (!build_fog_light_scene(renderer, world, kind, stage, error)) return fail(error);
        assets::Image img;
        img.width = s.width; img.height = s.height; img.channels = 4;
        for (std::uint32_t k = 0; k < frames; ++k) if (!renderer.render_to_image(world, s, img.pixels, error)) return fail(error);
        const RenderStats& st = renderer.stats();
        std::printf("fog-lights: %ux%ux%u froxels, %u lights, %u of the lamps at rest\n", st.fog_lights.width, st.fog_lights.height, st.fog_lights.slices, st.lights, st.fog_lights_standing);
        if (!out.empty()) {
            if (!platform::write_file(out, assets::encode_png(img))) return fail("cannot write " + out);
            std::printf("wrote %s (%ux%u)\n", out.c_str(), s.width, s.height);
        }
        return 0;
    }
    const std::vector<std::string> tiers = tier.empty() ? std::vector<std::string>{"high", "medium", "low"} : std::vector<std::string>{tier};
    std::printf("fog-lights %ux%u, GPU ms, the median of %u frames after 16: tier | fog-lights pass | forward passes | forward passes switched off | frame | frame switched off\n", width, height, frames);
    for (const std::string& t : tiers) {
        RenderSettings s = settings_of(t);
        FogCost on, without;
        s.fog_lights = FogLightsMode::On;
        if (!measure(*dev, s, kind, walk, frames, on, error)) return fail(error);
        s.fog_lights = FogLightsMode::Off;
        if (!measure(*dev, s, kind, walk, frames, without, error)) return fail(error);
        std::printf("%s | %.4f | %.4f | %.4f | %.4f | %.4f\n", t.c_str(), on.pass, on.opaque, without.opaque, on.frame, without.frame);
    }
    return 0;
}

bool probe_fog_lights() {
    constexpr std::string_view kProbe = "fog-lights";
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null || !fog_lights_capable(*dev)) {
        const FogLightsGrid high = fog_lights_grid(2);
        if (high.froxels() != 128u * 72u * 64u || fog_lights_grid(0).slices != 0 || fog_lights_limit(1) != 4) return probe_failed(kProbe, "the tiers' grids or lamp limits");
        return true;
    }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    std::string error;
    Renderer renderer(*dev);
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    FogLightStage stage;
    if (!build_fog_light_scene(renderer, world, FogLightScene::Wall, stage, error)) return probe_failed(kProbe, "scene: " + error);
    RenderSettings s = test_scene_settings();
    s.width = 192; s.height = 108; s.msaa = 1; s.post = false; s.fog_lights = FogLightsMode::On;
    std::vector<float> px;
    if (!renderer.render_to_float(world, s, px, error)) return probe_failed(kProbe, "frame: " + error);
    // 3 m before the wall and 3 m behind it on the spot's axis
    const std::size_t row = static_cast<std::size_t>(s.height / 2) * s.width;
    const float before = px[(row + s.width / 2 - 28) * 4 + 1], behind = px[(row + s.width / 2 + 28) * 4 + 1];
    if (renderer.stats().fog_lights.slices != 64 || !(before > 0.0005f) || !(behind < 0.02f * before))
        return probe_failed(kProbe, "the beam holds " + std::to_string(before) + " before the wall and " + std::to_string(behind) + " behind it");
    return true;
}
}  // namespace
}  // namespace jage::renderer

JAGE_COMMAND("fog-lights", "renderer", "the lamps in the fog (manual 15): a still of an acceptance scene (a spot against a wall, a corridor of lamps with the player's flashlight, a yard at night, a street at dusk with thirty lamps, eight of them with shadows), or the GPU cost per tier with the switch on and off",
             "still|cost [--scene wall|corridor|yard|street] [--size WxH] [--tier low|medium|high] [--frames N] [--walk] [--off] [--out <png>]", &jage::renderer::cmd_fog_lights, None,
             {.values = "scene size tier frames", .paths = "out", .flags = "walk off"});
JAGE_TEST_SCENE_PROBE("fog-lights", "renderer", &jage::renderer::probe_fog_lights);
