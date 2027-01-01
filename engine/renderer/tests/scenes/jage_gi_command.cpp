#include "jage/renderer/scene_clipmap_scene.hpp"
// source: own, manual 15 "Inspecting indirect light"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/gi_scene.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {
namespace {
namespace rg = rendergraph;
namespace r = rhi;
using U = std::uint32_t;
struct Args {
    std::string_view action;
    GiSceneKind kind{};
    SceneClipmapTier tier = SceneClipmapTier::Medium;
    U width = 640, height = 360, split = 1, frames = 0, rays = 4096, debug = 0;
    bool temporal = true;
    std::string out;
};

bool integer(std::string_view text, U& n, U limit) {
    const auto res = std::from_chars(text.data(), text.data() + text.size(), n);
    return res.ec == std::errc{} && res.ptr == text.data() + text.size() && n > 0 && n <= limit;
}

bool parse_gi_arguments(std::span<const std::string_view> args, Args& o) {
    if (args.size() < 2 || !parse_gi_scene_kind(args[1], o.kind)) return false;
    o.action = args.front();
    if (o.action != "measure" && o.action != "sheet" && o.action != "cost" && o.action != "response" && o.action != "path") return false;
    if (o.action == "cost") { o.width = 1920; o.height = 1080; o.frames = 120; }
    for (std::size_t i = 2; i < args.size(); ++i) {
        const auto key = args[i];
        if (key == "--no-temporal") { o.temporal = false; continue; }
        if (++i >= args.size()) return false;
        const auto value = args[i];
        if (key == "--tier") { if (!parse_scene_clipmap_tier(value, o.tier)) return false; }
        else if (key == "--size") {
            const auto x = value.find('x');
            if (x == value.npos || !integer(value.substr(0, x), o.width, 8192) || !integer(value.substr(x + 1), o.height, 8192)) return false;
        } else if (key == "--frames") { if (!integer(value, o.frames, 100000)) return false; }
        else if (key == "--rays") { if (!integer(value, o.rays, 1048576)) return false; }
        else if (key == "--split") { if (!integer(value, o.split, 4) || (o.split != 2 && o.split != 4)) return false; }
        else if (key == "--out") o.out = value;
        else if (key == "--debug") {
            if (value == "lit") o.debug = 0;
            else if (value == "irradiance") o.debug = 42;
            else if (value == "rays") o.debug = 43;
            else if (value == "history") o.debug = 44;
            else if (value == "bounce") o.debug = 45;
            else if (!integer(value, o.debug, 45) || o.debug < 42) return false;
        } else return false;
    }
    return o.action != "sheet" || !o.out.empty();
}

void split_screen(ecs::World& world, ecs::Entity camera, U count) {
    if (count == 1) return;
    const auto pose = *world.get_read<scene::Transform>(camera);
    auto c = *world.get_read<Camera>(camera);
    const std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
    const float h = count == 2 ? 1.0f : 0.5f;
    for (U i = 0; i < count; ++i) {
        const auto id = i == 0 ? camera : world.create(types);
        *world.get<scene::Transform>(id) = pose;
        c.viewport = {0.5f * static_cast<float>(i & 1u), h * static_cast<float>(i >> 1u), 0.5f, h};
        *world.get<Camera>(id) = c;
    }
}

double percentile(std::vector<double> v, double q) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[static_cast<std::size_t>(q * static_cast<double>(v.size() - 1))];
}
bool fail(std::string_view message) {
    core::emit(core::Severity::Error, "renderer", std::string("gi: ") + std::string(message));
    return false;
}

