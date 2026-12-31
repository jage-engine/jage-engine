// vfx.graph_runtime and vfx.graph_stop: the ParticleGraph component and its runtime (manual 49, "The runtime"), one test per acceptance point.
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/scene/document.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/runtime_texture.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/vfx/graph_tools.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "jage/vfx/stop.hpp"
#include "jage/vfx/test_effects.hpp"
#include "jage/vfx/vfx.hpp"
#include "graph_fixtures.hpp"

namespace v = jage::vfx;
namespace g = jage::vfx::graph;
namespace sc = jage::schema;
using jage::core::json::Value;
using jage::ecs::Entity;

namespace {

Value parse(std::string_view text) {
    Value out;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(text, out, pe));
    return out;
}

// spawn -> initialize -> update -> quad; the spawn context's and the initialize's settings as given
struct Fx {
    g::Graph graph;
    std::string spawn, init, update, quad, rate_prop;
    explicit Fx(std::string_view name, std::string_view spawn_settings = "{}", std::string_view init_settings = R"({"capacity": 512})") : graph(g::new_graph(std::string(name))) {
        std::string error;
        JAGE_CHECK(g::add_context(graph, "Spawn", 0, 0, parse(spawn_settings), spawn, error));
        JAGE_CHECK(g::add_context(graph, "Initialize", 0, 1, parse(init_settings), init, error));
        JAGE_CHECK(g::add_context(graph, "Update", 0, 2, Value(), update, error));
        JAGE_CHECK(g::add_context(graph, "OutputQuad", 0, 3, parse(R"({"blend": "additive"})"), quad, error));
        JAGE_CHECK(g::connect_flow(graph, spawn, 0, init, 0, error) && g::connect_flow(graph, init, 0, update, 0, error) && g::connect_flow(graph, update, 0, quad, 0, error));
    }
    std::string block(const std::string& context, std::string_view kind, std::string_view settings = "{}") {
        std::string id, error;
        const bool ok = g::add_block(graph, context, kind, -1, parse(settings), id, error);
        if (!ok) std::printf("    %s: %s\n", std::string(kind).c_str(), error.c_str());
        JAGE_CHECK(ok);
        return id;
    }
    void input(const std::string& node, std::string_view port, std::string_view value) {
        std::string error;
        const bool ok = g::set_input(graph, node, port, parse(value), error);
        if (!ok) std::printf("    %s.%s: %s\n", node.c_str(), std::string(port).c_str(), error.c_str());
        JAGE_CHECK(ok);
    }
    void lifetime(double seconds) { input(block(init, "SetAttribute", R"({"attribute": "lifetime"})"), "value", "{\"value\": [" + std::to_string(seconds) + "]}"); }
    // a constant spawn rate fed by the exposed property "Rate"
    void rate(double per_second) {
        std::string error, node;
        JAGE_CHECK(g::add_property(graph, "float", "Rate", rate_prop, error));
        JAGE_CHECK(g::set_property(graph, rate_prop, "value", parse("{\"value\": [" + std::to_string(per_second) + "]}"), error));
        JAGE_CHECK(g::add_node(graph, "Property", 0, 0, parse("{\"property\": \"" + rate_prop + "\"}"), node, error));
        const std::string r = block(spawn, "ConstantRate");
        JAGE_CHECK(g::connect(graph, g::PortRef{node, "value"}, g::PortRef{r, "rate"}, error));
    }
};

// the fire the tablet game's artists start from: rising orange sparks in a sphere, buoyant, dragged, sized over life
g::Graph fire(std::string_view path = "auto", std::uint32_t capacity = 512, double rate = 120) {
    Fx f("fire", "{}", "{\"capacity\": " + std::to_string(capacity) + ", \"path\": \"" + std::string(path) + "\"}");
    f.rate(rate);
    const std::string pos = f.block(f.init, "PositionSphere", R"({"placement": "volume"})");
    f.input(pos, "sphere", R"({"value": [0, 0, 0, 0.3]})");
    const std::string vel = f.block(f.init, "VelocityDirection");
    f.input(vel, "speed", R"({"value": [1.2]})");
    f.lifetime(1.2);
    const std::string col = f.block(f.init, "SetAttribute", R"({"attribute": "color"})");
    f.input(col, "value", R"({"value": [1, 0.45, 0.1]})");
    const std::string size = f.block(f.init, "SetAttribute", R"({"attribute": "size"})");
    f.input(size, "value", R"({"value": [0.25]})");
    const std::string up = f.block(f.update, "Gravity");
    f.input(up, "force", R"({"value": [0, 1.5, 0]})");
    f.block(f.update, "LinearDrag");
    return f.graph;
}

std::uint64_t g_next_asset = 0x6a00000000000001ull;
std::uint64_t bind(const g::Graph& graph) {
    const std::uint64_t id = g_next_asset++;
    const std::shared_ptr<const v::BoundGraph> b = v::bind_graph(id, graph);
    if (!b->ok) std::printf("    %s does not compile: %s\n", graph.name.c_str(), b->error.c_str());
    JAGE_CHECK(b->ok);
    return id;
}

Entity effect(jage::ecs::World& w, std::uint64_t asset, sc::Vec3 at = {}) {
    v::link_vfx_components();
    const Entity e = w.create<jage::scene::Transform, v::ParticleGraph>();
    w.get<jage::scene::Transform>(e)->position = at;
    v::ParticleGraph& pg = *w.get<v::ParticleGraph>(e);
    pg.asset.id = asset;
    pg.auto_random_seed = false;
    pg.seed = 11;
    return e;
}

void frames(jage::ecs::World& w, int n, float dt = 1.0f / 60.0f) {
    jage::scene::TransformSystem t;
    v::System& s = v::system_for(w);
    for (int f = 0; f < n; ++f) { (void)t.update(w); s.update(dt, 1); }
}

const v::ParticleGraphSystem& sys0(const jage::ecs::World& w, Entity e) {
    static const v::ParticleGraphSystem none{};
    const auto* st = w.get_read<v::ParticleGraphState>(e);
    return st != nullptr && !st->systems.empty() ? st->systems[0] : none;
}

// spawned in total over `n` frames
std::uint32_t spawned(jage::ecs::World& w, Entity e, int n, std::vector<std::uint32_t>* per_frame = nullptr) {
    std::uint32_t total = 0;
    for (int f = 0; f < n; ++f) {
        frames(w, 1);
        const auto* st = w.get_read<v::ParticleGraphState>(e);
        const std::uint32_t k = st != nullptr && !st->systems.empty() ? st->systems[0].spawned : 0u;
        total += k;
        if (per_frame != nullptr) per_frame->push_back(k);
    }
    return total;
}

}  // namespace

// The component, its fields and its implied state are in the generated schema, so the Inspector shows them and C# builds on them.
JAGE_TEST(graph_runtime, the_component_and_its_state_are_schema_types_with_implied_state_and_stop_count) {
    v::link_vfx_components();
    const sc::Type* t = sc::find_type("ParticleGraph");
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    std::vector<std::string> names;
    for (const sc::Field& f : t->fields) names.emplace_back(f.name);
    const std::vector<std::string> want = {"asset", "playing", "play_on_awake", "seed", "auto_random_seed", "simulation_speed", "use_unscaled_time", "stop_action", "culling", "overrides"};
    JAGE_CHECK(names == want);
    JAGE_CHECK(sc::find_type("ParticleGraphState") != nullptr && sc::find_type("ParticleGraphCurves") != nullptr);
    // an override names its asset by reference, so asset users and the Inspector's picker see it; its type is the graph's
    const sc::Type* o = sc::find_type("ParticleGraphOverride");
    JAGE_CHECK(o != nullptr);
    if (o == nullptr) return;
    std::vector<std::string> fields;
    for (const sc::Field& f : o->fields) fields.emplace_back(f.name);
    JAGE_CHECK((fields == std::vector<std::string>{"property", "value", "texture", "mesh", "point_cache"}));
    for (const sc::Field& f : o->fields) if (f.name != "property" && f.name != "value") JAGE_CHECK(f.kind == sc::Kind::AssetRef);
    jage::ecs::World w;
    const Entity e = w.create<jage::scene::Transform, v::ParticleGraph>();
    JAGE_CHECK(w.has<v::ParticleGraphState>(e) && w.has<v::ParticleStop>(e));
}

// Spawn contexts: a constant rate, and a loop of bursts and rate behind a delay before and between delays after, as the bound counts them.
JAGE_TEST(graph_runtime, spawn_contexts_follow_their_rates_loops_and_delays) {
    jage::ecs::World w;
    const Entity steady = effect(w, bind(fire("cpu", 512, 120)));
    JAGE_CHECK(w.get_read<v::ParticleGraphState>(steady) != nullptr);
    const std::uint32_t second = spawned(w, steady, 60);
    std::printf("    constant rate 120: %u in 60 frames\n", second);
    JAGE_CHECK(second >= 118 && second <= 121);
    v::release_system(w);

    jage::ecs::World l;
    Fx f("loops", R"({"loop_count_mode": "constant", "loop_duration_mode": "constant", "delay_before_mode": "constant", "delay_after_mode": "constant"})");
    f.input(f.spawn, "loop_count", R"({"value": [2]})");
    f.input(f.spawn, "loop_duration", R"({"value": [0.5]})");
    f.input(f.spawn, "delay_before", R"({"value": [0.25]})");
    f.input(f.spawn, "delay_after", R"({"value": [0.25]})");
    const std::string burst = f.block(f.spawn, "SingleBurst");
    f.input(burst, "count", R"({"value": [10]})");
    f.input(burst, "delay", R"({"value": [0.1]})");
    const std::string rate = f.block(f.spawn, "ConstantRate");
    f.input(rate, "rate", R"({"value": [20]})");
    f.lifetime(0.2);
    const Entity looped = effect(l, bind(f.graph));
    std::vector<std::uint32_t> per;
    const std::uint32_t total = spawned(l, looped, 150, &per);
    std::uint32_t before = 0, after = 0;
    for (int k = 0; k < 14; ++k) before += per[static_cast<std::size_t>(k)];
    for (int k = 92; k < 150; ++k) after += per[static_cast<std::size_t>(k)];
    std::printf("    two loops: %u spawned, %u in the delay before, %u after the last loop\n", total, before, after);
    JAGE_CHECK(before == 0 && after == 0 && total >= 39 && total <= 40);
    v::release_system(l);
}

