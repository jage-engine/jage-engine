// source: own, manual 15 "Sun shadow cache"

// `jage shadow cache` (manual 15, "Sun shadow cache: debug view, CLI and MCP"): the sun cache of a quality scene, counted and timed.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;
using core::json::Array;
using core::json::Object;
using core::json::Value;

namespace {
schema::Vec3 turn(const schema::Quat& q, const schema::Vec3& v) {
    const schema::Vec3 u{q.x, q.y, q.z};
    const auto cross = [](const schema::Vec3& a, const schema::Vec3& b) { return schema::Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; };
    const schema::Vec3 c1 = cross(u, v);
    const schema::Vec3 t{c1.x + q.w * v.x, c1.y + q.w * v.y, c1.z + q.w * v.z};
    const schema::Vec3 c2 = cross(u, t);
    return {v.x + 2 * c2.x, v.y + 2 * c2.y, v.z + 2 * c2.z};
}

const char* motion_name(SunCacheMotion m) noexcept { return m == SunCacheMotion::Still ? "still" : m == SunCacheMotion::Crate ? "crate moving" : "camera walking"; }

Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }

std::string fixed(double v, int digits) {
    char b[64];
    std::snprintf(b, sizeof b, "%.*f", digits, v);
    return b;
}

double median_of(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// One frame's counts of the sun cache as sun_shadow_state reports them, and per level of the first sun what its static tile did.
struct FrameCounts {
    std::uint32_t drawn = 0, kept = 0, scrolled = 0, moving = 0, moving_kept = 0, strips = 0, rects = 0, picks = 0, casters = 0, turns = 0;
    std::uint64_t texels = 0;
    std::vector<SunLevelDraw> levels;
};

FrameCounts counts_of(const SunShadowState& st) {
    FrameCounts c;
    c.drawn = st.drawn; c.kept = st.kept; c.scrolled = st.scrolled; c.moving = st.moving; c.moving_kept = st.moving_kept;
    c.strips = st.strips; c.rects = st.rects; c.picks = st.picks; c.casters = st.casters; c.turns = st.turns; c.texels = st.texels;
    if (!st.suns.empty()) for (const SunShadowLevelState& l : st.suns.front().levels) c.levels.push_back(l.draw);
    return c;
}


Value frame_json(const FrameCounts& c) {
    Object o;
    o.emplace_back("levels_drawn", whole(c.drawn));
    o.emplace_back("levels_kept", whole(c.kept));
    o.emplace_back("levels_scrolled", whole(c.scrolled));
    o.emplace_back("moving_drawn", whole(c.moving));
    o.emplace_back("moving_kept", whole(c.moving_kept));
    o.emplace_back("strips", whole(c.strips));
    o.emplace_back("rects", whole(c.rects));
    o.emplace_back("picks", whole(c.picks));
    o.emplace_back("casters", whole(c.casters));
    o.emplace_back("texels", whole(c.texels));
    o.emplace_back("turns", whole(c.turns));
    Array levels;
    for (const SunLevelDraw d : c.levels) levels.emplace_back(Value(sun_level_draw_name(d)));
    o.emplace_back("levels", Value(std::move(levels)));
    return Value(std::move(o));
}

// A case of a scene at a tier: `frames` frames after 8 warm ones, the counts a frame, GPU times of the sun's passes and the frame, CPU times of the sun cache and the recording.
struct CaseResult {
    double drawn = 0, kept = 0, scrolled = 0, moving = 0, casters = 0, texels = 0, level3_per_second = 0;
    double sun_gpu = 0, sun_gpu_max = 0, frame_gpu = 0, cache_cpu = 0, cache_cpu_max = 0, frame_cpu = 0;
    std::uint32_t levels = 0;
};

bool is_sun_pass(std::string_view name) { return name == "shadows" || name == "shadow-scroll-out" || name == "shadow-scroll-back"; }

bool measure_case(r::Device& dev, const QualityScene& qs, std::string_view tier, SunCacheMotion motion, std::uint32_t width, std::uint32_t height, std::uint32_t frames, CaseResult& out, std::string& error) {
    Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    RenderSettings tier_s;
    std::vector<std::string> issues;
    render_settings_from_json(quality_preset(tier), tier_s, issues);
    bool ok = true, visited = false;
    const QualitySceneVisit visit = [&](ecs::World& world, const RenderSettings& base) -> bool {
        visited = true;
        RenderSettings s;
        if (!sun_cache_settings(rnd, qs, tier, base, s, error)) return false;
        s.width = width; s.height = height;
        s.environment_amortised = true;  // as the player renders
        SunCacheMover mover;
        if (!sun_cache_mover(world, mover)) { error = std::string(qs.name) + " has no camera"; return false; }
        if (motion == SunCacheMotion::Crate && !mover.crate.valid()) { error = std::string(qs.name) + " has no crate to move"; return false; }
        r::TextureDesc td;
        td.width = width; td.height = height;
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        td.name = "shadow-cache-target";
        const r::TextureHandle target = dev.create_texture(td);
        rg::Graph graph(dev);
        graph.set_gpu_timing(rg::GpuTiming::On);
        struct Pending { double cache_cpu = 0, frame_cpu = 0; FrameCounts counts; };
        std::map<std::uint64_t, Pending> pending;
        std::vector<double> sun, frame_gpu, cache_cpu, frame_cpu;
        std::vector<FrameCounts> counted;
        constexpr std::uint32_t kWarm = 8;
        for (std::uint32_t k = 0; counted.size() < frames && k < frames + kWarm + 64 && ok; ++k) {
            sun_cache_move(world, mover, motion, k);
            const auto begin = std::chrono::steady_clock::now();
            dev.begin_frame();
            graph.begin();
            const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "shadow-cache-target");
            rnd.render(world, graph, id, s);
            graph.export_resource(id, r::ResourceState::Common);
            if (!graph.compile()) { error = "render graph did not compile"; ok = false; dev.end_frame(); break; }
            graph.execute();
            dev.end_frame();
            const double recorded = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
            dev.wait_idle();
            if (k < kWarm) continue;
            const Pending p{rnd.stats().sun_shadow_cache_ms, recorded, counts_of(rnd.sun_shadow_state())};
            const rg::FrameData& fd = graph.frame_data();
            pending[fd.frame] = p;
            const auto it = pending.find(fd.timed_frame);
            if (fd.timed.empty() || it == pending.end()) continue;
            std::uint64_t sh = 0, all = 0;
            for (const rg::PassTime& t : fd.timed) { all += t.gpu_ns; if (is_sun_pass(t.name)) sh += t.gpu_ns; }
            sun.push_back(static_cast<double>(sh) / 1e6);
            frame_gpu.push_back(static_cast<double>(all) / 1e6);
            cache_cpu.push_back(it->second.cache_cpu);
            frame_cpu.push_back(it->second.frame_cpu);
            counted.push_back(it->second.counts);
            pending.erase(pending.begin(), std::next(it));
        }
        if (ok && counted.size() < frames) { error = "the GPU timed " + std::to_string(counted.size()) + " of " + std::to_string(frames) + " frames"; ok = false; }
        dev.wait_idle();
        graph.release();
        dev.destroy(target);
        if (!ok) return false;
        const double n = static_cast<double>(counted.size());
        std::uint64_t level3 = 0;
        for (const FrameCounts& c : counted) {
            out.drawn += c.drawn; out.kept += c.kept; out.scrolled += c.scrolled; out.moving += c.moving; out.casters += c.casters; out.texels += static_cast<double>(c.texels);
            if (c.levels.size() > 3 && c.levels[3] == SunLevelDraw::Drawn) ++level3;
            out.levels = std::max(out.levels, static_cast<std::uint32_t>(c.levels.size()));
        }
        for (double* v : {&out.drawn, &out.kept, &out.scrolled, &out.moving, &out.casters, &out.texels}) *v /= n;
        out.level3_per_second = static_cast<double>(level3) / n * 60.0;  // frames at 60 Hz
        out.sun_gpu = median_of(sun);
        out.frame_gpu = median_of(frame_gpu);
        out.cache_cpu = median_of(cache_cpu);
        out.frame_cpu = median_of(frame_cpu);
        for (const double v : sun) out.sun_gpu_max = std::max(out.sun_gpu_max, v);
        for (const double v : cache_cpu) out.cache_cpu_max = std::max(out.cache_cpu_max, v);
        return true;
    };
    rnd.textures().set_mip_limit(tier_s.texture_mip_limit);
    if (!qs.run(rnd, tier_s, visit, error)) return false;
    if (!visited) { error = "the scene " + std::string(qs.name) + " rendered nothing"; return false; }
    return ok;
}

