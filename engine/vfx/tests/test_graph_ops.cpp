// vfx.graph_ops: every operation row through the CPU form's interpreter and the GPU form's program on the native device (manual 49).
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/tolerance.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/graph_compile.hpp"
#include "jage/vfx/graph_gpu.hpp"
#include "jage/vfx/graph_ops.hpp"
#include "jage/vfx/graph_run.hpp"
#include "jage/vfx/simulate.hpp"
#include "jage/vfx/vfx.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/weather.hpp"
#include "graph_fixtures.hpp"
#include "graph_batch.hpp"

namespace {
namespace g = jage::vfx::graph;
namespace v = jage::vfx;
namespace r = jage::rhi;
using W = std::uint32_t;

struct Compared {
    std::size_t floats = 0, words = 0;
    jage::test::Mismatch state, records;
    std::size_t alive_differ = 0, live_differ = 0, colour_differ = 0;
};

// the sample sets of a program's literal meshes and point caches: both forms take the GPU form's handle, its set's first row plus one
struct Samples {
    std::vector<W> handles;                  // per program asset
    std::map<W, const v::ShapeMesh*> meshes;  // by handle, for the CPU form
    std::vector<float> rows;                 // gSamples
};
Samples samples_of(const g::Program& p) {
    Samples out;
    for (std::size_t a = 0; a < p.assets.size(); ++a) {
        const std::shared_ptr<const v::ShapeMesh> m = v::shape_mesh(std::strtoull(p.assets[a].c_str(), nullptr, 16));
        if (m == nullptr) { out.handles.push_back(static_cast<W>(a + 1)); continue; }
        const W h = static_cast<W>(out.rows.size() / 4) + 1u;
        out.rows.insert(out.rows.end(), m->packed.begin(), m->packed.end());
        out.handles.push_back(h);
        out.meshes[h] = m.get();
    }
    return out;
}

// one system of a program `frames` frames on both forms, a burst in each frame `bursts` names
bool compare_result(const g::Program& p, W system, const g::RunPlan& plan, const g::GraphState& st, const g::GpuProgram& gp,
                    const v::GraphProbeResult& res, double tolerance, Compared& out) {
    const g::GraphState::System& s = st.systems[system];
    const g::RunPlan::System& ps = plan.systems[system];
    const g::Layout& layout = p.systems[system].layout;
    const std::uint32_t cap = ps.capacity, rows = gp.rows;
    std::vector<float> cpu_state, gpu_state;
    for (std::uint32_t slot = 0; slot < cap; ++slot) {
        const bool gpu_alive = std::bit_cast<W>(res.state[(static_cast<std::size_t>(slot) * rows + gp.alive_row) * 4u + gp.alive_lane]) != 0u;
        if (gpu_alive != (s.alive[slot] != 0)) { ++out.alive_differ; continue; }
        if (!gpu_alive) continue;
        for (std::size_t a = 0; a < layout.attributes.size(); ++a) {
            const g::StoredAttribute& at = layout.attributes[a];
            for (std::uint32_t c = 0; c < at.type.width; ++c) {
                const W cw = s.columns[ps.component_base[a] + c][slot];
                const W gw = std::bit_cast<W>(res.state[(static_cast<std::size_t>(slot) * rows + at.row) * 4u + at.lane + c]);
                if (at.type.base == g::Base::Float) { cpu_state.push_back(std::bit_cast<float>(cw)); gpu_state.push_back(std::bit_cast<float>(gw)); }
                else if (at.name.rfind("int", 0) == 0) { const std::int64_t d = static_cast<std::int64_t>(cw) - static_cast<std::int64_t>(gw); if (d > 1 || d < -1) ++out.words; }
                else if (at.type.base == g::Base::Bool ? (cw != 0u) != (gw != 0u) : cw != gw) ++out.words;
            }
        }
    }
    const jage::test::Tolerance tol{tolerance, tolerance, 0};
    out.state = jage::test::compare_within(cpu_state, gpu_state, tol);
    out.floats += cpu_state.size();
    std::vector<float> cpu_rec, gpu_rec;
    for (std::uint32_t o = 0; o < s.outputs.size(); ++o) {
        std::map<W, const v::ExpandRecord*> by_id;
        for (std::size_t k = 0; k < s.outputs[o].ids.size(); ++k) by_id[s.outputs[o].ids[k]] = &s.outputs[o].records[k];
        const std::size_t base = static_cast<std::size_t>(gp.output_base(o)) * 4u;
        for (std::uint32_t slot = 0; slot < cap; ++slot) {
            const float* gr = res.records.data() + base + static_cast<std::size_t>(slot) * 16u;
            const bool live = (std::bit_cast<W>(gr[14]) & g::kRecordAlive) != 0u;
            const auto it = s.alive[slot] != 0 ? by_id.find(s.serials[slot]) : by_id.end();
            if (live != (it != by_id.end())) { ++out.live_differ; continue; }
            if (!live) continue;
            const v::ExpandRecord& cr = *it->second;
            const float* c4[4] = {cr.a, cr.b, cr.c, cr.d};
            for (int k = 0; k < 16; ++k) {
                const float cv = c4[k / 4][k % 4], gv = gr[k];
                if (k == 7) {
                    const W x = std::bit_cast<W>(cv), y = std::bit_cast<W>(gv);
                    for (int ch = 0; ch < 4; ++ch) {
                        const int d = static_cast<int>((x >> (8 * ch)) & 255u) - static_cast<int>((y >> (8 * ch)) & 255u);
                        if (d > 1 || d < -1) ++out.colour_differ;
                    }
                    continue;
                }
                if (k == 14 || k == 15) { if (std::bit_cast<W>(cv) != std::bit_cast<W>(gv)) ++out.words; continue; }
                cpu_rec.push_back(cv);
                gpu_rec.push_back(gv);
            }
        }
    }
    out.records = jage::test::compare_within(cpu_rec, gpu_rec, tol);
    out.floats += cpu_rec.size();
    return true;
}

bool compare(r::Device& dev, const g::Graph& graph, const g::Program& p, std::uint32_t system, int frames, const std::vector<int>& bursts, double tolerance, Compared& out, std::string& error,
             std::span<const jage::weather::GustRows> winds = {}) {
    g::GpuProgram gp;
    if (!g::generate_gpu(graph, p, system, gp) || !gp.ok) { error = "no GPU form"; return false; }
    g::RunPlan plan;
    if (!g::make_plan(p, graph, g::RunOptions{}, plan, error)) return false;
    g::GraphState st;
    g::reset(plan, st);
    std::vector<std::vector<g::SpawnRequest>> spawns(plan.systems.size());
    g::StepInput in;
    in.dt = 1.0f / 60.0f;
    in.seed = 7u;
    in.spawns = spawns;
    const Samples samples = samples_of(p);
    in.asset_handles = samples.handles;
    in.mesh = [](const void* user, W handle) -> const v::ShapeMesh* {
        const auto& m = static_cast<const Samples*>(user)->meshes;
        const auto it = m.find(handle);
        return it != m.end() ? it->second : nullptr;
    };
    in.mesh_user = &samples;
    const W system_seed = v::hash32(in.seed, system);
    const std::vector<float> tables = g::gpu_tables(p);
    std::vector<v::GraphProbeFrame> probe;
    const std::uint32_t burst = std::min(40u, plan.systems[system].capacity);
    // the burst's source attributes: one value a lane, the CPU form's words and the GPU form's rows
    std::vector<W> source_words;
    std::vector<float> source_rows;
    const g::SourceLayout& layout_in = plan.systems[system].source;
    for (std::size_t i = 0; i < layout_in.names.size(); ++i)
        for (std::uint32_t c = 0; c < 4u; ++c) {
            const float value = 0.25f * static_cast<float>(i + 1) + 0.1f * static_cast<float>(c);
            if (c < layout_in.widths[i]) source_words.push_back(std::bit_cast<W>(value));
            source_rows.push_back(value);
        }
    for (int f = 0; f < frames; ++f) {
        for (auto& sp : spawns) sp.clear();
        spawns[system].push_back(g::SpawnRequest{std::find(bursts.begin(), bursts.end(), f) != bursts.end() ? burst : 0u, source_words});
        const W first = st.systems[system].serial;
        if (!winds.empty()) in.wind = winds[static_cast<std::size_t>(f) % winds.size()];
        g::step(plan, st, in);
        v::GraphProbeFrame fr;
        fr.first_serial = first;
        fr.spawn = st.systems[system].serial - first;
        fr.seed = system_seed;
        fr.dt = in.dt;
        fr.total = static_cast<float>(st.elapsed);
        for (const W w : st.properties) fr.props.push_back(std::bit_cast<float>(w));
        fr.tables = tables;
        std::vector<g::SourceEvent> events;
        if (fr.spawn > 0 && !layout_in.names.empty()) events.push_back(g::SourceEvent{0, fr.spawn, source_rows});
        fr.sources = g::gpu_sources(gp, events);
        fr.samples = samples.rows;
        probe.push_back(std::move(fr));
    }
    v::GraphProbeResult res;
    if (!v::run_graph_probe(dev, gp, probe, res, error)) return false;
    if (frames == 1 && (gp.source_rows || gp.strips)) v::test_graphs::check_batch(dev, {&gp, 1}, {&probe, 1}, {&res, 1});
    return compare_result(p, system, plan, st, gp, res, tolerance, out);
}

void compare_events(r::Device& dev, const g::Graph& graph, const g::Program& p, int frames) {
    std::string error;
    g::RunPlan plan;
    JAGE_CHECK(g::make_plan(p, graph, g::RunOptions{}, plan, error));
    g::GraphState st;
    g::reset(plan, st);
    std::vector<std::vector<g::SpawnRequest>> spawns(3);
    std::vector<g::GpuProgram> programs(3);
    std::vector<std::vector<v::GraphProbeFrame>> inputs(3);
    std::vector<v::GraphProbeResult> results(3);
    g::StepInput in;
    in.dt = 1.0f / 60.0f;
    in.seed = 7u;
    in.spawns = spawns;
    W order[3]{};
    for (W i = 0; i < 3; ++i) if (!plan.systems[i].event_fed) order[0] = i;
    for (W k = 0; k < 3; ++k) {
        const W i = order[k];
        JAGE_CHECK(g::generate_gpu(graph, p, i, programs[k]) && programs[k].ok);
        if (k < 2) order[k + 1] = p.systems[i].events.front().child;
    }
    const W bursts[] = {4, 4, 2, 5, 6, 0, 3, 5, 2, 7};
    for (int frame = 0; frame < frames; ++frame) {
        spawns[order[0]] = {g::SpawnRequest{bursts[frame], {}}};
        const W head = st.systems[order[0]].serial;
        g::step(plan, st, in);
        for (W k = 0; k < 3; ++k) {
            v::GraphProbeFrame f;
            f.seed = v::hash32(in.seed, order[k]);
            for (const W word : st.properties) f.props.push_back(std::bit_cast<float>(word));
            f.props.resize(4ull * programs[k].property_slots);
            for (const auto& event : p.systems[order[k]].events) {
                const W per = event.count_reg == g::kNoRegister ? 1u : g::frame_word(plan, st, event.count_reg, 0);
                f.props.insert(f.props.end(), {std::bit_cast<float>(per), 0.0f, 0.0f, 0.0f});
            }
            f.dt = in.dt;
            f.total = static_cast<float>(st.elapsed);
            if (!k) { f.first_serial = head; f.spawn = bursts[frame]; }
            inputs[k].push_back(std::move(f));
        }
    }
    if (!v::run_graph_probes(dev, programs, inputs, results, error)) {
        std::printf("    events: %s\n", error.c_str());
        JAGE_CHECK(error.find("does not run on it") != std::string::npos);
        return;
    }
    if (frames == 5) v::test_graphs::check_batch(dev, programs, inputs, results);
    if (programs[2].strips) {
        JAGE_CHECK(programs[2].strips == 2 && programs[2].event_slots > 0);
        const auto& child = programs[2];
        const auto first_strip = (child.rows * child.capacity + 1u + child.capacity) * 4u;
        JAGE_CHECK(std::bit_cast<W>(results[2].state[first_strip]) || std::bit_cast<W>(results[2].state[first_strip + 4]));
        return;
    }
    for (W k = 0; k < 3; ++k) {
        const W i = order[k];
        const auto& gp = programs[k];
        const auto& s = st.systems[i];
        Compared c;
        compare_result(p, i, plan, st, gp, results[k], 0.0001, c);
        std::printf("    events frame %d level %u state %zu records %zu alive %zu words %zu\n", frames, k, c.state.count, c.records.count, c.alive_differ, c.words);
        JAGE_CHECK(!c.state.count && !c.records.count && !c.words && !c.alive_differ && !c.live_differ && !c.colour_differ);
        if (!k) continue;
        const auto word = [&](W row, W lane) { return std::bit_cast<W>(results[k].state[(gp.rows * gp.capacity + row) * 4 + lane]); };
        std::printf("    head %u/%u live %u/%u triggers %u/%u drops %u/%u\n", word(0, 0), s.serial, word(0, 1), s.stats.alive,
                    word(0, 2), st.systems[order[k - 1]].stats.events, word(0, 3), s.stats.dropped);
        JAGE_CHECK(word(0, 0) == s.serial && word(0, 1) == s.stats.alive);
        JAGE_CHECK(word(0, 2) == st.systems[order[k - 1]].stats.events && word(0, 3) == s.stats.dropped);
        for (W slot = 0; slot < gp.capacity; ++slot) {
            JAGE_CHECK(word(slot + 1, 0) == s.serials[slot]);
            JAGE_CHECK(word(slot + 1, 1) == s.alive[slot]);
        }
    }
}


// the mesh the samplers' fixture reads (two triangles with normals, colours and uvs, one of them three times the other's area) and its
// point cache (five points with normals and colours)
void bind_sample_sets() {
    v::ShapeMesh m;
    m.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {3, 0, 1}, {0, 3, 1}};
    m.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0.6f, 0, 0.8f}, {0, 0.6f, 0.8f}};
    m.colors = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {1, 1, 0, 0.5f}, {0, 1, 1, 0.25f}};
    m.uvs = {{0, 0}, {1, 0}, {0, 1}, {1, 1}, {0.5f, 0.5f}};
    m.indices = {0, 1, 2, 0, 3, 4};
    v::bind_shape_mesh(std::strtoull(v::test_graphs::kSampleMesh, nullptr, 16), m);
    v::ShapeMesh c;
    c.positions = {{0, 0, 0}, {1, 2, 3}, {-1, 0.5f, 2}, {4, -2, 0}, {0.25f, 0.75f, -3}};
    c.normals = {{0, 1, 0}, {1, 0, 0}, {0, 0, 1}, {0, -1, 0}, {-1, 0, 0}};
    c.colors = {{1, 1, 1, 1}, {0.5f, 0.25f, 1, 1}, {0, 0, 0, 1}, {1, 0.5f, 0, 0.5f}, {0.2f, 0.4f, 0.6f, 0.8f}};
    v::bind_shape_mesh(std::strtoull(v::test_graphs::kSamplePoints, nullptr, 16), c);
}

