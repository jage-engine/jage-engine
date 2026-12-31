// source: own, manual 15 "Specular anti-aliasing"

// The glossy field of the specular anti-aliasing: its scene, its measures, `jage specular-aa` and the probe (manual 15).
#include "specular_aa_scene.hpp"
#include "glossy_figure_scene.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <span>

#include "probe_failure.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/command.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/tools.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
constexpr int kColumns = 12, kRows = 6;
constexpr float kDistance = 10.0f, kFov = 40.0f, kSmoothness = 0.8f;
constexpr float kBase[3] = {0.02f, 0.02f, 0.025f};

// A Lit shader graph with the Lit material's values.
std::uint32_t graph_material(Renderer& renderer, std::string& error) {
    namespace sg = shadergraph;
    using core::json::Value;
    const auto values = [](std::initializer_list<float> list) {
        core::json::Array a;
        for (const float f : list) a.push_back(sg::float_value(f));
        return Value(std::move(a));
    };
    sg::Graph g = sg::new_graph("specular-aa", sg::TargetMaterial::Lit);
    const auto block = [&](std::string_view descriptor, std::string& id) {
        for (const std::string& b : g.fragment_blocks)
            if (g.find_node(b)->setting("descriptor") == descriptor) { id = b; return true; }
        return sg::add_block(g, descriptor, id, error);
    };
    std::string base, metallic, smoothness;
    if (!block("SurfaceDescription.BaseColor", base) || !block("SurfaceDescription.Metallic", metallic) || !block("SurfaceDescription.Smoothness", smoothness) ||
        !sg::set_input(g, base, 0, values({kBase[0], kBase[1], kBase[2]}), error) || !sg::set_input(g, metallic, 0, values({0.0f}), error) || !sg::set_input(g, smoothness, 0, values({kSmoothness}), error))
        return 0;
    const Value m = sg::default_material(g, "specular-aa/graph", "specular-aa/graph");
    std::vector<std::string> issues;
    const MaterialTextureLoader none;
    const std::uint32_t index = add_graph_material(renderer.materials(), renderer.textures(), "specular-aa/graph", g, "specular-aa/graph", m, none, sg::GenerateOptions{}, issues);
    if (!issues.empty()) { error = issues.front(); return 0; }
    return index;
}

// The mean of each pixel's block of `factor` x `factor` values, linear.
std::vector<float> averaged(const std::vector<float>& large, std::uint32_t width, std::uint32_t height, std::uint32_t factor) {
    std::vector<float> out(static_cast<std::size_t>(width) * height * 4, 0.0f);
    const double share = 1.0 / static_cast<double>(factor * factor);
    for (std::uint32_t y = 0; y < height; ++y)
        for (std::uint32_t x = 0; x < width; ++x)
            for (int c = 0; c < 4; ++c) {
                double sum = 0;
                for (std::uint32_t sy = 0; sy < factor; ++sy)
                    for (std::uint32_t sx = 0; sx < factor; ++sx) sum += static_cast<double>(large[((static_cast<std::size_t>(y) * factor + sy) * width * factor + static_cast<std::size_t>(x) * factor + sx) * 4 + static_cast<std::size_t>(c)]);
                out[(static_cast<std::size_t>(y) * width + x) * 4 + static_cast<std::size_t>(c)] = static_cast<float>(sum * share);
            }
    return out;
}

// The mean absolute difference in display levels over the columns x0 to x1.
double level_error(const std::vector<float>& frame, const std::vector<float>& truth, std::uint32_t width, std::uint32_t height, std::uint32_t x0, std::uint32_t x1) {
    double sum = 0;
    for (std::uint32_t y = 0; y < height; ++y)
        for (std::uint32_t x = x0; x < x1; ++x)
            for (int c = 0; c < 3; ++c) {
                const std::size_t at = (static_cast<std::size_t>(y) * width + x) * 4 + static_cast<std::size_t>(c);
                sum += std::abs(aa_level(static_cast<double>(frame[at])) - aa_level(static_cast<double>(truth[at])));
            }
    return sum / (3.0 * static_cast<double>(height) * static_cast<double>(std::max(x1 - x0, 1u)));
}

