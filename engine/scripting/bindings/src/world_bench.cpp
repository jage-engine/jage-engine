// source: own, manual 13 "Cost of world UI"
#include "jage/scripting/world_bench.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <map>
#include <vector>

#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/scene/components.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/ui/world.hpp"

namespace jage::ui {
namespace {
namespace b = scripting::bindings;
namespace rn = renderer;
namespace rg = rendergraph;
using core::json::Object;
using core::json::Value;
constexpr unsigned width = 1920, height = 1080, warmup = 120;

struct Counts {
    unsigned labels = 0, texts = 0, panels = 0, animated = 0, frames = 600;
    std::string_view tier, family = "desktop";
};

bool parse_world_bench(std::span<const std::string_view> args, Counts& c) {
    bool counts = false;
    for (std::size_t n = 0; n < args.size(); ++n) {
        const auto key = args[n];
        if (key == "--json") continue;
        if (++n == args.size()) return false;
        const auto v = args[n];
        if (key == "--tier" && !v.empty()) { c.tier = v; continue; }
        if (key == "--platform-family") { c.family = v; continue; }
        unsigned x = 0;
        const auto result = std::from_chars(v.data(), v.data() + v.size(), x);
        if (result.ec != std::errc{} || result.ptr != v.data() + v.size()) return false;
        if (key == "--frames") { c.frames = x; continue; }
        counts = true;
        if (key == "--labels") c.labels = x;
        else if (key == "--texts") c.texts = x;
        else if (key == "--panels") c.panels = x;
        else if (key == "--animated") c.animated = x;
        else return false;
    }
    if (!counts) c.labels = 100;
    if (c.tier.empty()) c.tier = rn::engine_default_tier({}, c.family);
    return (c.family == "desktop" || c.family == "mobile") && (c.tier == "high" || c.tier == "medium" || c.tier == "low") &&
           c.frames && c.frames <= 36000 && c.labels <= 10000 && c.texts <= 10000 && c.panels <= 64 && c.animated <= c.panels &&
           (c.labels || c.texts || c.panels);
}

struct Samples {
    std::vector<std::int64_t> data;
    void add(std::int64_t x) { data.push_back(x); }
    Value summary(double unit = 1) {
        if (data.empty()) return {};
        std::sort(data.begin(), data.end());
        const auto mid = data.size() / 2;
        const auto median = 0.5 * static_cast<double>(data[mid] + data[(data.size() - 1) / 2]);
        return Value(Object{{"median", Value(median / unit)}, {"max", Value(static_cast<double>(data.back()) / unit)}});
    }
};

struct Results {
    std::vector<core::Zone> zones;
    std::map<std::string_view, Samples> costs;
    Samples cpu, full, empty, delta, shown, rays, batches, glyphs, draws, repaints, buffers;
    std::int64_t baseline = -1;

    void gpu(bool visible, std::int64_t ns) {
        if (!visible) baseline = ns;
        else if (baseline >= 0 && ns >= 0) {
            full.add(ns);
            empty.add(baseline);
            delta.add(ns - baseline);
        }
    }

    void record(std::uint64_t cursor, const LabelLayer::Stats& labels, std::size_t screen, std::size_t letters, const rn::Renderer& renderer, rhi::Device& device) {
        core::thread_zones(cursor, zones);
        std::int64_t total = 0, painted = 0;
        for (const auto& z : zones) {
            if (z.name == "ui.paint") ++painted;
            if (!z.name.starts_with("ui.world.")) continue;
            const auto dt = z.end - z.start;
            costs[z.name].add(dt);
            if (z.name != "ui.world.panels") total += dt;  // already inside panels.frame
        }
        cpu.add(total);
        rays.add(labels.rays);
        shown.add(labels.shown);
        batches.add(static_cast<std::int64_t>(screen));
        glyphs.add(static_cast<std::int64_t>(letters));
        repaints.add(painted - (labels.labels ? 1 : 0));
        draws.add(renderer.procedural_draws());
        buffers.add(device.frame_stats().buffers_created);
    }

