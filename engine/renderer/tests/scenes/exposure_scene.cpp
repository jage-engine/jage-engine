#include "jage/renderer/exposure_scene.hpp"
// source: reed2013, w3c2026, own, manual 15 "Exposure acceptance scenes"

// The exposure acceptance scenes, their camera paths, the walk that measures them, `jage exposure` and the test-scene probes.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/exposure.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/core/detmath.hpp"
#include "probe_failure.hpp"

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

// a leaf card's alpha: round blobs on a 4x4 grid, about half the texels open
std::vector<std::uint8_t> leaf_texture(std::uint32_t size) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(size) * size * 4);
    for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = 0; x < size; ++x) {
        const double u = (static_cast<double>(x) + 0.5) / size * 4.0, v = (static_cast<double>(y) + 0.5) / size * 4.0;
        const double fu = u - std::floor(u) - 0.5, fv = v - std::floor(v) - 0.5;
        const bool leaf = fu * fu + fv * fv < 0.16 + 0.04 * core::detmath::sin(std::floor(u) * 3.1 + std::floor(v) * 1.7);
        std::uint8_t* p = &px[(static_cast<std::size_t>(y) * size + x) * 4];
        p[0] = 70; p[1] = 120; p[2] = 40; p[3] = leaf ? 255 : 0;
    }
    return px;
}

std::uint32_t next_random(std::uint32_t& state) { state = state * 1664525u + 1013904223u; return state >> 8; }
float unit_random(std::uint32_t& state) { return static_cast<float>(next_random(state) & 0xFFFFu) / 65535.0f; }

double smooth(double a, double b, double t) {
    const double x = std::clamp((t - a) / (b - a), 0.0, 1.0);
    return x * x * (3.0 - 2.0 * x);
}
}  // namespace

double exposure_path_seconds(ExposureSceneKind kind) noexcept { return kind == ExposureSceneKind::Interior ? 16.0 : 6.0; }

bool exposure_path_inside(ExposureSceneKind kind, double seconds) noexcept {
    if (kind == ExposureSceneKind::Forest) return true;
    return seconds < 4.0 || seconds >= 11.0;
}

void place_exposure_camera(ecs::World& world, const ExposureScene& scene, double t) {
    scene::Transform* tr = world.get<scene::Transform>(scene.camera);
    if (tr == nullptr) return;
    if (scene.kind == ExposureSceneKind::Forest) {
        tr->position = {0, 1.7f, 0};
        tr->rotation = quat_from_euler_degrees(-14, static_cast<float>(10.0 * t), 0);
        return;
    }
    // 0-3 s in the room facing the door, 3-5 s out through it, 5-9 s outside, 9-10 s turning, 10-12 s back in, 12-16 s facing the back wall
    double z = -5.0, yaw = 180.0;
    if (t >= 3.0) z = -5.0 + 11.0 * smooth(3.0, 5.0, t);
    if (t >= 9.0) yaw = 180.0 - 180.0 * smooth(9.0, 10.0, t);
    if (t >= 10.0) z = 6.0 - 9.0 * smooth(10.0, 12.0, t);
    tr->position = {0, 1.6f, static_cast<float>(z)};
    tr->rotation = quat_from_euler_degrees(-4, static_cast<float>(yaw), 0);
}