// CPU events: an Event context spawns spawnCount particles at the event's position, starts and stops a Spawn context, and reaches scripts.
JAGE_TEST(graph_runtime, cpu_events_spawn_with_their_attributes_start_and_stop_spawners_and_reach_output_events) {
    Fx f("events");
    std::string error, ignite, start, halt, lit;
    JAGE_CHECK(g::add_context(f.graph, "Event", 1, 0, parse(R"({"name": "Ignite"})"), ignite, error));
    JAGE_CHECK(g::add_context(f.graph, "Event", 2, 0, parse(R"({"name": "Start"})"), start, error));
    JAGE_CHECK(g::add_context(f.graph, "Event", 3, 0, parse(R"({"name": "Halt"})"), halt, error));
    JAGE_CHECK(g::add_context(f.graph, "OutputEvent", 1, 4, parse(R"({"name": "Lit"})"), lit, error));
    JAGE_CHECK(g::connect_flow(f.graph, ignite, 0, f.init, 0, error) && g::connect_flow(f.graph, ignite, 0, lit, 0, error));
    JAGE_CHECK(g::connect_flow(f.graph, start, 0, f.spawn, 0, error) && g::connect_flow(f.graph, halt, 0, f.spawn, 1, error));
    const std::string rate = f.block(f.spawn, "ConstantRate");
    f.input(rate, "rate", R"({"value": [60]})");
    f.block(f.init, "InheritSource", R"({"attribute": "position"})");
    f.lifetime(5);
    jage::ecs::World w;
    const Entity e = effect(w, bind(f.graph), {0, 0, 0});
    frames(w, 10);
    JAGE_CHECK(sys0(w, e).alive == 0);
    const v::GraphEventAttribute attrs[] = {{"position", {1, 2, 3}}, {"spawnCount", {5}}};
    JAGE_CHECK(v::send_graph_event(w, e, "Ignite", attrs));
    frames(w, 1);
    v::System& sys = v::system_for(w);
    bool at = false;
    for (const v::GraphCpuDraw& d : v::graph_cpu_draws(sys))
        for (const v::ExpandRecord& r : d.records->records) at = at || (std::fabs(r.a[0] - 1) < 1e-4f && std::fabs(r.a[1] - 2) < 1e-4f && std::fabs(r.a[2] - 3) < 1e-4f);
    const std::vector<v::GraphOutputEvent>& outs = v::graph_output_events(sys);
    std::printf("    Ignite: %u alive, at the event's position %d, output events %zu\n", sys0(w, e).alive, at ? 1 : 0, outs.size());
    JAGE_CHECK(sys0(w, e).alive == 5 && at);
    JAGE_CHECK(outs.size() == 1 && outs[0].name == "Lit" && outs[0].entity == e && outs[0].count == 5);
    // the Spawn context waits for its start event, spawns while it runs and stops at the halt
    frames(w, 30);
    JAGE_CHECK(sys0(w, e).alive == 5);
    JAGE_CHECK(v::send_graph_event(w, e, "Start"));
    const std::uint32_t running = spawned(w, e, 30);
    JAGE_CHECK(v::send_graph_event(w, e, "Halt"));
    frames(w, 1);
    const std::uint32_t halted = spawned(w, e, 30);
    std::printf("    Start: %u spawned in 30 frames, %u after Halt\n", running, halted);
    JAGE_CHECK(running >= 29 && running <= 31 && halted == 0);
    v::release_system(w);
}

JAGE_TEST(graph_runtime, stop_and_play_in_one_update_deliver_both_events_in_order_and_restart_the_burst) {
    Fx f("restart");
    f.input(f.block(f.spawn, "SingleBurst"), "count", R"({"value":[7]})");
    f.lifetime(1);
    std::string error;
    for (const char* name : {"OnStop", "OnPlay"}) {
        std::string event, output;
        const auto settings = parse(std::string("{\"name\":\"") + name + "\"}");
        JAGE_CHECK(g::add_context(f.graph, "Event", 1, 0, settings, event, error));
        JAGE_CHECK(g::add_context(f.graph, "OutputEvent", 1, 1, settings, output, error));
        JAGE_CHECK(g::connect_flow(f.graph, event, 0, output, 0, error));
    }
    jage::ecs::World w;
    const auto e = effect(w, bind(f.graph));
    auto& sys = v::system_for(w);
    JAGE_CHECK(spawned(w, e, 2) == 7);
    sys.stop(e, false, true);
    sys.play(e, false);
    JAGE_CHECK(spawned(w, e, 1) == 7);
    const auto& events = v::graph_output_events(sys);
    JAGE_CHECK(events.size() == 2 && events[0].name == "OnStop" && events[1].name == "OnPlay");
    JAGE_CHECK(spawned(w, e, 1) == 0 && sys0(w, e).alive == 7);
    v::release_system(w);
}

// Exposed properties: an entity's override reaches its particles and leaves the graph's default to every other entity.
JAGE_TEST(graph_runtime, an_entitys_override_of_an_exposed_property_changes_its_effect_alone) {
    jage::ecs::World w;
    const std::uint64_t id = bind(fire("cpu", 1024, 60));
    const Entity a = effect(w, id, {-3, 0, 0}), b = effect(w, id, {3, 0, 0});
    std::string error;
    const double rate[] = {240};
    JAGE_CHECK(v::set_graph_property(w, a, "Rate", rate, &error));
    std::vector<double> read;
    JAGE_CHECK(v::graph_property(w, a, "Rate", read) && read.size() == 1 && read[0] == 240);
    JAGE_CHECK(v::graph_property(w, b, "Rate", read) && read[0] == 60);
    const double two[] = {1, 2};
    JAGE_CHECK(!v::set_graph_property(w, a, "Rate", two, &error) && !v::set_graph_property(w, a, "Nothing", rate, &error));
    frames(w, 60);
    const std::uint32_t na = sys0(w, a).alive, nb = sys0(w, b).alive;
    std::printf("    rate 240 against 60: %u and %u alive after a second\n", na, nb);
    JAGE_CHECK(na >= 236 && na <= 241 && nb >= 58 && nb <= 61);
    JAGE_CHECK(v::clear_graph_property(w, a, "Rate") && v::graph_property(w, a, "Rate", read) && read[0] == 60);
    v::release_system(w);
}

// The form per system: the GPU form from the row's threshold on where the device simulates, the CPU form below it, on rows without the
// GPU path and for systems GPU events feed; a tier row's overrides set the capacity and switch a system off.
JAGE_TEST(graph_runtime, each_system_takes_its_form_by_device_tier_and_path) {
    struct Case { const char* path; std::uint32_t capacity; const char* row; bool device; bool gpu; };
    const Case cases[] = {{"auto", 8192, "desktop", true, true}, {"auto", 1024, "desktop", true, false}, {"gpu", 1024, "desktop", true, true}, {"cpu", 8192, "desktop", true, false},
                          {"gpu", 1024, "mobile", true, false}, {"gpu", 1024, "web", true, false}, {"auto", 8192, "desktop", false, false}, {"auto", 9000, "low", true, true},
                          {"auto", 4096, "low", true, false}};
    for (const Case& c : cases) {
        jage::ecs::World w;
        const Entity e = effect(w, bind(fire(c.path, c.capacity)));
        v::System& sys = v::system_for(w);
        sys.set_budget(v::budget_for(c.row));
        sys.set_gpu(c.device);
        frames(w, 3);
        const bool gpu = sys0(w, e).on_gpu;
        bool submitted = false;
        for (const v::GraphGpuUpdate& u : sys.graph_updates()) submitted = submitted || (u.entity == e && u.spawn > 0);
        std::printf("    path %s, capacity %u, row %s, device %d: %s\n", c.path, c.capacity, c.row, c.device ? 1 : 0, gpu ? "GPU form" : "CPU form");
        JAGE_CHECK(gpu == c.gpu && submitted == c.gpu);
        v::release_system(w);
    }
    // a tier row's overrides
    Fx f("tiers", "{}", R"({"capacity": 2000})");
    const std::string r = f.block(f.spawn, "ConstantRate");
    f.input(r, "rate", R"({"value": [600]})");
    f.lifetime(5);
    std::string error;
    JAGE_CHECK(g::set_tier(f.graph, "low", f.init, "capacity", Value(static_cast<std::int64_t>(100)), error));
    JAGE_CHECK(g::set_tier(f.graph, "mobile", f.init, "enabled", Value(false), error));
    const std::uint64_t id = bind(f.graph);
    for (const char* row : {"desktop", "low", "mobile"}) {
        jage::ecs::World w;
        const Entity e = effect(w, id);
        v::system_for(w).set_budget(v::budget_for(row));
        frames(w, 60);
        std::printf("    row %s: capacity %u, enabled %d, alive %u\n", row, sys0(w, e).capacity, sys0(w, e).enabled ? 1 : 0, sys0(w, e).alive);
        if (std::string_view(row) == "desktop") JAGE_CHECK(sys0(w, e).capacity == 2000 && sys0(w, e).alive > 500);
        if (std::string_view(row) == "low") JAGE_CHECK(sys0(w, e).capacity == 100 && sys0(w, e).alive == 100);
        if (std::string_view(row) == "mobile") JAGE_CHECK(!sys0(w, e).enabled && sys0(w, e).alive == 0);
        v::release_system(w);
    }
    // a GPU event's parent and child take the GPU form together
    jage::ecs::World w;
    Fx p("events-gpu", "{}", R"({"capacity": 128})");
    const std::string pr = p.block(p.spawn, "ConstantRate");
    p.input(pr, "rate", R"({"value": [100]})");
    p.lifetime(0.1);
    const std::string die = p.block(p.update, "TriggerEventOnDie");
    std::string ev, child, child_out;
    JAGE_CHECK(g::add_context(p.graph, "GPUEvent", 1, 0, Value(), ev, error) && g::add_context(p.graph, "Initialize", 1, 1, parse(R"({"capacity": 8192})"), child, error));
    JAGE_CHECK(g::add_context(p.graph, "OutputQuad", 1, 2, Value(), child_out, error));
    JAGE_CHECK(g::connect_flow(p.graph, die, 0, ev, 0, error) && g::connect_flow(p.graph, ev, 0, child, 0, error) && g::connect_flow(p.graph, child, 0, child_out, 0, error));
    JAGE_CHECK(g::set_tier(p.graph, "desktop", p.init, "capacity", Value(static_cast<std::int64_t>(64)), error));
    const Entity e = effect(w, bind(p.graph));
    v::system_for(w).set_budget(v::budget_for("desktop"));
    v::system_for(w).set_gpu(true);
    frames(w, 30);
    const v::ParticleGraphState& st = *w.get_read<v::ParticleGraphState>(e);
    JAGE_CHECK(st.systems.size() == 2 && st.systems[0].on_gpu && st.systems[1].on_gpu);
    JAGE_CHECK(std::min(st.systems[0].capacity, st.systems[1].capacity) == 64);
    v::release_system(w);
}