    Value report(const Counts& c, const rhi::Capabilities& caps, ecs::World& world, std::uint64_t stream) {
        Object zones_ms;
        for (auto& [name, times] : costs) zones_ms.emplace_back(std::string(name), times.summary(1e6));
        std::uint64_t pages = 0;
        for (const auto& face : b::ui_glyph_face_bytes()) pages += face.bytes;
        const auto stats = b::ui_world_stats(&world);
        const auto number = [](unsigned n) { return Value(static_cast<std::int64_t>(n)); };
        constexpr std::uint64_t quad = 4 * sizeof(rn::GpuVertex) + 6 * sizeof(std::uint32_t);
        return Value(Object{
            {"backend", Value(rhi::backend_name(caps.backend))}, {"device", Value(caps.device_name)}, {"tier", Value(c.tier)},
            {"width", number(width)}, {"height", number(height)}, {"warmup", number(warmup)}, {"frames", number(c.frames)},
            {"labels", number(c.labels)}, {"texts", number(c.texts)}, {"panels", number(c.panels)}, {"animated", number(c.animated)},
            {"cpu_ms", cpu.summary(1e6)}, {"zones_ms", Value(std::move(zones_ms))},
            {"gpu_pairs", Value(static_cast<std::uint64_t>(delta.data.size()))}, {"gpu_delta_ms", delta.summary(1e6)},
            {"gpu_with_ms", full.summary(1e6)}, {"gpu_without_ms", empty.summary(1e6)},
            {"shown", shown.summary()}, {"rays", rays.summary()}, {"label_draws", batches.summary()},
            {"label_glyphs", glyphs.summary()}, {"scene_draws", draws.summary()},
            {"panel_paints", repaints.summary()}, {"device_buffers_per_frame", buffers.summary()},
            {"panel_bytes", *stats.find("panel_bytes")}, {"mesh_bytes", Value(quad * (20u * c.texts + (c.panels ? 1u : 0u)))},
            {"glyph_bytes", Value(pages)}, {"label_stream_bytes", Value(stream)}});
    }
};

// The same repeatable jitter and depth at every tier. The grid fills the middle of a 60 degree view.
schema::Vec3 grid(unsigned i, unsigned count, bool panel = false) {
    unsigned cols = 1;
    while (cols < count && cols * cols * 5 < count * 9) ++cols;
    const auto offset = [](unsigned cell, unsigned cells, unsigned hash) {
        const float noise = static_cast<float>(hash % 97) / 400 - 0.12f;
        return (static_cast<float>(cell) + 0.5f + noise) / static_cast<float>(cells) - 0.5f;
    };
    const float z = panel ? 5 : 5.5f + static_cast<float>((i * 193) % 500) * 0.01f;
    return {1.65f * z * offset(i % cols, cols, i * 31 + 47), 0.91f * z * offset(i / cols, (count + cols - 1) / cols, i * 79 + 53), -z};
}

bool populate(ecs::World& world, const Counts& c, std::vector<Element*>& bars) {
    for (unsigned i = 0; i < c.labels; ++i) {
        const auto e = world.create<scene::Transform, WorldLabel>();
        world.get<scene::Transform>(e)->position = grid(i, c.labels);
        auto& label = *world.get<WorldLabel>(e);
        label.text = schema::intern("River patrol " + std::to_string(i + 1));
        label.moves = 2;
        if (i % 3 == 0) {
            label.occlusion = LabelOcclusion::Fade;
            label.occluded_opacity = 0.3f;
        }
    }
    if (c.labels) {
        for (unsigned i = 0; i < 12; ++i) {
            const auto wall = world.create<scene::Transform, physics::Collider>();
            auto point = grid(i, 12, true);
            point.z = -4;
            world.get<scene::Transform>(wall)->position = point;
            world.get<physics::Collider>(wall)->size = {0.8f, 1, 0.25f};
        }
        physics::sync(world);
    }
    for (unsigned i = 0; i < c.texts; ++i) {
        const auto e = world.create<scene::Transform, WorldText>();
        world.get<scene::Transform>(e)->position = grid(i, c.texts);
        auto& t = *world.get<WorldText>(e);
        t.text = schema::intern("RIVERSIDE-DOCK-" + std::to_string(10000 + i));
        t.size = c.texts > 100 ? 0.105f : 0.22f;
    }
    if (!c.panels) return true;
    std::string markup = R"(<UI><VisualElement style="width: 512px; height: 256px; background-color: #203047">)";
    for (unsigned i = 1; i <= 8; ++i)
        markup += "<Label style=\"height: 28px; color: white\" text=\"Platform " + std::to_string(i) + "   River Walk\"/>";
    markup += R"(<ProgressBar name="load" value="0.5" style="height: 32px"/></VisualElement></UI>)";
    for (unsigned i = 0; i < c.panels; ++i) {
        const auto e = world.create<scene::Transform, WorldPanel>();
        world.get<scene::Transform>(e)->position = grid(i, c.panels, true);
        auto* doc = b::ui_document(b::ui_document_of(world, e));
        if (!doc || !doc->load_markup(markup) || !doc->find("load")) return false;
        if (i < c.animated) bars.push_back(doc->find("load"));
    }
    return true;
}

struct Bench {
    const Counts& counts;
    rhi::Device& device;
    rn::Renderer& renderer;
    rn::RenderSettings settings;
    rn::ExtractedCamera camera;
    ecs::World world;
    rg::Graph graph;
    rhi::TextureHandle scene, screen;
    WorldFonts fonts;
    Painter painter;
    Document doc;
    LabelLayer layer;
    std::unique_ptr<CanvasRenderer> canvas;
    DrawList overlay;
    std::vector<Element*> bars;
    Results results;