bool build_exposure_scene(Renderer& renderer, ecs::World& world, ExposureSceneKind kind, ExposureScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    out = ExposureScene{};
    out.kind = kind;
    const std::uint32_t cube = renderer.meshes().add_primitive("exposure/cube", make_cube(1));
    const std::uint32_t ground = renderer.meshes().add_primitive("exposure/ground", make_plane(400, 8));
    const std::uint32_t card = renderer.meshes().add_primitive("exposure/card", make_plane(2, 1));
    if (cube == 0 || ground == 0 || card == 0) { error = "exposure scene meshes did not upload"; return false; }
    const std::vector<std::uint8_t> leaves = leaf_texture(64);
    const std::uint32_t leaf_tex = renderer.textures().add_rgba8("exposure/leaves", 64, 64, leaves, true);
    auto material = [&](const char* key, float r_, float g_, float b_, float smoothness, std::uint32_t flags, std::uint32_t map) {
        GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = r_; m.base_color[1] = g_; m.base_color[2] = b_;
        m.smoothness = smoothness; m.flags = flags; m.base_map = map;
        return renderer.materials().add(key, m, "Lit", false, (flags & kDoubleSided) != 0);
    };
    const std::uint32_t wood = material("exposure/wood", 0.12f, 0.07f, 0.04f, 0.35f, 0, 0);
    const std::uint32_t floor_wood = material("exposure/floor", 0.09f, 0.055f, 0.03f, 0.3f, 0, 0);
    const std::uint32_t plaster = material("exposure/ceiling", 0.25f, 0.23f, 0.2f, 0.1f, 0, 0);
    const std::uint32_t grass = material("exposure/grass", 0.22f, 0.25f, 0.16f, 0.15f, 0, 0);
    const std::uint32_t stone = material("exposure/stone", 0.35f, 0.33f, 0.3f, 0.2f, 0, 0);
    const std::uint32_t bark = material("exposure/bark", 0.08f, 0.06f, 0.04f, 0.1f, 0, 0);
    const std::uint32_t leaf = material("exposure/leaf", 1, 1, 1, 0.25f, kAlphaClip | kDoubleSided, leaf_tex);
    std::uint64_t next_id = 582000;
    auto solid = [&](const schema::Vec3& pos, const schema::Vec3& scale, std::uint32_t mesh, std::uint32_t mat, const schema::Quat& rot = {}) {
        const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = place(world, pos, rot, scale, extra);
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, mat);
        return e;
    };
    (void)solid({0, 0, 0}, {1, 1, 1}, ground, grass);
    // the sun: 100000 lux, 40 degrees up, from the door's side
    {
        const ecs::TypeId extra[] = {ecs::type_id<Light>()};
        out.sun = place(world, {0, 20, 0}, kind == ExposureSceneKind::Interior ? quat_from_euler_degrees(-40, 20, 0) : quat_from_euler_degrees(-55, 35, 0), {1, 1, 1}, extra);
        Light* sun = world.get<Light>(out.sun);
        sun->kind = LightKind::Directional; sun->intensity = 100000; sun->color = {1, 0.96f, 0.9f, 1}; sun->shadows = true;
    }
    if (kind == ExposureSceneKind::Interior) {
        // the room: 8 x 6 x 3 m inside, walls 0.3 m, a door 1.4 x 2.2 m in the front wall (z = 0) and a window 1.5 x 1 m on the right
        (void)solid({0, 0.02f, -3}, {8.6f, 0.04f, 6.6f}, cube, floor_wood);
        (void)solid({0, 3.15f, -3}, {8.6f, 0.3f, 6.6f}, cube, plaster);
        (void)solid({0, 1.5f, -6.15f}, {8.6f, 3, 0.3f}, cube, wood);
        (void)solid({-4.15f, 1.5f, -3}, {0.3f, 3, 6.6f}, cube, wood);
        (void)solid({4.15f, 0.5f, -3}, {0.3f, 1, 6.6f}, cube, wood);
        (void)solid({4.15f, 2.5f, -3}, {0.3f, 1, 6.6f}, cube, wood);
        (void)solid({4.15f, 1.5f, -5.15f}, {0.3f, 1, 2.3f}, cube, wood);
        (void)solid({4.15f, 1.5f, -1.1f}, {0.3f, 1, 2.8f}, cube, wood);
        (void)solid({-2.5f, 1.5f, 0.15f}, {3.6f, 3, 0.3f}, cube, wood);
        (void)solid({2.5f, 1.5f, 0.15f}, {3.6f, 3, 0.3f}, cube, wood);
        (void)solid({0, 2.6f, 0.15f}, {1.4f, 0.8f, 0.3f}, cube, wood);
        (void)solid({-2, 0.4f, -4}, {1.6f, 0.8f, 0.9f}, cube, wood);
        (void)solid({2.6f, 0.5f, -5.3f}, {1.2f, 1, 0.8f}, cube, wood);
        // the exterior: a stone wall and blocks in the sun
        for (int i = 0; i < 6; ++i) (void)solid({-15.0f + 6.0f * static_cast<float>(i), 1.5f, 18}, {4, 3, 2}, cube, stone);
        // 16 lamps of 200 lm under the ceiling, 2700 K
        const ecs::TypeId extra[] = {ecs::type_id<Light>()};
        for (int i = 0; i < 16; ++i) {
            const ecs::Entity e = place(world, {-3.0f + 2.0f * static_cast<float>(i % 4), 2.6f, -5.2f + 1.4f * static_cast<float>(i / 4)}, {}, {1, 1, 1}, extra);
            Light* l = world.get<Light>(e);
            l->kind = LightKind::Point; l->unit = LightUnit::Lumen; l->intensity = 200; l->range = 5; l->color_temperature = 2700; l->shadows = false;
            out.lamps.push_back(e);
        }
    } else {
        std::uint32_t seed = 582u;
        for (int i = 0; i < 40; ++i) {
            const float x = (unit_random(seed) - 0.5f) * 50.0f, z = (unit_random(seed) - 0.5f) * 50.0f - 10.0f;
            (void)solid({x, 4.5f, z}, {0.4f, 9, 0.4f}, cube, bark);
        }
        for (int i = 0; i < 420; ++i) {
            const float x = (unit_random(seed) - 0.5f) * 44.0f, z = (unit_random(seed) - 0.5f) * 44.0f - 10.0f, y = 5.0f + unit_random(seed) * 4.0f;
            const float pitch = (unit_random(seed) - 0.5f) * 60.0f, yaw = unit_random(seed) * 360.0f;
            (void)solid({x, y, z}, {1, 1, 1}, card, leaf, quat_from_euler_degrees(pitch, yaw, 0));
        }
    }
    // the environment: the physical sky; a flat ambient stands in for the sky light's occlusion
    {
        const std::uint64_t sky_id = next_id++;
        renderer.bind_skybox(sky_id, default_sky());
        const ecs::TypeId extra[] = {ecs::type_id<Environment>()};
        out.environment = place(world, {}, {}, {1, 1, 1}, extra);
        Environment* env = world.get<Environment>(out.environment);
        env->skybox.id = sky_id;
        env->sun.id = out.sun.id();
        env->ambient_mode = AmbientMode::Flat;
        const float a = kind == ExposureSceneKind::Interior ? 0.0003f : 0.02f;
        env->ambient_sky_color = {a, a * 1.05f, a * 1.15f, 1};
        env->reflection_intensity = kind == ExposureSceneKind::Interior ? 0.02f : 0.3f;
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<Camera>()};
        out.camera = place(world, {0, 1.6f, -5}, {}, {1, 1, 1}, extra);
        Camera* cam = world.get<Camera>(out.camera);
        cam->fov = 60; cam->near_plane = 0.1f; cam->far_plane = 600; cam->msaa = 4; cam->main = true;
        cam->post_processing = true;
        cam->exposure_mode = ExposureMode::Auto;
    }
    place_exposure_camera(world, out, 0);
    world.advance_tick();
    return true;
}

