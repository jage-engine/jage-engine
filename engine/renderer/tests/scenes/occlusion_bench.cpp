// source: own, manual 15 "Measure the street"
#include "occlusion_bench.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer::street {

// Two rows of houses. One object in five stands indoors, the rest in the yard.
void build(Renderer& renderer, ecs::World& world, bool above, std::uint32_t per_house, std::uint32_t lists) {
    link_renderer_components();
    scene::link_builtin_components();
    constexpr std::uint64_t wall = 101, prop = 102, stone = 103, paint = 200;
    renderer.bind_mesh(wall, renderer.meshes().add_primitive("street/wall", make_cube(1)));
    renderer.bind_mesh(prop, renderer.meshes().add_primitive("street/prop", make_sphere(0.18f, 20, 8)));
    GpuMaterial grey, red;
    grey.base_color[0] = grey.base_color[1] = grey.base_color[2] = 0.6f;
    red.base_color[1] = red.base_color[2] = 0.1f;
    renderer.bind_material(stone, renderer.materials().add("street/stone", grey, "Lit", false, false));
    for (std::uint32_t i = 0; i < std::max(lists, 1u); ++i) renderer.bind_material(paint + i, renderer.materials().add("street/paint" + std::to_string(i), red, "Lit", false, false));
    std::uint32_t added = 0;
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
    const auto add = [&](std::uint64_t mesh, schema::Vec3 at, schema::Vec3 scale) {
        const auto e = world.create(types);
        auto& tr = *world.get<scene::Transform>(e);
        tr.position = at;
        tr.scale = scale;
        auto& mr = *world.get<MeshRenderer>(e);
        mr.mesh.id = mesh;
        mr.material.id = mesh == wall ? stone : paint + added++ % std::max(lists, 1u);
    };
    for (std::uint32_t i = 0; i < houses; ++i) {
        const float side = i % 2 == 0 ? 1.0f : -1.0f;
        const float z = -10.0f * static_cast<float>(i / 2);
        for (const float x : {5.0f, 11.0f}) add(wall, {side * x, 3, z}, {0.25f, 6, 10});
        for (const float end : {-4.75f, 4.75f}) add(wall, {side * 8, 3, z + end}, {5.75f, 6, 0.25f});
        add(wall, {side * 8, 6.1f, z}, {6.25f, 0.2f, 9.8f});
        for (std::uint32_t k = 0; k < per_house; ++k) {
            const float x = (k % 5 == 0 ? 6.0f : 11.5f) + 0.5f * static_cast<float>(k % 10);
            const float dz = 0.56f * static_cast<float>(k / 10) - 3.92f;
            add(prop, {side * x, 0.18f, z + dz}, {1, 1, 1});
        }
    }
    const ecs::TypeId sun_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Light>()};
    const auto sun = world.create(sun_types);
    world.get<scene::Transform>(sun)->rotation = quat_from_euler_degrees(-50, 35, 0);
    auto& light = *world.get<Light>(sun);
    light.kind = LightKind::Directional;
    light.shadows = false;
    light.intensity = 2;
    const ecs::TypeId camera_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
    const auto eye = world.create(camera_types);
    auto& tr = *world.get<scene::Transform>(eye);
    tr.position = above ? schema::Vec3{0, 130, -95} : schema::Vec3{0, 1.7f, 22};
    if (above) tr.rotation = quat_from_euler_degrees(-90, 90, 0);
    auto& camera = *world.get<Camera>(eye);
    camera.fov = 60;
    camera.near_plane = 0.2f;
    camera.far_plane = 300;
    camera.clear_flags = CameraClearFlags::SolidColor;
    camera.ev100 = 1;
    camera.msaa = 4;
    world.advance_tick();
}