    Bench(const Counts& c, rhi::Device& d, rn::Renderer& r)
        : counts(c), device(d), renderer(r), graph(d), fonts(b::ui_scene_fonts(r)), painter(fonts.fonts), layer(world, doc) {}
    ~Bench() {
        device.wait_idle();
        graph.release();
        if (screen.valid()) device.destroy(screen);
        if (scene.valid()) device.destroy(scene);
    }

    bool init(std::string& error) {
        std::vector<std::string> issues;
        if (!rn::apply_renderer_json(renderer, rn::quality_preset(counts.tier), {}, settings, issues)) {
            error = issues.empty() ? "Check the quality tier." : issues.front();
            return false;
        }
        settings.width = width;
        settings.height = height;
        settings.environment_amortised = true;
        camera.valid = true;
        camera.camera.fov = 60;
        camera.camera.msaa = settings.msaa;
        settings.view = &camera;
        b::set_render_settings(settings);
        rhi::TextureDesc td;
        td.width = width;
        td.height = height;
        td.usage = rhi::TextureUsage::RenderTarget | rhi::TextureUsage::CopyDest | rhi::TextureUsage::CopySource;
        if (counts.texts || counts.panels) {
            td.format = rhi::Format::RGBA16Float;
            td.name = "world-view";
            scene = device.create_texture(td);
            if (!scene.valid()) { error = "Cannot create the world view."; return false; }
        }
        if (counts.labels) {
            td.format = rhi::Format::RGBA8Unorm;
            td.name = "world-overlay";
            screen = device.create_texture(td);
            if (!screen.valid()) { error = "Cannot create the label target."; return false; }
            canvas = std::make_unique<CanvasRenderer>(device);
            if (!canvas->valid()) { error = canvas->error(); return false; }
            canvas->share_textures(fonts.pages);
            canvas->register_fonts(*fonts.fonts);
            doc.set_size(width, height);
            doc.set_pixel_grid(1);
            doc.set_measure(painter.measure());
        }
        if (!populate(world, counts, bars)) { error = "Cannot prepare the panel documents."; return false; }
        return true;
    }

    void labels(bool visible) {
        if (visible) {
            layer.update_labels(camera, settings, 1.0f / 60);
            JAGE_PROFILE_ZONE("ui.world.labels.paint", "ui");
            if (fonts.fonts->pending()) fonts.fonts->settle();
            canvas->sync_fonts();
            if (fonts.pages->glyphs_pending()) fonts.pages->settle();
            painter.paint(doc, overlay);
        }
        canvas->begin_frame();
        const auto id = graph.import_texture(screen, rhi::ResourceState::Common, "world-overlay");
        rg::PassDesc pass;
        pass.name = "world-labels";
        rg::PassAttachment ink;
        ink.texture = id;
        pass.colors = {ink};
        pass.execute = [this, visible](rg::PassContext& ctx) {
            if (visible) canvas->render(overlay, ctx.list, width, height);
        };
        (void)graph.add_pass(std::move(pass));
        graph.export_resource(id, rhi::ResourceState::Common);
    }