// The mean over the pixels of the columns x0 to x1 of the largest step in levels of the green between two frames that follow each other.
double level_ripple(std::span<const std::vector<float>> frames, std::uint32_t width, std::uint32_t height, std::uint32_t x0, std::uint32_t x1) {
    double sum = 0;
    for (std::uint32_t y = 0; y < height; ++y)
        for (std::uint32_t x = x0; x < x1; ++x) {
            const std::size_t at = (static_cast<std::size_t>(y) * width + x) * 4 + 1;
            double step = 0;
            for (std::size_t f = 1; f < frames.size(); ++f) step = std::max(step, std::abs(aa_level(static_cast<double>(frames[f][at])) - aa_level(static_cast<double>(frames[f - 1][at]))));
            sum += step;
        }
    return sum / (static_cast<double>(height) * static_cast<double>(std::max(x1 - x0, 1u)));
}
}  // namespace

bool build_specular_aa_scene(Renderer& renderer, ecs::World& world, bool flat, std::uint32_t height, SpecularAaScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    const std::uint32_t mesh = flat ? renderer.meshes().add_primitive("specular-aa/cube", make_cube(1)) : renderer.meshes().add_primitive("specular-aa/ball", make_sphere(1, 64, 32));
    if (mesh == 0) { error = "the field's mesh did not upload"; return false; }
    GpuMaterial m;
    m.sampler = renderer.textures().sampler();
    m.base_color[0] = kBase[0]; m.base_color[1] = kBase[1]; m.base_color[2] = kBase[2];
    m.smoothness = kSmoothness;
    const std::uint32_t lit = renderer.materials().add("specular-aa/lit", m, "Lit", false, false);
    const std::uint32_t graph = graph_material(renderer, error);
    if (graph == 0) { if (error.empty()) error = "the graph material did not build"; return false; }
    std::uint64_t next_id = 3281500;
    const auto place = [&](const schema::Vec3& at, ecs::TypeId type) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), type};
        const ecs::Entity e = world.create(types);
        world.get<scene::Transform>(e)->position = at;
        return e;
    };
    const ecs::Entity environment = place({}, ecs::type_id<Environment>());
    Environment* env = world.get<Environment>(environment);
    env->ambient_mode = AmbientMode::Flat;
    env->ambient_sky_color = {0, 0, 0, 1};
    env->reflection_intensity = 0;
    env->fog = false;
    out.camera = place({0, 0, 0}, ecs::type_id<Camera>());
    Camera* cam = world.get<Camera>(out.camera);
    cam->fov = kFov; cam->near_plane = 0.1f; cam->far_plane = 100; cam->msaa = 1; cam->main = true;
    cam->clear_flags = CameraClearFlags::SolidColor; cam->clear_color = {0, 0, 0, 1};
    cam->post_processing = false;
    cam->exposure_mode = ExposureMode::Fixed;
    out.sun = place({0, 0, 0}, ecs::type_id<Light>());
    world.get<scene::Transform>(out.sun)->rotation = quat_from_euler_degrees(-25, 20, 0);
    Light* sun = world.get<Light>(out.sun);
    sun->kind = LightKind::Directional; sun->shadows = false;
    set_reference_intensity(*sun, 3.0f);
    // the view's height in the balls' plane over the frame's lines
    out.pixel = 2.0f * kDistance * std::tan(kFov * 3.14159265f / 360.0f) / static_cast<float>(std::max(height, 1u));
    const float radius = 10.0f * out.pixel * static_cast<float>(std::max(height, 1u)) / 180.0f, pitch = 2.6f * radius;
    out.balls.clear();
    out.start.clear();
    for (int row = 0; row < kRows; ++row)
        for (int column = 0; column < kColumns; ++column) {
            const schema::Vec3 at = {(static_cast<float>(column) - 0.5f * (kColumns - 1)) * pitch, (static_cast<float>(row) - 0.5f * (kRows - 1)) * pitch, -kDistance};
            const ecs::Entity e = place(at, ecs::type_id<MeshRenderer>());
            scene::Transform* t = world.get<scene::Transform>(e);
            t->scale = flat ? schema::Vec3{1.5f * radius, 1.5f * radius, 1.5f * radius} : schema::Vec3{radius, radius, radius};
            if (flat) t->rotation = quat_from_euler_degrees(20, 30, 0);
            MeshRenderer* mr = world.get<MeshRenderer>(e);
            mr->mesh.id = next_id++; mr->material.id = next_id++;
            renderer.bind_mesh(mr->mesh.id, mesh);
            renderer.bind_material(mr->material.id, column < kColumns / 2 ? lit : graph);
            out.balls.push_back(e);
            out.start.push_back(at);
        }
    world.advance_tick();
    return true;
}