namespace {
struct Run {
    std::vector<double> cpu, gpu, wall;
    std::uint32_t objects = 0, hidden = 0, tested = 0, active = 0, paused = 0;
    std::uint64_t triangles = 0, saved = 0, prepass = 0;
};

double median(std::vector<double>& values) {
    std::sort(values.begin(), values.end());
    return (values[values.size() / 2] + values[(values.size() - 1) / 2]) * 0.5;
}

// Count the second picture synchronously, outside the timer. In flight the counts can belong to an earlier frame.
bool measure(rhi::Device& dev, Renderer& renderer, ecs::World& world, RenderSettings settings, std::uint32_t frames, Run& run, std::string& error) {
    renderer.cut_camera();
    std::vector<std::uint8_t> image;
    for (int i = 0; i < 2; ++i) if (!renderer.render_to_image(world, settings, image, error)) return false;
    const auto& st = renderer.stats();
    if (st.aa_method != static_cast<std::uint32_t>(settings.aa_method) || !st.visible ||
        (settings.occlusion == Occlusion::On && !st.occlusion) || (st.occlusion && st.occlusion_tested != st.visible) ||
        st.occlusion_culled > st.visible || st.occlusion_culled_triangles > st.triangles) {
        error = "street: missing camera draws, occlusion counts or requested anti-aliasing";
        return false;
    }
    run.tested = st.occlusion_tested;
    run.hidden = st.occlusion_culled;
    run.objects = st.visible - run.hidden;
    run.saved = st.occlusion_culled_triangles;
    run.triangles = st.triangles - run.saved;
    run.prepass = st.occlusion_phase_one_triangles;

    rhi::TextureDesc td;
    td.width = settings.width;
    td.height = settings.height;
    td.format = rhi::Format::RGBA16Float;
    td.usage = rhi::TextureUsage::CopyDest | rhi::TextureUsage::CopySource;
    td.name = "street-target";
    const auto target = dev.create_texture(td);
    if (!target.valid()) { error = "street: no render target"; return false; }
    rendergraph::Graph graph(dev);
    graph.set_gpu_timing(rendergraph::GpuTiming::Off);
    graph.set_frame_timer(true);
    const auto latency = std::max(1u, dev.frames_in_flight());
    const auto warm = 8u + latency;
    const auto end = warm + frames;
    for (std::uint32_t f = 0; f < end; ++f) {
        world.advance_tick();
        settings.time_seconds = static_cast<double>(f) / 60.0;
        const auto begin = platform::monotonic_ns();
        dev.begin_frame();
        const auto cpu = platform::monotonic_ns();
        graph.begin();
        const auto id = graph.import_texture(target, rhi::ResourceState::Common, td.name);
        renderer.render(world, graph, id, settings);
        graph.export_resource(id, rhi::ResourceState::Common);
        if (!graph.compile()) { dev.end_frame(); error = "street: graph compile failed"; break; }
        graph.execute();
        dev.end_frame();
        const auto finish = platform::monotonic_ns();
        if (f >= warm) {
            run.cpu.push_back(static_cast<double>(finish - cpu) * 1e-6);
            run.wall.push_back(static_cast<double>(finish - begin) * 1e-6);
            if (renderer.stats().occlusion) ++run.active;
            if (renderer.stats().occlusion_paused) ++run.paused;
        }
        const auto ns = graph.frame_data().gpu_frame_ns;
        if (graph.frame_data().gpu_frame >= warm && ns != 0) run.gpu.push_back(static_cast<double>(ns) * 1e-6);
    }
    dev.wait_idle();
    for (const auto& t : graph.drain_frame_times())
        if (t.frame >= warm) run.gpu.push_back(static_cast<double>(t.ns) * 1e-6);
    graph.release();
    dev.destroy(target);
    if (error.empty()) error = rhi::gpu_error_text(dev);
    if (error.empty() && run.gpu.empty()) error = "street: no GPU frame times";
    return error.empty();
}

bool number(std::string_view text, std::uint32_t& result, std::uint32_t maximum) {
    const auto end = text.data() + text.size();
    const auto read = std::from_chars(text.data(), end, result);
    return read.ec == std::errc{} && read.ptr == end && result && result <= maximum;
}
}  // namespace

