// vfx.graph_cpu: the CPU form of a VFX graph (manual 49, "The CPU form"): rings, state arrays, records, sort, jobs, GPU events.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/test/test.hpp"
#include "jage/vfx/graph.hpp"
#include "jage/vfx/graph_compile.hpp"
#include "jage/vfx/graph_run.hpp"
#include "jage/vfx/graph_tools.hpp"
#include "graph_fixtures.hpp"

namespace {
using namespace jage::vfx::graph;
using jage::core::json::Value;

Value parse(std::string_view text) {
    Value v;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(text, v, pe));
    return v;
}

// spawn -> initialize -> update -> quad, the contexts' settings as given
struct Effect {
    Graph g;
    std::string spawn, init, update, quad;
    explicit Effect(std::string_view name, std::string_view init_settings = "{}", std::string_view quad_settings = "{}") : g(new_graph(std::string(name))) {
        std::string error;
        JAGE_CHECK(add_context(g, "Spawn", 0, 0, Value(), spawn, error));
        JAGE_CHECK(add_context(g, "Initialize", 0, 1, parse(init_settings), init, error));
        JAGE_CHECK(add_context(g, "Update", 0, 2, Value(), update, error));
        JAGE_CHECK(add_context(g, "OutputQuad", 0, 3, parse(quad_settings), quad, error));
        JAGE_CHECK(connect_flow(g, spawn, 0, init, 0, error) && connect_flow(g, init, 0, update, 0, error) && connect_flow(g, update, 0, quad, 0, error));
    }
    std::string block(const std::string& context, std::string_view kind, std::string_view settings = "{}") {
        std::string id, error;
        JAGE_CHECK(add_block(g, context, kind, -1, parse(settings), id, error));
        if (id.empty()) std::printf("    %s: %s\n", std::string(kind).c_str(), error.c_str());
        return id;
    }
    void input(const std::string& node, std::string_view port, std::string_view value) {
        std::string error;
        const bool ok = set_input(g, node, port, parse(value), error);
        if (!ok) std::printf("    %s.%s: %s\n", node.c_str(), std::string(port).c_str(), error.c_str());
        JAGE_CHECK(ok);
    }
    void lifetime(float lo, float hi) {
        if (lo == hi) { const std::string b = block(init, "SetAttribute", R"({"attribute": "lifetime"})"); input(b, "value", "{\"value\": [" + std::to_string(lo) + "]}"); return; }
        const std::string b = block(init, "SetAttribute", R"({"attribute": "lifetime", "random": "uniform"})");
        input(b, "min", "{\"value\": [" + std::to_string(lo) + "]}");
        input(b, "max", "{\"value\": [" + std::to_string(hi) + "]}");
    }
};

struct Run {
    Program program;
    RunPlan plan;
    GraphState state;
    std::vector<std::vector<SpawnRequest>> spawns;
    StepInput in;
    explicit Run(const Graph& g, RunOptions options = {}) {
        CompileOptions co;
        const bool ok = compile(g, co, program);
        if (!ok)
            for (const Issue& i : program.issues) std::printf("    issue %s %s: %s\n", std::string(issue_kind_name(i.kind)).c_str(), i.node.c_str(), i.message.c_str());
        JAGE_CHECK(ok);
        std::string error;
        JAGE_CHECK(make_plan(program, g, options, plan, error));
        reset(plan, state);
        spawns.resize(plan.systems.size());
        in.dt = 0.1f;
        in.seed = 7u;
        in.spawns = spawns;
    }
    void frame(std::uint32_t count) {
        spawns[0].assign(1, SpawnRequest{count, {}});
        step(plan, state, in);
    }
    std::uint32_t alive(std::size_t s = 0) const { return state.systems[s].stats.alive; }
};

bool finite(const std::vector<jage::vfx::ExpandRecord>& rs) {
    for (const jage::vfx::ExpandRecord& r : rs)
        for (int i = 0; i < 4; ++i)
            if (!std::isfinite(r.a[i]) || !std::isfinite(r.c[i]) || (i < 3 && !std::isfinite(r.b[i]))) return false;
    return true;
}