bool cost(Renderer& renderer, ecs::World& world, const Args& o, RenderSettings settings) {
    auto& dev = renderer.device();
    r::TextureDesc td;
    td.width = o.width;
    td.height = o.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "jage-gi-cost";
    const auto target = dev.create_texture(td);
    if (!target.valid()) return fail("no cost target");
    struct Release { r::Device& dev; r::TextureHandle texture; ~Release() { dev.destroy(texture); } } release{dev, target};
    renderer.time_camera_graphs(true);
    rg::Graph graph(dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    graph.set_frame_timer(true);
    const auto tier = settings.final_gather;
    double baseline = 0;
    std::uint64_t base = 0;
    for (bool enabled : {false, true}) {
        settings.final_gather = enabled ? tier : FinalGather::Off;
        settings.gi_bounce = !enabled && tier == FinalGather::Off ? GiBounce::Off : o.tier == SceneClipmapTier::Off ? GiBounce::Off : GiBounce::Pixel;
        std::map<std::string, std::vector<double>> samples;
        const auto first = base + 32, end = first + o.frames;
        const auto collect = [&](std::uint64_t frame, std::uint64_t ns) {
            if (ns && frame >= first && frame < end) samples["frame"].push_back(static_cast<double>(ns) * 1e-6);
        };
        for (; base < end + dev.frames_in_flight(); ++base) {
            world.advance_tick();
            dev.begin_frame();
            graph.begin();
            const auto id = graph.import_texture(target, r::ResourceState::Common, td.name);
            renderer.render(world, graph, id, settings);
            graph.export_resource(id, r::ResourceState::Common);
            if (!graph.compile()) { dev.end_frame(); return fail("cost graph failed"); }
            graph.execute();
            dev.end_frame();
            const auto& data = graph.frame_data();
            collect(data.gpu_frame, data.gpu_frame_ns);
            if (data.timed_frame < first || data.timed_frame >= end) continue;
            if (renderer.stats().final_gather != settings.final_gather) return fail(renderer.stats().final_gather_reason);
            std::map<std::string, double> ms;
            auto add = [&](const rg::FrameData& frame) {
                for (const auto& t : frame.timed) {
                    const double time = static_cast<double>(t.gpu_ns) * 1e-6;
                    if (t.name.starts_with("gi-")) ms["gather"] += time;
                    if (t.name.starts_with("forward")) ms["forward-total"] += time;
                    ms[std::string(t.name)] += time;
                }
            };
            add(graph.frame_data());
            for (const auto& cam : renderer.camera_graphs()) add(cam->frame_data());
            if (ms.empty() || (settings.final_gather != FinalGather::Off && ms["gather"] <= 0)) return fail("no GPU timings");
            for (const auto& [name, value] : ms) samples[name].push_back(value);
        }
        dev.wait_idle();
        for (const auto& t : graph.drain_frame_times()) collect(t.frame, t.ns);
        if (samples["frame"].empty()) return fail("no GPU frame timings");
        const double span = percentile(samples["frame"], 0.5);
        if (!enabled) baseline = span;
        std::printf("%s %ux%u, %u camera(s), %ux MSAA, %u samples, median GPU ms, span delta %+.6f\n",
                    enabled ? "on" : "off", o.width, o.height, o.split, settings.msaa, o.frames, span - baseline);
        for (const auto& [name, values] : samples) std::printf("  %s %.6f\n", name.c_str(), percentile(values, 0.5));
    }
    graph.release();
    return r::gpu_error_text(dev).empty() || fail(r::gpu_error_text(dev));
}

using Rgb = std::array<double, 3>;
double luma(const Rgb& c) { return c[0] * 0.2126 + c[1] * 0.7152 + c[2] * 0.0722; }

bool inspect(Renderer& renderer, ecs::World& world, GiScene& scene, const Args& o, RenderSettings settings) {
    std::string error;
    const auto& d = scene.desc;
    const bool screen = settings.final_gather != FinalGather::Off;
    const U warm = screen ? renderer.still_frames() : 1;
    auto run = [&](U frames) {
        std::vector<std::uint8_t> pixels;
        for (U i = 0; i < frames; ++i) {
            world.advance_tick();
            if (!renderer.render_to_image(world, settings, pixels, error)) return false;
        }
        return true;
    };
    if (o.action == "sheet") {
        assets::Image image;
        image.width = o.width * 4;
        image.height = o.height;
        image.pixels.resize(static_cast<std::size_t>(image.width) * image.height * 4);
        const auto on = settings;
        std::size_t offset = 0;
        for (const U mode : {0u, 1u, 42u, 43u}) {
            settings = on;
            if (mode == 0) { settings.final_gather = FinalGather::Off; settings.gi_bounce = GiBounce::Off; }
            settings.debug_view = mode > 1 ? mode : 0;
            if (mode == 1) {
                U settled = 0;
                if (!settle_clipmap(renderer, world, settings, 900, settled, error) || !run(o.frames ? o.frames : warm)) return fail(error);
            }
            std::vector<std::uint8_t> pixels;
            world.advance_tick();
            if (!renderer.render_to_image(world, settings, pixels, error)) return fail(error);
            const std::size_t row = static_cast<std::size_t>(o.width) * 4;
            for (std::size_t y = 0; y < o.height; ++y) std::copy_n(pixels.data() + y * row, row, image.pixels.data() + y * row * 4 + offset);
            offset += row;
        }
        return platform::write_file(o.out, assets::encode_png(image)) || fail("cannot write sheet");
    }
    const bool response = o.action == "response";
    const bool path = o.action == "path";
    if (response && o.kind != GiSceneKind::Lamp && o.kind != GiSceneKind::Door && o.kind != GiSceneKind::Emissive) return fail("response needs lamp, door or emissive");
    if (response && o.kind == GiSceneKind::Lamp && !gi_scene_light(world, scene, false)) return fail("no lamp");
    if (response && o.kind == GiSceneKind::Lamp) {
        U settled = 0;
        if (!settle_clipmap(renderer, world, settings, 900, settled, error)) return fail(error);
    }
    if (!run(warm)) return fail(error);
    const U count = o.frames ? o.frames : response ? 240u : path ? 32u : 64u;
    std::vector<std::vector<double>> curves(d.points.size());
    std::vector<Rgb> sums(d.points.size());
    settings.debug_view = screen ? 42u : 45u;
    std::vector<std::vector<double>> rays(d.points.size());
    const bool measure = screen && o.action == "measure";
    double image_sum = 0;
    for (U pass = 0; pass <= (measure ? 1u : 0u); ++pass) {
        renderer.measure_gather_ray(pass != 0);
        for (U frame = 0; frame <= count; ++frame) {
            if (response && frame == 1) {
                if (o.kind == GiSceneKind::Lamp && !gi_scene_light(world, scene, true)) return fail("no lamp");
                if (o.kind == GiSceneKind::Emissive && !gi_enable_emitter(renderer, world, scene, error)) return fail(error);
            }
            if (path) {
                auto* t = world.get<scene::Transform>(scene.camera);
                t->position.x = d.eye[0] + static_cast<float>(frame) * 0.02f;
                t->rotation = quat_from_euler_degrees(d.pitch, d.yaw + static_cast<float>(frame) * 0.1f, 0);
            }
            if (response && frame > 0) gi_scene_step(world, scene, frame);
            world.advance_tick();
            std::vector<float> pixels;
            if (!renderer.render_to_float(world, settings, pixels, error)) return fail(error);
            if (screen && renderer.stats().final_gather != settings.final_gather) return fail(renderer.stats().final_gather_reason);
            if (measure && pass == 0 && frame > 0) {
                double sum = 0;
                for (std::size_t k = 0; k < pixels.size(); k += 4) sum += luma({static_cast<double>(pixels[k]), static_cast<double>(pixels[k + 1]), static_cast<double>(pixels[k + 2])});
                image_sum += sum * 4 / static_cast<double>(pixels.size()) / static_cast<double>(renderer.frame_pre_exposure());
            }
            const Camera& camera = *world.get_read<Camera>(scene.camera);
            const auto transform = Extractor::world_matrix(world, scene.camera);
            for (std::size_t i = 0; i < d.points.size(); ++i) {
                const auto& at = d.points[i].position;
                const auto px = world_to_screen_point(camera, transform, o.width, o.height, {static_cast<float>(at[0]), static_cast<float>(at[1]), static_cast<float>(at[2])});
                if (px.z <= 0 || px.x < 0 || px.y < 0 || px.x >= static_cast<float>(o.width) || px.y >= static_cast<float>(o.height)) continue;
                const auto first = (static_cast<std::size_t>(px.y) * o.width + static_cast<U>(px.x)) * 4;
                Rgb rgb{};
                for (std::size_t k = 0; k < 3; ++k) {
                    rgb[k] = static_cast<double>(pixels[first + k]) / static_cast<double>(renderer.frame_pre_exposure());
                    if (frame && pass == 0) sums[i][k] += rgb[k];
                }
                if (pass == 0 || frame) (pass ? rays[i] : curves[i]).push_back(luma(rgb));
            }
        }
    }
    renderer.measure_gather_ray(false);
    if (measure && (o.kind == GiSceneKind::Box || o.kind == GiSceneKind::BoxWhite)) {
        const double ref = gi_reference_mean(world, scene, o.width, o.height, std::min(o.rays, 1024u));
        const double value = image_sum / count;
        std::printf("image mean %.6f reference %.6f relative error %.6f\n", value, ref, std::abs(value - ref) / std::max(ref, 1e-8));
    }
    for (std::size_t i = 0; i < d.points.size(); ++i) {
        const auto& curve = curves[i];
        if (curve.size() < 2) { std::printf("%s outside view\n", d.points[i].name.c_str()); continue; }
        Rgb mean = sums[i];
        for (auto& x : mean) x /= static_cast<double>(curve.size() - 1);
        const auto ref = gi_reference(d, d.points[i], GiReferenceOptions{o.rays});
        const double avg = luma(mean);
        double variance = 0;
        std::vector<double> changes;
        for (std::size_t j = 1; j < curve.size(); ++j) {
            variance += (curve[j] - avg) * (curve[j] - avg);
            changes.push_back(std::abs(curve[j] - curve[j - 1]) / std::max(avg, 1e-8));
        }
        const double relative = std::sqrt(variance / static_cast<double>(curve.size() - 1)) / std::max(avg, 1e-8);
        std::printf("%s mean %.6f %.6f %.6f reference %.6f %.6f %.6f relative error %.6f p95 %.6f deviation %.6f\n",
                    d.points[i].name.c_str(), mean[0], mean[1], mean[2], ref[0], ref[1], ref[2],
                    std::abs(avg - luma(ref)) / std::max(luma(ref), 1e-8), percentile(changes, 0.95), relative);
        if (o.kind == GiSceneKind::Bleed || o.kind == GiSceneKind::TwoWalls) {
            const bool blue = o.kind == GiSceneKind::TwoWalls;
            const auto channel = blue ? 2u : 1u;
            const double ratio = mean[0] / std::max(mean[channel], 1e-10);
            const double want = ref[0] / std::max(ref[channel], 1e-10);
            std::printf("  red over %s %.6f reference %.6f ratio error %.6f\n", blue ? "blue" : "green", ratio, want, std::abs(ratio - want) / std::max(want, 1e-8));
        }
        if (measure && !rays[i].empty()) {
            double sum = 0, squares = 0;
            for (double y : rays[i]) { sum += y; squares += y * y; }
            const double n = static_cast<double>(rays[i].size());
            const double raw = sum / n;
            const double s1 = std::sqrt(std::max(0.0, squares / n - raw * raw)) / std::max(raw, 1e-8);
            std::printf("  single ray mean %.6f s1 %.6f raw error %.6f\n", raw, s1, std::abs(raw - luma(ref)) / std::max(luma(ref), 1e-8));
        }
        if (response) {
            const double last = curve.back();
            std::size_t t = curve.size() - 1;
            while (t > 0 && std::abs(curve[t - 1] - last) <= 0.1 * std::abs(last - curve[0])) --t;
            std::printf("  step %.6f to %.6f, 90 percent at frame %zu\n", curve.front(), last, t);
        }
    }
    if (!o.out.empty()) {
        settings.debug_view = o.debug;
        assets::Image img;
        img.width = o.width; img.height = o.height;
        world.advance_tick();
        if (!renderer.render_to_image(world, settings, img.pixels, error)) return fail(error);
        if (!platform::write_file(o.out, assets::encode_png(img))) return fail("cannot write view");
    }
    return true;
}

int cmd_gi(std::span<const std::string_view> args) {
    Args o;
    if (!parse_gi_arguments(args, o)) {
        std::printf("usage: jage gi measure|sheet|cost|response|path <scene> [--tier off|low|medium|high] [--split 2|4] [--size WxH] [--frames N] [--rays N] [--debug view] [--no-temporal] [--out png]\n");
        return 2;
    }
    const jobs::ScopedStart pool;
    r::DeviceDesc desc;
    auto dev = r::create_device(desc);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { fail("a native graphics device is required"); return 1; }
    Renderer renderer(*dev);
    ecs::World world;
    GiScene scene;
    std::string error;
    if (!renderer.init(error) || !build_gi_scene(renderer, world, o.kind, scene, error)) { fail(error); return 1; }
    auto s = test_scene_settings();
    s.width = o.width;
    s.height = o.height;
    s.post_effects = false;
    s.msaa = 1;
    s.scene_clipmap = o.tier;
    s.gi_bounce = o.tier == SceneClipmapTier::Off ? GiBounce::Off : GiBounce::Pixel;
    s.final_gather = o.tier == SceneClipmapTier::High ? FinalGather::High : o.tier == SceneClipmapTier::Medium ? FinalGather::Medium : FinalGather::Off;
    s.final_gather_temporal = o.temporal;
    s.depth_normals_prepass = s.final_gather != FinalGather::Off;
    split_screen(world, scene.camera, o.split);
    U settled = 0;
    RenderSettings cells = s;
    cells.final_gather = FinalGather::Off;
    if (!settle_clipmap(renderer, world, cells, 900, settled, error)) { fail(error); return 1; }
    world.advance_tick();
    std::vector<std::uint8_t> first;
    if (!renderer.render_to_image(world, s, first, error)) { fail(error); return 1; }
    const auto& st = renderer.stats();
    std::printf("%s tier %s, final gather %s (%s), trace %ux%u, %llu bytes, settled %u frames\n",
                std::string(gi_scene_kind_name(o.kind)).c_str(), std::string(scene_clipmap_tier_name(o.tier)).c_str(),
                std::string(final_gather_name(st.final_gather)).c_str(), std::string(st.final_gather_reason).c_str(), st.gi_trace_width, st.gi_trace_height,
                static_cast<unsigned long long>(st.gi_gpu_bytes), settled);
    if (st.final_gather != s.final_gather) { fail(st.final_gather_reason); return 1; }
    return (o.action == "cost" ? cost(renderer, world, o, s) : inspect(renderer, world, scene, o, s)) ? 0 : 1;
}
}  // namespace
}  // namespace jage::renderer

JAGE_COMMAND("gi", "renderer", "measure indirect light against the CPU reference, save a sheet, time a tier, measure response to a change or follow a moving camera",
             "measure|sheet|cost|response|path <scene> [--tier off|low|medium|high] [--split 2|4] [--size WxH] [--frames N] [--rays N] [--debug lit|irradiance|rays|history|bounce] [--no-temporal] [--out png]", &jage::renderer::cmd_gi, None,
             {.values = "tier split size frames rays debug", .paths = "out", .flags = "no-temporal"});