void split_names(const std::string& text, std::vector<std::string>& out) {
    out.clear();
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t c = text.find(',', start);
        const std::string part = text.substr(start, c == std::string::npos ? std::string::npos : c - start);
        if (!part.empty()) out.push_back(part);
        if (c == std::string::npos) break;
        start = c + 1;
    }
}

std::string case_row(std::string_view scene, std::string_view tier, SunCacheMotion m, const CaseResult& c) {
    return std::string(scene) + " | " + std::string(tier) + " | " + motion_name(m) + " | " + fixed(c.drawn, 2) + " | " + fixed(c.kept, 2) + " | " + fixed(c.scrolled, 2) + " | " + fixed(c.moving, 2) + " | " + fixed(c.casters, 1) + " | " +
           fixed(c.texels, 0) + " | " + (c.levels > 3 ? fixed(c.level3_per_second, 2) : std::string("no level 3")) + " | " + fixed(c.sun_gpu, 4) + " (" + fixed(c.sun_gpu_max, 4) + ") | " + fixed(c.frame_gpu, 4) + " | " + fixed(c.cache_cpu, 4) + " (" + fixed(c.cache_cpu_max, 4) + ") | " +
           fixed(c.frame_cpu, 4) + "\n";
}

Value case_json(std::string_view scene, std::string_view tier, SunCacheMotion m, const CaseResult& c) {
    Object o;
    o.emplace_back("scene", Value(std::string(scene)));
    o.emplace_back("tier", Value(std::string(tier)));
    o.emplace_back("case", Value(motion_name(m)));
    o.emplace_back("levels", whole(c.levels));
    o.emplace_back("levels_drawn", Value(c.drawn));
    o.emplace_back("levels_kept", Value(c.kept));
    o.emplace_back("levels_scrolled", Value(c.scrolled));
    o.emplace_back("moving_drawn", Value(c.moving));
    o.emplace_back("casters", Value(c.casters));
    o.emplace_back("texels", Value(c.texels));
    o.emplace_back("level3_redraws_per_second", c.levels > 3 ? Value(c.level3_per_second) : Value());
    o.emplace_back("sun_gpu_ms", Value(c.sun_gpu));
    o.emplace_back("sun_gpu_ms_largest", Value(c.sun_gpu_max));
    o.emplace_back("frame_gpu_ms", Value(c.frame_gpu));
    o.emplace_back("cache_cpu_ms", Value(c.cache_cpu));
    o.emplace_back("cache_cpu_ms_largest", Value(c.cache_cpu_max));
    o.emplace_back("frame_cpu_ms", Value(c.frame_cpu));
    return Value(std::move(o));
}

