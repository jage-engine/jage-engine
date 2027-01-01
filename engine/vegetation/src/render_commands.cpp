#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <string>

#include "render_commands.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/terrain/render.hpp"
#include "jage/vegetation/render.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/weather.hpp"

namespace jage::vegetation {
namespace rn = renderer;
using core::json::Array;
using core::json::Object;
using core::json::Value;

namespace view {
std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
bool flag(std::span<const std::string_view> args, std::string_view name) { return std::find(args.begin(), args.end(), name) != args.end(); }
std::uint32_t number(std::span<const std::string_view> args, std::string_view name, std::uint32_t fallback) {
    const std::string v = option(args, name, "");
    return v.empty() ? fallback : static_cast<std::uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
}
bool vec3(const std::string& text, schema::Vec3& out) { return std::sscanf(text.c_str(), "%f,%f,%f", &out.x, &out.y, &out.z) == 3; }
std::unique_ptr<rhi::Device> device(std::string& error) {
    rhi::DeviceDesc dd;
    dd.name = "vegetation-render";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == rhi::Backend::Null) { error = "no native GPU backend"; return nullptr; }
    return dev;
}
Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }


using scene_detail::ProjectScene;

// The frames drawn and what the last one held
int report(rn::Renderer& r, ecs::World& world, VegetationRenderer& cells, const rn::RenderSettings& s, std::uint32_t frames, bool json, const std::string& out) {
    std::string error;
    std::vector<std::uint8_t> px;
    for (std::uint32_t f = 0; f < std::max(frames, 1u); ++f)
        if (!r.render_to_image(world, s, px, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (!out.empty()) {
        assets::Image img;
        img.width = s.width;
        img.height = s.height;
        img.pixels = px;
        if (!platform::write_file(out, assets::encode_png(img))) { std::printf("cannot write %s\n", out.c_str()); return 1; }
    }
    const RenderStats& v = cells.stats();
    const rn::RenderStats& rs = r.stats();
    if (json) {
        Object o;
        o.emplace_back("slots", whole(v.slots));
        o.emplace_back("grown_slots", whole(v.grown_slots));
        o.emplace_back("blocks", whole(v.blocks));
        o.emplace_back("caster_blocks", whole(v.caster_blocks));
        o.emplace_back("instances", whole(v.instances));
        o.emplace_back("occlusion_tested_blocks", whole(v.occlusion_tested_blocks));
        o.emplace_back("occluded_blocks", whole(v.occluded_blocks));
        o.emplace_back("occluded_instances", whole(v.occluded_instances));
        o.emplace_back("casters", whole(v.casters));
        o.emplace_back("draws", whole(rs.vegetation_draws));
        o.emplace_back("shadow_draws", whole(rs.vegetation_shadow_draws));
        o.emplace_back("commands", whole(rs.vegetation_commands));
        o.emplace_back("grown_blocks", whole(v.grown_blocks));
        o.emplace_back("stage", Value(v.gpu ? "gpu" : "cpu"));
        o.emplace_back("pages_uploaded", whole(v.pages_uploaded));
        o.emplace_back("bytes_uploaded", whole(v.bytes_uploaded));
        std::printf("%s\n", core::json::write(Value(std::move(o))).c_str());
    } else {
        std::printf("%s stage: %u of %u chunk slots grown, %u blocks with %llu instances, %u caster blocks with %llu casters, %u camera and %u caster draws, %u commands\n", v.gpu ? "GPU" : "CPU", v.grown_slots,
                    v.slots, v.blocks, static_cast<unsigned long long>(v.instances), v.caster_blocks, static_cast<unsigned long long>(v.casters), rs.vegetation_draws, rs.vegetation_shadow_draws, rs.vegetation_commands);
    }
    return 0;
}


// ---- jage vegetation bench (manual 48, "Bench")

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}
std::vector<std::string> split(const std::string& text) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at <= text.size()) {
        const std::size_t c = text.find(',', at);
        out.push_back(text.substr(at, c == std::string::npos ? std::string::npos : c - at));
        if (c == std::string::npos) break;
        at = c + 1;
    }
    return out;
}
bool timed_frames(rhi::Device& dev, rn::Renderer& r, ecs::World& w, const rn::RenderSettings& s, VegetationRenderer& cells, std::uint32_t frames, std::uint32_t first,
                  const std::function<void(std::uint32_t)>& move, double frame_seconds, Timed& out, std::string& error, bool span) {
    rhi::TextureDesc td;
    td.width = s.width;
    td.height = s.height;
    td.format = rhi::Format::RGBA16Float;
    td.usage = rhi::TextureUsage::CopyDest | rhi::TextureUsage::CopySource;
    td.name = "vegetation-bench-target";
    const rhi::TextureHandle target = dev.create_texture(td);
    rendergraph::Graph graph(dev);
    graph.set_gpu_timing(rendergraph::GpuTiming::On);
    graph.set_frame_timer(span);
    constexpr std::uint32_t kSettle = 4;
    bool ok = true;
    for (std::uint32_t f = 0; f < frames + kSettle && ok; ++f) {
        move(first + f);
        const auto t0 = std::chrono::steady_clock::now();
        dev.begin_frame();
        graph.begin();
        const rendergraph::TextureId id = graph.import_texture(target, rhi::ResourceState::Common, "vegetation-bench-target");
        rn::RenderSettings at = s;
        at.time_seconds += (first + f) * frame_seconds;
        r.render(w, graph, id, at);
        graph.export_resource(id, rhi::ResourceState::Common);
        if (!graph.compile()) { error = "render graph did not compile"; ok = false; break; }
        graph.execute();
        dev.end_frame();
        if (f < kSettle) continue;
        if (r.stats().occlusion) ++out.active;
        if (r.stats().occlusion_paused) ++out.paused;
        out.frame_cpu.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        if (span && s.occlusion == rn::Occlusion::On) {
            const auto& passes = graph.frame_data().passes;
            if (std::none_of(passes.begin(), passes.end(), [](const auto& pass) { return !pass.culled && pass.name == "occlusion-prepass"; })) {
                error = "the forced camera pyramid lost its occluder pass";
                ok = false;
                break;
            }
        }
        out.collect.push_back(cells.stats().collect_ms);
        out.grow.push_back(cells.stats().grow_ms);
        out.cull.push_back(cells.stats().cull_ms);
        const auto& data = graph.frame_data();
        if (span && data.gpu_frame >= kSettle && data.gpu_frame_ns) out.frame_gpu.push_back(static_cast<double>(data.gpu_frame_ns) / 1e6);
        if (data.timed.empty() || data.timed_frame < kSettle) continue;
        std::uint64_t all = 0;
        std::map<std::string, std::uint64_t> per;
        for (const rendergraph::PassStats& p : graph.frame_data().passes) { all += p.gpu_ns; per[p.name] += p.gpu_ns; }
        if (all == 0) continue;
        if (!span) out.frame_gpu.push_back(static_cast<double>(all) / 1e6);
        for (const auto& [name, ns] : per) out.pass_ms[name].push_back(static_cast<double>(ns) / 1e6);
    }
    dev.wait_idle();
    for (const auto& t : graph.drain_frame_times())
        if (t.frame >= kSettle) out.frame_gpu.push_back(static_cast<double>(t.ns) / 1e6);
    graph.release();
    dev.destroy(target);
    return ok;
}