// every operator on particle values, each summed into a custom attribute the output draws as alpha, so none folds or drops
g::Graph rows() {
    v::test_graphs::Builder b("g_rows", R"({"capacity": 64})");
    b.lifetime(R"({"value": [3]})");
    b.block(b.init, "PositionSphere", R"({"placement": "volume"})");
    b.block(b.init, "VelocityRandom");
    std::string error;
    JAGE_CHECK(g::add_attribute(b.g, "acc", "float", error));
    const std::string x = b.node("Random"), y = b.node("Random");
    b.input(x, "min", R"({"value": [0.2]})");
    b.input(x, "max", R"({"value": [0.9]})");
    b.input(y, "min", R"({"value": [0.3]})");
    b.input(y, "max", R"({"value": [0.8]})");
    const std::string pos = b.node("GetAttribute", R"({"attribute": "position"})"), vel = b.node("GetAttribute", R"({"attribute": "velocity"})");
    const std::string id = b.node("GetAttribute", R"({"attribute": "particleId"})"), seed = b.node("GetAttribute", R"({"attribute": "seed"})");
    // a float into the sum, in the Update so age, the alive flag and the times are particle values
    const auto sum = [&](const std::string& node, std::string_view port) {
        const std::string add = b.block(b.update, "SetAttribute", R"({"attribute": "acc", "composition": "add"})");
        b.wire(node, port, add, "value");
    };
    const auto unary = [&](std::string_view kind, std::string_view settings = "{}") { const std::string n = b.node(kind, settings); b.wire(x, "out", n, "x"); sum(n, "out"); };
    for (const char* k : {"Negate", "OneMinus", "Reciprocal", "SquareRoot", "Saturate", "Absolute", "Sign", "Floor", "Ceiling", "Round", "Fraction", "Sine", "Cosine", "Tangent",
                          "ArcTangent"})
        unary(k);
    // asin and acos over their whole domain, so the mirrored and the far branches run on both forms
    const std::string w = b.node("Random");
    b.input(w, "min", R"({"value": [-1]})");
    b.input(w, "max", R"({"value": [1]})");
    for (const char* k : {"ArcSine", "ArcCosine"}) { const std::string n = b.node(k); b.wire(w, "out", n, "x"); sum(n, "out"); }
    unary("Exponent", R"({"base": "e"})");
    unary("Exponent", R"({"base": "two"})");
    unary("Logarithm", R"({"base": "e"})");
    unary("Logarithm", R"({"base": "two"})");
    unary("Logarithm", R"({"base": "ten"})");
    const auto binary = [&](std::string_view kind, std::string_view a, std::string_view bp) { const std::string n = b.node(kind); b.wire(x, "out", n, a); b.wire(y, "out", n, bp); sum(n, "out"); };
    for (const char* k : {"Add", "Subtract", "Multiply", "Divide", "Modulo", "Minimum", "Maximum"}) binary(k, "a", "b");
    binary("Power", "base", "exponent");
    binary("ArcTangent2", "y", "x");
    const std::string clamp = b.node("Clamp"), lerp = b.node("Lerp"), smooth = b.node("Smoothstep"), remap = b.node("Remap", R"({"clamp": true})");
    b.wire(x, "out", clamp, "x");
    b.wire(y, "out", clamp, "max");
    sum(clamp, "out");
    b.wire(x, "out", lerp, "a");
    b.wire(y, "out", lerp, "t");
    sum(lerp, "out");
    b.wire(x, "out", smooth, "x");
    sum(smooth, "out");
    b.wire(x, "out", remap, "x");
    b.wire(y, "out", remap, "old_max");
    sum(remap, "out");
    // compares, logic and branches
    std::vector<std::string> bools;
    for (const char* c : {"equal", "not_equal", "less", "less_or_equal", "greater", "greater_or_equal"}) {
        const std::string n = b.node("Compare", std::string(R"({"condition": ")") + c + R"("})");
        b.wire(x, "out", n, "left");
        b.wire(y, "out", n, "right");
        bools.push_back(n);
    }
    const std::string a1 = b.node("And"), o1 = b.node("Or"), x1 = b.node("Xor"), n1 = b.node("Not");
    b.wire(bools[2], "out", a1, "a"); b.wire(bools[3], "out", a1, "b");
    b.wire(bools[4], "out", o1, "a"); b.wire(bools[5], "out", o1, "b");
    b.wire(a1, "out", x1, "a"); b.wire(o1, "out", x1, "b");
    b.wire(x1, "out", n1, "x");
    for (const std::string& c : {bools[0], bools[1], n1}) {
        const std::string br = b.node("Branch");
        b.wire(c, "out", br, "predicate");
        b.wire(x, "out", br, "true");
        b.wire(y, "out", br, "false");
        sum(br, "out");
    }
    // bits of the particle id and seed, back to a float through the uint to float conversion
    // bit operations into a uint attribute, compared word for word
    JAGE_CHECK(g::add_attribute(b.g, "bits", "uint", error));
    const auto bits_sum = [&](const std::string& node, std::string_view port, const std::string& context) {
        const std::string add = b.block(context, "SetAttribute", R"({"attribute": "bits", "composition": "add"})");
        b.wire(node, port, add, "value");
    };
    for (const char* k : {"BitwiseAnd", "BitwiseOr", "BitwiseXor"}) {
        const std::string n = b.node(k);
        b.wire(id, "value", n, "a");
        b.wire(seed, "value", n, "b");
        bits_sum(n, "out", b.update);
    }
    const std::string bnot = b.node("BitwiseComplement");
    b.wire(seed, "value", bnot, "x");
    bits_sum(bnot, "out", b.update);
    for (const char* k : {"BitwiseLeftShift", "BitwiseRightShift"}) {
        const std::string n = b.node(k);
        b.wire(seed, "value", n, "x");
        b.wire(id, "value", n, "n");
        bits_sum(n, "out", b.update);
    }
    // float functions of integer operands: computed in float, truncated back on both forms; each into its own uint attribute,
    // compared within one step, as a float a few ulps apart may truncate to the neighbouring integer
    int k_int = 0;
    const auto int_row = [&](std::string_view kind, std::string_view settings, std::initializer_list<std::string_view> ports) {
        const std::string name = "int" + std::to_string(k_int++);
        JAGE_CHECK(g::add_attribute(b.g, name, "uint", error));
        const std::string n = b.node(kind, settings);
        for (const std::string_view port : ports) b.wire(seed, "value", n, port);
        const std::string set = b.block(b.update, "SetAttribute", std::string(R"({"attribute": ")") + name + R"("})");
        b.wire(n, "out", set, "value");
        // the output reads it, so it is stored, through a compare that is true for every value
        const std::string read = b.node("GetAttribute", std::string(R"({"attribute": ")") + name + R"("})");
        const std::string cmp = b.node("Compare", R"({"condition": "greater"})"), br = b.node("Branch");
        b.wire(read, "value", cmp, "left");
        b.input(cmp, "right", R"({"value": [-1]})");
        b.wire(cmp, "out", br, "predicate");
        b.wire(x, "out", br, "true");
        b.wire(y, "out", br, "false");
        const std::string keep = b.block(b.outputs[0], "SetAttribute", R"({"attribute": "texIndex", "composition": "add"})");
        b.wire(br, "out", keep, "value");
    };
    int_row("SquareRoot", "{}", {"x"});
    int_row("Logarithm", R"({"base": "two"})", {"x"});
    int_row("Sine", "{}", {"x"});
    int_row("Reciprocal", "{}", {"x"});
    int_row("Round", "{}", {"x"});
    int_row("Fraction", "{}", {"x"});
    int_row("Smoothstep", "{}", {"x"});
    int_row("ArcTangent2", "{}", {"y", "x"});
    int_row("Lerp", "{}", {"a", "b"});
    // atan2 at an exact zero x, with y of either sign
    const std::string centre = b.node("Subtract"), sgn = b.node("Sign"), at2 = b.node("ArcTangent2");
    b.wire(x, "out", centre, "a");
    b.input(centre, "b", R"({"value": [0.55]})");
    b.wire(centre, "out", sgn, "x");
    b.wire(sgn, "out", at2, "y");
    b.input(at2, "x", R"({"value": [0]})");
    sum(at2, "out");
    // vectors: products, lengths, swizzles, append, split, rotations, a field of the position (an insert)
    const std::string dot = b.node("Dot"), cross = b.node("Cross"), len = b.node("Length"), norm = b.node("Normalize"), dist = b.node("Distance");
    b.wire(pos, "value", dot, "a"); b.wire(vel, "value", dot, "b"); sum(dot, "out");
    b.wire(pos, "value", cross, "a"); b.wire(vel, "value", cross, "b");
    b.wire(cross, "out", len, "x"); sum(len, "out");
    b.wire(vel, "value", norm, "x");
    b.wire(norm, "out", dist, "a"); b.wire(pos, "value", dist, "b"); sum(dist, "out");
    const std::string sw = b.node("Swizzle", R"({"mask": "zx"})"), app = b.node("Append"), split = b.node("Split"), r2 = b.node("Rotate2D"), r3 = b.node("Rotate3D");
    b.wire(pos, "value", sw, "x");
    b.wire(sw, "out", app, "a"); b.wire(x, "out", app, "b");
    b.wire(app, "out", split, "x");
    sum(split, "z");
    b.wire(sw, "out", r2, "uv"); b.wire(y, "out", r2, "angle");
    const std::string s2 = b.node("Split");
    b.wire(r2, "out", s2, "x");
    sum(s2, "y");
    b.wire(pos, "value", r3, "position"); b.wire(x, "out", r3, "angle");
    const std::string s3 = b.node("Split");
    b.wire(r3, "out", s3, "x");
    sum(s3, "x");
    const std::string lift = b.block(b.update, "SetAttribute", R"({"attribute": "velocity", "composition": "add"})");
    JAGE_CHECK(g::connect(b.g, g::PortRef{x, "out"}, g::PortRef{lift, "value", 1}, error));
    // random modes, noise of each kind, curves and gradients over a particle value
    const std::string rc = b.node("Random", R"({"mode": "per_component"})"), rk = b.node("Random", R"({"mode": "constant"})");
    sum(rc, "out");
    b.wire(id, "value", rk, "seed");
    sum(rk, "out");
    for (const char* t : {"value", "gradient", "cellular"})
        for (const char* d : {"one", "two", "three"}) {
            const std::string n = b.node("Noise", std::string(R"({"type": ")") + t + R"(", "dimensions": ")" + d + R"("})");
            b.wire(pos, "value", n, "coordinate");
            sum(n, "noise");
        }
    const std::string sc = b.node("SampleCurve"), sg = b.node("SampleGradient"), sgs = b.node("Split");
    b.wire(x, "out", sc, "time"); sum(sc, "out");
    b.wire(y, "out", sg, "time"); b.wire(sg, "out", sgs, "x"); sum(sgs, "w");
    // the context values a particle reads
    for (const char* k : {"DeltaTime", "TotalTime", "ParticleTotalTime", "AgeOverLifetime"}) { const std::string n = b.node(k); const std::string m = b.node("Multiply"); b.wire(n, "out", m, "a"); b.wire(x, "out", m, "b"); sum(m, "out"); }
    bits_sum(b.node("SystemSeed"), "out", b.update);
    const std::string alive = b.node("GetAttribute", R"({"attribute": "alive"})"), ab = b.node("Branch");
    b.wire(alive, "value", ab, "predicate"); b.wire(x, "out", ab, "true");
    sum(ab, "out");
    const std::string ltw = b.node("ChangeSpace", R"({"space": "world"})"), lsp = b.node("Length");
    b.wire(pos, "value", ltw, "x"); b.wire(ltw, "out", lsp, "x");
    sum(lsp, "out");
    // a source attribute of the spawn and a direction given in world space, which the local system turns into its own
    b.block(b.init, "InheritSource", R"({"attribute": "color"})");
    const std::string toward = b.block(b.init, "VelocityDirection", R"({"composition": "add"})");
    b.input(toward, "direction", R"({"value": [0, 1, 1], "space": "world"})");
    // spawn values in the Initialize
    bits_sum(b.node("GetAttribute", R"({"attribute": "spawnIndex"})"), "value", b.init);
    for (const char* a : {"spawnCount", "spawnTime"}) {
        const std::string n = b.node("GetAttribute", std::string(R"({"attribute": ")") + a + R"("})"), m = b.node("Multiply");
        b.wire(n, "value", m, "a");
        b.input(m, "b", R"({"value": [0.001]})");
        const std::string add = b.block(b.init, "SetAttribute", R"({"attribute": "acc", "composition": "add"})");
        b.wire(m, "out", add, "value");
    }
    const std::string get = b.node("GetAttribute", R"({"attribute": "acc"})"), scale = b.node("Multiply"), sat = b.node("Saturate");
    b.wire(get, "value", scale, "a");
    b.input(scale, "b", R"({"value": [0.001]})");
    b.wire(scale, "out", sat, "x");
    const std::string alpha = b.block(b.outputs[0], "SetAttribute", R"({"attribute": "alpha"})");
    b.wire(sat, "out", alpha, "value");
    const std::string sz = b.block(b.outputs[0], "SetAttribute", R"({"attribute": "size"})");
    b.wire(get, "value", sz, "value");
    return b.g;
}

// particles over 40 m of ground, each blown at the wind of its place
g::Graph windy() {
    v::test_graphs::Builder b("windy");
    b.lifetime(R"({"value": [4]})");
    const std::string spread = b.block(b.init, "SetAttribute", R"({"attribute": "position", "random": "per_component"})");
    b.input(spread, "min", R"({"value": [-20, 0, -20]})");
    b.input(spread, "max", R"({"value": [20, 2, 20]})");
    const std::string wind = b.node("SceneWind"), at = b.node("GetAttribute", R"({"attribute": "position"})");
    b.wire(at, "value", wind, "position");
    const std::string blow = b.block(b.update, "SetAttribute", R"({"attribute": "velocity"})");
    b.wire(wind, "velocity", blow, "value");
    const std::string size = b.block(b.outputs[0], "SetAttribute", R"({"attribute": "size"})");
    b.wire(wind, "gust", size, "value");
    return b.g;
}

}  // namespace

// Acceptance: Scene Wind carries a gust front past the particles: each reads the front at its own place, alike on both forms
JAGE_TEST(graph_ops, scene_wind_carries_a_front_past_the_particles) {
    const g::Graph graph = windy();
    g::Program p;
    JAGE_CHECK(g::compile(graph, g::CompileOptions{}, p));
    jage::weather::Weather air;
    air.preset = jage::weather::WeatherPreset::Custom;
    air.wind_speed = 12; air.wind_direction = 90; air.gustiness = 0.9f;
    const jage::weather::ResolvedWeather blowing = jage::weather::resolve(air, 0, 60);
    std::vector<jage::weather::GustRows> winds;
    for (int f = 0; f < 120; ++f) {
        const jage::weather::GustField field = jage::weather::gust_field(blowing, 30.0 + f / 60.0);
        winds.push_back(jage::weather::gust_rows(field, field, 0, 0));
    }
    // the CPU form alone: the velocity of every particle is the wind at its place
    g::RunPlan plan;
    std::string error;
    JAGE_CHECK(g::make_plan(p, graph, g::RunOptions{}, plan, error));
    g::GraphState st;
    g::reset(plan, st);
    std::vector<std::vector<g::SpawnRequest>> spawns(plan.systems.size());
    g::StepInput in;
    in.dt = 1.0f / 60.0f;
    in.spawns = spawns;
    float least = 1e9f, most = 0, off = 0;
    for (std::size_t f = 0; f < 60; ++f) {
        for (auto& sp : spawns) sp.clear();
        spawns[0].push_back(g::SpawnRequest{f == 0 ? 40u : 0u, {}});
        in.wind = winds[f];
        std::vector<std::vector<float>> before(plan.systems[0].capacity);
        for (std::uint32_t slot = 0; f > 0 && slot < plan.systems[0].capacity; ++slot) (void)g::read_attribute(plan, st, 0, slot, "position", before[slot]);
        g::step(plan, st, in);
        for (std::uint32_t slot = 0; f > 0 && slot < plan.systems[0].capacity; ++slot) {
            std::vector<float> v;
            if (before[slot].size() != 3 || !g::read_attribute(plan, st, 0, slot, "velocity", v)) continue;
            const jage::weather::GustField field = jage::weather::gust_field(blowing, 30.0 + static_cast<double>(f) / 60.0);
            const float want = 12.0f * (1.0f + 0.9f * (2.0f * jage::weather::gust_share(field, static_cast<double>(before[slot][0]), static_cast<double>(before[slot][2])) - 1.0f));
            off = std::max(off, std::fabs(v[0] - want));
            least = std::min(least, v[0]); most = std::max(most, v[0]);
        }
    }
    std::printf("    the particles blow at %.2f to %.2f m/s, at most %.5f off the wind at their places\n", static_cast<double>(least), static_cast<double>(most), static_cast<double>(off));
    JAGE_CHECK(least < 12 && most > 18 && off < 0.01f);
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(r::DeviceDesc{}, "vfx.graph_ops wind");
    if (!dev) return;
    for (const int frames : {1, 60}) {
        Compared c;
        const bool ran = compare(*dev, graph, p, 0, frames, {0}, 2e-3, c, error, winds);
        if (!ran && error.find("does not run on it") != std::string::npos) { std::printf("    %s\n", error.c_str()); return; }
        std::printf("    %d frames on both forms: %zu floats, state %zu and records %zu apart (worst %g against %g)\n", frames, c.floats, c.state.count, c.records.count, c.state.actual, c.state.reference);
        JAGE_CHECK(ran && c.floats > 0 && c.state.count == 0 && c.records.count == 0 && c.alive_differ == 0);
    }
}

// every operation row with both forms runs in the test effects; their particles and records agree after the birth frame within
// 1e-5, after 30 frames and after 130 frames of five bursts within 1e-3 (the forms' float functions drift apart along a path)
JAGE_TEST(graph_ops, every_operation_row_runs_alike_on_the_cpu_form_and_the_gpu_form) {
    std::set<std::size_t> seen;
    std::vector<std::pair<std::string, g::Graph>> graphs;
    for (const v::test_graphs::Named& n : v::test_graphs::all()) graphs.emplace_back(n.name, n.make());
    v::test_graphs::Builder strips("strip_rows", R"({"data":"strips","strip_count":4,"points_per_strip":16})");
    strips.lifetime(R"({"value":[1]})");
    const auto select = strips.node("Compare", R"({"condition":"greater"})");
    strips.wire(strips.node("GetAttribute", R"({"attribute":"stripIndex"})"), "value", select, "left");
    strips.wire(strips.node("GetAttribute", R"({"attribute":"particleIndexInStrip"})"), "value", select, "right");
    const auto size = strips.node("Branch");
    strips.wire(select, "out", size, "predicate");
    strips.input(size, "true", R"({"value":[1]})");
    strips.input(size, "false", R"({"value":[2]})");
    strips.wire(size, "out", strips.block(strips.update, "SetAttribute", R"({"attribute":"size"})"), "value");
    graphs.emplace_back("strip_rows", strips.g);
    graphs.emplace_back("g_events", v::test_graphs::event_chain());
    graphs.emplace_back("g_rows", rows());
    graphs.emplace_back("g_samplers", v::test_graphs::samplers());
    graphs.emplace_back("g_wind", windy());
    bind_sample_sets();
    std::vector<g::Program> programs;
    for (const auto& [name, graph] : graphs) {
        g::Program p;
        JAGE_CHECK(g::compile(graph, g::CompileOptions{}, p));
        for (const g::SystemProgram& sp : p.systems) {
            for (const g::Op& op : sp.initialize_ops.ops) seen.insert(static_cast<std::size_t>(op.code));
            for (const g::Op& op : sp.update_ops.ops) seen.insert(static_cast<std::size_t>(op.code));
            for (const g::OutputProgram& o : sp.outputs) for (const g::Op& op : o.ops.ops) seen.insert(static_cast<std::size_t>(op.code));
        }
        for (const g::Op& op : p.frame.ops) seen.insert(static_cast<std::size_t>(op.code));
        programs.push_back(std::move(p));
    }
    // look_at makes a matrix, and no node of the library takes one: no graph keeps it
    const std::set<std::string> unreachable = {"look_at"};
    std::string missing, without;
    for (std::size_t o = 0; o < g::opcode_table().size(); ++o) {
        const g::OpInfo& info = g::opcode_table()[o];
        if (!info.cpu_form || !g::has_gpu_form(static_cast<g::Opcode>(o))) { without += std::string(info.name) + " "; continue; }
        if (seen.count(o) == 0 && unreachable.count(std::string(info.name)) == 0) missing += std::string(info.name) + " ";
    }
    std::printf("    rows without both forms: %s\n", without.c_str());
    if (!missing.empty()) std::printf("    rows no test effect runs: %s\n", missing.c_str());
    JAGE_CHECK(missing.empty());
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(r::DeviceDesc{}, "vfx.graph_ops");
    if (!dev) return;
    auto strip_events = v::test_graphs::event_chain();
    for (auto& node : strip_events.nodes) {
        if (node.kind == "Initialize" && node.settings.find("capacity") && node.settings.find("capacity")->as_int() == 8)
            node.settings = v::test_graphs::json(R"({"data":"strips","strip_count":2,"points_per_strip":4})");
    }
    g::Program strip_program;
    const bool ready = g::compile(strip_events, g::CompileOptions{}, strip_program);
    JAGE_CHECK(ready);
    if (ready) compare_events(*dev, strip_events, strip_program, 5);
    for (std::size_t k = 0; k < graphs.size(); ++k) {
        const g::Program& p = programs[k];
        if (graphs[k].first == "g_events") {
            for (int frames : {1, 2, 3, 4, 5, 8, 10}) compare_events(*dev, graphs[k].second, p, frames);
            continue;
        }
        for (std::uint32_t sys = 0; sys < p.systems.size(); ++sys)
            for (const auto& [frames, tol] : {std::pair<int, double>{1, 1e-5}, std::pair<int, double>{30, 1e-3}, std::pair<int, double>{130, 1e-3}}) {
                // g_math adds a noise of the position to the velocity every frame, which grows a 1e-7 difference without bound
                if (frames == 130 && graphs[k].first == "g_math") continue;
                // the long run: bursts while older particles live, deaths by lifetime and recycled slots
                const std::vector<int> bursts = frames == 130 ? std::vector<int>{0, 20, 40, 75, 95} : std::vector<int>{0};
                Compared c;
                std::string error;
                const bool ran = compare(*dev, graphs[k].second, p, sys, frames, bursts, tol, c, error);
                if (!ran && error.find("does not run on it") != std::string::npos) { std::printf("    %s\n", error.c_str()); return; }
                if (!ran) std::printf("    %s system %u: %s\n", graphs[k].first.c_str(), sys, error.c_str());
                JAGE_CHECK(ran);
                if (!ran) continue;
                const bool agree = c.state.count == 0 && c.records.count == 0 && c.words == 0 && c.alive_differ == 0 && c.live_differ == 0 && c.colour_differ == 0;
                std::printf("    %s system %u, %d frames: %zu floats; state %zu, records %zu outside %g (worst %g against %g, %g against %g); %zu words, %zu alive, %zu live, %zu colours differ\n",
                            graphs[k].first.c_str(), sys, frames, c.floats, c.state.count, c.records.count, tol, c.state.actual, c.state.reference, c.records.actual, c.records.reference, c.words,
                            c.alive_differ, c.live_differ, c.colour_differ);
                JAGE_CHECK(agree);
            }
    }
}

// the inverse trigonometric functions both forms share: within 4 ulps of detmath, odd, signed zeros kept, asin and acos clamped
JAGE_TEST(graph_ops, inverse_trigonometry_within_four_ulps_of_detmath) {
    namespace dm = jage::core::detmath;
    const jage::test::Tolerance ulps{0, 0, 4};
    std::vector<float> unit, wide;
    for (int i = -100000; i <= 100000; ++i) unit.push_back(static_cast<float>(i) / 100000.0f);
    for (const float e : {1e-38f, 1e-6f, 1e-4f, 0.49999997f, 0.5f, 0.50000006f, 0.99999994f, 1.0f}) { unit.push_back(e); unit.push_back(-e); }
    for (int i = -100000; i <= 100000; ++i) wide.push_back(static_cast<float>(i) / 1000.0f);
    for (const float e : {1e-30f, 0.41421354f, 0.41421357f, 2.4142134f, 2.4142137f, 1e6f, 1e30f}) { wide.push_back(e); wide.push_back(-e); }
    std::vector<float> got, want;
    std::size_t odd = 0;
    const auto run = [&](const char* what, const std::vector<float>& xs, float (*rule)(float), float (*ref)(float), bool is_odd) {
        got.clear();
        want.clear();
        for (const float x : xs) {
            got.push_back(rule(x));
            want.push_back(ref(x));
            if (is_odd && rule(-x) != -rule(x)) ++odd;
        }
        JAGE_CHECK(jage::test::check_within(what, got, want, ulps));
    };
    run("asin", unit, g::asin_rule, dm::asinf, true);
    run("acos", unit, g::acos_rule, dm::acosf, false);
    run("atan", wide, g::atan_rule, dm::atanf, true);
    JAGE_CHECK(odd == 0);
    got.clear();
    want.clear();
    for (int yi = -200; yi <= 200; ++yi)
        for (int xi = -200; xi <= 200; ++xi) {
            if (xi == 0) continue;
            const float y = static_cast<float>(yi) / 100.0f, x = static_cast<float>(xi) / 100.0f;
            got.push_back(g::atan2_rule(y, x));
            want.push_back(dm::atan2f(y, x));
        }
    JAGE_CHECK(jage::test::check_within("atan2", got, want, ulps));
    for (float (*f)(float) : {g::asin_rule, g::atan_rule}) {
        JAGE_CHECK(f(0.0f) == 0.0f && !std::signbit(f(0.0f)));
        JAGE_CHECK(f(-0.0f) == 0.0f && std::signbit(f(-0.0f)));
    }
    JAGE_CHECK(g::acos_rule(1.0f) == 0.0f && g::acos_rule(-1.0f) == dm::acosf(-1.0f));
    JAGE_CHECK(g::asin_rule(1.0000001f) == g::asin_rule(1.0f) && g::asin_rule(-1.0000001f) == g::asin_rule(-1.0f));
    JAGE_CHECK(g::acos_rule(1.0000001f) == 0.0f && g::acos_rule(-1.0000001f) == g::acos_rule(-1.0f));
    JAGE_CHECK(g::atan2_rule(0.0f, -1.0f) == dm::atan2f(0.0f, -1.0f) && g::atan2_rule(-0.0f, -1.0f) == dm::atan2f(-0.0f, -1.0f));
    JAGE_CHECK(g::atan2_rule(1.0f, 0.0f) == g::asin_rule(1.0f) && g::atan2_rule(-1.0f, 0.0f) == -g::asin_rule(1.0f) && g::atan2_rule(0.0f, 0.0f) == 0.0f);
}

JAGE_TEST(graph_ops, inverse_angles_cover_both_sides_of_each_octant) {
    constexpr float pi = 3.14159265358979323846f;
    for (const float sign : {-1.0f, 1.0f}) {
        JAGE_CHECK(g::asin_rule(sign) == sign * (0.5f * pi));
        JAGE_CHECK(g::acos_rule(sign) == (sign < 0 ? pi : 0.0f));
        JAGE_CHECK(g::acos_rule(sign * 0.0f) == 0.5f * pi);
        JAGE_CHECK(g::atan_rule(sign) == sign * (0.25f * pi));
        JAGE_CHECK(g::atan2_rule(sign, 1.0f) == sign * (0.25f * pi));
        JAGE_CHECK(g::atan2_rule(sign, -1.0f) == sign * (0.75f * pi));
        JAGE_CHECK(std::signbit(g::atan2_rule(sign * 0.0f, 1.0f)) == (sign < 0));
    }
    const auto error = [](float angle, double exact) { return std::isfinite(angle) ? std::fabs(static_cast<double>(angle) - exact) : std::numeric_limits<double>::infinity(); };
    double sine = 0, cosine = 0, tangent = 0, polar = 0;
    const auto check = [&](float u) {
        const double x = static_cast<double>(u);
        sine = std::max(sine, error(g::asin_rule(u), std::asin(x)));
        cosine = std::max(cosine, error(g::acos_rule(u), std::acos(x)));
        tangent = std::max(tangent, error(g::atan_rule(u), std::atan(x)));
        if (u != 0.0f) {
            const float reciprocal = 1.0f / u;
            tangent = std::max(tangent, error(g::atan_rule(reciprocal), std::atan(static_cast<double>(reciprocal))));
        }
        for (const float axis : {-1.0f, 1.0f}) {
            polar = std::max(polar, error(g::atan2_rule(u, axis), std::atan2(x, static_cast<double>(axis))));
            polar = std::max(polar, error(g::atan2_rule(axis, u), std::atan2(static_cast<double>(axis), x)));
        }
    };
    constexpr int steps = 1 << 18;
    for (int i = -steps; i <= steps; ++i) check(static_cast<float>(i) / static_cast<float>(steps));
    for (int i = 1; i <= 126; ++i) {
        const float u = std::ldexp(1.0f, -i);
        check(u);
        check(-u);
    }
    std::printf("    max radians vs double asin %.10g acos %.10g atan %.10g atan2 %.10g\n", sine, cosine, tangent, polar);
    JAGE_CHECK(sine < 1.4e-7 && cosine < 2.5e-7 && tangent < 1.2e-7 && polar < 2.1e-7);
}