bool write_report(const std::string& file, const Value& v) {
    const std::string text = core::json::write(v);
    return platform::write_text(file, text);
}

// The still: frames rendered as images, each frame's counts, the last frame as a PNG.
int cache_still(r::Device& dev, const QualityScene& qs, std::string_view tier, SunCacheMotion motion, std::uint32_t width, std::uint32_t height, std::uint32_t frames, std::uint32_t debug_view, const std::string& out,
                const std::string& report) {
    Renderer rnd(dev);
    std::string error;
    if (!rnd.init(error)) { core::emit(core::Severity::Error, "renderer", "shadow cache: " + error); return 1; }
    RenderSettings tier_s;
    std::vector<std::string> issues;
    render_settings_from_json(quality_preset(tier), tier_s, issues);
    Array rows;
    std::vector<std::uint8_t> px;
    std::string text;
    const QualitySceneVisit visit = [&](ecs::World& world, const RenderSettings& base) -> bool {
        RenderSettings s;
        if (!sun_cache_settings(rnd, qs, tier, base, s, error)) return false;
        s.width = width; s.height = height;
        s.environment_amortised = true;
        s.debug_view = debug_view;
        SunCacheMover mover;
        if (!sun_cache_mover(world, mover)) { error = std::string(qs.name) + " has no camera"; return false; }
        if (motion == SunCacheMotion::Crate && !mover.crate.valid()) { error = std::string(qs.name) + " has no crate to move"; return false; }
        for (std::uint32_t k = 0; k < frames; ++k) {
            sun_cache_move(world, mover, motion, k);
            if (!rnd.render_to_image(world, s, px, error)) return false;
            const FrameCounts c = counts_of(rnd.sun_shadow_state());
            std::string levels;
            for (const SunLevelDraw d : c.levels) levels += (levels.empty() ? "" : " ") + std::string(sun_level_draw_name(d));
            text += "frame " + std::to_string(k + 1) + ": levels drawn " + std::to_string(c.drawn) + ", kept " + std::to_string(c.kept) + ", scrolled " + std::to_string(c.scrolled) + ", moving tiles drawn " + std::to_string(c.moving) +
                    " (kept " + std::to_string(c.moving_kept) + "), strips " + std::to_string(c.strips) + ", rects " + std::to_string(c.rects) + ", picks " + std::to_string(c.picks) + ", casters " + std::to_string(c.casters) + ", texels " + std::to_string(c.texels) + ", turns " + std::to_string(c.turns) + "; first sun: " +
                    (levels.empty() ? "none" : levels) + "\n";
            rows.emplace_back(frame_json(c));
        }
        return true;
    };
    rnd.textures().set_mip_limit(tier_s.texture_mip_limit);
    if (!qs.run(rnd, tier_s, visit, error)) { core::emit(core::Severity::Error, "renderer", "shadow cache: " + error); return 1; }
    if (!out.empty()) {
        assets::Image img;
        img.width = width; img.height = height; img.channels = 4; img.pixels = px;
        if (!platform::write_file(out, assets::encode_png(img))) { core::emit(core::Severity::Error, "renderer", "shadow cache: cannot write " + out); return 1; }
        text += "wrote " + out + " (" + std::to_string(width) + "x" + std::to_string(height) + ", " + std::string(qs.name) + ", tier " + std::string(tier) + ")\n";
    }
    if (!report.empty()) {
        Object o;
        o.emplace_back("scene", Value(std::string(qs.name)));
        o.emplace_back("tier", Value(std::string(tier)));
        o.emplace_back("case", Value(motion_name(motion)));
        o.emplace_back("width", whole(width));
        o.emplace_back("height", whole(height));
        o.emplace_back("debug_view", whole(debug_view));
        o.emplace_back("frames", Value(std::move(rows)));
        if (!write_report(report, Value(std::move(o)))) { core::emit(core::Severity::Error, "renderer", "shadow cache: cannot write " + report); return 1; }
    }
    std::fwrite(text.data(), 1, text.size(), stdout);
    return 0;
}
}  // namespace