int bench_command(Args args, const Positions& pos, const BenchSource* source) {
    const bool json = flag(args, "--json");
    const auto usage = [] { std::printf("jage vegetation bench <project> <world> [--reach <m,...>] [--tint surface,layer_mean] [--stage auto|cpu|gpu] [--size WxH] [--frames n] [--eye x,y,z] [--target x,y,z] [--wind <m/s>] [--gustiness <0..1>] [--still] [--no-shadows] [--no-casters] [--no-prepass] [--layers <table>] [--json]\n"); return 2; };
    if (!source && pos.size() != 2) return usage();
    unsigned w = 1920, h = 1080;
    if (const std::string size = option(args, "--size", ""); !size.empty() && std::sscanf(size.c_str(), "%ux%u", &w, &h) != 2) return usage();
    const std::uint32_t frames = std::clamp(number(args, "--frames", 60), 1u, 10000u);
    const std::string stage_name = option(args, "--stage", "auto");
    if (stage_name != "auto" && stage_name != "cpu" && stage_name != "gpu") return usage();
    const StageMode mode = stage_name == "cpu" ? StageMode::Cpu : stage_name == "gpu" ? StageMode::Gpu : StageMode::Auto;
    std::vector<float> reaches;
    for (const std::string& t : split(option(args, "--reach", "70,150"))) {
        char* end = nullptr;
        const float m = std::strtof(t.c_str(), &end);
        if (t.empty() || *end != 0 || !(m > 0)) return usage();
        reaches.push_back(m);
    }
    std::vector<bool> tints;  // true: surface
    for (const std::string& t : split(option(args, "--tint", "surface,layer_mean"))) {
        if (t != "surface" && t != "layer_mean") return usage();
        tints.push_back(t == "surface");
    }
    const bool still = flag(args, "--still"), shadows = !flag(args, "--no-shadows"), casters = !flag(args, "--no-casters"), prepass = !flag(args, "--no-prepass");
    // a wind of the bench's own along x in place of the scene's, with gust fronts by the gustiness
    weather::Weather wind;
    wind.preset = weather::WeatherPreset::Custom;
    wind.wind_direction = 90;
    const std::string speed = option(args, "--wind", ""), gustiness = option(args, "--gustiness", "0");
    if (std::sscanf(gustiness.c_str(), "%f", &wind.gustiness) != 1 || !(wind.gustiness >= 0 && wind.gustiness <= 1)) return usage();
    if (!speed.empty() && (std::sscanf(speed.c_str(), "%f", &wind.wind_speed) != 1 || !(wind.wind_speed >= 0 && wind.wind_speed <= 60))) return usage();
    if (speed.empty() && wind.gustiness > 0) return usage();
    const weather::ResolvedWeather air = weather::resolve(wind, 0, 60);
    const double frame_seconds = speed.empty() ? 0.0 : 1.0 / 60.0;
    std::string error;
    std::unique_ptr<rhi::Device> dev = device(error);
    if (dev == nullptr) { std::printf("%s\n", error.c_str()); return 1; }
    if (!dev->capabilities().timestamps) { std::printf("the device gives no GPU timestamps\n"); return 1; }
    rn::Renderer r(*dev);
    if (!r.init(error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (source && source->measure) return source->measure(*dev, r, w, h, frames, json);
    const float greatest_asked = *std::max_element(reaches.begin(), reaches.end());
    ProjectScene ps;
    const bool project = source == nullptr;
    if (project && !scene_detail::open_project(pos[0], pos[1], option(args, "--layers", ""), ps, error)) { std::printf("%s\n", error.c_str()); return 2; }
    Array runs;
    for (const bool surface : tints) {
        BenchView view;
        auto& [stage, cells, eye, target, plant_reach, resources] = view;
        if (source) {
            if (!source->prepare(r, surface, greatest_asked, shadows, view, error)) { std::printf("%s\n", error.c_str()); return 1; }
        } else {
            Table table = ps.world.table;
            for (VegetationClass& k : table.source.classes) k.tint = surface ? VegetationTint::Surface : VegetationTint::LayerMean;
            eye = ps.eye;
            target = {eye.x + 40, eye.y - 25, eye.z + 40};
            if (!option(args, "--eye", "").empty() && !vec3(option(args, "--eye", ""), eye)) return usage();
            if (!option(args, "--target", "").empty() && !vec3(option(args, "--target", ""), target)) return usage();
            if (!scene_detail::draw_project(r, ps, eye, target, table, nullptr, error)) { std::printf("%s\n", error.c_str()); return 1; }
            stage = &ps.stage;
            cells = ps.cells.get();
            plant_reach = table.greatest_reach;
        }
        cells->set_stage(mode);
        ecs::World* world = &stage->world;
        // a walk at 1.4 m/s and 60 frames a second along x, so every frame's eye moves and the stage culls
        const auto move = [&](std::uint32_t f) {
            const float dx = still ? 0.0f : 1.4f / 60.0f * static_cast<float>(f);
            scene_detail::aim(*stage, {eye.x + dx, eye.y, eye.z}, {target.x + dx, target.y, target.z});
            if (speed.empty()) return;
            rn::FrameOverride& o = r.frame_override();
            o.wind = true;
            o.wind_velocity[0] = air.wind_speed;
            o.gusts = weather::gust_field(air, 20.0 + f / 60.0);
        };
        std::uint32_t frame = 0;
        for (const float reach_m : reaches) {
            rn::RenderSettings s = scene_detail::check_settings(w, h);
            s.shadows = shadows;
            s.vegetation_shadows = casters;
            if (!prepass) s.depth_normals_prepass = false;
            const float scale = plant_reach > 0 ? std::clamp(reach_m / plant_reach, 0.25f, 1.0f) : 1.0f;
            s.vegetation_reach = scale;
            // every block in reach grown before the timed frames
            std::vector<std::uint8_t> px;
            rn::RenderSettings warm = s;
            warm.width = std::min(w, 320u);
            warm.height = std::min(h, 180u);
            for (int f = 0; f < 64; ++f) {
                move(frame);
                if (!r.render_to_image(*world, warm, px, error)) { std::printf("%s\n", error.c_str()); return 1; }
                if (cells->stats().waiting_blocks == 0) break;
            }
            Timed on, off;
            if (!timed_frames(*dev, r, *world, s, *cells, frames, frame, move, frame_seconds, on, error)) { std::printf("%s\n", error.c_str()); return 1; }
            const RenderStats v = cells->stats();
            std::uint64_t triangles = 0;
            Array counts;
            for (std::size_t p = 0; p < cells->cover_table().plants.size(); ++p) {
                const auto levels = cells->levels(p);
                for (std::size_t l = 0; l < levels.size(); ++l) {
                    const DrawnLevel& at = levels[l];
                    const std::uint64_t n = at.places * at.triangles;
                    triangles += n;
                    counts.emplace_back(Object{{"plant", whole(p)}, {"level", whole(l)}, {"places", whole(at.places)}, {"triangles", whole(n)}});
                }
            }
            const rn::RenderStats rs = r.stats();
            rn::RenderSettings bare = s;
            bare.vegetation_cells = false;
            if (!timed_frames(*dev, r, *world, bare, *cells, frames, frame, move, frame_seconds, off, error)) { std::printf("%s\n", error.c_str()); return 1; }
            frame += frames + 4;
            const auto pass = [](const Timed& t, const std::string& name) { const auto it = t.pass_ms.find(name); return it == t.pass_ms.end() ? 0.0 : median(it->second); };
            double stage_ms = 0;
            Object gpu;
            for (const char* name : {"vegetation-upload", "vegetation-grow", "vegetation-count", "vegetation-scan", "vegetation-scatter", "vegetation-lean"}) {
                const double ms = pass(on, name);
                stage_ms += ms;
                gpu.emplace_back(std::string(name).substr(11), Value(ms));
            }
            const double frame_on = median(on.frame_gpu), frame_off = median(off.frame_gpu);
            gpu.emplace_back("stage", Value(stage_ms));
            gpu.emplace_back("frame_on", Value(frame_on));
            gpu.emplace_back("frame_off", Value(frame_off));
            gpu.emplace_back("draws", Value(frame_on - stage_ms - frame_off));
            Array passes;
            for (const auto& [name, ms] : on.pass_ms) {
                const double a = median(ms), b = pass(off, name);
                if (a == 0 && b == 0) continue;
                passes.emplace_back(Object{{"name", Value(name)}, {"on", Value(a)}, {"off", Value(b)}});
            }
            Object cpu{{"collect", Value(median(on.collect))}, {"grow", Value(median(on.grow))}, {"cull", Value(median(on.cull))}, {"frame_on", Value(median(on.frame_cpu))}, {"frame_off", Value(median(off.frame_cpu))}};
            Object run{{"camera_triangles", whole(triangles)}, {"plant_levels", Value(std::move(counts))}, {"tint", Value(surface ? "surface" : "layer_mean")}, {"reach_m", Value(static_cast<double>(scale * plant_reach))}, {"asked_m", Value(static_cast<double>(reach_m))},
                       {"reach_scale", Value(static_cast<double>(scale))}, {"stage", Value(v.gpu ? "gpu" : "cpu")}, {"blocks", whole(v.blocks)}, {"caster_blocks", whole(v.caster_blocks)},
                       {"instances", whole(v.instances)}, {"casters", whole(v.casters)}, {"draws", whole(rs.vegetation_draws)}, {"shadow_draws", whole(rs.vegetation_shadow_draws)},
                       {"commands", whole(rs.vegetation_commands)}, {"grown_blocks", whole(v.grown_blocks)}, {"pages_uploaded", whole(v.pages_uploaded)}, {"bytes_uploaded", whole(v.bytes_uploaded)},
                       {"cpu_ms", Value(std::move(cpu))}, {"gpu_ms", Value(std::move(gpu))}, {"passes", Value(std::move(passes))}};
            if (!json)
                std::printf("%s %.0f m (%s stage): %llu instances, %llu casters, %u draws, %u commands; GPU stage %.3f ms, draws %.3f ms, frame %.3f ms (%.3f without cells); CPU collect %.3f ms (grow %.3f, cull %.3f); %llu bytes uploaded\n",
                            surface ? "surface" : "layer_mean", static_cast<double>(scale * plant_reach), v.gpu ? "GPU" : "CPU", static_cast<unsigned long long>(v.instances), static_cast<unsigned long long>(v.casters),
                            rs.vegetation_draws, rs.vegetation_commands, stage_ms, frame_on - stage_ms - frame_off, frame_on, frame_off, median(on.collect), median(on.grow), median(on.cull),
                            static_cast<unsigned long long>(v.bytes_uploaded));
            runs.emplace_back(std::move(run));
        }
    }
    if (json) {
        Object o{{"scene", Value(project ? pos[1] : source->name)}, {"width", whole(w)}, {"height", whole(h)}, {"frames", whole(frames)}, {"moving", Value(!still)},
                 {"shadows", Value(shadows)}, {"wind_mps", speed.empty() ? Value() : Value(static_cast<double>(air.wind_speed))}, {"gustiness", Value(static_cast<double>(wind.gustiness))}, {"device", Value(std::string(dev->capabilities().device_name))}, {"runs", Value(std::move(runs))}};
        std::printf("%s\n", core::json::write(Value(std::move(o))).c_str());
    }
    return 0;
}

int render_cells(Args args, const Positions& pos, Draw draw) {
    const bool json = flag(args, "--json");
    if (!draw && pos.size() != 2) { std::printf("jage vegetation render <project> <world> [--size WxH] [--frames n] [--eye x,y,z] [--target x,y,z] [--stage auto|cpu|gpu] [--tint surface|layer_mean] [--reach m] [--layers <table>] [--no-shadows] [--out <png>] [--json]\n"); return 2; }
    unsigned w = 640, h = 360;
    if (const std::string size = option(args, "--size", ""); !size.empty() && std::sscanf(size.c_str(), "%ux%u", &w, &h) != 2) { std::printf("--size takes WxH\n"); return 2; }
    const std::uint32_t frames = number(args, "--frames", 2);
    const std::string stage_name = option(args, "--stage", "auto");
    if (stage_name != "auto" && stage_name != "cpu" && stage_name != "gpu") { std::printf("--stage takes auto, cpu or gpu\n"); return 2; }
    const StageMode mode = stage_name == "cpu" ? StageMode::Cpu : stage_name == "gpu" ? StageMode::Gpu : StageMode::Auto;
    std::string error;
    std::unique_ptr<rhi::Device> dev = device(error);
    if (dev == nullptr) { std::printf("%s\n", error.c_str()); return 1; }
    rn::Renderer r(*dev);
    if (!r.init(error)) { std::printf("%s\n", error.c_str()); return 1; }
    rn::RenderSettings s = scene_detail::check_settings(w, h);
    s.shadows = !flag(args, "--no-shadows");
    const std::string out = option(args, "--out", ""), tint = option(args, "--tint", "");
    if (!tint.empty() && tint != "surface" && tint != "layer_mean") { std::printf("--tint takes surface or layer_mean\n"); return 2; }
    const std::string reach = option(args, "--reach", "");
    float reach_m = 0;
    if (!reach.empty() && (std::sscanf(reach.c_str(), "%f", &reach_m) != 1 || reach_m <= 0)) { std::printf("--reach takes metres\n"); return 2; }
    if (draw) return draw(args, r, s, mode, reach_m, frames, json, out);
    ProjectScene ps;
    if (!scene_detail::open_project(pos[0], pos[1], option(args, "--layers", ""), ps, error)) { std::printf("%s\n", error.c_str()); return 2; }
    schema::Vec3 eye = ps.eye, target{};
    if (!option(args, "--eye", "").empty() && !vec3(option(args, "--eye", ""), eye)) { std::printf("--eye takes x,y,z\n"); return 2; }
    target = {eye.x + 40, eye.y - 25, eye.z + 40};
    if (!option(args, "--target", "").empty() && !vec3(option(args, "--target", ""), target)) { std::printf("--target takes x,y,z\n"); return 2; }
    Table table = ps.world.table;
    if (!tint.empty()) for (VegetationClass& k : table.source.classes) k.tint = tint == "surface" ? VegetationTint::Surface : VegetationTint::LayerMean;
    if (reach_m > 0 && table.greatest_reach > 0) s.vegetation_reach = std::clamp(reach_m / table.greatest_reach, 0.25f, 1.0f);
    if (!scene_detail::draw_project(r, ps, eye, target, table, nullptr, error)) { std::printf("%s\n", error.c_str()); return 1; }
    ps.cells->set_stage(mode);
    return report(r, ps.stage.world, *ps.cells, s, frames, json, out);
}

int render_command(Args args) {
    Positions pos;
    const auto& options = core::find_command("vegetation")->options;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (!args[i].starts_with("--")) { pos.emplace_back(args[i]); continue; }
        const auto kind = options.kind(args[i]);
        if (kind == core::OptionKind::Unknown || (kind != core::OptionKind::Flag && ++i == args.size())) return 2;
    }
    if (pos.empty()) {
        if (const auto part = core::command_part("vegetation", args)) return part(args);
    } else if (const auto* part = core::command_parts.find("vegetation", args.front())) {
        for (auto arg : args) if (part->options.kind(arg) != core::OptionKind::Unknown) return 2;
    }
    return args.front() == "bench" ? bench_command(args, pos, nullptr) : render_cells(args, pos, nullptr);
}

[[maybe_unused]] const bool g_command = (set_render_command(&render_command), true);

}  // namespace view
}  // namespace jage::vegetation