JAGE_TEST(graph_cpu, invalid_strip_tiers_and_particle_strip_outputs_fail_at_compile_time) {
    std::string error;
    Program p;
    Effect bad("bad-tier", R"({"data":"strips","strip_count":3,"points_per_strip":4})");
    JAGE_CHECK(set_tier(bad.g, "low", bad.init, "capacity", Value(static_cast<std::int64_t>(8)), error));
    JAGE_CHECK(!compile(bad.g, CompileOptions{}, p));
    Effect wrong("particle-strip");
    wrong.g.find_node(wrong.quad)->kind = "OutputStripQuad";
    JAGE_CHECK(!compile(wrong.g, CompileOptions{}, p));
}

JAGE_TEST(graph_cpu, strip_records_follow_each_head_and_keep_dead_gaps) {
    Effect effect("ribbon", R"({"data":"strips","strip_count":2,"points_per_strip":4})");
    effect.g.find_node(effect.quad)->kind = "OutputStripQuad";
    effect.lifetime(30, 30);
    Run run(effect.g);
    run.frame(6);
    run.frame(5);
    auto& sys = run.state.systems[0];
    const auto& rec = sys.outputs[0];
    JAGE_CHECK(run.alive() == 8 && rec.strips == 2 && rec.strip_points.size() == 8);
    if (rec.strip_points.size() != 8) return;
    const std::uint32_t expected[] = {4, 6, 8, 10, 3, 5, 7, 9};
    for (std::size_t k = 0; k < 8; ++k)
        JAGE_CHECK(rec.strip_points[k] > 0 && rec.ids[rec.strip_points[k] - 1] == expected[k]);
    sys.alive[6] = 0;
    run.frame(0);
    JAGE_CHECK(rec.strip_points[1] == 0 && rec.strip_points[0] != 0 && rec.strip_points[2] != 0);
}

