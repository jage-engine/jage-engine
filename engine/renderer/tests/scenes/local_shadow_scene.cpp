// source: own, manual 15 "Local light shadow scene"

// The local light shadows' acceptance scene and `jage local-shadows` (manual 15, "Local light shadows").
#include <algorithm>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
// A hall of pillars, crates and walls under 20 shadowed lamps of 500 lm and four spots on the back wall; a fixed camera above the floor.
struct LampHall {
    ecs::Entity camera, mover;
    schema::Vec3 mover_at{};
};

ecs::Entity place(ecs::World& w, const schema::Vec3& pos, const schema::Quat& rot, std::span<const ecs::TypeId> extra) {
    std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>()};
    types.insert(types.end(), extra.begin(), extra.end());
    const ecs::Entity e = w.create(types);
    scene::Transform* t = w.get<scene::Transform>(e);
    t->position = pos; t->rotation = rot;
    return e;
}

bool build_lamp_hall(Renderer& renderer, ecs::World& world, LampHall& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    const std::uint32_t cube = renderer.meshes().add_primitive("local-shadows/cube", make_cube(1));
    if (cube == 0) { error = "the hall's cube did not upload"; return false; }
    auto material = [&](const char* key, float red, float green, float blue, float smoothness) {
        GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = red; m.base_color[1] = green; m.base_color[2] = blue;
        m.smoothness = smoothness;
        return renderer.materials().add(key, m, "Lit", false, false);
    };
    const std::uint32_t stone = material("local-shadows/stone", 0.46f, 0.44f, 0.41f, 0.15f), wood = material("local-shadows/wood", 0.34f, 0.22f, 0.13f, 0.3f), plaster = material("local-shadows/plaster", 0.62f, 0.60f, 0.56f, 0.1f);
    std::uint64_t next_id = 581500;
    const ecs::TypeId mesh_types[] = {ecs::type_id<MeshRenderer>()};
    auto box = [&](const schema::Vec3& pos, const schema::Vec3& size, std::uint32_t mat) {
        const ecs::Entity e = place(world, pos, {}, mesh_types);
        world.get<scene::Transform>(e)->scale = size;
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, cube);
        renderer.bind_material(mr->material.id, mat);
        return e;
    };
    (void)box({0, -0.1f, -4}, {28, 0.2f, 30}, stone);
    (void)box({0, 2.5f, -19}, {28, 5, 0.4f}, plaster);
    (void)box({-14, 2.5f, -4}, {0.4f, 5, 30}, plaster);
    (void)box({14, 2.5f, -4}, {0.4f, 5, 30}, plaster);
    for (const float z : {-14.0f, -8.0f, -2.0f, 4.0f})
        for (const float x : {-8.0f, -2.6f, 2.6f, 8.0f}) (void)box({x, 2, z}, {0.5f, 4, 0.5f}, stone);
    const float crates[9][3] = {{-5.2f, -11, 1.0f}, {5.4f, -5, 0.8f}, {-0.4f, -6.2f, 0.6f}, {0.7f, 1.2f, 0.5f}, {-5.0f, 1.0f, 0.9f}, {5.0f, -12.5f, 0.7f}, {-10.5f, -5.5f, 1.2f}, {10.8f, 0.5f, 1.0f}, {0.2f, -15.6f, 0.9f}};
    for (const auto& c : crates) {
        const ecs::Entity e = box({c[0], c[2] / 2, c[1]}, {c[2], c[2], c[2]}, wood);
        if (!out.mover.valid()) { out.mover = e; out.mover_at = {c[0], c[2] / 2, c[1]}; }
        (void)box({c[0] + 0.12f * c[2], c[2] * 1.15f, c[1] - 0.1f * c[2]}, {c[2] * 0.6f, c[2] * 0.3f, c[2] * 0.6f}, wood);
    }
    for (const float x : {-6.0f, -3.0f, 3.0f, 6.2f}) (void)box({x, 0.6f, 7.8f}, {0.12f, 1.2f, 0.12f}, wood);
    const ecs::TypeId light_types[] = {ecs::type_id<Light>()};
    for (const float z : {-11.0f, -5.0f, 1.0f, 7.0f})
        for (const float x : {-10.8f, -5.3f, 0.0f, 5.3f, 10.8f}) {
            Light* l = world.get<Light>(place(world, {x, 1.9f, z}, {}, light_types));
            l->kind = LightKind::Point; l->unit = LightUnit::Lumen; l->intensity = 500; l->range = 5; l->color_temperature = 2700; l->shadows = true;
        }
    for (const float x : {-8.0f, -2.6f, 2.6f, 8.0f}) {
        Light* l = world.get<Light>(place(world, {x + 1.2f, 4.6f, -17}, quat_from_euler_degrees(-90, 0, 0), light_types));
        l->kind = LightKind::Spot; l->unit = LightUnit::Lumen; l->intensity = 2500; l->range = 9; l->spot_angle = 55; l->color_temperature = 4200; l->shadows = true;
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<Environment>()};
        Environment* env = world.get<Environment>(place(world, {}, {}, extra));
        env->ambient_mode = AmbientMode::Flat;
        const float a = 0.000005f;
        env->ambient_sky_color = {a, a, a * 1.05f, 1};
        env->reflection_intensity = 0.05f;
    }
    const ecs::TypeId camera_types[] = {ecs::type_id<Camera>()};
    out.camera = place(world, {0.6f, 3.6f, 11.5f}, quat_from_euler_degrees(-17, 0, 0), camera_types);
    Camera* cam = world.get<Camera>(out.camera);
    cam->fov = 60; cam->near_plane = 0.1f; cam->far_plane = 200; cam->msaa = 4; cam->main = true;
    cam->clear_flags = CameraClearFlags::SolidColor; cam->clear_color = {0, 0, 0, 1};
    cam->post_processing = true;
    cam->exposure_mode = ExposureMode::Fixed;
    cam->ev100 = 4;
    world.advance_tick();
    return true;
}