// Thousands of effects: the nearest max_emitters systems simulate, the CPU particle budget holds, and the frame's CPU time is printed.
JAGE_TEST(graph_runtime, a_world_with_thousands_of_effects_stays_within_the_budget) {
    jage::ecs::World w;
    const std::uint64_t id = bind(fire("cpu", 64, 120));
    std::vector<Entity> all;
    for (int i = 0; i < 3000; ++i) all.push_back(effect(w, id, {static_cast<float>(i) * 0.5f, 0, 0}));
    v::System& sys = v::system_for(w);
    v::Budget b = v::budget_for("desktop");
    b.max_emitters = 512;
    b.max_particles = 20000;
    sys.set_budget(b);
    sys.set_view({0, 0, -5}, true);
    if (!jage::jobs::started()) jage::jobs::start();
    frames(w, 40);
    std::uint32_t simulated = 0, alive = 0;
    for (const Entity e : all) {
        const v::ParticleGraphState& st = *w.get_read<v::ParticleGraphState>(e);
        simulated += st.culled ? 0u : 1u;
        alive += st.systems.empty() ? 0u : st.systems[0].alive;
    }
    const v::Stats& s = sys.stats();
    std::printf("    3000 effects: %u simulated, %u CPU particles (budget %u), update %.3f ms wall, %.3f ms CPU\n", simulated, alive, b.max_particles,
                static_cast<double>(s.simulate_ns) / 1e6, static_cast<double>(s.simulate_cpu_ns) / 1e6);
    JAGE_CHECK(simulated == 512 && alive <= b.max_particles && alive > 10000);
    JAGE_CHECK(!w.get_read<v::ParticleGraphState>(all.front())->culled && w.get_read<v::ParticleGraphState>(all.back())->culled);
    jage::jobs::stop();
    v::release_system(w);
}

// LOD: past a distance the spawns scale down by the LOD's rate, past the cull distance nothing simulates, both scaled by the row's bias.
JAGE_TEST(graph_runtime, lod_scales_the_spawns_and_culls_far_effects) {
    jage::ecs::World w;
    const std::uint64_t id = bind(fire("cpu", 1024, 120));
    const Entity near = effect(w, id, {0, 0, 0}), mid = effect(w, id, {20, 0, 0}), far = effect(w, id, {80, 0, 0});
    for (const Entity e : {near, mid, far}) {
        (void)w.add(e, jage::ecs::type_id<v::ParticleLod>());
        v::ParticleLod& lod = *w.get<v::ParticleLod>(e);
        lod.distance_1 = 10;
        lod.rate_1 = 0.5f;
        lod.distance_2 = 40;
        lod.rate_2 = 0.25f;
        lod.cull_distance = 60;
    }
    v::System& sys = v::system_for(w);
    sys.set_view({0, 0, 0}, true);
    frames(w, 60);
    std::printf("    LOD: %u near, %u at 20 m, %u at 80 m (culled %d)\n", sys0(w, near).alive, sys0(w, mid).alive, sys0(w, far).alive, w.get_read<v::ParticleGraphState>(far)->culled ? 1 : 0);
    JAGE_CHECK(sys0(w, near).alive >= 118 && sys0(w, mid).alive >= 58 && sys0(w, mid).alive <= 61 && sys0(w, far).alive == 0 && w.get_read<v::ParticleGraphState>(far)->culled);
    v::release_system(w);
}

// A floating origin's move is no motion: a world-space system's stored positions map with the origin on the CPU form, once, and the GPU
// form's update carries the move.
JAGE_TEST(graph_runtime, a_floating_origin_move_maps_world_space_particles_once) {
    jage::ecs::World w;
    jage::scene::link_builtin_components();
    const Entity origin = w.create<jage::scene::SceneOrigin>();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    jage::scene::OriginWatch watch(w);
    (void)watch.moved();
    Fx f("still", R"({"loop_count_mode": "constant", "loop_duration_mode": "constant"})", R"({"capacity": 64, "space": "world"})");
    const std::string burst = f.block(f.spawn, "SingleBurst");
    f.input(burst, "count", R"({"value": [16]})");
    const std::string pos = f.block(f.init, "PositionSphere", R"({"placement": "volume"})");
    f.input(pos, "sphere", R"({"value": [0, 0, 0, 2]})");
    f.lifetime(10);
    const Entity e = effect(w, bind(f.graph), {990, 0, 0});
    frames(w, 5);
    v::System& sys = v::system_for(w);
    auto positions = [&]() {
        std::vector<sc::Vec3> out;
        for (const v::GraphCpuDraw& d : v::graph_cpu_draws(sys))
            if (d.entity == e) for (const v::ExpandRecord& r : d.records->records) out.push_back({r.a[0], r.a[1], r.a[2]});
        return out;
    };
    const std::vector<sc::Vec3> before = positions();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
    JAGE_CHECK(watch.moved());
    w.get<jage::scene::Transform>(e)->position = watch.map(sc::Vec3{990, 0, 0});
    frames(w, 1, 0.0f);
    const std::vector<sc::Vec3> after = positions();
    float worst = before.size() == after.size() && !before.empty() ? 0.0f : 1e9f;
    for (std::size_t i = 0; i < before.size() && i < after.size(); ++i) {
        const sc::Vec3 m = watch.map(before[i]);
        worst = std::max(worst, std::fabs(m.x - after[i].x) + std::fabs(m.y - after[i].y) + std::fabs(m.z - after[i].z));
    }
    std::printf("    origin move: %zu particles, at most %.5f m from their mapped positions\n", after.size(), static_cast<double>(worst));
    JAGE_CHECK(after.size() == 16 && worst < 1e-3f);
    // the GPU form: the next update carries the move, once
    Fx gf("still-gpu", "{}", R"({"capacity": 8192, "space": "world", "path": "gpu"})");
    const std::string gr = gf.block(gf.spawn, "ConstantRate");
    gf.input(gr, "rate", R"({"value": [60]})");
    gf.lifetime(2);
    const Entity ge = effect(w, bind(gf.graph), watch.map(sc::Vec3{990, 0, 0}));
    sys.set_gpu(true);
    frames(w, 3);
    auto shifted = [&]() { bool s = false; for (const v::GraphGpuUpdate& u : sys.graph_updates()) s = s || (u.entity == ge && u.shifted); return s; };
    JAGE_CHECK(sys0(w, ge).on_gpu && !shifted());
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 2000.0, 0};
    frames(w, 1);
    JAGE_CHECK(shifted());
    v::release_system(w);
}

// The strict stop bound: Disable and Destroy fire the compiled bound in game steps after the start, however the effect draws.
namespace {
constexpr std::uint32_t kHz = 60;
constexpr std::int64_t kFrameNs = 1'000'000'000 / kHz;
struct Hasher final : jage::sim::StepObserver {
    std::vector<std::uint64_t>* out = nullptr;
    void before_step(jage::sim::Simulation&, std::uint64_t) override {}
    void after_step(jage::sim::Simulation& s, std::uint64_t) override { out->push_back(jage::ecs::world_hash(s.world())); }
};
enum class Drive { EveryStep, FrameLate, Headless, LodCulled, BudgetCut, OutOfView, Scaled2x };
struct StopRun { std::vector<std::uint64_t> hashes; std::uint64_t died = 0; std::int64_t remaining_at_10 = 0; };
std::uint64_t g_stop_graph = 0;
StopRun graph_stop_run(Drive d) {
    StopRun out;
    jage::ecs::World w;
    jage::sim::Simulation sim(w, kHz);
    const Entity e = effect(w, g_stop_graph);
    v::ParticleGraph& pg = *w.get<v::ParticleGraph>(e);
    pg.stop_action = v::ParticleStopAction::Destroy;
    pg.culling = v::ParticleCulling::Pause;
    (void)w.add(e, jage::ecs::type_id<v::ParticleLod>());
    w.get<v::ParticleLod>(e)->cull_distance = 10;
    v::System* sys = v::system_of(w);
    JAGE_CHECK(sys != nullptr);
    if (sys == nullptr) return out;
    if (d == Drive::LodCulled || d == Drive::OutOfView) sys->set_view({1000, 0, 0}, true);
    if (d == Drive::BudgetCut) { v::Budget b = sys->budget(); b.max_emitters = 0; sys->set_budget(b); }
    Hasher h;
    h.out = &out.hashes;
    sim.set_observer(&h);
    sim.stop_at(90);
    if (d == Drive::Scaled2x) JAGE_CHECK(sim.set_time_scale(2));
    while (sim.step() < 90) {
        if (d == Drive::Scaled2x) (void)sim.frame(kFrameNs);
        else {
            (void)sim.step_once();
            if (d == Drive::FrameLate) (void)sim.step_once();
            if (d == Drive::OutOfView) if (auto* st = w.get<v::ParticleGraphState>(e)) st->visible = false;
            if (d != Drive::Headless) sim.present(d == Drive::FrameLate ? 2 * kFrameNs : kFrameNs);
        }
        if (sim.step() == 10 && w.alive(e)) out.remaining_at_10 = v::stop_ticks_remaining(w, e);
        if (out.died == 0 && !w.alive(e)) out.died = sim.step();
    }
    sim.set_observer(nullptr);
    return out;
}
}  // namespace