// the CPU form's own test effects: fire, smoke, sparks with a GPU event child, orient
std::vector<std::pair<std::string, Graph>> fixtures() {
    std::vector<std::pair<std::string, Graph>> out;
    {
        Effect e("fixture-fire", R"({"capacity": 4000})", R"({"blend": "additive"})");
        const std::string pos = e.block(e.init, "PositionSphere", R"({"placement": "volume"})");
        e.input(pos, "sphere", R"({"value": [0, 0, 0, 0.5]})");
        const std::string vel = e.block(e.init, "VelocityDirection", R"({"speed_mode": "random"})");
        e.input(vel, "speed", R"({"value": [1]})");
        e.input(vel, "speed_max", R"({"value": [2]})");
        e.lifetime(0.8f, 1.6f);
        const std::string col = e.block(e.init, "SetAttribute", R"({"attribute": "color"})");
        e.input(col, "value", R"({"value": [1, 0.45, 0.1]})");
        const std::string up = e.block(e.update, "Gravity");
        e.input(up, "force", R"({"value": [0, 2, 0]})");
        e.block(e.update, "LinearDrag");
        e.block(e.update, "Turbulence", R"({"noise": "gradient"})");
        e.block(e.quad, "AttributeFromCurve", R"({"attribute": "size"})");
        out.emplace_back("fire", e.g);
    }
    {
        Effect e("fixture-smoke", R"({"capacity": 3000, "space": "world"})", R"({"blend": "alpha"})");
        const std::string pos = e.block(e.init, "PositionCircle", R"({"placement": "thickness_relative"})");
        e.input(pos, "thickness", R"({"value": [0.3]})");
        e.block(e.init, "VelocityRandom");
        e.lifetime(2.0f, 3.0f);
        const std::string size = e.block(e.init, "SetAttribute", R"({"attribute": "size", "random": "uniform"})");
        e.input(size, "min", R"({"value": [0.3]})");
        e.input(size, "max", R"({"value": [0.6]})");
        const std::string f = e.block(e.update, "Force");
        e.input(f, "force", R"({"value": [0, 1, 0]})");
        e.block(e.update, "ConformToSphere");
        e.block(e.quad, "AttributeFromCurve", R"({"attribute": "color"})");
        e.block(e.quad, "CameraFade");
        out.emplace_back("smoke", e.g);
    }
    {
        Effect e("fixture-sparks", R"({"capacity": 2000})", R"({"blend": "additive"})");
        const std::string pos = e.block(e.init, "PositionCone", R"({"height_mode": "volume", "placement": "volume"})");
        (void)pos;
        const std::string vel = e.block(e.init, "VelocityDirection");
        e.input(vel, "speed", R"({"value": [4]})");
        e.lifetime(0.6f, 1.0f);
        e.block(e.update, "Gravity");
        e.block(e.update, "CollidePlane", R"({"radius_mode": "from_size"})");
        const std::string die = e.block(e.update, "TriggerEventOnDie");
        std::string error, gpu, child, child_update, child_out;
        JAGE_CHECK(add_context(e.g, "GPUEvent", 1, 0, Value(), gpu, error) && add_context(e.g, "Initialize", 1, 1, parse(R"({"capacity": 4000})"), child, error));
        JAGE_CHECK(add_context(e.g, "Update", 1, 2, Value(), child_update, error) && add_context(e.g, "OutputQuad", 1, 3, parse(R"({"blend": "additive"})"), child_out, error));
        JAGE_CHECK(connect_flow(e.g, die, 0, gpu, 0, error) && connect_flow(e.g, gpu, 0, child, 0, error) && connect_flow(e.g, child, 0, child_update, 0, error) &&
                   connect_flow(e.g, child_update, 0, child_out, 0, error));
        e.input(gpu, "count", R"({"value": [3]})");
        e.block(child, "InheritSource", R"({"attribute": "position"})");
        const std::string cv = e.block(child, "VelocityRandom");
        e.input(cv, "speed", R"({"value": [2]})");
        const std::string cl = e.block(child, "SetAttribute", R"({"attribute": "lifetime"})");
        e.input(cl, "value", R"({"value": [0.4]})");
        e.block(child_update, "Gravity");
        out.emplace_back("sparks", e.g);
    }
    {
        Effect e("fixture-orient", R"({"capacity": 512})", R"({"blend": "alpha", "sort": "youngest_first"})");
        e.block(e.init, "PositionSequentialCircle");
        e.lifetime(2.0f, 2.0f);
        const std::string spin = e.block(e.init, "SetAttribute", R"({"attribute": "angularVelocity"})");
        e.input(spin, "value", R"({"value": [0, 0, 90]})");
        const std::string kill = e.block(e.update, "KillSphere", R"({"mode": "inverted"})");
        e.input(kill, "sphere", R"({"value": [0, 0, 0, 3]})");
        e.block(e.update, "Turbulence", R"({"noise": "cellular"})");
        e.block(e.quad, "Orient", R"({"mode": "advanced", "axes": "zy"})");
        out.emplace_back("orient", e.g);
    }
    return out;
}

}  // namespace

JAGE_TEST(graph_cpu, the_interpreter_runs_the_compiled_program_and_follows_its_motion) {
    Effect e("motion");
    const std::string v = e.block(e.init, "SetAttribute", R"({"attribute": "velocity"})");
    e.input(v, "value", R"({"value": [1, 2, 0]})");
    e.lifetime(100, 100);
    const std::string g = e.block(e.update, "Gravity");
    e.input(g, "force", R"({"value": [0, -10, 0]})");
    Run r(e.g);
    r.frame(1);
    for (int f = 0; f < 19; ++f) r.frame(0);
    // the particle born in the first frame updated in it and in the 19 after: velocity then position, as the update orders them
    float px = 0, py = 0, vx = 1, vy = 2;
    for (int f = 0; f < 20; ++f) { vy += -10.0f * 0.1f; px += vx * 0.1f; py += vy * 0.1f; }
    std::vector<float> pos, age;
    JAGE_CHECK(read_attribute(r.plan, r.state, 0, 0, "position", pos) && pos.size() == 3);
    JAGE_CHECK(std::fabs(pos[0] - px) < 1e-4f && std::fabs(pos[1] - py) < 1e-4f && pos[2] == 0.0f);
    JAGE_CHECK(read_attribute(r.plan, r.state, 0, 0, "age", age) && std::fabs(age[0] - 2.0f) < 1e-5f);
    JAGE_CHECK(r.alive() == 1);
}