bool run_exposure_walk(r::Device& device, const ExposureWalkOptions& o, ExposureWalk& out, std::string& error) {
    out = ExposureWalk{};
    Renderer renderer(device);
    if (!renderer.init(error)) return false;
    ecs::World world;
    ExposureScene scene;
    if (!build_exposure_scene(renderer, world, o.kind, scene, error)) return false;
    const RenderSettings& s = o.settings;
    const std::uint32_t frames = o.frames != 0 ? o.frames : static_cast<std::uint32_t>(exposure_path_seconds(o.kind) * o.fps);
    out.kept.resize(o.keep.size());
    std::vector<float> pixels;
    r::TextureHandle target;
    std::unique_ptr<rg::Graph> graph;
    if (o.timing) {
        r::TextureDesc td;
        td.width = s.width; td.height = s.height;
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "exposure-walk-target";
        target = device.create_texture(td);
        graph = std::make_unique<rg::Graph>(device);
        graph->set_gpu_timing(rg::GpuTiming::On);
    }
    for (std::uint32_t f = 0; f < frames; ++f) {
        const double t = static_cast<double>(f) / o.fps;
        place_exposure_camera(world, scene, t);
        world.advance_tick();
        RenderSettings fs = s;
        fs.time_seconds = t;
        fs.post_time = static_cast<float>(t);
        ExposureWalkFrame wf;
        wf.seconds = t;
        wf.inside = exposure_path_inside(o.kind, t);
        const auto t0 = std::chrono::steady_clock::now();
        if (o.timing) {
            device.begin_frame();
            graph->begin();
            const rg::TextureId id = graph->import_texture(target, r::ResourceState::Common, "exposure-walk-target");
            renderer.render(world, *graph, id, fs);
            graph->export_resource(id, r::ResourceState::Common);
            if (!graph->compile()) { error = "render graph did not compile"; device.end_frame(); return false; }
            graph->execute();
            device.end_frame();
            wf.frame_cpu_ms = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()) / 1e6;
            std::uint64_t all = 0, histogram = 0, exposure = 0;
            for (const rg::PassStats& p : graph->frame_data().passes) {
                all += p.gpu_ns;
                if (p.name == "exposure-histogram") histogram += p.gpu_ns;
                if (p.name.starts_with("exposure-")) { exposure += p.gpu_ns; ++wf.passes; }
            }
            wf.frame_gpu_ms = static_cast<double>(all) / 1e6;
            wf.histogram_gpu_ms = static_cast<double>(histogram) / 1e6;
            wf.exposure_gpu_ms = static_cast<double>(exposure) / 1e6;
        } else {
            if (!renderer.render_to_float(world, fs, pixels, error)) return false;
            wf.frame_cpu_ms = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()) / 1e6;
            std::size_t clipped = 0, kept_px = 0;
            double sum = 0;
            std::vector<std::uint8_t> rgba(pixels.size());
            for (std::size_t i = 0; i < pixels.size(); i += 4) {
                float c[3];
                bool clip = false;
                for (int k = 0; k < 3; ++k) {
                    c[k] = std::max(0.0f, pixels[i + static_cast<std::size_t>(k)]);
                    const float v = std::min(c[k], 1.0f);
                    const float e = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
                    rgba[i + static_cast<std::size_t>(k)] = static_cast<std::uint8_t>(std::clamp(e, 0.0f, 1.0f) * 255.0f + 0.5f);
                    clip = clip || rgba[i + static_cast<std::size_t>(k)] == 255;
                }
                rgba[i + 3] = 255;
                if (clip) { ++clipped; continue; }
                sum += 0.2126 * static_cast<double>(c[0]) + 0.7152 * static_cast<double>(c[1]) + 0.0722 * static_cast<double>(c[2]);
                ++kept_px;
            }
            const std::size_t count = pixels.size() / 4;
            wf.clipped = count > 0 ? static_cast<double>(clipped) / static_cast<double>(count) : 0.0;
            wf.mean_display = kept_px > 0 ? sum / static_cast<double>(kept_px) : 0.0;
            for (std::size_t k = 0; k < o.keep.size(); ++k) if (o.keep[k] == f) out.kept[k] = rgba;
        }
        const RenderStats& st = renderer.stats();
        wf.ev100 = st.exposure_ev100; wf.target_ev100 = st.exposure_target_ev100; wf.metered_ev100 = st.exposure_metered_ev100;
        wf.histogram = st.exposure_histogram; wf.mean = st.exposure_mean; wf.latency = st.exposure_latency;
        if (!o.timing && st.exposure_histogram) wf.passes = 3;
        if (!o.timing && st.exposure_mean) {
            const auto scaled = render_scale_size(fs, fs.width, fs.height);
            wf.passes = exposure_mean_passes(scaled[0], scaled[1], fs.exposure_metering_stride);
        }
        wf.exposure_cpu_ms = static_cast<double>(st.exposure_cpu_ns) / 1e6;
        out.frames.push_back(wf);
    }
    if (o.timing) {
        device.wait_idle();
        graph->release();
        device.destroy(target);
    }
    return true;
}