JAGE_TEST(graph_stop, destroy_fires_at_the_compiled_bound_step_however_the_effect_draws) {
    // one loop of 0.5 s at 40 a second, lifetime 0.25 s: the bound is 0.75 s, 45 steps at 60 Hz
    Fx f("stopping", R"({"loop_count_mode": "constant", "loop_duration_mode": "constant"})");
    f.input(f.spawn, "loop_duration", R"({"value": [0.5]})");
    const std::string r = f.block(f.spawn, "ConstantRate");
    f.input(r, "rate", R"({"value": [40]})");
    f.lifetime(0.25);
    g_stop_graph = bind(f.graph);
    const std::shared_ptr<const v::BoundGraph> b = v::bound_graph(g_stop_graph);
    JAGE_CHECK(b->program.stop_finite && b->program.stop_bound == 0.75 && b->program.emission_bound == 0.5 && b->program.lifetime_chain == 0.25);
    const StopRun base = graph_stop_run(Drive::EveryStep);
    std::printf("    every step: destroyed in step %llu, %lld ticks left in step 10\n", static_cast<unsigned long long>(base.died), static_cast<long long>(base.remaining_at_10));
    JAGE_CHECK(base.died == 46 && base.hashes.size() == 90 && base.remaining_at_10 == 36 * v::kStopStep);
    for (const Drive d : {Drive::FrameLate, Drive::Headless, Drive::LodCulled, Drive::BudgetCut, Drive::OutOfView, Drive::Scaled2x}) {
        const StopRun run = graph_stop_run(d);
        std::printf("    drive %d: destroyed in step %llu, hashes equal %d\n", static_cast<int>(d), static_cast<unsigned long long>(run.died), run.hashes == base.hashes ? 1 : 0);
        // twice the time scale runs two steps a frame: the step the test sees the entity gone in may be the second of them
        JAGE_CHECK(run.died - base.died <= (d == Drive::Scaled2x ? 1u : 0u) && run.hashes == base.hashes);
    }
}

// Stop waits the longest lifetime chain, Stop with clear fires in the step that applies it, and an effect without an end has no count.
JAGE_TEST(graph_stop, stop_waits_the_lifetime_chain_and_an_endless_effect_has_no_count) {
    jage::ecs::World w;
    jage::sim::Simulation sim(w, kHz);
    Fx f("long", R"({"loop_count_mode": "constant", "loop_duration_mode": "constant"})");
    f.input(f.spawn, "loop_duration", R"({"value": [10]})");
    const std::string r = f.block(f.spawn, "ConstantRate");
    f.input(r, "rate", R"({"value": [40]})");
    f.lifetime(0.5);
    const Entity e = effect(w, bind(f.graph));
    w.get<v::ParticleGraph>(e)->stop_action = v::ParticleStopAction::Disable;
    const Entity endless = effect(w, bind(fire("cpu")));
    w.get<v::ParticleGraph>(endless)->stop_action = v::ParticleStopAction::Destroy;
    for (int s = 0; s < 10; ++s) { (void)sim.step_once(); sim.present(kFrameNs); }
    JAGE_CHECK(v::stop_ticks_remaining(w, endless) == -1 && !v::stop_finished(w, endless));
    v::System& sys = *v::system_of(w);
    sys.stop(e);
    (void)sim.step_once();
    // the request counts in the step that applies it: 0.5 s of lifetime is 30 steps from there
    const std::int64_t left = v::stop_ticks_remaining(w, e);
    std::printf("    Stop: %lld ticks left (the 0.5 s lifetime is %lld)\n", static_cast<long long>(left), static_cast<long long>(30 * v::kStopStep));
    JAGE_CHECK(left == 29 * v::kStopStep && w.enabled(e));
    for (int s = 0; s < 29; ++s) (void)sim.step_once();
    JAGE_CHECK(!w.enabled(e) && v::stop_finished(w, e));
    JAGE_CHECK(w.alive(endless) && w.enabled(endless));
}