bool sun_cache_mover(ecs::World& world, SunCacheMover& out) {
    out = {};
    out.camera = main_camera(world);
    if (!out.camera.valid()) {
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Camera>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) {
            const std::span<const ecs::Entity> ents = v.entities();
            for (std::uint32_t row = 0; row < v.count; ++row) if (v.enabled(row) && (!out.camera.valid() || ents[row].id() < out.camera.id())) out.camera = ents[row];
        }
    }
    const scene::Transform* ct = out.camera.valid() ? world.get<scene::Transform>(out.camera) : nullptr;
    if (ct == nullptr) return false;
    out.camera_at = ct->position;
    schema::Vec3 f = turn(ct->rotation, {0, 0, -1});
    f.y = 0;
    const float fl = std::sqrt(f.x * f.x + f.z * f.z);
    if (fl < 1e-4f) f = {0, 0, -1};
    else f = {f.x / fl, 0, f.z / fl};
    constexpr float kStep = 1.4f / 60.0f;  // 23 mm a frame
    out.walk = {f.x * kStep, 0, f.z * kStep};
    const schema::Vec3 view = turn(ct->rotation, {0, 0, -1});
    float best = 0;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<MeshRenderer>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const ecs::Entity> ents = v.entities();
        const std::span<const MeshRenderer> mrs = v.get_read<MeshRenderer>();
        const std::span<const scene::Transform> ts = v.get_read<scene::Transform>();
        for (std::uint32_t row = 0; row < v.count; ++row) {
            const scene::Transform& t = ts[row];
            if (!v.enabled(row) || mrs[row].shadow_casting_mode == ShadowCastingMode::Off || std::max({std::fabs(t.scale.x), std::fabs(t.scale.y), std::fabs(t.scale.z)}) > 4.0f) continue;
            const schema::Vec3 d{t.position.x - ct->position.x, t.position.y - ct->position.y, t.position.z - ct->position.z};
            if (d.x * view.x + d.y * view.y + d.z * view.z <= 0) continue;
            const float dist = d.x * d.x + d.y * d.y + d.z * d.z;
            if (!out.crate.valid() || dist < best || (dist == best && ents[row].id() < out.crate.id())) { out.crate = ents[row]; best = dist; out.crate_at = t.position; }
        }
    }
    return true;
}