double median_of(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// What moves while the hall is measured: nothing, one crate every frame, or the camera walking down the hall.
enum class Motion : std::uint8_t { Standing, Crate, Walk };
const char* motion_name(Motion m) noexcept { return m == Motion::Standing ? "standing" : m == Motion::Crate ? "one crate moving" : "camera walking"; }

void move_hall(ecs::World& world, const LampHall& hall, Motion motion, std::uint32_t k) {
    if (motion == Motion::Standing) return;
    if (motion == Motion::Crate) {
        scene::Transform* t = world.get<scene::Transform>(hall.mover);
        t->position = {hall.mover_at.x + 0.002f * static_cast<float>(k % 50), hall.mover_at.y, hall.mover_at.z};
    } else {
        scene::Transform* t = world.get<scene::Transform>(hall.camera);
        t->position = {0.6f, 3.6f, 11.5f - 0.05f * static_cast<float>(k % 240)};
    }
    world.advance_tick();
}

struct Cost {
    double shadow_gpu = 0, shadow_gpu_max = 0, frame_gpu = 0, local_cpu = 0, local_cpu_max = 0, frame_cpu = 0, draws = 0, local_views = 0;
    std::uint32_t shadow_views = 0;
};

// The hall at one tier, `frames` frames after 8 warm ones: GPU times of the shadow passes and the frame, CPU times of the local shadows' work and the frame's recording.
bool measure_hall(r::Device& dev, const RenderSettings& s, Motion motion, std::uint32_t frames, Cost& out, std::string& error) {
    Renderer renderer(dev);
    if (!renderer.init(error)) return false;
    ecs::World world;
    LampHall hall;
    if (!build_lamp_hall(renderer, world, hall, error)) return false;
    r::TextureDesc td;
    td.width = s.width; td.height = s.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "local-shadows-timing-target";
    const r::TextureHandle target = dev.create_texture(td);
    rg::Graph graph(dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    const core::ProfilerConsumer profiling;
    std::vector<double> shadow, frame_gpu, local_cpu, frame_cpu;
    std::uint64_t draws = 0, local_views = 0;
    // a frame's GPU times arrive in a later frame's data (timed_frame): each measured frame waits there with its CPU times and counts
    struct Pending { double local_cpu = 0, frame_cpu = 0; std::uint32_t draws = 0, views = 0; };
    std::map<std::uint64_t, Pending> pending;
    bool ok = true;
    for (std::uint32_t k = 0; shadow.size() < frames && k < frames + 64 && ok; ++k) {
        move_hall(world, hall, motion, k);
        const core::Nanoseconds begin = core::now();
        dev.begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "local-shadows-timing-target");
        renderer.render(world, graph, id, s);
        graph.export_resource(id, r::ResourceState::Common);
        if (!graph.compile()) { error = "render graph did not compile"; ok = false; dev.end_frame(); break; }
        graph.execute();
        dev.end_frame();
        const core::Nanoseconds recorded = core::now();
        dev.wait_idle();
        const rg::FrameData& fd = graph.frame_data();
        if (k >= 8) {
            const std::int64_t grant = core::latest_value("local-shadows", false), digests = core::latest_value("local-shadow-digests", false);
            const RenderStats& st = renderer.stats();
            pending[fd.frame] = Pending{static_cast<double>(std::max<std::int64_t>(grant, 0) + std::max<std::int64_t>(digests, 0)) / 1e6, static_cast<double>(recorded - begin) / 1e6,
                                        st.shadow_draws, st.local_shadow_views_rendered + st.local_shadow_views_moving};
        }
        const auto it = pending.find(fd.timed_frame);
        if (fd.timed.empty() || it == pending.end()) continue;
        std::uint64_t sh = 0, all = 0;
        for (const rg::PassTime& p : fd.timed) {
            all += p.gpu_ns;
            if (p.name == "shadows" || p.name.starts_with("local-shadow")) sh += p.gpu_ns;
        }
        shadow.push_back(static_cast<double>(sh) / 1e6);
        frame_gpu.push_back(static_cast<double>(all) / 1e6);
        local_cpu.push_back(it->second.local_cpu);
        frame_cpu.push_back(it->second.frame_cpu);
        out.shadow_gpu_max = std::max(out.shadow_gpu_max, shadow.back());
        out.local_cpu_max = std::max(out.local_cpu_max, local_cpu.back());
        draws += it->second.draws;
        local_views += it->second.views;
        pending.erase(pending.begin(), std::next(it));
    }
    if (ok && shadow.size() < frames) { error = "the GPU timed " + std::to_string(shadow.size()) + " of " + std::to_string(frames) + " frames"; ok = false; }
    dev.wait_idle();
    graph.release();
    dev.destroy(target);
    out.shadow_gpu = median_of(shadow);
    out.frame_gpu = median_of(frame_gpu);
    out.local_cpu = median_of(local_cpu);
    out.frame_cpu = median_of(frame_cpu);
    out.draws = shadow.empty() ? 0.0 : static_cast<double>(draws) / static_cast<double>(shadow.size());
    out.local_views = shadow.empty() ? 0.0 : static_cast<double>(local_views) / static_cast<double>(shadow.size());
    out.shadow_views = renderer.stats().shadow_views;
    return ok;
}

RenderSettings tier_settings(std::string_view tier, std::uint32_t width, std::uint32_t height) {
    RenderSettings s;
    std::vector<std::string> issues;
    render_settings_from_json(quality_preset(tier), s, issues);
    s.width = width; s.height = height;
    s.render_scale = 1;
    return s;
}

int cmd_local_shadows(std::span<const std::string_view> args) {
    const auto usage = [] { std::printf("usage: jage local-shadows still|cost|measure [--size WxH] [--tier low|medium|high] [--frames N] [--move] [--walk] [--debug-view N] [--out <png>]\n"); };
    if (args.empty() || (args[0] != "still" && args[0] != "cost" && args[0] != "measure")) { usage(); return 2; }
    const bool still = args[0] == "still", measure = args[0] == "measure";
    std::uint32_t width = still ? 1280 : 1920, height = still ? 720 : 1080;
    std::string tier = "high", out;
    std::uint32_t frames = still ? 3 : 64;
    Motion motion = Motion::Standing;
    std::uint32_t debug_view = 0;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--size" && has) { if (std::sscanf(next.c_str(), "%ux%u", &width, &height) != 2 || width == 0 || height == 0) { usage(); return 2; } ++i; }
        else if (args[i] == "--tier" && has && !measure) { tier = next; ++i; }
        else if (args[i] == "--frames" && has) { frames = static_cast<std::uint32_t>(std::max(1, std::atoi(next.c_str()))); ++i; }
        else if (args[i] == "--out" && has && still) { out = next; ++i; }
        else if (args[i] == "--debug-view" && has && still) { debug_view = static_cast<std::uint32_t>(std::max(0, std::atoi(next.c_str()))); ++i; }
        else if (args[i] == "--move" && !measure) motion = Motion::Crate;
        else if (args[i] == "--walk" && !measure) motion = Motion::Walk;
        else { usage(); return 2; }
    }
    if (tier != "low" && tier != "medium" && tier != "high") { usage(); return 2; }
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("local-shadows: a native graphics device is required\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    std::string error;
    if (still) {
        RenderSettings s = tier_settings(tier, width, height);
        s.debug_view = debug_view;
        Renderer renderer(*dev);
        if (!renderer.init(error)) { std::printf("local-shadows: %s\n", error.c_str()); return 1; }
        ecs::World world;
        LampHall hall;
        if (!build_lamp_hall(renderer, world, hall, error)) { std::printf("local-shadows: %s\n", error.c_str()); return 1; }
        std::vector<std::uint8_t> px;
        for (std::uint32_t k = 0; k < frames; ++k) {
            move_hall(world, hall, motion, k);
            if (!renderer.render_to_image(world, s, px, error)) { std::printf("local-shadows: %s\n", error.c_str()); return 1; }
            const RenderStats& st = renderer.stats();
            std::printf("frame %u: %u lights, %u shadow views, %u local views drawn, %u moving-layer views drawn, %u shadow draws, %llu shadow triangles, %u folded\n", k + 1, st.lights, st.shadow_views, st.local_shadow_views_rendered,
                        st.local_shadow_views_moving, st.shadow_draws, static_cast<unsigned long long>(st.shadow_triangles), st.lights_folded);
        }
        if (!out.empty()) {
            assets::Image img;
            img.width = s.width; img.height = s.height; img.channels = 4; img.pixels = px;
            if (!platform::write_file(out, assets::encode_png(img))) { std::printf("cannot write %s\n", out.c_str()); return 1; }
            std::printf("wrote %s (%ux%u, tier %s)\n", out.c_str(), s.width, s.height, tier.c_str());
        }
        return 0;
    }
    const std::vector<std::string> tiers = measure ? std::vector<std::string>{"high", "medium", "low"} : std::vector<std::string>{tier};
    const std::vector<Motion> motions = measure ? std::vector<Motion>{Motion::Standing, Motion::Crate, Motion::Walk} : std::vector<Motion>{motion};
    if (measure) std::printf("local-shadows %ux%u, the median of %u frames after 8: tier | case | GPU ms shadow passes (largest) | GPU ms frame | CPU ms local shadows (largest) | CPU ms frame recording | local views drawn a frame (static and moving) | shadow draws a frame\n", width, height, frames);
    for (const std::string& t : tiers)
        for (const Motion m : motions) {
            Cost c;
            if (!measure_hall(*dev, tier_settings(t, width, height), m, frames, c, error)) { std::printf("local-shadows: %s\n", error.c_str()); return 1; }
            if (measure) std::printf("%s | %s | %.4f (%.4f) | %.4f | %.4f (%.4f) | %.4f | %.1f | %.1f\n", t.c_str(), motion_name(m), c.shadow_gpu, c.shadow_gpu_max, c.frame_gpu, c.local_cpu, c.local_cpu_max, c.frame_cpu, c.local_views, c.draws);
            else std::printf("local-shadows %ux%u tier %s %s: median over %u frames GPU ms: shadow passes %.4f (largest %.4f), frame %.4f; CPU ms: local shadows %.4f (largest %.4f), frame recording %.4f; %.1f shadow draws and %.1f local views drawn a frame, %u shadow views\n",
                             width, height, t.c_str(), motion_name(m), frames, c.shadow_gpu, c.shadow_gpu_max, c.frame_gpu, c.local_cpu, c.local_cpu_max, c.frame_cpu, c.draws, c.local_views, c.shadow_views);
        }
    return 0;
}
}  // namespace
}  // namespace jage::renderer

JAGE_COMMAND("local-shadows", "renderer", "the local light shadows' acceptance scene (a hall of pillars and crates under 20 shadowed lamps and four spots): a still from its fixed camera, the GPU and CPU cost per frame of one tier and case, or measure: every tier standing, with one crate moving and with the camera walking",
             "still|cost|measure [--size WxH] [--tier low|medium|high] [--frames N] [--move] [--walk] [--debug-view N] [--out <png>]", &jage::renderer::cmd_local_shadows, None,
             {.values = "size tier frames debug-view", .paths = "out", .flags = "move walk"});