// Acceptance: a scene with a fire effect placed by an entity draws on the CPU and the GPU form of the native device, and a texture bound
// by asset id reaches the GPU form's sampler through the property block.
JAGE_TEST(graph_runtime, a_fire_effect_placed_by_an_entity_draws_on_both_forms) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "VFX graph runtime");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const bool device_gpu = v::gpu_simulates(rn);
    // a red texture bound by asset id, and an effect whose colour samples it at the particle's position
    const std::uint64_t tex = rn.create_texture("graph-red", 4, 4);
    if (jage::renderer::RuntimeTexture* t = rn.runtime_texture(tex)) {
        const std::vector<sc::Color> red(16, sc::Color{1, 0, 0, 1});
        JAGE_CHECK(t->set_pixels(red));
    }
    JAGE_CHECK(rn.apply_texture(tex));
    const std::uint64_t tex_asset = 0x00000000000a5a5aull;
    rn.bind_asset_texture(tex_asset, jage::renderer::Renderer::texture_reference(tex));
    const auto green_tex = rn.create_texture("graph-green", 4, 4);
    if (auto* t = rn.runtime_texture(green_tex)) {
        const std::vector<sc::Color> green(16, sc::Color{0, 1, 0, 1});
        JAGE_CHECK(t->set_pixels(green));
    }
    JAGE_CHECK(rn.apply_texture(green_tex));
    rn.bind_asset_texture(tex_asset + 1, jage::renderer::Renderer::texture_reference(green_tex));
    auto textured = [&]() {
        g::Graph graph = fire("gpu", 2048, 300);
        std::string prop, node, sample, err;
        JAGE_CHECK(g::add_property(graph, "texture2d", "Flame", prop, err));
        JAGE_CHECK(g::set_property(graph, prop, "value", parse(R"({"asset": "00000000000a5a5a"})"), err));
        JAGE_CHECK(g::add_node(graph, "Property", 0, 0, parse("{\"property\": \"" + prop + "\"}"), node, err) && g::add_node(graph, "SampleTexture2D", 0, 0, Value(), sample, err));
        JAGE_CHECK(g::connect(graph, g::PortRef{node, "value"}, g::PortRef{sample, "texture"}, err));
        std::string quad;
        for (const g::Context& c : graph.contexts) if (const g::Node* n = graph.find_node(c.node); n != nullptr && n->kind == "OutputQuad") quad = c.node;
        std::string col;
        JAGE_CHECK(g::add_block(graph, quad, "SetAttribute", -1, parse(R"({"attribute": "color"})"), col, err));
        const bool wired = g::connect(graph, g::PortRef{sample, "out"}, g::PortRef{col, "value"}, err);
        if (!wired) std::printf("    texture to colour: %s\n", err.c_str());
        JAGE_CHECK(wired);
        return graph;
    };
    std::uint32_t seen = 0, dropped = 0;
    enum class Mix { Pairs, Textures, Tables };
    auto render = [&](const g::Graph* graph, std::vector<std::uint8_t>& img, bool& on_gpu, int copies = 1, Mix mix = Mix::Pairs) {
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        Entity e{};
        if (graph != nullptr) {
            const auto asset = bind(*graph);
            for (int i = 0; i < copies; ++i) {
                e = effect(w, asset, {copies == 1 ? 0.0f : 0.45f * static_cast<float>(i - 3), 1.0f, 0.5f});
                if (mix == Mix::Tables) {
                    auto curve = v::ramp();
                    curve.keys[1].value = i % 2 ? 3.0f : 2.0f;
                    JAGE_CHECK(v::set_graph_curve(w, e, "Envelope", curve));
                    continue;
                }
                if (mix == Mix::Textures) {
                    if (i % 2) JAGE_CHECK(v::set_graph_asset(w, e, "Flame", tex_asset + 1));
                    continue;
                }
                if (copies == 1) continue;
                w.get<v::ParticleGraph>(e)->seed += static_cast<std::uint32_t>(i);
                const double size[] = {0.05 + 0.025 * i};
                JAGE_CHECK(v::set_graph_property(w, e, "Width", size));
            }
        }
        v::System& sys = v::system_for(w);
        sys.set_gpu(device_gpu);
        jage::scene::TransformSystem t;
        for (int f = 0; f < (graph != nullptr ? 30 : 1); ++f) {
            if (copies > 1 && f == 15) sys.present_play(e, v::System::Start::Restart);
            (void)t.update(w);
            sys.update(1.0f / 60.0f, 1);
            JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
            seen += sys.stats().graph_events;
            dropped += sys.stats().graph_events_dropped;
        }
        on_gpu = graph != nullptr && w.get_read<v::ParticleGraphState>(e)->systems[0].on_gpu;
        if (on_gpu && copies > 1) {
            std::printf("    %d graph pairs: %u simulation dispatches\n", copies, sys.stats().graph_dispatches);
            JAGE_CHECK(sys.stats().graph_dispatches == (mix == Mix::Pairs ? 5u : 2u));
        }
        v::release_system(w);
    };
    const g::Graph cpu = fire("cpu", 2048, 300), gpu = fire("gpu", 2048, 300), tinted = textured();
    std::vector<std::uint8_t> none, on_cpu, on_gpu, red;
    bool g0 = false, g1 = false, g2 = false, g3 = false;
    render(nullptr, none, g0);
    render(&cpu, on_cpu, g1);
    render(&gpu, on_gpu, g2);
    render(&tinted, red, g3);
    auto changed = [&](const std::vector<std::uint8_t>& img) { std::size_t n = 0; for (std::size_t i = 0; i + 3 < img.size() && i + 3 < none.size(); i += 4) if (std::abs(static_cast<int>(img[i]) - static_cast<int>(none[i])) > 24) ++n; return n; };
    // red against green: the sampled texture's colour, where the fire's own is orange with green 0.45
    auto reddish = [&](const std::vector<std::uint8_t>& img) {
        std::size_t r = 0, o = 0;
        for (std::size_t i = 0; i + 3 < img.size() && i + 3 < none.size(); i += 4) {
            if (std::abs(static_cast<int>(img[i]) - static_cast<int>(none[i])) <= 24) continue;
            const int dg = static_cast<int>(img[i + 1]) - static_cast<int>(none[i + 1]);
            (dg <= 4 ? r : o) += 1;
        }
        return std::make_pair(r, o);
    };
    const auto [red_px, other_px] = reddish(red);
    std::printf("    fire: %zu pixels on the CPU form, %zu on the GPU form (device simulates %d); textured %zu red, %zu other\n", changed(on_cpu), changed(on_gpu), device_gpu ? 1 : 0, red_px, other_px);
    JAGE_CHECK(!g1 && g2 == device_gpu && changed(on_cpu) > 200 && changed(on_gpu) > 200);
    if (device_gpu) {
        JAGE_CHECK(g3 && red_px > 200 && red_px > 4 * other_px);
        std::vector<std::uint8_t> mixed;
        render(&tinted, mixed, g3, 4, Mix::Textures);
        std::size_t reds = 0, greens = 0;
        for (std::size_t i = 0; i + 3 < mixed.size() && i + 3 < none.size(); i += 4) {
            const int r = static_cast<int>(mixed[i]) - none[i], green = static_cast<int>(mixed[i + 1]) - none[i + 1];
            if (r > green + 24) ++reds;
            if (green > r + 24) ++greens;
        }
        JAGE_CHECK(g3 && reds > 200 && greens > 200);
        auto envelopes = gpu;
        std::string envelope;
        JAGE_CHECK(g::add_property(envelopes, "curve", "Envelope", envelope, error));
        render(&envelopes, mixed, g3, 4, Mix::Tables);
        JAGE_CHECK(g3);
        const auto trail = [&](const std::string& path) {
            Fx fx("trail", "{}", "{\"data\":\"strips\",\"strip_count\":2,\"points_per_strip\":16,\"path\":\"" + path + "\"}");
            fx.graph.find_node(fx.quad)->kind = "OutputStripQuad";
            fx.input(fx.block(fx.spawn, "ConstantRate"), "rate", R"({"value":[120]})");
            fx.lifetime(8);
            const auto pos = fx.block(fx.init, "SetAttribute", R"({"attribute":"position","random":"uniform"})");
            fx.input(pos, "min", R"({"value":[-1,-0.5,-0.2]})");
            fx.input(pos, "max", R"({"value":[1,0.5,0.2]})");
            fx.input(fx.block(fx.init, "SetAttribute", R"({"attribute":"size"})"), "value", R"({"value":[0.18]})");
            return fx.graph;
        };
        for (const auto* path : {"cpu","gpu"}) {
            Fx fx("finite-strip", "{}", std::string(R"({"data":"strips","strip_count":2,"points_per_strip":16,"path":")") + path + R"("})");
            fx.graph.find_node(fx.quad)->kind = "OutputStripQuad";
            fx.input(fx.block(fx.spawn, "SingleBurst"), "count", R"({"value":[32]})");
            fx.lifetime(1);
            jage::ecs::World finite;
            const auto entity = effect(finite, bind(fx.graph));
            v::system_for(finite).set_gpu(true);
            frames(finite, 1);
            JAGE_CHECK(sys0(finite, entity).alive == 32);
            frames(finite, 119);
            JAGE_CHECK(sys0(finite, entity).alive == 0);
            v::release_system(finite);
        }
        const auto strip_cpu = trail("cpu"), strip_gpu = trail("gpu");
        render(&strip_cpu, on_cpu, g1);
        render(&strip_gpu, on_gpu, g2);
        JAGE_CHECK(!g1 && g2 && changed(on_cpu) > 200 && changed(on_gpu) > 200);
        std::size_t strip_difference = 0;
        for (std::size_t i = 0; i < on_cpu.size() && i < on_gpu.size(); ++i)
            if (std::abs(static_cast<int>(on_cpu[i]) - static_cast<int>(on_gpu[i])) > 4) ++strip_difference;
        std::printf("    two strips: CPU %zu GPU %zu, %zu channels beyond four levels\n", changed(on_cpu), changed(on_gpu), strip_difference);
        JAGE_CHECK(on_cpu.size() == on_gpu.size() && strip_difference * 1000 <= on_cpu.size());
        auto dark_cpu = strip_cpu, dark_gpu = strip_gpu;
        for (auto* dark : {&dark_cpu, &dark_gpu}) {
            std::vector<std::string> strips;
            for (const auto& node : dark->nodes)
                if (node.kind == "OutputStripQuad") strips.push_back(node.id);
            for (const std::string& id : strips) JAGE_CHECK(g::set_setting(*dark, id, "brightness", Value(0.0), error));
        }
        std::vector<std::uint8_t> dark;
        render(&dark_cpu, dark, g1);
        JAGE_CHECK(dark != on_cpu);
        render(&dark_gpu, dark, g2);
        JAGE_CHECK(dark != on_gpu);
        const auto sparks = [&](const std::string& path, bool trails = false, bool moving = false) {
            Fx fx("children", "{}", "{\"capacity\":128,\"path\":\"" + path + "\"}");
            if (moving) {
                fx.input(fx.block(fx.spawn, "ConstantRate"), "rate", R"({"value":[32]})");
                fx.input(fx.block(fx.init, "SetAttribute", R"({"attribute":"velocity"})"), "value", R"({"value":[3,1,0]})");
                fx.input(fx.block(fx.init, "SetAttribute", R"({"attribute":"size"})"), "value", R"({"value":[0]})");
            } else fx.input(fx.block(fx.spawn, "SingleBurst"), "count", R"({"value":[91]})");
            fx.lifetime(moving ? 0.18 : 0.1);
            const auto pos = fx.block(fx.init, "SetAttribute", R"({"attribute":"position","random":"uniform"})");
            fx.input(pos, "min", R"({"value":[-1,-0.5,-0.2]})");
            fx.input(pos, "max", R"({"value":[1,0.5,0.2]})");
            const auto trigger = fx.block(fx.update, moving ? "TriggerEventAlways" : "TriggerEventOnDie");
            std::string event, child, output;
            JAGE_CHECK(g::add_context(fx.graph, "GPUEvent", 1, 0, Value(), event, error));
            JAGE_CHECK(g::add_context(fx.graph, "Initialize", 1, 1, parse((trails ? std::string("{\"data\":\"strips\",\"strip_count\":7,\"points_per_strip\":24,") : std::string("{\"capacity\":144,")) + "\"path\":\"" + path + "\"}"), child, error));
            JAGE_CHECK(g::add_context(fx.graph, trails ? "OutputStripQuad" : "OutputQuad", 1, 2, Value(), output, error));
            JAGE_CHECK(g::connect_flow(fx.graph, trigger, 0, event, 0, error) && g::connect_flow(fx.graph, event, 0, child, 0, error));
            JAGE_CHECK(g::connect_flow(fx.graph, child, 0, output, 0, error));
            fx.input(event, "count", trails ? R"({"value":[1]})" : R"({"value":[2]})");
            fx.block(child, "InheritSource", R"({"attribute":"position"})");
            fx.input(fx.block(child, "SetAttribute", R"({"attribute":"size"})"), "value", R"({"value":[0.25]})");
            return fx.graph;
        };
        const auto ref = sparks("cpu"), computed = sparks("gpu");
        seen = dropped = 0;
        render(&ref, on_cpu, g1);
        JAGE_CHECK(seen == 91 && dropped == 38);
        seen = dropped = 0;
        render(&computed, on_gpu, g2);
        JAGE_CHECK(seen == 91 && dropped == 38);
        JAGE_CHECK(!g1 && g2 && changed(on_cpu) > 200 && changed(on_gpu) > 200);
        std::size_t different = 0;
        for (std::size_t i = 0; i < on_cpu.size() && i < on_gpu.size(); ++i)
            if (std::abs(static_cast<int>(on_cpu[i]) - static_cast<int>(on_gpu[i])) > 4) ++different;
        JAGE_CHECK(on_cpu.size() == on_gpu.size() && different * 1000 <= on_cpu.size());
        const auto group = [&](const std::string& path) {
            auto graph = sparks(path);
            std::string prop, node, size;
            for (const auto& n : graph.nodes) if (n.kind == "SetAttribute" && n.setting("attribute") == "size") size = n.id;
            JAGE_CHECK(g::add_property(graph, "float", "Width", prop, error));
            JAGE_CHECK(g::add_node(graph, "Property", 0, 0, parse("{\"property\":\"" + prop + "\"}"), node, error));
            JAGE_CHECK(g::connect(graph, {node, "value"}, {size, "value"}, error));
            return graph;
        };
        const auto grouped_cpu = group("cpu"), grouped_gpu = group("gpu");
        render(&grouped_cpu, on_cpu, g1, 7);
        seen = dropped = 0;
        render(&grouped_gpu, on_gpu, g2, 7);
        JAGE_CHECK(!g1 && g2 && seen == 8 * 91 && dropped == 8 * 38);
        different = 0;
        for (std::size_t i = 0; i < on_cpu.size() && i < on_gpu.size(); ++i)
            if (std::abs(static_cast<int>(on_cpu[i]) - static_cast<int>(on_gpu[i])) > 4) ++different;
        std::printf("    grouped children: CPU %zu GPU %zu, %zu channels beyond four levels\n", changed(on_cpu), changed(on_gpu), different);
        JAGE_CHECK(changed(on_cpu) > 200 && on_cpu.size() == on_gpu.size() && different * 1000 <= on_cpu.size());
        const auto child_cpu = sparks("cpu", true), child_gpu = sparks("gpu", true);
        render(&child_cpu, on_cpu, g1);
        seen = dropped = 0;
        render(&child_gpu, on_gpu, g2);
        JAGE_CHECK(!g1 && g2 && seen == 91 && dropped == 0);
        different = 0;
        for (std::size_t i = 0; i < on_cpu.size() && i < on_gpu.size(); ++i)
            if (std::abs(static_cast<int>(on_cpu[i]) - static_cast<int>(on_gpu[i])) > 4) ++different;
        std::printf("    isolated trail points: CPU %zu GPU %zu, %zu channels beyond four levels\n", changed(on_cpu), changed(on_gpu), different);
        JAGE_CHECK(changed(on_cpu) == 0 && changed(on_gpu) == 0);
        const auto moving_cpu = sparks("cpu", true, true), moving_gpu = sparks("gpu", true, true);
        render(&moving_cpu, on_cpu, g1);
        render(&moving_gpu, on_gpu, g2);
        different = 0;
        for (std::size_t i = 0; i < on_cpu.size() && i < on_gpu.size(); ++i)
            if (std::abs(static_cast<int>(on_cpu[i]) - static_cast<int>(on_gpu[i])) > 4) ++different;
        std::printf("    moving trail points: CPU %zu GPU %zu, %zu channels beyond four levels\n", changed(on_cpu), changed(on_gpu), different);
        JAGE_CHECK(!g1 && g2 && changed(on_cpu) > 40 && changed(on_gpu) > 40);
        JAGE_CHECK(on_cpu.size() == on_gpu.size() && different * 1000 <= on_cpu.size());
    }
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// Review M1: a new plan (a budget row switched live, a graph bound again under its id, another asset) starts the spawners of a playing
// effect again as Play would, and Play recovers an effect that spawns nothing.
JAGE_TEST(graph_runtime, a_new_plan_restarts_the_spawners_of_a_playing_effect) {
    jage::ecs::World w;
    const std::uint64_t id = bind(fire("cpu", 1024, 120));
    const Entity e = effect(w, id);
    v::System& sys = v::system_for(w);
    JAGE_CHECK(spawned(w, e, 30) > 50);
    sys.set_budget(v::budget_for("low"));
    const std::uint32_t after_row = spawned(w, e, 30);
    const double elapsed = w.get_read<v::ParticleGraphState>(e)->elapsed;
    (void)v::bind_graph(id, fire("cpu", 2048, 60));
    const std::uint32_t after_rebind = spawned(w, e, 30);
    const std::uint64_t other = bind(fire("cpu", 512, 90));
    w.get<v::ParticleGraph>(e)->asset.id = other;
    const std::uint32_t after_asset = spawned(w, e, 30);
    std::printf("    spawned after a row switch %u, a rebind %u, another asset %u; elapsed kept %d\n", after_row, after_rebind, after_asset,
                w.get_read<v::ParticleGraphState>(e)->elapsed > elapsed ? 1 : 0);
    JAGE_CHECK(after_row > 50 && after_rebind > 20 && after_asset > 35 && w.get_read<v::ParticleGraphState>(e)->elapsed > elapsed);
    // Play on a playing effect whose spawners ran out starts them again
    jage::ecs::World x;
    Fx f("once", R"({"loop_count_mode": "constant", "loop_duration_mode": "constant"})");
    const std::string r = f.block(f.spawn, "ConstantRate");
    f.input(r, "rate", R"({"value": [60]})");
    f.lifetime(5);
    const Entity once = effect(x, bind(f.graph));
    JAGE_CHECK(spawned(x, once, 90) >= 59);
    JAGE_CHECK(spawned(x, once, 10) == 0);
    v::system_for(x).play(once);
    JAGE_CHECK(spawned(x, once, 30) >= 29);
    v::release_system(x);
    v::release_system(w);
}

// Review M2: a property set from simulation code writes the same hashed override whether a renderer bound the graph or the resolver binds
// it in the step: rendered and headless runs keep equal world hashes.
namespace {
g::Graph* g_resolved = nullptr;
std::uint64_t g_resolved_id = 0;
bool resolve_in_memory(std::uint64_t id, std::string& error) {
    if (id != g_resolved_id || g_resolved == nullptr) { error = "unknown graph"; return false; }
    return v::bind_graph(id, *g_resolved) != nullptr;
}
struct Setter { Entity e{}; };
std::vector<std::uint64_t> setter_run(bool bound_first) {
    std::vector<std::uint64_t> hashes;
    if (bound_first) (void)v::bind_graph(g_resolved_id, *g_resolved);
    else v::unbind_graph(g_resolved_id);
    jage::ecs::World w;
    jage::sim::Simulation sim(w, kHz);
    Setter st;
    st.e = effect(w, g_resolved_id);
    jage::sim::System s;
    s.name = "test-graph-setter";
    s.main = [](jage::ecs::World& world, const jage::sim::Tick& t, void* user) {
        if (t.step != 1) return;
        const double rate[] = {45};
        JAGE_CHECK(v::set_graph_property(world, static_cast<Setter*>(user)->e, "Rate", rate));
    };
    s.user = &st;
    JAGE_CHECK(sim.add(std::move(s)) != jage::sim::kNoSystem);
    Hasher h;
    h.out = &hashes;
    sim.set_observer(&h);
    while (sim.step() < 20) (void)sim.step_once();
    sim.set_observer(nullptr);
    return hashes;
}
}  // namespace

JAGE_TEST(graph_runtime, a_property_set_in_the_first_step_hashes_alike_rendered_and_headless) {
    g::Graph graph = fire("cpu", 256, 60);
    g_resolved = &graph;
    g_resolved_id = g_next_asset++;
    const v::GraphResolver before = v::graph_resolver();
    v::set_graph_resolver(&resolve_in_memory);
    const std::vector<std::uint64_t> rendered = setter_run(true), headless = setter_run(false);
    v::set_graph_resolver(before);
    std::printf("    %zu and %zu steps, hashes equal %d\n", rendered.size(), headless.size(), rendered == headless ? 1 : 0);
    JAGE_CHECK(rendered.size() == 20 && rendered == headless);
}

// Review M3: a texture override's asset id keeps all 64 bits from a document to the renderer's binding list.
JAGE_TEST(graph_runtime, a_texture_override_above_int64_max_reaches_the_sink_with_its_id) {
    g::Graph graph = fire("cpu");
    std::string prop, error;
    JAGE_CHECK(g::add_property(graph, "texture2d", "Flame", prop, error));
    const std::uint64_t id = bind(graph);
    jage::scene::Document doc;
    jage::scene::Entity& e = doc.create("fx", jage::scene::LocalId{});
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
    e.components["ParticleGraph"] = parse(std::string(R"({"asset": ")") + hex + R"(", "overrides": [{"property": ")" + prop + R"(", "texture": "c3a5000000000017"}]})");
    const std::vector<v::GraphTextureOverride> found = v::document_texture_overrides(doc);
    const std::vector<std::uint64_t> textures = v::graph_textures(*v::bound_graph(id), id, found);
    JAGE_CHECK(found.size() == 1 && found[0].texture == 0xc3a5000000000017ull && found[0].graph == id);
    JAGE_CHECK(textures.size() == 1 && textures[0] == 0xc3a5000000000017ull);
}

// A snapshot restore across an origin move brings the CPU form's world-space particles back into the restored frame.
JAGE_TEST(graph_runtime, a_snapshot_restore_across_a_move_maps_the_cpu_forms_particles) {
    jage::ecs::World w;
    jage::scene::link_builtin_components();
    const Entity origin = w.create<jage::scene::SceneOrigin>();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    Fx f("still", R"({"loop_count_mode": "constant", "loop_duration_mode": "constant"})", R"({"capacity": 64, "space": "world"})");
    const std::string burst = f.block(f.spawn, "SingleBurst");
    f.input(burst, "count", R"({"value": [16]})");
    f.lifetime(10);
    const Entity e = effect(w, bind(f.graph), {990, 0, 0});
    frames(w, 5);
    v::System& sys = v::system_for(w);
    auto positions = [&]() {
        std::vector<sc::Vec3> out;
        for (const v::GraphCpuDraw& d : v::graph_cpu_draws(sys))
            if (d.entity == e) for (const v::ExpandRecord& r : d.records->records) out.push_back({r.a[0], r.a[1], r.a[2]});
        return out;
    };
    const std::vector<sc::Vec3> kept = positions();
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(jage::ecs::capture(w, bytes, error));
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
    frames(w, 1, 0.0f);
    const auto snap = jage::ecs::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr && jage::ecs::restore(w, *snap, error));
    frames(w, 1, 0.0f);
    const std::vector<sc::Vec3> now = positions();
    float worst = kept.size() == now.size() && !kept.empty() ? 0.0f : 1e9f;
    for (std::size_t i = 0; i < kept.size() && i < now.size(); ++i) worst = std::max(worst, std::fabs(now[i].x - kept[i].x) + std::fabs(now[i].y - kept[i].y) + std::fabs(now[i].z - kept[i].z));
    std::printf("    restore across a move: %zu particles, at most %.4f m from the snapshot's\n", now.size(), static_cast<double>(worst));
    JAGE_CHECK(worst < 1e-3f);
    v::release_system(w);
}

// A system keeps its form while its effect plays, so a neighbour that stops running does not move it; a system that
// samples a texture takes the GPU form below the threshold; a GPU ring an effect left while culled starts anew when it runs again.
JAGE_TEST(graph_runtime, forms_hold_while_playing_textures_want_the_gpu_and_a_culled_ring_starts_anew) {
    jage::ecs::World w;
    const std::uint64_t big = bind(fire("gpu", 150000, 600));
    const Entity a = effect(w, big, {0, 0, 0}), b = effect(w, big, {5, 0, 0});
    (void)w.add(a, jage::ecs::type_id<v::ParticleLod>());
    w.get<v::ParticleLod>(a)->cull_distance = 50;
    v::System& sys = v::system_for(w);
    sys.set_budget(v::budget_for("low"));
    sys.set_gpu(true);
    sys.set_view({0, 0, -5}, true);
    frames(w, 5);
    JAGE_CHECK(sys0(w, a).on_gpu && !sys0(w, b).on_gpu);
    const std::uint32_t alive = sys0(w, b).alive;
    w.get<jage::scene::Transform>(a)->position = {500, 0, 0};
    frames(w, 5);
    JAGE_CHECK(w.get_read<v::ParticleGraphState>(a)->culled && !sys0(w, b).on_gpu && sys0(w, b).alive > alive);
    std::uint32_t before = 0, after = 0;
    for (const v::GraphGpuUpdate& u : sys.graph_updates()) if (u.entity == a) before = u.generation;
    w.get<jage::scene::Transform>(a)->position = {0, 0, 0};
    frames(w, 1);
    bool spawning = false;
    for (const v::GraphGpuUpdate& u : sys.graph_updates()) if (u.entity == a) { after = u.generation; spawning = u.spawn > 0 && u.first_serial == 0; }
    std::printf("    culled and back: ring generation %u to %u, spawning from serial 0 %d\n", before, after, spawning ? 1 : 0);
    JAGE_CHECK(after > before && spawning && sys0(w, a).on_gpu);
    v::release_system(w);
    // a texture sampler below the threshold
    jage::ecs::World t;
    g::Graph graph = fire("auto", 512, 60);
    std::string prop, node, sample, col, error;
    JAGE_CHECK(g::add_property(graph, "texture2d", "Flame", prop, error));
    JAGE_CHECK(g::add_node(graph, "Property", 0, 0, parse("{\"property\": \"" + prop + "\"}"), node, error) && g::add_node(graph, "SampleTexture2D", 0, 0, Value(), sample, error));
    JAGE_CHECK(g::connect(graph, g::PortRef{node, "value"}, g::PortRef{sample, "texture"}, error));
    std::string quad;
    for (const g::Context& c : graph.contexts) if (const g::Node* n = graph.find_node(c.node); n != nullptr && n->kind == "OutputQuad") quad = c.node;
    JAGE_CHECK(g::add_block(graph, quad, "SetAttribute", -1, parse(R"({"attribute": "color"})"), col, error) && g::connect(graph, g::PortRef{sample, "out"}, g::PortRef{col, "value"}, error));
    const Entity te = effect(t, bind(graph));
    v::system_for(t).set_gpu(true);
    frames(t, 3);
    JAGE_CHECK(sys0(t, te).on_gpu);
    v::release_system(t);
}

// OnPlay and OnStop are refused as script events, and a queue that does not drain stops at 256 and counts the rest.
JAGE_TEST(graph_runtime, reserved_event_names_are_refused_and_the_queue_is_capped) {
    jage::ecs::World w;
    const Entity e = effect(w, bind(fire("cpu")), {0, 0, 0});
    (void)w.add(e, jage::ecs::type_id<v::ParticleLod>());
    w.get<v::ParticleLod>(e)->cull_distance = 1;
    v::System& sys = v::system_for(w);
    sys.set_view({0, 0, 0}, true);
    frames(w, 2);
    sys.set_view({100, 0, 0}, true);
    frames(w, 1);
    JAGE_CHECK(!v::send_graph_event(w, e, "OnPlay") && !v::send_graph_event(w, e, "OnStop"));
    std::uint32_t taken = 0;
    for (int k = 0; k < 300; ++k) taken += v::send_graph_event(w, e, "Hit") ? 1u : 0u;
    frames(w, 1);
    JAGE_CHECK(taken == 256 && sys.stats().graph_events_dropped == 44);
    v::release_system(w);
}

JAGE_TEST(graph_runtime, stats_count_graph_gpu_particles_and_spawned_particles) {
    jage::ecs::World w;
    const Entity cpu_e = effect(w, bind(fire("cpu", 256, 60)), {0, 0, 0});
    const Entity gpu_e = effect(w, bind(fire("gpu", 256, 60)), {3, 0, 0});
    v::System& sys = v::system_for(w);
    sys.set_gpu(true);
    frames(w, 10);
    const v::Stats& st = sys.stats();
    JAGE_CHECK(st.graph_effects == 2 && st.graph_systems == 2 && st.graph_gpu_systems == 1);
    JAGE_CHECK(st.graph_particles == sys0(w, cpu_e).alive + sys0(w, gpu_e).alive);
    JAGE_CHECK(st.graph_gpu_particles == sys0(w, gpu_e).alive && st.graph_gpu_particles > 0);
    JAGE_CHECK(st.graph_spawned > 0);
    v::release_system(w);
}

JAGE_TEST(graph_runtime, simulate_keeps_its_particles_when_gpu_is_available) {
    jage::ecs::World w;
    const std::uint64_t id = bind(fire("gpu", 256, 60));
    const Entity e = effect(w, id, {0, 0, 0});
    v::System& sys = v::system_for(w);
    sys.set_gpu(true);
    frames(w, 3);
    JAGE_CHECK(sys0(w, e).on_gpu);
    sys.simulate(e, 0.5f, false, false);
    const std::uint32_t after_sim = sys0(w, e).alive;
    JAGE_CHECK(!sys0(w, e).on_gpu && after_sim > 0);
    frames(w, 1);
    std::printf("    simulate then frame: on_gpu=%d alive=%u (after_sim=%u)\n", sys0(w, e).on_gpu ? 1 : 0, sys0(w, e).alive, after_sim);
    JAGE_CHECK(!sys0(w, e).on_gpu && sys0(w, e).alive >= after_sim);
    // Simulate on an undecided effect before any frame must also keep its prewarmed particles on the next frame.
    const Entity e2 = effect(w, id, {2, 0, 0});
    sys.simulate(e2, 0.5f, false, true);
    const std::uint32_t prewarm = sys0(w, e2).alive;
    JAGE_CHECK(!sys0(w, e2).on_gpu && prewarm > 0);
    frames(w, 1);
    JAGE_CHECK(!sys0(w, e2).on_gpu && sys0(w, e2).alive >= prewarm);
    v::release_system(w);
}

JAGE_TEST(graph_runtime, late_gpu_promotes_only_untouched_systems_without_dropping_playing_or_linked_ones) {
    // Untouched delayed system decided while gpu_available is false moves to GPU once gpu_available turns true.
    {
        jage::ecs::World w;
        Fx delayed("delayed-gpu", R"({"delay_before_mode": "constant"})", R"({"capacity": 256, "path": "gpu"})");
        delayed.input(delayed.spawn, "delay_before", R"({"value": [0.25]})");
        delayed.rate(60);
        delayed.lifetime(1.0);
        const Entity e = effect(w, bind(delayed.graph), {0, 0, 0});
        v::System& sys = v::system_for(w);
        sys.set_gpu(false);
        frames(w, 1);
        JAGE_CHECK(!sys0(w, e).on_gpu && sys0(w, e).alive == 0 && sys.graph_updates().empty());
        sys.set_gpu(true);
        frames(w, 20);
        JAGE_CHECK(sys0(w, e).on_gpu && !sys.graph_updates().empty());
        v::release_system(w);
    }
    // Playing system with live CPU particles keeps its CPU form and live particles when gpu_available turns true.
    {
        jage::ecs::World w;
        const Entity e = effect(w, bind(fire("gpu", 256, 60)), {0, 0, 0});
        v::System& sys = v::system_for(w);
        sys.set_gpu(false);
        frames(w, 5);
        const std::uint32_t alive = sys0(w, e).alive;
        JAGE_CHECK(!sys0(w, e).on_gpu && alive > 0);
        sys.set_gpu(true);
        frames(w, 2);
        std::printf("    playing CPU kept: on_gpu=%d alive=%u (was %u)\n", sys0(w, e).on_gpu ? 1 : 0, sys0(w, e).alive, alive);
        JAGE_CHECK(!sys0(w, e).on_gpu && sys0(w, e).alive >= alive && sys.graph_updates().empty());
        v::release_system(w);
    }
    // GPU system that falls back when set_gpu(false) does not ping-pong back to GPU on set_gpu(true).
    {
        jage::ecs::World w;
        const Entity e = effect(w, bind(fire("gpu", 256, 60)), {0, 0, 0});
        v::System& sys = v::system_for(w);
        sys.set_gpu(true);
        frames(w, 3);
        JAGE_CHECK(sys0(w, e).on_gpu && !sys.graph_updates().empty());
        const std::uint64_t last_gpu_update = sys.graph_updates().back().update;
        sys.set_gpu(false);
        frames(w, 1, 0.0f);
        JAGE_CHECK(!sys0(w, e).on_gpu);
        sys.set_gpu(true);
        frames(w, 2);
        JAGE_CHECK(!sys0(w, e).on_gpu && sys.graph_updates().back().update == last_gpu_update);
        v::release_system(w);
    }
    // Linked systems A (fits budget) and B (exceeds budget) beside independent GPU system C do not double-bump generation.
    {
        jage::ecs::World w;
        std::string error;
        Fx g("linked-no-double-reset", R"({"delay_before_mode": "constant"})", R"({"capacity": 256, "path": "gpu"})");
        g.input(g.spawn, "delay_before", R"({"value": [0.25]})");
        g.rate(60);
        g.lifetime(1.0);
        const std::string die = g.block(g.update, "TriggerEventOnDie");
        std::string ev, child, child_out;
        JAGE_CHECK(g::add_context(g.graph, "GPUEvent", 1, 0, Value(), ev, error));
        JAGE_CHECK(g::add_context(g.graph, "Initialize", 1, 1, parse(R"({"capacity": 250000, "path": "gpu"})"), child, error));
        JAGE_CHECK(g::add_context(g.graph, "OutputQuad", 1, 2, Value(), child_out, error));
        JAGE_CHECK(g::connect_flow(g.graph, die, 0, ev, 0, error) && g::connect_flow(g.graph, ev, 0, child, 0, error) && g::connect_flow(g.graph, child, 0, child_out, 0, error));
        // Independent system C in the same graph reports the instance generation once it promotes to GPU.
        std::string cs, ci, cu, co, cr, cl;
        JAGE_CHECK(g::add_context(g.graph, "Spawn", 2, 0, parse(R"({"delay_before_mode": "constant"})"), cs, error));
        JAGE_CHECK(g::add_context(g.graph, "Initialize", 2, 1, parse(R"({"capacity": 256, "path": "gpu"})"), ci, error));
        JAGE_CHECK(g::add_context(g.graph, "Update", 2, 2, Value(), cu, error));
        JAGE_CHECK(g::add_context(g.graph, "OutputQuad", 2, 3, Value(), co, error));
        JAGE_CHECK(g::connect_flow(g.graph, cs, 0, ci, 0, error) && g::connect_flow(g.graph, ci, 0, cu, 0, error) && g::connect_flow(g.graph, cu, 0, co, 0, error));
        JAGE_CHECK(g::set_input(g.graph, cs, "delay_before", parse(R"({"value": [0.25]})"), error));
        JAGE_CHECK(g::add_block(g.graph, cs, "ConstantRate", -1, Value(), cr, error) && g::set_input(g.graph, cr, "rate", parse(R"({"value": [60]})"), error));
        JAGE_CHECK(g::add_block(g.graph, ci, "SetAttribute", -1, parse(R"({"attribute": "lifetime"})"), cl, error) && g::set_input(g.graph, cl, "value", parse(R"({"value": [1.0]})"), error));

        const Entity e = effect(w, bind(g.graph), {0, 0, 0});
        v::System& sys = v::system_for(w);
        sys.set_budget(v::budget_for("low"));
        sys.set_gpu(false);
        frames(w, 1);
        sys.set_gpu(true);
        frames(w, 1);
        const v::ParticleGraphState& st = *w.get_read<v::ParticleGraphState>(e);
        std::uint32_t gpu_count = 0, gen = 0;
        for (const auto& s : st.systems) if (s.on_gpu) ++gpu_count;
        for (const v::GraphGpuUpdate& u : sys.graph_updates()) if (u.entity == e) gen = u.generation;
        std::printf("    linked group: gpu_systems=%u generation=%u\n", gpu_count, gen);
        JAGE_CHECK(st.systems.size() == 3 && gpu_count == 1 && gen == 2);
        v::release_system(w);
    }
}

JAGE_TEST(graph_runtime, disabled_child_in_gpu_event_chain_keeps_enabled_systems_on_gpu) {
    // Part 1: test-water-jet on low (where tier override disables mist) with path=gpu keeps jet and spray on GPU.
    g::Graph wj;
    std::string error;
    JAGE_CHECK(g::test_effect("test-water-jet", wj, error));
    std::vector<std::string> inits;
    for (const auto& node : wj.nodes)
        if (node.kind == "Initialize") inits.push_back(node.id);
    for (const std::string& id : inits) JAGE_CHECK(g::set_setting(wj, id, "path", Value("gpu"), error));
    const std::uint64_t wj_id = bind(wj);
    {
        jage::ecs::World w;
        const Entity e = effect(w, wj_id, {0, 0, 0});
        v::System& sys = v::system_for(w);
        sys.set_budget(v::budget_for("low"));
        sys.set_gpu(true);
        frames(w, 10);
        const v::ParticleGraphState& st = *w.get_read<v::ParticleGraphState>(e);
        std::uint32_t gpu_on = 0, enabled_count = 0;
        for (const auto& ps : st.systems) {
            if (ps.on_gpu) ++gpu_on;
            if (ps.enabled) ++enabled_count;
        }
        std::printf("    water-jet on low (path=gpu): systems=%zu enabled=%u on_gpu=%u\n", st.systems.size(), enabled_count, gpu_on);
        JAGE_CHECK(st.systems.size() == 3 && enabled_count == 2 && gpu_on == 2);
        v::release_system(w);
    }
    // Part 2: disabled parent with enabled child keeps the child on CPU so it never reads uninitialised GPU event slots.
    {
        jage::ecs::World w;
        Fx g("disabled-parent-chain", "{}", R"({"capacity": 128, "path": "gpu"})");
        g.rate(60);
        g.lifetime(0.5);
        const std::string die = g.block(g.update, "TriggerEventOnDie");
        std::string ev, child, child_out;
        JAGE_CHECK(g::add_context(g.graph, "GPUEvent", 1, 0, Value(), ev, error));
        JAGE_CHECK(g::add_context(g.graph, "Initialize", 1, 1, parse(R"({"capacity": 256, "path": "gpu"})"), child, error));
        JAGE_CHECK(g::add_context(g.graph, "OutputQuad", 1, 2, Value(), child_out, error));
        JAGE_CHECK(g::connect_flow(g.graph, die, 0, ev, 0, error) && g::connect_flow(g.graph, ev, 0, child, 0, error) && g::connect_flow(g.graph, child, 0, child_out, 0, error));
        JAGE_CHECK(g::set_tier(g.graph, "low", g.init, "enabled", Value(false), error));
        const Entity e = effect(w, bind(g.graph), {0, 0, 0});
        v::System& sys = v::system_for(w);
        sys.set_budget(v::budget_for("low"));
        sys.set_gpu(true);
        frames(w, 5);
        const v::ParticleGraphState& st = *w.get_read<v::ParticleGraphState>(e);
        std::uint32_t enabled_count = 0, gpu_on = 0;
        for (const auto& ps : st.systems) { if (ps.enabled) ++enabled_count; if (ps.on_gpu) ++gpu_on; }
        JAGE_CHECK(st.systems.size() == 2 && enabled_count == 1 && gpu_on == 0);
        v::release_system(w);
    }
    // Part 2b: disabled GPU child does not pull a small auto parent onto GPU in plan_for.
    {
        jage::ecs::World w;
        Fx g("disabled-child-auto-parent", "{}", R"({"capacity": 64, "path": "auto"})");
        g.rate(60);
        g.lifetime(0.5);
        const std::string die = g.block(g.update, "TriggerEventOnDie");
        std::string ev, child, child_out;
        JAGE_CHECK(g::add_context(g.graph, "GPUEvent", 1, 0, Value(), ev, error));
        JAGE_CHECK(g::add_context(g.graph, "Initialize", 1, 1, parse(R"({"capacity": 16384, "path": "gpu"})"), child, error));
        JAGE_CHECK(g::add_context(g.graph, "OutputQuad", 1, 2, Value(), child_out, error));
        JAGE_CHECK(g::connect_flow(g.graph, die, 0, ev, 0, error) && g::connect_flow(g.graph, ev, 0, child, 0, error) && g::connect_flow(g.graph, child, 0, child_out, 0, error));
        JAGE_CHECK(g::set_tier(g.graph, "low", child, "enabled", Value(false), error));
        const Entity e = effect(w, bind(g.graph), {0, 0, 0});
        v::System& sys = v::system_for(w);
        sys.set_budget(v::budget_for("low"));
        sys.set_gpu(true);
        frames(w, 5);
        const v::ParticleGraphState& st = *w.get_read<v::ParticleGraphState>(e);
        std::uint32_t enabled_count = 0, gpu_on = 0;
        for (const auto& ps : st.systems) { if (ps.enabled) ++enabled_count; if (ps.on_gpu) ++gpu_on; }
        JAGE_CHECK(st.systems.size() == 2 && enabled_count == 1 && gpu_on == 0);
        v::release_system(w);
    }
    // Part 3: render test-water-jet on low with path=gpu on a native GPU device and verify pixels draw cleanly.
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "VFX graph disabled child");
    if (dev) {
        if (!jage::jobs::started()) jage::jobs::start();
        jage::renderer::Renderer rn(*dev);
        JAGE_CHECK(rn.init(error));
        v::attach_renderer(rn);
        if (v::gpu_simulates(rn)) {
            auto render_img = [&](bool with_fx, std::vector<std::uint8_t>& out, std::uint32_t& gpu_on) {
                jage::ecs::World w;
                jage::renderer::TestScene ts;
                JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
                Entity e{};
                if (with_fx) e = effect(w, wj_id, {0.0f, 1.0f, 0.5f});
                v::System& sys = v::system_for(w);
                sys.set_budget(v::budget_for("low"));
                sys.set_gpu(true);
                jage::scene::TransformSystem xform;
                for (int f = 0; f < (with_fx ? 30 : 1); ++f) {
                    (void)xform.update(w);
                    sys.update(1.0f / 60.0f, 1.0f);
                    JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), out, error));
                }
                gpu_on = 0;
                if (with_fx) for (const auto& ps : w.get_read<v::ParticleGraphState>(e)->systems) if (ps.on_gpu) ++gpu_on;
                v::release_system(w);
            };
            std::vector<std::uint8_t> base, drawn;
            std::uint32_t gpu_none = 0, gpu_on = 0;
            render_img(false, base, gpu_none);
            render_img(true, drawn, gpu_on);
            std::uint32_t changed = 0;
            for (std::size_t i = 0; i + 3 < base.size() && i + 3 < drawn.size(); i += 4)
                if (std::abs(int(base[i]) - int(drawn[i])) + std::abs(int(base[i + 1]) - int(drawn[i + 1])) + std::abs(int(base[i + 2]) - int(drawn[i + 2])) > 12) ++changed;
            std::printf("    water-jet low GPU render: on_gpu=%u changed_pixels=%u\n", gpu_on, changed);
            JAGE_CHECK(gpu_on == 2 && changed > 20);
        }
        v::detach_renderer(rn);
    }
}