void sun_cache_move(ecs::World& world, const SunCacheMover& m, SunCacheMotion motion, std::uint32_t k) {
    if (motion == SunCacheMotion::Still) return;
    if (motion == SunCacheMotion::Crate) {
        if (scene::Transform* t = world.get<scene::Transform>(m.crate); t != nullptr) t->position = {m.crate_at.x + 0.002f * static_cast<float>(k % 50), m.crate_at.y, m.crate_at.z};
    } else if (scene::Transform* t = world.get<scene::Transform>(m.camera); t != nullptr) {
        const float n = static_cast<float>(k);
        t->position = {m.camera_at.x + m.walk.x * n, m.camera_at.y, m.camera_at.z + m.walk.z * n};
    }
    world.advance_tick();
}

int shadow_cache_command(std::span<const std::string_view> args) {
    const std::string_view what = args.empty() ? std::string_view{} : args[0];
    if (what != "still" && what != "cost" && what != "measure") { core::emit(core::Severity::Error, "renderer", "shadow cache: still, cost or measure expected"); return 2; }
    const bool still = what == "still", measure = what == "measure";
    std::uint32_t width = still ? 1280 : 1920, height = still ? 720 : 1080, frames = still ? 3 : measure ? 300 : 96, debug_view = 0;
    std::vector<std::string> scenes = measure ? std::vector<std::string>{"test-scene", "hlod"} : std::vector<std::string>{"test-scene"};
    std::vector<std::string> tiers = measure ? std::vector<std::string>{"high", "medium", "low"} : std::vector<std::string>{"high"};
    SunCacheMotion motion = SunCacheMotion::Still;
    std::string out, report;
    const auto fail = [&](const std::string& why) { core::emit(core::Severity::Error, "renderer", "shadow cache " + std::string(what) + ": " + why); return 2; };
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--move" && !measure) { motion = SunCacheMotion::Crate; continue; }
        if (a == "--walk" && !measure) { motion = SunCacheMotion::Walk; continue; }
        const bool takes = a == "--size" || a == "--frames" || a == "--report" || (measure ? a == "--scenes" || a == "--tiers" : a == "--scene" || a == "--tier") || (still && (a == "--out" || a == "--debug-view"));
        if (!takes) return fail("unknown option " + std::string(a));
        const std::string_view v = i + 1 < args.size() ? args[i + 1] : std::string_view{};
        if (v.empty() || v.starts_with("--")) return fail(std::string(a) + " needs a value");
        ++i;
        const std::string text(v);
        if (a == "--size") { if (std::sscanf(text.c_str(), "%ux%u", &width, &height) != 2 || width < 32 || height < 32 || width > 8192 || height > 8192) return fail("--size WxH, 32 to 8192"); }
        else if (a == "--frames" || a == "--debug-view") {
            if (text.find_first_not_of("0123456789") != std::string::npos || text.size() > 5) return fail(std::string(a) + " takes a whole number");
            const auto n = static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
            if (a == "--frames") { if (n == 0) return fail("--frames takes 1 to 99999"); frames = n; }
            else debug_view = n;
        }
        else if (a == "--report") report = text;
        else if (a == "--out") out = text;
        else split_names(text, a == "--scene" || a == "--scenes" ? scenes : tiers);
    }
    if (scenes.empty() || (!measure && scenes.size() != 1)) return fail(measure ? "--scenes names at least one scene" : "--scene names one scene");
    if (tiers.empty() || (!measure && tiers.size() != 1)) return fail(measure ? "--tiers names at least one tier" : "--tier names one tier");
    for (const std::string& t : tiers) if (t != "low" && t != "medium" && t != "high") return fail("no tier " + t + ": low, medium or high");
    for (const std::string& n : scenes) if (find_quality_scene(n) == nullptr) return fail("no scene " + n);
    r::DeviceDesc dd;
    dd.name = "shadow-cache";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { core::emit(core::Severity::Error, "renderer", "shadow cache: a native graphics device is required"); return 1; }
    const bool own_jobs = !jobs::started();
    if (own_jobs) jobs::start(0);
    struct JobsStop { bool own; ~JobsStop() { if (own && jobs::started()) jobs::stop(); } } jobs_stop{own_jobs};
    if (still) return cache_still(*dev, *find_quality_scene(scenes[0]), tiers[0], motion, width, height, frames, debug_view, out, report);
    if (!dev->capabilities().timestamps) { core::emit(core::Severity::Error, "renderer", "shadow cache " + std::string(what) + ": the device gives no GPU timestamps"); return 1; }
    const std::vector<SunCacheMotion> motions = measure ? std::vector<SunCacheMotion>{SunCacheMotion::Still, SunCacheMotion::Crate, SunCacheMotion::Walk} : std::vector<SunCacheMotion>{motion};
    std::string text = "shadow cache " + std::to_string(width) + "x" + std::to_string(height) + ", the median of " + std::to_string(frames) +
                       " frames after 8: scene | tier | case | levels drawn | kept | scrolled | moving tiles drawn | casters | texels | level 3 redraws a second at 60 Hz | GPU ms sun passes (largest) | GPU ms frame | CPU ms sun cache (largest) | CPU ms frame recording\n";
    Array rows;
    for (const std::string& sn : scenes)
        for (const std::string& tn : tiers)
            for (const SunCacheMotion m : motions) {
                CaseResult c;
                std::string error;
                if (!measure_case(*dev, *find_quality_scene(sn), tn, m, width, height, frames, c, error)) { core::emit(core::Severity::Error, "renderer", "shadow cache: " + sn + " " + tn + " " + motion_name(m) + ": " + error); return 1; }
                text += case_row(sn, tn, m, c);
                rows.emplace_back(case_json(sn, tn, m, c));
            }
    if (!report.empty() && !write_report(report, Value(Object{{"width", whole(width)}, {"height", whole(height)}, {"frames", whole(frames)}, {"rows", Value(std::move(rows))}}))) {
        core::emit(core::Severity::Error, "renderer", "shadow cache: cannot write " + report);
        return 1;
    }
    std::fwrite(text.data(), 1, text.size(), stdout);
    return 0;
}

}  // namespace jage::renderer
