#include "vfx_graph_preview.hpp"
#include "graph_inspector.hpp"
#include <algorithm>
#include "jage/core/saturate.hpp"
#include <chrono>
#include <cmath>
#include <set>
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/transform.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/vfx/particle_graph.hpp"

namespace jage::editor {

using core::json::Object;
using core::json::Value;
using Clock = std::chrono::steady_clock;

struct GraphPreview::Frame {
    struct Item {
        ecs::Entity entity;
        std::string path;
        std::shared_ptr<const vfx::BoundGraph> binding;
        std::uint64_t asset = 0;
    };
    ecs::World world;
    vfx::System simulation{world};
    std::vector<Item> items;
    std::unique_ptr<shaders::BackgroundBatch> batch;
    Clock::time_point started;
    double compile_ms = 0;
    bool warming = false;
    std::uint64_t mirror = 0, project = 0, assets = 0;
    scene::LocalId selected;

    template<class F> void visit(F f) const {
        for (const auto& item : items) {
            const auto* state = world.get_read<vfx::ParticleGraphState>(item.entity);
            if (!state) continue;
            const auto& systems = item.binding->program.systems;
            for (std::size_t i = 0; i < systems.size() && i < state->systems.size(); ++i) {
                const auto& live = state->systems[i];
                const auto& gpu = item.binding->gpu;
                std::int64_t bytes = 6;  // CPU serial, alive and event marker per slot
                for (const auto& a : systems[i].layout.attributes) bytes += 4 * a.type.width;
                if (live.on_gpu && i < gpu.size() && gpu[i]) bytes = static_cast<std::int64_t>(gpu[i]->rows) * 16;
                f(item.path, systems[i].initialize, live, bytes * live.capacity);
            }
        }
    }
};

GraphPreview::GraphPreview() = default;
GraphPreview::~GraphPreview() = default;

void release_graph_preview(Session& session) { session.command_state("vfxgraph.preview").reset(); }

GraphPreview& graph_preview(Session& session) {
    auto& p = session.command_state("vfxgraph.preview");
    if (!p) p = std::make_unique<GraphPreview>();
    return static_cast<GraphPreview&>(*p);
}

bool GraphPreview::rebuild(Session& s, double seek, std::string& error, bool gpu) {
    auto& mirror = edit_mirror(s);
    if (!s.active() || !s.assets() || !mirror.sync(error) || !mirror.expanded()) {
        if (error.empty()) error = "Open a scene to preview its effects";
        return false;
    }
    auto next = std::make_unique<Frame>();
    next->mirror = mirror.revision();
    next->project = s.project_revision();
    next->assets = s.asset_change_serial();
    next->selected = s.primary();
    const auto& doc = *mirror.expanded();
    const auto instances = scene::instantiate(doc, next->world);
    double length = 0;
    for (const auto& [id, e] : instances.entities) {
        auto* pg = next->world.get<vfx::ParticleGraph>(e);
        if (!pg) continue;
        if (!all && document_owner(*s.active()->doc, doc, id) != next->selected) {
            next->world.remove(e, ecs::type_id<vfx::ParticleGraph>());
            continue;
        }
        const auto asset = pg->asset.id;
        const auto rec = s.assets()->find(assets::AssetId{asset});
        if (!rec) { error = "Missing effect " + assets::AssetId{asset}.str(); return false; }
        if (!hold_graph(s, asset, false, error)) return false;
        const auto bound = vfx::bound_graph(asset);
        if (!bound || !bound->ok) { error = bound ? bound->error : "Missing graph binding"; return false; }
        pg->play_on_awake = true;
        pg->playing = true;
        pg->auto_random_seed = false;
        next->items.push_back({e, rec->path, bound, asset});
        const auto& p = bound->program;
        length = std::max(length, p.stop_finite ? p.stop_bound : 10.0);
    }
    if (next->items.empty()) { error = all ? "No particle graphs in the scene" : "Select an entity with a ParticleGraph"; return false; }
    scene::TransformSystem transforms;
    (void)transforms.update(next->world);
    next->simulation.set_gpu(gpu);
    next->warming = gpu || seek > 0;
    next->simulation.update(0);
    const int steps = core::saturate_cast<int>(std::ceil(seek * 60));
    for (int i = 0; i < steps; ++i)
        next->simulation.update(static_cast<float>(std::min(1.0 / 60, seek - i / 60.0)));
    frame = std::move(next);
    time = seek;
    duration = std::max(0.1, length);
    enabled = true;
    invalid = false;
    ++revision;
    return true;
}

void GraphPreview::advance(Session& s, float seconds, bool wanted) {
    step_graph_reads(s);
    if (!enabled || !frame) return;
    if (s.playing() || !s.active() || frame->project != s.project_revision()) {
        frame.reset();
        enabled = playing = false;
        ++revision;
        return;
    }
    if (!wanted || lacks_graphs(s)) return;
    auto& mirror = edit_mirror(s);
    std::string error;
    if (!mirror.sync(error) || invalid || frame->mirror != mirror.revision() ||
        (!all && frame->selected != s.primary()) || frame->assets != s.asset_change_serial() ||
        std::any_of(frame->items.begin(), frame->items.end(), [](const Frame::Item& i) { return vfx::bound_graph(i.asset) != i.binding; })) {
        if (!rebuild(s, 0, error)) {
            if (lacks_graphs(s)) return;  // the shown one stays until they are in
            frame.reset();
            enabled = playing = false;
            ++revision;
            s.log(core::Severity::Warning, "vfx", error);
            return;
        }
    }
    if (!playing || !(seconds > 0)) return;
    if (frame->batch && frame->batch->done()) {
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - frame->started).count();
        frame->batch.reset();
        if (rebuild(s, 0, error, true)) frame->compile_ms = ms;
    }
    const double dt = static_cast<double>(seconds) * speed;
    frame->simulation.update(static_cast<float>(dt));
    time += dt;
    ++revision;
}