void step_specular_aa_scene(ecs::World& world, const SpecularAaScene& scene, std::uint32_t frame) {
    const float step = static_cast<float>(frame == 0 ? 0u : frame - 1u);
    for (std::size_t i = 0; i < scene.balls.size(); ++i) {
        scene::Transform* t = world.get<scene::Transform>(scene.balls[i]);
        t->position = {scene.start[i].x + 0.37f * scene.pixel * step, scene.start[i].y + 0.21f * scene.pixel * step, scene.start[i].z};
    }
    world.advance_tick();
}

RenderSettings specular_aa_settings(std::uint32_t width, std::uint32_t height, bool filter) {
    RenderSettings s = test_scene_settings();
    s.width = width; s.height = height; s.msaa = 1;
    s.shadows = false;
    s.post = false;
    s.specular_aa = filter;
    return s;
}

bool measure_specular_aa(r::Device& device, std::uint32_t width, std::uint32_t height, std::uint32_t frames, std::uint32_t supersample, SpecularAaMeasure& out, std::string& error) {
    Renderer renderer(device);
    if (!renderer.init(error)) return false;
    ecs::World world;
    SpecularAaScene scene;
    if (!build_specular_aa_scene(renderer, world, false, height, scene, error)) return false;
    std::vector<std::vector<float>> off(frames), on(frames);
    double error_off[2] = {0, 0}, error_on[2] = {0, 0};
    const std::uint32_t half = width / 2;
    for (std::uint32_t f = 0; f < frames; ++f) {
        step_specular_aa_scene(world, scene, f + 1);
        std::vector<float> large;
        if (!renderer.render_to_float(world, specular_aa_settings(width, height, false), off[f], error) || !renderer.render_to_float(world, specular_aa_settings(width, height, true), on[f], error) ||
            !renderer.render_to_float(world, specular_aa_settings(width * supersample, height * supersample, false), large, error))
            return false;
        const std::vector<float> truth = averaged(large, width, height, supersample);
        for (int side = 0; side < 2; ++side) {
            const std::uint32_t x0 = side == 0 ? 0u : half, x1 = side == 0 ? half : width;
            error_off[side] += level_error(off[f], truth, width, height, x0, x1) / static_cast<double>(frames);
            error_on[side] += level_error(on[f], truth, width, height, x0, x1) / static_cast<double>(frames);
        }
    }
    for (int side = 0; side < 2; ++side) {
        const std::uint32_t x0 = side == 0 ? 0u : half, x1 = side == 0 ? half : width;
        out.error_off[side] = error_off[side];
        out.error_on[side] = error_on[side];
        out.ripple_off[side] = level_ripple(off, width, height, x0, x1);
        out.ripple_on[side] = level_ripple(on, width, height, x0, x1);
    }
    return true;
}