    bool run(Value& report, std::string& error) {
        if (!init(error)) return false;
        const rhi::FrameGpuSpanScope timing(device);
        const unsigned lag = device.frames_in_flight();
        const unsigned end = 2 * (warmup + counts.frames);
        for (unsigned i = 0; i < end + lag; ++i) {
            const bool visible = i % 2 != 0;
            const auto step = i / 2;
            settings.time_seconds = static_cast<double>(step) / 60;
            const float a = 0.09f * std::sin(static_cast<float>(step) * 0.018f);
            camera.world = scene::Mat4::translation(0, 0, -8) * scene::Mat4::rotation({0, std::sin(a), 0, std::cos(a)}) * scene::Mat4::translation(0, 0, 8);
            camera.camera.layers = visible ? 1 : 2;
            world.advance_tick();
            device.begin_frame();
            if (i >= 2 * warmup + lag) {
                std::uint64_t ns = 0;
                const bool valid = device.frame_gpu_span(device.frame_index() - lag, ns);
                results.gpu((i - lag) % 2 != 0, valid ? static_cast<std::int64_t>(ns) : -1);
            }
            const auto cursor = core::thread_zone_cursor();
            if (visible && counts.panels) {
                JAGE_PROFILE_ZONE("ui.world.panels.frame", "ui");
                for (auto* bar : bars) bar->set_value(static_cast<double>(step % 100) / 100);
                b::ui_scene_panels(renderer, world, settings);
            }
            graph.begin();
            if (scene.valid()) {
                const auto id = graph.import_texture(scene, rhi::ResourceState::Common, "world-view");
                renderer.render(world, graph, id, settings);
                graph.export_resource(id, rhi::ResourceState::Common);
            }
            if (canvas) labels(visible);
            const bool compiled = graph.compile();
            if (compiled) graph.execute();
            device.end_frame();
            if (!compiled) { error = "Cannot compile the world UI render graph."; return false; }
            if (visible && step >= warmup && i < end)
                results.record(cursor, layer.stats(), canvas ? canvas->draws() : 0, painter.glyphs_drawn(), renderer, device);
        }
        device.wait_idle();
        error = rhi::gpu_error_text(device);
        if (!error.empty()) return false;
        report = results.report(counts, device.capabilities(), world, canvas ? canvas->stream_bytes() : 0);
        report.set("platform_family", Value(counts.family));
        report.set("label_budget", Value(static_cast<int>(settings.world_label_budget)));
        report.set("occlusion_rays", Value(static_cast<int>(settings.world_occlusion_rays)));
        report.set("panel_scale", Value(static_cast<double>(settings.world_panel_scale)));
        report.set("panel_mips", Value(settings.world_panel_mips));
        report.set("text_min_pixels", Value(static_cast<double>(settings.world_text_min_pixels)));
        report.set("render_scale", Value(static_cast<double>(settings.render_scale)));
        report.set("label_bytes", Value(static_cast<std::uint64_t>(layer.storage_bytes())));
        report.set("label_text_bytes", Value(static_cast<std::uint64_t>(canvas ? painter.kept_text_bytes() : 0)));
        return true;
    }
};
}  // namespace

int world_bench(std::span<const std::string_view> args, Value& report, std::string& error) {
    Counts c;
    if (!parse_world_bench(args, c)) {
        error = "Use jage ui world bench [--labels 0..10000] [--texts 0..10000] [--panels 0..64] [--animated n] [--tier high|medium|low] [--platform-family desktop|mobile] [--frames 1..36000] [--json]. Choose at least one object and animate at most the panel count.";
        return 2;
    }
    link_ui_components();
    physics::link_physics_components();
    jobs::ScopedStart jobs;
    rhi::DeviceDesc desc;
    desc.name = "ui-world-bench";
    auto device = rhi::create_device(desc);
    if (!device || device->capabilities().backend == rhi::Backend::Null) { error = "Choose a native graphics device."; return 1; }
    rn::Renderer renderer(*device);
    if (!renderer.init(error)) return 1;
    b::bind_renderer(&renderer, device.get());
    b::set_ui_glyph_clock(false);
    const bool ok = Bench(c, *device, renderer).run(report, error);
    b::bind_renderer(nullptr, nullptr);
    b::reset();
    return ok ? 0 : 1;
}
}  // namespace jage::ui