int bench(std::span<const std::string_view> args) {
    std::uint32_t width = 1920, height = 1080, frames = 96, per_house = props, lists = 1, rounds = 3;
    bool json = false;
    std::string_view aa = "all";
    const auto usage = [] {
        std::printf("usage: jage occlusion bench [--size WxH] [--frames N] [--rounds N] [--per-house 1..250] [--lists 1..500] [--aa 1|4|temporal|all] [--json]\n");
        return 2;
    };
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto key = args[i];
        if (key == "--json") { json = true; continue; }
        if (++i == args.size()) return usage();
        const auto arg = args[i];
        if (key == "--size") {
            const auto x = arg.find('x');
            if (x == arg.npos || !number(arg.substr(0, x), width, 8192) || !number(arg.substr(x + 1), height, 8192)) return usage();
        } else if (key == "--frames") {
            if (!number(arg, frames, 10000)) return usage();
        } else if (key == "--rounds") {
            if (!number(arg, rounds, 100)) return usage();
        } else if (key == "--per-house") {
            if (!number(arg, per_house, most_props)) return usage();
        } else if (key == "--lists") {
            if (!number(arg, lists, most_lists)) return usage();
        } else if (key == "--aa" && (arg == "1" || arg == "4" || arg == "temporal" || arg == "all")) aa = arg;
        else return usage();
    }
    const auto fail = [](const std::string& why) { std::printf("%s\n", why.c_str()); return 1; };
    rhi::DeviceDesc dd;
    dd.name = "occlusion-bench";
    auto dev = rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == rhi::Backend::Null || !occlusion_capable(dev->capabilities()) || !dev->capabilities().indirect_draws)
        return fail("street: a native device with occlusion and indirect draws is required");
    if ((aa == "all" || aa == "4") && rhi::supported_samples(dev->capabilities(), 4) != 4) return fail("street: four samples unavailable");
    const jobs::ScopedStart pool;
    using core::json::Object;
    using core::json::Value;
    const auto count = [](std::uint64_t n) { return Value(static_cast<std::int64_t>(n)); };
    core::json::Array rows;
    constexpr Occlusion modes[] = {Occlusion::Off, Occlusion::On, Occlusion::Auto};
    constexpr const char* names[] = {"off", "on", "auto"};
    const auto backend = std::string(rhi::backend_name(dev->capabilities().backend));
    if (!json) std::printf("%s %ux%u, %u houses, %u props in %u lists, %u frames per run. Counts from picture two. Times in ms, positive deltas cost more.\n",
                          backend.c_str(), width, height, houses, houses * per_house, lists, frames);
    for (const char* method : {"1", "4", "temporal"}) {
        if (aa != "all" && aa != method) continue;
        QualityRequest q;
        q.tier = "high";
        q.capabilities = &dev->capabilities();
        auto settings = resolve_quality(q).settings;
        settings.width = width;
        settings.height = height;
        settings.msaa = std::string_view(method) == "4" ? 4u : 1u;
        settings.aa_method = std::string_view(method) == "temporal" ? AaMethod::Temporal : AaMethod::None;
        settings.scene_clipmap = SceneClipmapTier::Off;
        settings.shadows = false;
        for (const bool above : {false, true}) {
            const char* view = above ? "above" : "street";
            for (std::uint32_t round = 0; round < rounds; ++round) {
                std::string error;
                Renderer renderer(*dev);
                if (!renderer.init(error)) return fail(error);
                ecs::World world;
                build(renderer, world, above, per_house, lists);
                std::array<Run, 3> runs;
                for (std::size_t i = 0; i < runs.size(); ++i) {
                    const auto index = (round + i) % runs.size();
                    settings.occlusion = modes[index];
                    if (!measure(*dev, renderer, world, settings, frames, runs[index], error)) return fail(error);
                }
                const double base_cpu = median(runs[0].cpu), base_gpu = median(runs[0].gpu), base_wall = median(runs[0].wall);
                for (std::size_t i = 0; i < runs.size(); ++i) {
                    Run& run = runs[i];
                    const double cpu = median(run.cpu), gpu = median(run.gpu), wall = median(run.wall);
                    if (run.objects + run.hidden != runs[0].objects || run.triangles + run.saved != runs[0].triangles)
                        return fail("street: the counts do not match the picture with culling off");
                    if (json) {
                        rows.emplace_back(Object{{"view", Value(view)}, {"aa", Value(method)}, {"round", count(round + 1)}, {"mode", Value(names[i])},
                            {"drawn", count(run.objects)}, {"triangles", count(run.triangles)}, {"tested", count(run.tested)}, {"hidden", count(run.hidden)},
                            {"hidden_triangles", count(run.saved)}, {"prepass_triangles", count(run.prepass)}, {"active_frames", count(run.active)},
                            {"paused_frames", count(run.paused)}, {"gpu_samples", count(run.gpu.size())}, {"cpu_ms", Value(cpu)}, {"gpu_ms", Value(gpu)},
                            {"wall_ms", Value(wall)}, {"cpu_delta_ms", Value(cpu - base_cpu)}, {"gpu_delta_ms", Value(gpu - base_gpu)},
                            {"wall_delta_ms", Value(wall - base_wall)}, {"gpu_slower", Value(gpu > base_gpu)}, {"wall_slower", Value(wall > base_wall)}});
                    } else {
                        std::printf("%s %s #%u %s: %u drawn, %llu triangles, %u of %u hidden (%llu triangles), prepass %llu triangles, active %u paused %u, CPU %.4f (%+.4f) GPU %.4f (%+.4f)%s wall %.4f (%+.4f)%s\n",
                            view, method, round + 1, names[i], run.objects, static_cast<unsigned long long>(run.triangles), run.hidden, run.tested,
                            static_cast<unsigned long long>(run.saved), static_cast<unsigned long long>(run.prepass), run.active, run.paused,
                            cpu, cpu - base_cpu, gpu, gpu - base_gpu, gpu > base_gpu ? " GPU slower" : "", wall, wall - base_wall, wall > base_wall ? " wall slower" : "");
                    }
                }
            }
        }
    }
    if (json) std::printf("%s\n", core::json::write(Value(Object{{"backend", Value(backend)}, {"width", count(width)}, {"height", count(height)},
        {"houses", count(houses)}, {"props", count(houses * per_house)}, {"lists", count(lists)}, {"frames", count(frames)}, {"runs", Value(std::move(rows))}})).c_str());
    return 0;
}
}  // namespace jage::renderer::street