namespace {

double median_of(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// `jage exposure walk|forest`: the acceptance path frame by frame, its costs, and a sheet of frames
int cmd_exposure(std::span<const std::string_view> args) {
    if (args.empty() || (args[0] != "walk" && args[0] != "forest")) {
        std::printf("usage: jage exposure walk|forest [--size WxH] [--fps N] [--frames N] [--profile <name>] [--fixed] [--display-transform none|neutral|aces|filmic|agx] [--timing] [--debug] [--sheet <png>] [--every N]\n");
        return 2;
    }
    ExposureWalkOptions o;
    o.kind = args[0] == "walk" ? ExposureSceneKind::Interior : ExposureSceneKind::Forest;
    o.settings = RenderSettings{};
    o.settings.width = 320; o.settings.height = 180;
    std::string sheet, profile;
    std::uint32_t every = 30;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--size" && has) { unsigned w = 0, h = 0; if (std::sscanf(next.c_str(), "%ux%u", &w, &h) == 2 && w > 0 && h > 0) { o.settings.width = w; o.settings.height = h; } ++i; }
        else if (args[i] == "--fps" && has) { o.fps = std::max(1.0, std::atof(next.c_str())); ++i; }
        else if (args[i] == "--frames" && has) { o.frames = static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10)); ++i; }
        else if (args[i] == "--profile" && has) { profile = next; ++i; }
        else if (args[i] == "--fixed") o.settings.auto_exposure = false;
        else if (args[i] == "--display-transform" && has) { if (!parse_display_transform(next, o.settings.display_transform)) { std::printf("unknown display transform %s\n", next.c_str()); return 2; } ++i; }
        else if (args[i] == "--timing") o.timing = true;
        else if (args[i] == "--debug") o.settings.exposure_debug = true;
        else if (args[i] == "--sheet" && has) { sheet = next; ++i; }
        else if (args[i] == "--every" && has) { every = std::max(1u, static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10))); ++i; }
        else { std::printf("unknown option %s\n", std::string(args[i]).c_str()); return 2; }
    }
    if (!profile.empty()) {
        std::vector<std::string> issues;
        const RenderSettings keep = o.settings;
        render_settings_from_json(renderer_profile_defaults(profile), o.settings, issues);
        o.settings.width = keep.width; o.settings.height = keep.height; o.settings.auto_exposure = keep.auto_exposure; o.settings.display_transform = keep.display_transform;
        o.settings.exposure_debug = keep.exposure_debug;
    }
    const std::uint32_t frames = o.frames != 0 ? o.frames : static_cast<std::uint32_t>(exposure_path_seconds(o.kind) * o.fps);
    if (!sheet.empty() && !o.timing) for (std::uint32_t f = 0; f < frames; f += every) o.keep.push_back(f);
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("exposure: a native graphics device is required\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    ExposureWalk walk;
    std::string error;
    if (!run_exposure_walk(*dev, o, walk, error)) { std::printf("exposure: %s\n", error.c_str()); return 1; }
    std::printf("frame seconds inside ev100 target metered latency clipped mean_display cpu_ms exposure_cpu_ms gpu_ms histogram_gpu_ms exposure_gpu_ms passes\n");
    std::vector<double> cpu, gpu, hist, exp_gpu, exp_cpu;
    for (std::size_t i = 0; i < walk.frames.size(); ++i) {
        const ExposureWalkFrame& f = walk.frames[i];
        std::printf("%zu %.4f %d %.4f %.4f %.4f %u %.5f %.5f %.3f %.4f %.4f %.4f %.4f %u\n", i, f.seconds, f.inside ? 1 : 0, static_cast<double>(f.ev100), static_cast<double>(f.target_ev100),
                    static_cast<double>(f.metered_ev100), f.latency, f.clipped, f.mean_display, f.frame_cpu_ms, f.exposure_cpu_ms, f.frame_gpu_ms, f.histogram_gpu_ms, f.exposure_gpu_ms, f.passes);
        if (i >= 10) { cpu.push_back(f.frame_cpu_ms); exp_cpu.push_back(f.exposure_cpu_ms); if (f.frame_gpu_ms > 0) gpu.push_back(f.frame_gpu_ms); if (f.histogram_gpu_ms > 0) hist.push_back(f.histogram_gpu_ms); if (f.exposure_gpu_ms > 0) exp_gpu.push_back(f.exposure_gpu_ms); }
    }
    std::printf("median over %zu frames at %ux%u (%s): frame CPU %.3f ms, exposure CPU %.4f ms, frame GPU %.3f ms, histogram GPU %.4f ms, exposure passes GPU %.4f ms\n", cpu.size(), o.settings.width, o.settings.height,
                std::string(r::backend_name(dev->capabilities().backend)).c_str(), median_of(cpu), median_of(exp_cpu), median_of(gpu), median_of(hist), median_of(exp_gpu));
    if (!sheet.empty() && !walk.kept.empty()) {
        const std::uint32_t cols = 4, cw = o.settings.width / 2, ch = o.settings.height / 2;
        const std::uint32_t rows = (static_cast<std::uint32_t>(walk.kept.size()) + cols - 1) / cols;
        assets::Image img;
        img.width = cols * cw; img.height = rows * ch;
        img.pixels.assign(static_cast<std::size_t>(img.width) * img.height * 4, 0);
        for (std::size_t k = 0; k < walk.kept.size(); ++k) {
            const std::vector<std::uint8_t>& src = walk.kept[k];
            if (src.empty()) continue;
            const std::uint32_t ox = static_cast<std::uint32_t>(k % cols) * cw, oy = static_cast<std::uint32_t>(k / cols) * ch;
            for (std::uint32_t y = 0; y < ch; ++y) for (std::uint32_t x = 0; x < cw; ++x) for (int c = 0; c < 4; ++c) {
                const std::size_t si = (static_cast<std::size_t>(y * 2) * o.settings.width + x * 2) * 4 + static_cast<std::size_t>(c);
                img.pixels[(static_cast<std::size_t>(oy + y) * img.width + ox + x) * 4 + static_cast<std::size_t>(c)] = src[si];
            }
        }
        if (!platform::write_file(sheet, assets::encode_png(img))) { std::printf("cannot write %s\n", sheet.c_str()); return 1; }
        std::printf("sheet %s: %zu frames, every %u\n", sheet.c_str(), walk.kept.size(), every);
    }
    return 0;
}