// Bug: an effect placed in an edited world asked the resolvers for its files on the frame. While its document is read beside the frame it
// stays unstarted and silent, a playing one goes on, and it starts once nobody expects its asset; a world with steps never waits.
namespace {
std::atomic<int> g_effect_asks{0}, g_graph_asks{0};
bool ask_effect(std::uint64_t, std::string& error) { ++g_effect_asks; error = "asked on the frame"; return false; }
bool ask_graph(std::uint64_t, std::string& error) { ++g_graph_asks; error = "asked on the frame"; return false; }
}  // namespace

JAGE_TEST(graph_runtime, an_effect_whose_files_are_read_beside_the_frame_starts_once_they_are_in) {
    const v::AssetResolver effects_before = v::asset_resolver();
    const v::GraphResolver graphs_before = v::graph_resolver();
    v::set_asset_resolver(&ask_effect);
    v::set_graph_resolver(&ask_graph);
    g_effect_asks = g_graph_asks = 0;
    const std::uint64_t puff = 0x6a37320000000001ull, sparks = 0x6a37320000000002ull;
    {
        jage::ecs::World w;
        const Entity graph = effect(w, sparks), placed = w.create<jage::scene::Transform, v::ParticleEffect>();
        w.get<v::ParticleEffect>(placed)->asset.id = puff;
        const std::uint64_t ids[] = {puff, sparks};
        std::shared_ptr<const void> word = v::expect_assets(ids);
        JAGE_CHECK(v::asset_expected(puff) && v::asset_expected(sparks) && v::effects_wait(w));
        frames(w, 4);
        std::printf("    expected: spawned %d, the resolvers asked %d and %d times\n", w.get_read<v::ParticleEffect>(placed)->spawned ? 1 : 0, g_effect_asks.load(), g_graph_asks.load());
        JAGE_CHECK(!w.get_read<v::ParticleEffect>(placed)->spawned && v::graph_alive(w, graph) == 0 && g_effect_asks == 0 && g_graph_asks == 0);
        // bound while the document is still read: the start waits for all of it
        v::ParticleAsset puffs;
        JAGE_CHECK(v::builtin_effect("fire", puffs));
        v::bind_asset(puff, puffs);
        JAGE_CHECK(v::bind_graph(sparks, fire("cpu"))->ok);
        frames(w, 4);
        JAGE_CHECK(!w.get_read<v::ParticleEffect>(placed)->spawned && v::graph_alive(w, graph) == 0);
        word.reset();
        JAGE_CHECK(!v::effects_wait(w));
        frames(w, 8);
        const std::uint32_t alive = v::graph_alive(w, graph);
        std::printf("    in: spawned %d, %u graph particles\n", w.get_read<v::ParticleEffect>(placed)->spawned ? 1 : 0, alive);
        JAGE_CHECK(w.get_read<v::ParticleEffect>(placed)->spawned && alive > 0 && g_effect_asks == 0 && g_graph_asks == 0);
        // the scene is read again: what plays goes on
        word = v::expect_assets(ids);
        JAGE_CHECK(v::bind_graph(sparks, fire("cpu", 256))->ok);
        frames(w, 4);
        JAGE_CHECK(w.get_read<v::ParticleEffect>(placed)->spawned && v::graph_alive(w, graph) > alive);
        word.reset();
        v::release_system(w);
    }
    // a world with steps starts its effects at their step, whoever reads the same assets meanwhile
    {
        const std::uint64_t ids[] = {puff, sparks};
        const std::shared_ptr<const void> word = v::expect_assets(ids);
        jage::ecs::World w;
        jage::sim::Simulation sim(w, 60);
        const Entity placed = w.create<jage::scene::Transform, v::ParticleEffect>();
        w.get<v::ParticleEffect>(placed)->asset.id = puff;
        (void)sim.run(2);
        JAGE_CHECK(w.get_read<v::ParticleEffect>(placed)->spawned);
    }
    v::set_asset_resolver(effects_before);
    v::set_graph_resolver(graphs_before);
}