JAGE_TEST(graph_cpu, state_arrays_take_one_column_per_component_and_dead_slots_return_without_allocation) {
    Effect e("ring", R"({"capacity": 100})");
    e.lifetime(0.5f, 0.5f);
    e.block(e.init, "VelocityRandom");
    Run r(e.g);
    const RunPlan::System& ps = r.plan.systems[0];
    JAGE_CHECK(ps.capacity == 100 && !ps.immortal && ps.max_lifetime == 0.5);
    JAGE_CHECK(r.state.systems[0].words.size() == static_cast<std::size_t>(ps.components) * 100u);
    // 40 a frame into 100 slots of particles that live 5 frames: the ring holds 100, the rest is dropped
    r.frame(40);
    r.frame(40);
    r.frame(40);
    JAGE_CHECK(r.alive() == 100 && r.state.systems[0].stats.dropped == 20);
    for (int f = 0; f < 10; ++f) r.frame(40);
    const std::uint32_t* words = r.state.systems[0].words.data();
    const std::size_t records_capacity = r.state.systems[0].outputs[0].records.capacity();
    const std::size_t spawn_capacity = r.state.systems[0].spawn_slot.capacity();
    for (int f = 0; f < 50; ++f) {
        r.frame(40);
        JAGE_CHECK(r.alive() <= 100);
    }
    // the arrays and the work buffers keep their storage frame after frame
    JAGE_CHECK(r.state.systems[0].words.data() == words);
    JAGE_CHECK(r.state.systems[0].outputs[0].records.capacity() == records_capacity && r.state.systems[0].spawn_slot.capacity() == spawn_capacity);
    // no spawns: every particle is gone after its lifetime and the window empties
    for (int f = 0; f < 6; ++f) r.frame(0);
    JAGE_CHECK(r.alive() == 0 && r.state.systems[0].outputs[0].records.empty());
}

JAGE_TEST(graph_cpu, records_carry_world_positions_packed_colour_and_the_cull) {
    Effect e("records", R"({"capacity": 64})", R"({"sort": "off"})");
    const std::string p = e.block(e.init, "SetAttribute", R"({"attribute": "position"})");
    e.input(p, "value", R"({"value": [1, 0, 0]})");
    const std::string c = e.block(e.init, "SetAttribute", R"({"attribute": "color"})");
    e.input(c, "value", R"({"value": [1, 0.5, 0]})");
    e.lifetime(10, 10);
    Run r(e.g);
    r.in.local_to_world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 5, 0, 0, 1};
    r.frame(3);
    const OutputRecords& o = r.state.systems[0].outputs[0];
    JAGE_CHECK(o.records.size() == 3 && o.ids.size() == 3);
    const auto& rc = o.records[0];
    JAGE_CHECK(rc.a[0] == 6.0f && rc.a[1] == 0.0f);
    std::uint32_t colour = 0, flags = 0;
    std::memcpy(&colour, &rc.b[3], 4);
    std::memcpy(&flags, &rc.d[2], 4);
    JAGE_CHECK(colour == (255u | (128u << 8) | (0u << 16) | (255u << 24)));
    JAGE_CHECK(flags == kRecordAlive && rc.b[0] == 0.1f);
    JAGE_CHECK(o.ids[0] == 0 && o.ids[2] == 2);
    // a camera fade culls what sits closer than its fade-out distance
    Effect f("fade", R"({"capacity": 64})");
    const std::string fp = f.block(f.init, "SetAttribute", R"({"attribute": "position"})");
    f.input(fp, "value", R"({"value": [0, 0, 0]})");
    f.lifetime(10, 10);
    f.block(f.quad, "CameraFade");
    Run rf(f.g);
    rf.in.camera[2] = 0.05f;
    rf.frame(4);
    JAGE_CHECK(rf.alive() == 4 && rf.state.systems[0].outputs[0].records.empty());
    rf.in.camera[2] = 5.0f;
    rf.frame(0);
    JAGE_CHECK(rf.state.systems[0].outputs[0].records.size() == 4);
}