// The interior walk at 160x90 meters, adapts and stays inside its limits; with auto exposure off no exposure pass runs.
bool probe_exposure_walk() {
    constexpr std::string_view kProbe = "exposure-walk";
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == r::Backend::Null) return true;
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    ExposureWalkOptions o;
    o.settings.width = 160; o.settings.height = 90;
    o.fps = 10;
    ExposureWalk on, off;
    std::string error;
    if (!run_exposure_walk(*dev, o, on, error)) return probe_failed(kProbe, "walk with auto exposure: " + error);
    o.settings.auto_exposure = false;
    if (!run_exposure_walk(*dev, o, off, error)) return probe_failed(kProbe, "walk without auto exposure: " + error);
    bool metered = false;
    for (const ExposureWalkFrame& f : on.frames) metered = metered || f.histogram || f.mean;
    for (const ExposureWalkFrame& f : off.frames)
        if (f.passes != 0 || f.histogram || f.mean || f.ev100 != 15.0f) return probe_failed(kProbe, "a frame without auto exposure ran " + std::to_string(f.passes) + " passes at EV100 " + std::to_string(f.ev100) + ", none at 15 expected");
    if (!metered) return probe_failed(kProbe, "no frame of the walk metered, neither by the histogram nor by the mean");
    const ExposureWalkFrame& inside = on.frames[30], &outside = on.frames[85];
    if (outside.ev100 <= inside.ev100 + 6.0f) return probe_failed(kProbe, "EV100 outside " + std::to_string(outside.ev100) + " is not 6 above inside " + std::to_string(inside.ev100));
    return true;
}

}  // namespace
}  // namespace jage::renderer

JAGE_COMMAND("exposure", "renderer", "walk the exposure acceptance scenes (a dark room with 16 lamps and a sunlit exterior, or alpha-tested cards over bright ground): the EV100 per frame, clipped pixels, display luminance, the passes' GPU and CPU time, and a sheet of frames", "walk|forest [--size WxH] [--fps N] [--frames N] [--profile <name>] [--fixed] [--display-transform none|neutral|aces|filmic|agx] [--timing] [--debug] [--sheet <png>] [--every N]", &jage::renderer::cmd_exposure, None,
             {.values = "size fps frames profile display-transform every", .paths = "sheet", .flags = "fixed timing debug"});
JAGE_TEST_SCENE_PROBE("exposure-walk", "renderer", &jage::renderer::probe_exposure_walk);