void GraphPreview::attach(Session& s, renderer::Renderer& renderer) {
    if (!enabled || !frame || s.playing()) return;
    if (!frame->warming && vfx::gpu_simulates(renderer)) {
        frame->warming = true;
        std::vector<std::shared_ptr<const vfx::graph::GpuProgram>> programs;
        std::set<std::uint64_t> seen;
        for (const auto& item : frame->items)
            for (const auto& gp : item.binding->gpu)
                if (gp && seen.insert(gp->hash).second) programs.push_back(gp);
        frame->started = Clock::now();
        frame->batch = vfx::warm_graph_preview(renderer, programs);
    }
    vfx::set_graph_preview(renderer, &frame->simulation);
}

void GraphPreview::detach(renderer::Renderer& renderer) const {
    if (enabled) vfx::set_graph_preview(renderer, nullptr);
}

Value GraphPreview::report() const {
    core::json::Array systems;
    if (frame) frame->visit([&](const auto& path, const auto& init, const auto& live, auto bytes) {
        systems.emplace_back(Object{{"path", Value(path)}, {"initialize", Value(init)}, {"bytes", Value(bytes)},
            {"capacity", Value(static_cast<std::int64_t>(live.capacity))}, {"alive", Value(static_cast<std::int64_t>(live.alive))},
            {"form", Value(live.on_gpu ? "GPU" : "CPU")}});
    });
    return Value(Object{{"enabled", Value(enabled)}, {"playing", Value(playing)}, {"all", Value(all)}, {"time", Value(time)},
        {"speed", Value(speed)}, {"duration", Value(duration)}, {"compile_ms", Value(frame ? frame->compile_ms : 0.0)}, {"systems", Value(std::move(systems))}});
}

std::string GraphPreview::readout(std::string_view path, std::string_view init) const {
    std::string text;
    if (frame) frame->visit([&](const auto& file, const auto& node, const auto& live, auto bytes) {
        if (path != file || init != node) return;
        if (!text.empty()) text += " | ";
        text += (live.on_gpu ? "GPU " : "CPU ") + std::to_string(live.alive) + "/" + std::to_string(live.capacity) + "  " + std::to_string(bytes) + " B";
    });
    return text;
}

namespace {
CommandResult control(Session& s, const CommandArgs& a) {
    auto& fx = graph_preview(s);
    if (s.playing()) return CommandResult::fail("Stop Play mode before previewing effects");
    const double speed = a.num("speed", fx.speed);
    const double seek = a.num("time", 0);
    if (!(speed >= 0.05 && speed <= 4 && seek >= 0 && seek <= 3600)) return CommandResult::fail("Speed must be 0.05 to 4, time 0 to 3600 seconds");
    if (a.params.as_object().empty()) return CommandResult::success(fx.report());
    if (!a.flag("enabled", true)) {
        fx.enabled = fx.playing = false;
        fx.frame.reset();
        fx.time = 0;
        ++fx.revision;
    } else {
        const bool old = fx.all;
        fx.all = a.flag("all", old);
        const bool play = a.flag("play", !a.get("time") && (!fx.enabled || fx.playing));
        if (!fx.enabled || old != fx.all || a.flag("restart") || a.get("time") || fx.invalid) {
            std::string error;
            if (!fx.rebuild(s, seek, error)) { fx.all = old; return CommandResult::fail(error); }
        }
        fx.speed = speed;
        fx.playing = play;
    }
    s.touch("vfxgraph.preview");
    return CommandResult::success(fx.report());
}
constexpr CommandParam kPreview[] = {
    {"enabled", "bool", "False releases the preview world"}, {"all", "bool", "All effects instead of the selected entity"},
    {"play", "bool", "Advance or pause"}, {"restart", "bool", "Rebuild from the document"},
    {"time", "number", "Seek in seconds from zero and pause unless play is set"}, {"speed", "number", "Playback multiplier from 0.05 to 4"}};
JAGE_EDITOR_COMMAND("vfxgraph.preview", "Preview VFX Graph", "VFX Graph", "", "Previews graph effects in the Scene camera with scene depth", kPreview,
                    [](Session& s, const CommandArgs& a) { return after_graphs(s, "vfxgraph.preview", a, control(s, a)); }, true, true, false, None);
}  // namespace
}  // namespace jage::editor