namespace {
double median_of(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// The forward passes' GPU median of `frames` frames after 16.
bool forward_cost(r::Device& dev, const RenderSettings& s, std::uint32_t frames, double& forward_ms, std::string& error) {
    Renderer renderer(dev);
    if (!renderer.init(error)) return false;
    ecs::World world;
    SpecularAaScene scene;
    if (!build_specular_aa_scene(renderer, world, false, s.height, scene, error)) return false;
    r::TextureDesc td;
    td.width = s.width; td.height = s.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "specular-aa-timing-target";
    const r::TextureHandle target = dev.create_texture(td);
    rg::Graph graph(dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    std::vector<double> forward;
    bool ok = true;
    for (std::uint32_t k = 0; forward.size() < frames && k < frames + 80 && ok; ++k) {
        dev.begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "specular-aa-timing-target");
        renderer.render(world, graph, id, s);
        graph.export_resource(id, r::ResourceState::Common);
        if (!graph.compile()) { error = "render graph did not compile"; ok = false; dev.end_frame(); break; }
        graph.execute();
        dev.end_frame();
        dev.wait_idle();
        const rg::FrameData& fd = graph.frame_data();
        if (k < 16 || fd.timed.empty()) continue;
        std::uint64_t opaque = 0;
        for (const rg::PassTime& p : fd.timed) if (p.name.starts_with("forward")) opaque += p.gpu_ns;
        forward.push_back(static_cast<double>(opaque) / 1e6);
    }
    dev.wait_idle();
    graph.release();
    dev.destroy(target);
    if (ok && forward.size() < frames) { error = "the GPU timed " + std::to_string(forward.size()) + " of " + std::to_string(frames) + " frames"; ok = false; }
    forward_ms = median_of(forward);
    return ok;
}

int cmd_specular_aa(std::span<const std::string_view> args) {
    const auto usage = [] { std::printf("usage: jage specular-aa still|measure|cost [--off] [--truth] [--flat] [--frame N] [--frames N] [--supersample N] [--size WxH] [--out <png>]\n       jage specular-aa figure [--body B] [--wear W] [--choices C,..] [--poses N] [--out <directory>]\n"); return 2; };
    if (!args.empty() && args[0] == "figure") return glossy_figure_command(args.subspan(1));
    if (args.empty() || (args[0] != "still" && args[0] != "measure" && args[0] != "cost")) return usage();
    const std::string_view mode = args[0];
    std::uint32_t width = mode == "cost" ? 1920u : 320u, height = mode == "cost" ? 1080u : 180u, frame = 1, frames = mode == "cost" ? 120u : 8u, supersample = 8;
    bool off = false, truth = false, flat = false;
    std::string out;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--size" && has) { if (std::sscanf(next.c_str(), "%ux%u", &width, &height) != 2 || width < 2 || height == 0) return usage(); ++i; }
        else if (args[i] == "--off" && mode == "still") off = true;
        else if (args[i] == "--truth" && mode == "still") truth = true;
        else if (args[i] == "--flat" && mode == "still") flat = true;
        else if (args[i] == "--frame" && has && mode == "still") { frame = static_cast<std::uint32_t>(std::max(1, std::atoi(next.c_str()))); ++i; }
        else if (args[i] == "--frames" && has && mode != "still") { frames = static_cast<std::uint32_t>(std::clamp(std::atoi(next.c_str()), 2, 4096)); ++i; }
        else if (args[i] == "--supersample" && has && mode != "cost") { supersample = static_cast<std::uint32_t>(std::clamp(std::atoi(next.c_str()), 2, 16)); ++i; }
        else if (args[i] == "--out" && has && mode == "still") { out = next; ++i; }
        else return usage();
    }
    const auto fail = [](const std::string& why) { std::printf("specular-aa: %s\n", why.c_str()); return 1; };
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return fail("a native graphics device is required");
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    std::string error;
    if (mode == "measure") {
        SpecularAaMeasure m;
        if (!measure_specular_aa(*dev, width, height, frames, supersample, m, error)) return fail(error);
        std::printf("specular-aa %ux%u, %u frames against %ux%u samples a pixel, display levels: half | error without | error with | ripple without | ripple with\n", width, height, frames, supersample, supersample);
        std::printf("material | %.3f | %.3f | %.3f | %.3f\n", m.error_off[0], m.error_on[0], m.ripple_off[0], m.ripple_on[0]);
        std::printf("graph | %.3f | %.3f | %.3f | %.3f\n", m.error_off[1], m.error_on[1], m.ripple_off[1], m.ripple_on[1]);
        return 0;
    }
    if (mode == "cost") {
        double without = 0, with = 0;
        if (!forward_cost(*dev, specular_aa_settings(width, height, false), frames, without, error) || !forward_cost(*dev, specular_aa_settings(width, height, true), frames, with, error)) return fail(error);
        std::printf("specular-aa %ux%u, the balls over the whole view, GPU ms, the median of %u frames after 16: forward passes without | with | the filter\n", width, height, frames);
        std::printf("%.4f | %.4f | %.4f\n", without, with, with - without);
        return 0;
    }
    Renderer renderer(*dev);
    if (!renderer.init(error)) return fail(error);
    ecs::World world;
    SpecularAaScene scene;
    if (!build_specular_aa_scene(renderer, world, flat, height, scene, error)) return fail(error);
    step_specular_aa_scene(world, scene, frame);
    std::vector<float> px;
    if (truth) {
        std::vector<float> large;
        if (!renderer.render_to_float(world, specular_aa_settings(width * supersample, height * supersample, false), large, error)) return fail(error);
        px = averaged(large, width, height, supersample);
    } else if (!renderer.render_to_float(world, specular_aa_settings(width, height, !off), px, error)) return fail(error);
    std::printf("specular-aa: frame %u, %s\n", frame, truth ? "the supersampled frame" : off ? "without the filter" : "with the filter");
    if (!out.empty()) {
        assets::Image img;
        img.width = width; img.height = height; img.channels = 4;
        img.pixels.resize(px.size());
        for (std::size_t i = 0; i < px.size(); ++i) img.pixels[i] = i % 4 == 3 ? std::uint8_t{255} : static_cast<std::uint8_t>(std::clamp(aa_level(static_cast<double>(px[i])), 0.0, 255.0) + 0.5);
        if (!platform::write_file(out, assets::encode_png(img))) return fail("cannot write " + out);
        std::printf("wrote %s (%ux%u)\n", out.c_str(), width, height);
    }
    return 0;
}

bool probe_aa_specular() {
    constexpr std::string_view kProbe = "aa-specular";
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    std::string error;
    SpecularAaMeasure m;
    if (!measure_specular_aa(*dev, 160, 90, 4, 4, m, error)) return probe_failed(kProbe, error);
    for (int side = 0; side < 2; ++side)
        if (!(m.error_off[side] > 0) || !(m.ripple_off[side] > 0) || m.error_on[side] == m.error_off[side] || m.ripple_on[side] == m.ripple_off[side])
            return probe_failed(kProbe, std::string(side == 0 ? "material" : "graph") + ": error " + std::to_string(m.error_on[side]) + " with the filter, " + std::to_string(m.error_off[side]) + " without; ripple " + std::to_string(m.ripple_on[side]) + " and " + std::to_string(m.ripple_off[side]));
    return true;
}
}  // namespace
}  // namespace jage::renderer

JAGE_COMMAND("specular-aa", "renderer", "the specular anti-aliasing on a field of glossy balls that drift (manual 15): a still with or without the filter or supersampled, the error and ripple against the supersampled frames, or the filter's GPU cost; figure: a glossy clothed figure at six metres against 64 samples a pixel",
             "figure [--body figure|folds] [--wear material|graph|skinned] [--choices <choice,..>] [--poses N] [--out <directory>] | still|measure|cost [--off] [--truth] [--flat] [--frame N] [--frames N] [--supersample N] [--size WxH] [--out <png>]", &jage::renderer::cmd_specular_aa, None,
             {.values = "body wear choices poses frame frames supersample size", .paths = "out", .flags = "off truth flat"});
JAGE_TEST_SCENE_PROBE("aa-specular", "renderer", &jage::renderer::probe_aa_specular);