JAGE_TEST(graph_cpu, distance_sort_draws_far_to_near_and_youngest_first_reverses_the_ring) {
    for (const char* sort : {"distance", "youngest_first"}) {
        Effect e("sort", R"({"capacity": 64})", std::string(R"({"sort": ")") + sort + R"("})");
        const std::string p = e.block(e.init, "SetAttribute", R"({"attribute": "position", "random": "uniform"})");
        e.input(p, "min", R"({"value": [-5, -5, -5]})");
        e.input(p, "max", R"({"value": [5, 5, 5]})");
        e.lifetime(10, 10);
        Run r(e.g);
        r.in.camera[0] = 20.0f;
        r.frame(30);
        r.frame(10);
        const OutputRecords& o = r.state.systems[0].outputs[0];
        JAGE_CHECK(o.records.size() == 40);
        if (std::string(sort) == "distance") {
            float last = 1e30f;
            for (const auto& rc : o.records) {
                const float dx = rc.a[0] - 20.0f, d = dx * dx + rc.a[1] * rc.a[1] + rc.a[2] * rc.a[2];
                JAGE_CHECK(d <= last);
                last = d;
            }
        } else {
            for (std::size_t k = 0; k < o.ids.size(); ++k) JAGE_CHECK(o.ids[k] == 39u - k);
        }
    }
}

JAGE_TEST(graph_cpu, batches_on_the_job_system_give_the_state_of_one_thread) {
    jage::jobs::ScopedStart started(4);
    for (const auto& [name, g] : fixtures()) {
        Run a(g), b(g);
        b.in.jobs = false;
        for (int f = 0; f < 90; ++f) {
            for (std::size_t s = 0; s < a.plan.systems.size(); ++s) {
                a.spawns[s].clear();
                b.spawns[s].clear();
                if (a.plan.systems[s].event_fed) continue;
                a.spawns[s].push_back(SpawnRequest{f < 45 ? 60u : 0u, {}});
                b.spawns[s].push_back(SpawnRequest{f < 45 ? 60u : 0u, {}});
            }
            step(a.plan, a.state, a.in);
            step(b.plan, b.state, b.in);
        }
        const std::uint64_t ha = state_hash(a.plan, a.state), hb = state_hash(b.plan, b.state);
        std::printf("    %s: %u live, hash %016llx\n", name.c_str(), a.alive(), static_cast<unsigned long long>(ha));
        JAGE_CHECK(ha == hb);
        for (std::size_t s = 0; s < a.state.systems.size(); ++s)
            for (std::size_t o = 0; o < a.state.systems[s].outputs.size(); ++o) {
                const OutputRecords& x = a.state.systems[s].outputs[o];
                const OutputRecords& y = b.state.systems[s].outputs[o];
                JAGE_CHECK(x.ids == y.ids && x.records.size() == y.records.size());
                JAGE_CHECK(x.records.empty() || std::memcmp(x.records.data(), y.records.data(), x.records.size() * sizeof x.records[0]) == 0);
                JAGE_CHECK(finite(x.records));
            }
    }
}

JAGE_TEST(graph_cpu, recycled_parents_never_link_their_trails) {
    Effect e("moving", R"({"capacity":16})");
    const auto set = e.block(e.init, "SetAttribute", R"({"attribute":"position","random":"uniform"})");
    e.input(set, "min", R"({"value":[-3,0,-3]})");
    e.input(set, "max", R"({"value":[3,0,3]})");
    e.input(e.block(e.init, "SetAttribute", R"({"attribute":"velocity"})"), "value", R"({"value":[1,0,0]})");
    e.lifetime(0.18f, 0.18f);
    const auto trigger = e.block(e.update, "TriggerEventAlways");
    std::string error, event, child, output;
    JAGE_CHECK(add_context(e.g, "GPUEvent", 1, 0, Value(), event, error));
    JAGE_CHECK(add_context(e.g, "Initialize", 1, 1, parse(R"({"data":"strips","strip_count":8,"points_per_strip":16})"), child, error));
    JAGE_CHECK(add_context(e.g, "OutputStripQuad", 1, 2, Value(), output, error));
    JAGE_CHECK(connect_flow(e.g, trigger, 0, event, 0, error) && connect_flow(e.g, event, 0, child, 0, error) && connect_flow(e.g, child, 0, output, 0, error));
    e.block(child, "InheritSource", R"({"attribute":"position"})");
    Run run(e.g);
    const std::size_t parent = run.plan.systems[0].event_fed ? 1u : 0u;
    run.in.dt = 1.0f / 60.0f;
    unsigned cuts = 0, links = 0;
    for (unsigned frame = 0; frame < 30; ++frame) {
        run.spawns[parent] = {SpawnRequest{frame % 2, {}}};
        step(run.plan, run.state, run.in);
        const auto& rec = run.state.systems[1 - parent].outputs[0];
        for (std::size_t k = 1; k < rec.strip_points.size(); ++k) {
            if (k % 16 == 0 || !rec.strip_points[k] || !rec.strip_points[k - 1]) continue;
            if (rec.strip_start[k]) { ++cuts; continue; }
            const auto& a = rec.records[rec.strip_points[k] - 1];
            const auto& b = rec.records[rec.strip_points[k - 1] - 1];
            JAGE_CHECK(std::abs(a.a[0] - b.a[0]) <= 2 * run.in.dt && a.a[2] == b.a[2]);
            ++links;
        }
    }
    JAGE_CHECK(cuts && links);
}

JAGE_TEST(graph_cpu, gpu_events_spawn_children_at_their_parents_in_slot_order_and_drop_past_capacity) {
    Effect e("events", R"({"capacity": 16})");
    const std::string p = e.block(e.init, "SetAttribute", R"({"attribute": "position", "random": "uniform"})");
    e.input(p, "min", R"({"value": [-3, 0, -3]})");
    e.input(p, "max", R"({"value": [3, 0, 3]})");
    e.lifetime(0.2f, 0.2f);
    const std::string die = e.block(e.update, "TriggerEventOnDie");
    std::string error, gpu, child, child_out;
    JAGE_CHECK(add_context(e.g, "GPUEvent", 1, 0, Value(), gpu, error) && add_context(e.g, "Initialize", 1, 1, parse(R"({"capacity": 8})"), child, error));
    JAGE_CHECK(add_context(e.g, "OutputQuad", 1, 3, Value(), child_out, error));
    JAGE_CHECK(connect_flow(e.g, die, 0, gpu, 0, error) && connect_flow(e.g, gpu, 0, child, 0, error) && connect_flow(e.g, child, 0, child_out, 0, error));
    e.input(gpu, "count", R"({"value": [2]})");
    e.block(child, "InheritSource", R"({"attribute": "position"})");
    Run r(e.g);
    const std::size_t parent = r.plan.systems[0].event_fed ? 1u : 0u, kid = 1u - parent;
    JAGE_CHECK(r.plan.systems[kid].event_fed && r.plan.systems[kid].capacity == 8);
    r.spawns[parent].assign(1, SpawnRequest{10, {}});
    step(r.plan, r.state, r.in);
    std::vector<std::vector<float>> parents;
    for (std::uint32_t s = 0; s < 10; ++s) { std::vector<float> v; JAGE_CHECK(read_attribute(r.plan, r.state, static_cast<std::uint32_t>(parent), s, "position", v)); parents.push_back(v); }
    JAGE_CHECK(r.alive(parent) == 10 && r.alive(kid) == 0);
    r.spawns[parent].clear();
    step(r.plan, r.state, r.in);
    // born and updated in the first frame, the parents reach their lifetime in the second; ten die at once and ask for two children each: eight slots take the first four parents' children in slot order
    JAGE_CHECK(r.alive(parent) == 0 && r.alive(kid) == 8);
    const OutputRecords& o = r.state.systems[kid].outputs[0];
    JAGE_CHECK(r.state.systems[parent].stats.events == 10 && r.state.systems[parent].stats.events_dropped == 12);
    JAGE_CHECK(o.records.size() == 8);
    for (std::size_t k = 0; k < o.records.size(); ++k) {
        JAGE_CHECK(o.ids[k] < 8u);
        const std::vector<float>& from = parents[o.ids[k] / 2];
        JAGE_CHECK(o.records[k].a[0] == from[0] && o.records[k].a[2] == from[2]);
    }
}

JAGE_TEST(graph_cpu, a_budget_rows_tier_overrides_set_capacity_and_switch_systems_and_outputs_off) {
    Effect e("tiers", R"({"capacity": 1000})");
    e.lifetime(1, 1);
    std::string error;
    JAGE_CHECK(set_tier(e.g, "mobile", e.init, "capacity", Value(static_cast<std::int64_t>(64)), error));
    JAGE_CHECK(set_tier(e.g, "low", e.init, "enabled", Value(false), error));
    JAGE_CHECK(set_tier(e.g, "web", e.quad, "enabled", Value(false), error));
    RunOptions mobile;
    mobile.row = "mobile";
    Run m(e.g, mobile);
    JAGE_CHECK(m.plan.systems[0].capacity == 64);
    m.frame(200);
    JAGE_CHECK(m.alive() == 64 && m.state.systems[0].outputs[0].records.size() == 64);
    RunOptions low;
    low.row = "low";
    Run l(e.g, low);
    l.frame(10);
    JAGE_CHECK(!l.plan.systems[0].enabled && l.alive() == 0);
    RunOptions web;
    web.row = "web";
    Run w(e.g, web);
    w.frame(10);
    JAGE_CHECK(w.alive() == 10 && w.state.systems[0].outputs[0].records.empty());
    Run d(e.g);
    JAGE_CHECK(d.plan.systems[0].capacity == 1000);
}

JAGE_TEST(graph_cpu, properties_reach_the_particles_through_the_block) {
    Effect e("props");
    std::string error, prop;
    JAGE_CHECK(add_property(e.g, "vector3", "Push", prop, error));
    std::string pn;
    JAGE_CHECK(add_node(e.g, "Property", 0, 0, parse(std::string(R"({"property": ")") + prop + R"("})"), pn, error));
    const std::string v = e.block(e.init, "SetAttribute", R"({"attribute": "velocity"})");
    JAGE_CHECK(connect(e.g, PortRef{pn, "value"}, PortRef{v, "value"}, error));
    e.lifetime(10, 10);
    Run r(e.g);
    std::vector<std::uint32_t> block = r.plan.defaults;
    const double push[3] = {0, 0, 3};
    JAGE_CHECK(set_property(r.plan, block, "Push", push));
    JAGE_CHECK(!set_property(r.plan, block, "Nothing", push));
    r.in.properties = block;
    r.frame(1);
    r.frame(0);
    std::vector<float> pos;
    JAGE_CHECK(read_attribute(r.plan, r.state, 0, 0, "position", pos) && std::fabs(pos[2] - 0.6f) < 1e-6f);
}

JAGE_TEST(graph_cpu, every_test_effect_runs_on_the_cpu_form_with_finite_records) {
    std::vector<std::pair<std::string, Graph>> all = fixtures();
    for (const jage::vfx::test_graphs::Named& n : jage::vfx::test_graphs::all()) all.emplace_back(n.name, n.make());
    for (const auto& [name, g] : all) {
        Run r(g);
        std::size_t drawn = 0;
        for (int f = 0; f < 60; ++f) {
            for (std::size_t s = 0; s < r.plan.systems.size(); ++s) {
                r.spawns[s].clear();
                if (!r.plan.systems[s].event_fed) r.spawns[s].push_back(SpawnRequest{40, {}});
            }
            step(r.plan, r.state, r.in);
            for (const auto& sys : r.state.systems)
                for (const OutputRecords& o : sys.outputs) { drawn += o.records.size(); JAGE_CHECK(finite(o.records)); }
        }
        std::printf("    %s: %zu records over 60 frames\n", name.c_str(), drawn);
        JAGE_CHECK(drawn > 0);
    }
}

namespace {
// parents of capacity 16 living 0.2 s whose death spawns `count` children each into a ring of `child_capacity` with an Update
struct EventRing {
    Effect e{"event-ring", R"({"capacity": 16})"};
    explicit EventRing(std::uint32_t count, std::uint32_t child_capacity) {
        e.lifetime(0.2f, 0.2f);
        const std::string die = e.block(e.update, "TriggerEventOnDie");
        std::string error, gpu, child, child_update, child_out;
        JAGE_CHECK(add_context(e.g, "GPUEvent", 1, 0, Value(), gpu, error));
        JAGE_CHECK(add_context(e.g, "Initialize", 1, 1, parse("{\"capacity\": " + std::to_string(child_capacity) + "}"), child, error));
        JAGE_CHECK(add_context(e.g, "Update", 1, 2, Value(), child_update, error) && add_context(e.g, "OutputQuad", 1, 3, Value(), child_out, error));
        JAGE_CHECK(connect_flow(e.g, die, 0, gpu, 0, error) && connect_flow(e.g, gpu, 0, child, 0, error) && connect_flow(e.g, child, 0, child_update, 0, error) &&
                   connect_flow(e.g, child_update, 0, child_out, 0, error));
        e.input(gpu, "count", "{\"value\": [" + std::to_string(count) + "]}");
        const std::string life = e.block(child, "SetAttribute", R"({"attribute": "lifetime"})");
        e.input(life, "value", R"({"value": [10]})");
        e.block(child_update, "Gravity");
    }
};
std::size_t parent_of(const Run& r) { return r.plan.systems[0].event_fed ? 1u : 0u; }
}  // namespace

// a GPU event spawn into a slot that holds a particle is dropped and leaves that particle to its one Update of the frame
JAGE_TEST(graph_cpu, a_dropped_event_spawn_does_not_update_the_particle_in_its_slot_again) {
    EventRing ring(2, 8);
    Run r(ring.e.g);
    const std::size_t parent = parent_of(r), kid = 1u - parent;
    r.spawns[parent].assign(1, SpawnRequest{4, {}});
    step(r.plan, r.state, r.in);
    r.spawns[parent].clear();
    step(r.plan, r.state, r.in);
    JAGE_CHECK(r.alive(kid) == 8);
    r.spawns[parent].assign(1, SpawnRequest{1, {}});
    step(r.plan, r.state, r.in);
    r.spawns[parent].clear();
    step(r.plan, r.state, r.in);
    JAGE_CHECK(r.alive(kid) == 8 && r.state.systems[parent].stats.events_dropped == 2);
    std::vector<float> first, third;
    JAGE_CHECK(read_attribute(r.plan, r.state, static_cast<std::uint32_t>(kid), 0, "age", first) && read_attribute(r.plan, r.state, static_cast<std::uint32_t>(kid), 2, "age", third));
    JAGE_CHECK(!first.empty() && !third.empty() && first[0] == third[0]);
}

// more event spawns in one frame than the child has slots: each slot takes one, the same on the job system as on one thread
JAGE_TEST(graph_cpu, event_spawns_past_the_childs_capacity_take_each_slot_once_on_any_worker_count) {
    jage::jobs::ScopedStart started(4);
    EventRing one(10, 4), many(10, 4);
    Run a(one.e.g), b(many.e.g);
    b.in.jobs = false;
    for (Run* r : {&a, &b}) {
        const std::size_t parent = parent_of(*r);
        r->spawns[parent].assign(1, SpawnRequest{1, {}});
        step(r->plan, r->state, r->in);
        r->spawns[parent].clear();
        step(r->plan, r->state, r->in);
        step(r->plan, r->state, r->in);
    }
    const std::size_t kid = 1u - parent_of(a);
    JAGE_CHECK(a.alive(kid) == 4 && state_hash(a.plan, a.state) == state_hash(b.plan, b.state));
    std::vector<float> age0, age;
    JAGE_CHECK(read_attribute(a.plan, a.state, static_cast<std::uint32_t>(kid), 0, "age", age0));
    for (std::uint32_t slot = 1; slot < 4; ++slot) {
        JAGE_CHECK(read_attribute(a.plan, a.state, static_cast<std::uint32_t>(kid), slot, "age", age));
        JAGE_CHECK(!age.empty() && !age0.empty() && age[0] == age0[0]);
    }
}
