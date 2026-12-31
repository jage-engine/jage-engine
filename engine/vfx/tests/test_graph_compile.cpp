// The VFX graph compiler (manual 49, "Compiling"): rate classes, layout, bounds, sub-graphs and the derivation's bytes.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "jage/test/test.hpp"
#include "jage/vfx/graph.hpp"
#include "jage/vfx/graph_compile.hpp"
#include "jage/vfx/graph_library.hpp"
#include "jage/vfx/graph_tools.hpp"

namespace {
using namespace jage::vfx::graph;
using jage::core::json::Array;
using jage::core::json::Object;
using jage::core::json::Value;

Value parse(std::string_view text) {
    Value v;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(text, v, pe));
    return v;
}

// a system: spawn (a burst of 1 s, one loop) -> initialize -> update -> quad
struct Effect {
    Graph g = new_graph("fx");
    std::string spawn, init, update, quad, burst;
    explicit Effect(bool looping = false) {
        std::string error;
        JAGE_CHECK(add_context(g, "Spawn", 0, 0, looping ? Value() : parse(R"({"loop_count_mode": "constant", "loop_duration_mode": "constant"})"), spawn, error));
        JAGE_CHECK(add_context(g, "Initialize", 0, 1, Value(), init, error));
        JAGE_CHECK(add_context(g, "Update", 0, 2, Value(), update, error));
        JAGE_CHECK(add_context(g, "OutputQuad", 0, 3, Value(), quad, error));
        JAGE_CHECK(connect_flow(g, spawn, 0, init, 0, error) && connect_flow(g, init, 0, update, 0, error) && connect_flow(g, update, 0, quad, 0, error));
        JAGE_CHECK(add_block(g, spawn, "SingleBurst", -1, Value(), burst, error));
    }
    std::string block(std::string_view context, std::string_view kind, std::string_view settings = "{}") {
        std::string id, error;
        JAGE_CHECK(add_block(g, context, kind, -1, parse(settings), id, error));
        return id;
    }
    std::string node(std::string_view kind, std::string_view settings = "{}") {
        std::string id, error;
        JAGE_CHECK(add_node(g, kind, 0, 0, parse(settings), id, error));
        return id;
    }
    void input(const std::string& node, std::string_view port, std::string_view value) {
        std::string error;
        JAGE_CHECK(set_input(g, node, port, parse(value), error));
    }
    void wire(const std::string& from, std::string_view out, const std::string& to, std::string_view in) {
        std::string error;
        JAGE_CHECK(connect(g, PortRef{from, std::string(out)}, PortRef{to, std::string(in)}, error));
    }
};

Program build(const Graph& g, bool expect_ok = true, const SubgraphResolver* subgraphs = nullptr) {
    Program p;
    CompileOptions o;
    o.subgraphs = subgraphs;
    const bool ok = compile(g, o, p);
    if (ok != expect_ok)
        for (const Issue& i : p.issues) std::printf("  issue %s %s: %s\n", std::string(issue_kind_name(i.kind)).c_str(), i.node.c_str(), i.message.c_str());
    JAGE_CHECK(ok == expect_ok);
    return p;
}
bool has(const Section& s, Opcode code) { return std::any_of(s.ops.begin(), s.ops.end(), [&](const Op& op) { return op.code == code; }); }
bool names(const Program& p, const std::string& node, std::string_view text) {
    return std::any_of(p.issues.begin(), p.issues.end(), [&](const Issue& i) { return i.node == node && i.message.find(text) != std::string::npos; });
}
}  // namespace

JAGE_TEST(graph_compile, the_operation_table_is_complete_and_every_program_keeps_its_arity) {
    const auto table = opcode_table();
    JAGE_CHECK(table.size() == static_cast<std::size_t>(Opcode::SceneWind) + 1);
    for (const OpInfo& o : table) JAGE_CHECK(!o.name.empty() && o.min_args <= o.max_args);
    Effect e;
    const std::string size = e.block(e.init, "SetAttribute", R"({"attribute": "size", "random": "uniform"})");
    e.block(e.init, "PositionSphere");
    e.block(e.init, "VelocityRandom");
    e.block(e.update, "Turbulence");
    e.block(e.update, "CollidePlane");
    e.block(e.update, "LinearDrag");
    e.block(e.quad, "Orient", R"({"mode": "advanced"})");
    e.block(e.quad, "CameraFade");
    const std::string life = e.block(e.init, "SetAttribute", R"({"attribute": "lifetime"})");
    e.input(life, "value", R"({"value": [2]})");
    e.block(e.init, "AttributeFromCurve", R"({"attribute": "color"})");
    (void)size;
    const Program p = build(e.g);
    // JAGE_VFX_GRAPH_DUMP=<file> writes this program's derivation for reading it
    if (const char* dump = std::getenv("JAGE_VFX_GRAPH_DUMP"); dump != nullptr) {
        if (std::FILE* f = std::fopen(dump, "wb")) {
            const std::string text = p.write();
            std::fwrite(text.data(), 1, text.size(), f);
            std::fclose(f);
        }
    }
    auto arity = [](const Section& s) {
        for (std::size_t i = 0; i < s.ops.size(); ++i) {
            const Op& op = s.ops[i];
            const OpInfo& info = op_info(op.code);
            if (op.args.size() < info.min_args || op.args.size() > info.max_args) return false;
            for (const std::uint32_t a : op.args) if (a >= i) return false;
        }
        return true;
    };
    JAGE_CHECK(arity(p.frame));
    for (const SystemProgram& s : p.systems) {
        JAGE_CHECK(arity(s.initialize_ops) && arity(s.update_ops));
        for (const OutputProgram& o : s.outputs) JAGE_CHECK(arity(o.ops) && has(o.ops, Opcode::WriteRecord));
    }
}

JAGE_TEST(graph_compile, rate_classes_fold_constants_and_move_frame_values_into_the_property_block) {
    Effect e;
    std::string error, flow;
    JAGE_CHECK(add_property(e.g, "float", "Flow", flow, error));
    // constant: 2 * 3 folds to 6
    const std::string mul = e.node("Multiply");
    e.input(mul, "a", R"({"value": [2]})");
    e.input(mul, "b", R"({"value": [3]})");
    const std::string size = e.block(e.init, "SetAttribute", R"({"attribute": "size"})");
    e.wire(mul, "out", size, "value");
    // frame: a property times 2 is evaluated once a frame and read from the property block
    const std::string prop = e.node("Property", R"({"property": ")" + flow + R"("})");
    const std::string scale = e.node("Multiply");
    e.wire(prop, "value", scale, "a");
    e.input(scale, "b", R"({"value": [2]})");
    const std::string alpha = e.block(e.init, "SetAttribute", R"({"attribute": "alpha"})");
    e.wire(scale, "out", alpha, "value");
    // particle: age over lifetime stays in the particle section
    const std::string age = e.node("AgeOverLifetime");
    const std::string tex = e.block(e.update, "SetAttribute", R"({"attribute": "texIndex"})");
    e.wire(age, "out", tex, "value");
    const Program p = build(e.g);
    const SystemProgram& s = p.systems[0];
    JAGE_CHECK(!has(s.initialize_ops, Opcode::Mul) && has(s.initialize_ops, Opcode::LoadFrame));
    JAGE_CHECK(std::any_of(p.constants.begin(), p.constants.end(), [](const Constant& c) { return c.value == std::vector<double>{6}; }));
    JAGE_CHECK(has(p.frame, Opcode::LoadProperty) && has(p.frame, Opcode::Mul));
    JAGE_CHECK(p.properties.frame_values.size() == 2 && p.properties.properties.size() == 1);
    JAGE_CHECK(p.properties.properties[0].slot == 0 && p.properties.properties[0].lane == 0 && p.properties.frame_values[0].slot == 0 && p.properties.frame_values[0].lane == 1);
    JAGE_CHECK(has(s.update_ops, Opcode::Div) && !has(p.frame, Opcode::Div));
    // a particle value where no particle exists is an error at its node
    const std::string get = e.node("GetAttribute", R"({"attribute": "position"})");
    const std::string len = e.node("Length");
    e.wire(get, "value", len, "x");
    e.wire(len, "out", e.burst, "count");
    const Program bad = build(e.g, false);
    JAGE_CHECK(names(bad, len, "no particle exists"));
}

// A ShaderGraphProperty's value is a frame value of its output, in block order with its reference and type; a particle value is refused.
JAGE_TEST(graph_compile, shader_graph_properties_are_frame_values_of_their_output) {
    Effect e;
    std::string error, tint;
    JAGE_CHECK(add_property(e.g, "color", "Tint", tint, error));
    const std::string prop = e.node("Property", R"({"property": ")" + tint + R"("})");
    const std::string first = e.block(e.quad, "ShaderGraphProperty", R"({"reference": "_Tint", "type": "color"})");
    e.wire(prop, "value", first, "value");
    const std::string second = e.block(e.quad, "ShaderGraphProperty", R"({"reference": "_Glow", "type": "float"})");
    e.input(second, "value", R"({"value": [2]})");
    const Program p = build(e.g);
    const std::vector<ShaderValue>& sv = p.systems[0].outputs[0].shader_values;
    JAGE_CHECK(sv.size() == 2 && sv[0].node == first && sv[0].reference == "_Tint" && sv[0].type == PortType::Color && sv[1].reference == "_Glow" && sv[1].type == PortType::Float);
    JAGE_CHECK(sv[0].reg != kNoRegister && sv[1].reg != kNoRegister && has(p.frame, Opcode::LoadProperty));
    const std::string bytes = p.write();
    JAGE_CHECK(bytes.find("\"shader_values\"") != std::string::npos && bytes.find("\"_Glow\"") != std::string::npos);
    const std::string age = e.node("AgeOverLifetime");
    e.wire(age, "out", second, "value");
    const Program bad = build(e.g, false);
    JAGE_CHECK(names(bad, age, "no particle exists"));
}

JAGE_TEST(graph_compile, liveness_stores_only_what_a_later_frame_reads_in_table_order) {
    Effect e;
    std::string error;
    JAGE_CHECK(add_attribute(e.g, "heat", "float", error));
    const std::string heat = e.block(e.init, "SetAttribute", R"({"attribute": "heat"})");
    e.input(heat, "value", R"({"value": [0.5]})");
    const std::string get = e.node("GetAttribute", R"({"attribute": "heat"})");
    const std::string alpha = e.block(e.init, "SetAttribute", R"({"attribute": "alpha"})");
    e.wire(get, "value", alpha, "value");
    e.block(e.init, "SetAttribute", R"({"attribute": "color"})");
    e.block(e.update, "Gravity");
    const Program p = build(e.g);
    const Layout& l = p.systems[0].layout;
    std::vector<std::string> stored;
    for (const StoredAttribute& a : l.attributes) stored.push_back(a.name);
    // position (integrated), velocity (gravity), color and alpha (read by the output); heat is a local of the Initialize
    JAGE_CHECK((stored == std::vector<std::string>{"position", "velocity", "color", "alpha"}));
    JAGE_CHECK(l.attributes[0].row == 0 && l.attributes[0].lane == 0 && l.attributes[1].row == 1 && l.attributes[2].row == 2 && l.attributes[3].row == 0 && l.attributes[3].lane == 3);
    JAGE_CHECK(l.rows == 3);
    JAGE_CHECK(p.systems[0].immortal && !p.stop_finite);
    // size is read by the output and never written: a constant, no state
    JAGE_CHECK(std::none_of(l.attributes.begin(), l.attributes.end(), [](const StoredAttribute& a) { return a.name == "size"; }));
}

JAGE_TEST(graph_compile, lifetime_and_stop_bounds_by_interval_arithmetic) {
    // a burst of one loop of 1 s, lifetime random 1 to 3: stop bound 1 + 3
    Effect e;
    const std::string life = e.block(e.init, "SetAttribute", R"({"attribute": "lifetime", "random": "uniform"})");
    e.input(life, "min", R"({"value": [1]})");
    e.input(life, "max", R"({"value": [3]})");
    Program p = build(e.g);
    JAGE_CHECK(!p.systems[0].immortal && p.systems[0].max_lifetime == 3.0);
    JAGE_CHECK(p.stop_finite && p.stop_bound == 4.0);
    // a GPU event child that lives 0.5 s after its parent dies adds its lifetime to the chain
    std::string error, gpu, child, child_update, out;
    JAGE_CHECK(add_context(e.g, "GPUEvent", 1, 0, Value(), gpu, error) && add_context(e.g, "Initialize", 1, 1, Value(), child, error));
    JAGE_CHECK(add_context(e.g, "Update", 1, 2, Value(), child_update, error) && add_context(e.g, "OutputQuad", 1, 3, Value(), out, error));
    const std::string trig = e.block(e.update, "TriggerEventOnDie");
    JAGE_CHECK(connect_flow(e.g, trig, 0, gpu, 0, error) && connect_flow(e.g, gpu, 0, child, 0, error) && connect_flow(e.g, child, 0, child_update, 0, error) && connect_flow(e.g, child_update, 0, out, 0, error));
    const std::string child_life = e.block(child, "SetAttribute", R"({"attribute": "lifetime"})");
    e.input(child_life, "value", R"({"value": [0.5]})");
    e.block(child, "InheritSource", R"({"attribute": "position"})");
    p = build(e.g);
    JAGE_CHECK(p.stop_finite && p.stop_bound == 4.5);
    const auto parent = std::find_if(p.systems.begin(), p.systems.end(), [&](const SystemProgram& s) { return s.initialize == e.init; });
    JAGE_CHECK(parent->events.size() == 1 && parent->events[0].attributes == std::vector<std::string>{"position"} && has(parent->update_ops, Opcode::TriggerEvent));
    // a lifetime from a property without a range has no bound: an error naming the setting to set
    Effect u;
    std::string prop;
    JAGE_CHECK(add_property(u.g, "float", "Life", prop, error));
    const std::string pn = u.node("Property", R"({"property": ")" + prop + R"("})");
    const std::string ul = u.block(u.init, "SetAttribute", R"({"attribute": "lifetime"})");
    u.wire(pn, "value", ul, "value");
    const Program unbounded = build(u.g, false);
    JAGE_CHECK(std::any_of(unbounded.issues.begin(), unbounded.issues.end(), [&](const Issue& i) { return i.node == u.init && i.setting == "max_lifetime_mode"; }));
    // its range bounds it; an authored max_lifetime clamps it
    JAGE_CHECK(set_property(u.g, prop, "range", parse("[0.5, 4]"), error));
    JAGE_CHECK(build(u.g).systems[0].max_lifetime == 4.0);
    JAGE_CHECK(set_property(u.g, prop, "range", Value(), error));
    JAGE_CHECK(set_setting(u.g, u.init, "max_lifetime_mode", Value("authored"), error));
    JAGE_CHECK(set_input(u.g, u.init, "max_lifetime", parse(R"({"value": [1.5]})"), error));
    const Program clamped = build(u.g);
    JAGE_CHECK(clamped.systems[0].max_lifetime == 1.5 && has(clamped.systems[0].initialize_ops, Opcode::Min));
    // a curve's bound is its keys' extremum, not only its samples
    Effect c;
    const std::string sample = c.node("SampleCurve");
    c.input(sample, "curve", R"({"curve": [[0, 0, 8, 8], [1, 1, 0, 0]]})");
    const std::string cl = c.block(c.init, "SetAttribute", R"({"attribute": "lifetime"})");
    c.wire(sample, "out", cl, "value");
    const Program curved = build(c.g);
    const float peak = curve_table_bound(std::vector<jage::vfx::CurveKey>{{0, 0, 8, 8}, {1, 1, 0, 0}});
    JAGE_CHECK(peak > 1.0f && curved.systems[0].max_lifetime == static_cast<double>(peak));
    // a looping spawn has no stop bound
    Effect l(true);
    const std::string ll = l.block(l.init, "SetAttribute", R"({"attribute": "lifetime"})");
    (void)ll;
    JAGE_CHECK(!build(l.g).stop_finite);
}

JAGE_TEST(graph_compile, the_derivation_is_the_same_bytes_for_the_same_document) {
    Effect e;
    std::string error, prop;
    JAGE_CHECK(add_property(e.g, "gradient", "Heat", prop, error));
    e.block(e.init, "PositionCone");
    e.block(e.init, "AttributeFromCurve", R"({"attribute": "color"})");
    e.block(e.update, "Turbulence");
    const Program a = build(e.g), b = build(e.g);
    JAGE_CHECK(a.write() == b.write());
    Value v = e.g.to_json();
    for (const char* key : {"nodes", "edges", "flow", "contexts"}) std::reverse(v.find(key)->as_array().begin(), v.find(key)->as_array().end());
    Graph shuffled;
    JAGE_CHECK(shuffled.from_json(v, error));
    JAGE_CHECK(build(shuffled).write() == a.write());
    JAGE_CHECK(a.key == derivation_key(e.g));
    std::string id;
    JAGE_CHECK(move_node(e.g, e.init, 5, 5, error));
    JAGE_CHECK(!(derivation_key(e.g) == a.key));
    JAGE_CHECK(a.write().find("\"format\": \"jage-vfxgraph-program\"") != std::string::npos);
    JAGE_CHECK(a.tables.size() == 2 && a.tables[0].samples.size() == kTableSamples * 4);
}

JAGE_TEST(graph_compile, sub_graphs_are_inlined_and_unknown_kinds_reported) {
    Graph sub = new_graph("double", GraphKind::Operator);
    std::string error, prop, pn, mul, out;
    JAGE_CHECK(add_property(sub, "float", "In", prop, error));
    JAGE_CHECK(add_node(sub, "Property", 0, 0, Value(Object{{"property", Value(prop)}}), pn, error));
    JAGE_CHECK(add_node(sub, "Multiply", 0, 0, Value(), mul, error));
    JAGE_CHECK(add_node(sub, "SubgraphOutput", 0, 0, parse(R"({"outputs": "twice:float"})"), out, error));
    JAGE_CHECK(connect(sub, PortRef{pn, "value"}, PortRef{mul, "a"}, error));
    JAGE_CHECK(set_input(sub, mul, "b", parse(R"({"value": [2]})"), error));
    JAGE_CHECK(connect(sub, PortRef{mul, "out"}, PortRef{out, "twice"}, error));
    const SubgraphResolver resolve = [&](std::string_view ref) -> const Graph* { return ref == "double.vfxsubgraph.json" ? &sub : nullptr; };
    Effect e;
    const std::string host = e.node("Subgraph", R"({"graph": "double.vfxsubgraph.json"})");
    const std::string random = e.node("Random");
    JAGE_CHECK(connect(e.g, PortRef{random, "out"}, PortRef{host, prop}, error, &resolve));
    const std::string size = e.block(e.init, "SetAttribute", R"({"attribute": "size"})");
    JAGE_CHECK(connect(e.g, PortRef{host, "twice"}, PortRef{size, "value"}, error, &resolve));
    const Program p = build(e.g, true, &resolve);
    JAGE_CHECK(std::any_of(p.systems[0].initialize_ops.ops.begin(), p.systems[0].initialize_ops.ops.end(), [&](const Op& op) { return op.code == Opcode::Mul && op.node == host + "." + mul; }));
    const Program unresolved = build(e.g, false);
    JAGE_CHECK(names(unresolved, host, "not resolved"));
    // a block of an unknown kind is reported and skipped; the rest compiles
    Value v = e.g.to_json();
    v.find("nodes")->as_array().push_back(parse(R"({"id": "u1", "kind": "UnityFlipbookBlock", "position": [0, 0]})"));
    for (Value& c : v.find("contexts")->as_array())
        if (c.find("node")->as_string() == e.update) c.find("blocks")->as_array().emplace_back("u1");
    Graph g;
    JAGE_CHECK(g.from_json(v, error));
    const Program partial = build(g, false, &resolve);
    JAGE_CHECK(std::any_of(partial.issues.begin(), partial.issues.end(), [](const Issue& i) { return i.node == "u1" && i.kind == IssueKind::Unsupported; }));
    JAGE_CHECK(partial.systems.size() == 1 && !partial.systems[0].outputs.empty());
}

// a block sub-graph's blocks keep the contexts they may sit in
JAGE_TEST(graph_compile, block_sub_graphs_keep_their_blocks_contexts) {
    Graph blocks = new_graph("pull", GraphKind::Block);
    std::string error, id;
    JAGE_CHECK(add_block(blocks, blocks.contexts[0].node, "Gravity", -1, Value(), id, error));
    const SubgraphResolver resolve = [&](std::string_view ref) -> const Graph* { return ref == "pull.vfxsubgraph.json" ? &blocks : nullptr; };
    Effect e;
    const std::string in_update = e.block(e.update, "SubgraphBlock", R"({"graph": "pull.vfxsubgraph.json"})");
    const Program ok = build(e.g, true, &resolve);
    JAGE_CHECK(has(ok.systems[0].update_ops, Opcode::StoreAttribute));
    const std::string in_init = e.block(e.init, "SubgraphBlock", R"({"graph": "pull.vfxsubgraph.json"})");
    const Program bad = build(e.g, false, &resolve);
    JAGE_CHECK(names(bad, in_init, "does not sit in Initialize") && !names(bad, in_update, "does not sit"));
}

namespace {
bool arity_ok(const Program& p) {
    auto check = [](const Section& s) {
        for (std::size_t i = 0; i < s.ops.size(); ++i) {
            const Op& op = s.ops[i];
            const OpInfo& info = op_info(op.code);
            if (op.args.size() < info.min_args || op.args.size() > info.max_args) return false;
            for (const std::uint32_t a : op.args) if (a >= i) return false;
        }
        return true;
    };
    if (!check(p.frame)) return false;
    for (const SystemProgram& s : p.systems) {
        if (!check(s.initialize_ops) || !check(s.update_ops)) return false;
        for (const OutputProgram& o : s.outputs) if (!check(o.ops)) return false;
    }
    return true;
}
const Op* first(const Section& s, Opcode code) {
    for (const Op& op : s.ops) if (op.code == code) return &op;
    return nullptr;
}
}  // namespace

// bug: relinking unstored attributes pushed onto the section it walked and left load_attribute with the compiler's own ids
JAGE_TEST(graph_compile, unstored_attributes_relink_to_constants_in_any_section_size) {
    for (int k = 0; k <= 50; ++k) {
        Effect e;
        std::string error;
        for (int i = 0; i < k; ++i) {
            const std::string name = "c" + std::to_string(i);
            JAGE_CHECK(add_attribute(e.g, name, "float", error));
            const std::string b = e.block(e.quad, "SetAttribute", R"({"attribute": ")" + name + R"("})");
            e.input(b, "value", R"({"value": [)" + std::to_string(i + 2) + "]}");
        }
        const Program p = build(e.g);
        const SystemProgram& s = p.systems[0];
        for (const Section* sec : {&s.initialize_ops, &s.update_ops, &s.outputs[0].ops})
            for (const Op& op : sec->ops) JAGE_CHECK(op.code != Opcode::LoadAttribute || op.imm < s.layout.attributes.size());
        const Op* record = first(s.outputs[0].ops, Opcode::WriteRecord);
        JAGE_CHECK(record != nullptr && s.outputs[0].ops.ops[record->args[8]].code == Opcode::Const);
    }
}

// bug: a blend composition on a position or velocity block and a custom spawn on the box shapes passed a missing register on
JAGE_TEST(graph_compile, blend_and_custom_spawn_on_every_shape_compile) {
    Effect e;
    const std::string sphere = e.block(e.init, "PositionSphere", R"({"composition": "blend"})");
    e.input(sphere, "blend", R"({"value": [0.25]})");
    e.block(e.init, "VelocityRandom", R"({"composition": "blend"})");
    e.block(e.init, "PositionBox", R"({"spawn": "custom"})");
    e.block(e.init, "PositionOrientedBox", R"({"spawn": "custom"})");
    e.block(e.update, "Gravity");
    const Program p = build(e.g);
    JAGE_CHECK(arity_ok(p) && has(p.systems[0].initialize_ops, Opcode::Lerp));
}

// bug: surface placement compiled as thickness_absolute, and orient and camera fade mixed world and system space
JAGE_TEST(graph_compile, placements_and_the_camera_have_their_own_encodings) {
    Effect e;
    e.block(e.init, "PositionSphere");
    e.block(e.update, "PositionSphere", R"({"placement": "thickness_absolute"})");
    e.block(e.quad, "CameraFade");
    Program p = build(e.g);
    JAGE_CHECK(first(p.systems[0].initialize_ops, Opcode::SampleShape)->imm2 == 0 && first(p.systems[0].update_ops, Opcode::SampleShape)->imm2 == 2);
    const Section& out = p.systems[0].outputs[0].ops;
    const Op* fade = first(out, Opcode::CameraFade);
    JAGE_CHECK(out.ops[fade->args[1]].code == Opcode::TransformPosition);
    std::string error;
    JAGE_CHECK(set_setting(e.g, e.init, "space", Value("world"), error));
    p = build(e.g);
    const Section& world = p.systems[0].outputs[0].ops;
    JAGE_CHECK(world.ops[first(world, Opcode::CameraFade)->args[1]].code == Opcode::LoadFrame);
}

// bug: samplers without a CPU form were rated frame and landed in the frame section the CPU runs
JAGE_TEST(graph_compile, samplers_without_a_cpu_form_stay_out_of_the_frame_section) {
    Effect e;
    const std::string tex = e.node("SampleTexture2D");
    const std::string color = e.block(e.init, "SetAttribute", R"({"attribute": "color"})");
    e.wire(tex, "out", color, "value");
    const Program p = build(e.g);
    JAGE_CHECK(has(p.systems[0].initialize_ops, Opcode::SampleTexture2D) && !has(p.frame, Opcode::SampleTexture2D));
    e.wire(tex, "out", e.burst, "count");
    const Program bad = build(e.g, false);
    JAGE_CHECK(names(bad, tex, "no CPU form"));
}

// bug: the 64-level stop counted sub-graph uses, and the key ignored the sub-graphs' bytes
JAGE_TEST(graph_compile, sub_graph_depth_counts_nesting_and_the_key_follows_sub_graphs) {
    Graph sub = new_graph("double", GraphKind::Operator);
    std::string error, prop, mul, out;
    JAGE_CHECK(add_property(sub, "float", "In", prop, error));
    JAGE_CHECK(add_node(sub, "Multiply", 0, 0, Value(), mul, error));
    JAGE_CHECK(set_input(sub, mul, "b", parse(R"({"value": [2]})"), error));
    JAGE_CHECK(add_node(sub, "SubgraphOutput", 0, 0, parse(R"({"outputs": "twice:float"})"), out, error));
    JAGE_CHECK(connect(sub, PortRef{mul, "out"}, PortRef{out, "twice"}, error));
    Graph loop = new_graph("loop", GraphKind::Operator);
    std::string self;
    JAGE_CHECK(add_node(loop, "Subgraph", 0, 0, parse(R"({"graph": "loop.vfxsubgraph.json"})"), self, error));
    const SubgraphResolver resolve = [&](std::string_view ref) -> const Graph* { return ref == "double.vfxsubgraph.json" ? &sub : ref == "loop.vfxsubgraph.json" ? &loop : nullptr; };
    Effect e;
    std::string last;
    for (int i = 0; i < 65; ++i) JAGE_CHECK(add_node(e.g, "Subgraph", 0, 0, parse(R"({"graph": "double.vfxsubgraph.json"})"), last, error));
    const std::string size = e.block(e.init, "SetAttribute", R"({"attribute": "size"})");
    JAGE_CHECK(connect(e.g, PortRef{last, "twice"}, PortRef{size, "value"}, error, &resolve));
    CompileOptions o;
    o.subgraphs = &resolve;
    const Program before = build(e.g, true, &resolve);
    JAGE_CHECK(set_input(sub, mul, "b", parse(R"({"value": [3]})"), error));
    const Program after = build(e.g, true, &resolve);
    JAGE_CHECK(!(before.key == after.key) && before.write() != after.write() && after.key == derivation_key(e.g, o));
    std::string host;
    JAGE_CHECK(add_node(e.g, "Subgraph", 0, 0, parse(R"({"graph": "loop.vfxsubgraph.json"})"), host, error));
    const Program looped = build(e.g, false, &resolve);
    JAGE_CHECK(std::any_of(looped.issues.begin(), looped.issues.end(), [&](const Issue& i) { return i.node.rfind(host + ".", 0) == 0 && i.message.find("includes itself") != std::string::npos; }));
}

// bug: the clamp interval, initial and rewritten ages and age_particles off gave bounds below the real lifetimes
JAGE_TEST(graph_compile, bounds_follow_clamps_and_age) {
    Effect e;
    const std::string clamp = e.node("Clamp");
    const std::string random = e.node("Random");
    e.input(random, "min", R"({"value": [5]})");
    e.input(random, "max", R"({"value": [10]})");
    e.input(clamp, "x", R"({"value": [0]})");
    e.input(clamp, "max", R"({"value": [20]})");
    e.wire(random, "out", clamp, "min");
    const std::string life = e.block(e.init, "SetAttribute", R"({"attribute": "lifetime"})");
    e.wire(clamp, "out", life, "value");
    JAGE_CHECK(build(e.g).systems[0].max_lifetime == 10.0);
    Effect a;
    const std::string al = a.block(a.init, "SetAttribute", R"({"attribute": "lifetime"})");
    a.input(al, "value", R"({"value": [2]})");
    const std::string age = a.block(a.init, "SetAttribute", R"({"attribute": "age"})");
    a.input(age, "value", R"({"value": [-2]})");
    JAGE_CHECK(build(a.g).systems[0].max_lifetime == 4.0);
    const std::string reset = a.block(a.update, "SetAttribute", R"({"attribute": "age"})");
    const Program reset_program = build(a.g, false);
    JAGE_CHECK(names(reset_program, reset, "no bound"));
    std::string error;
    JAGE_CHECK(remove_node(a.g, reset, error) && set_setting(a.g, a.update, "age_particles", Value(false), error));
    const Program unaged = build(a.g, false);
    JAGE_CHECK(std::any_of(unaged.issues.begin(), unaged.issues.end(), [&](const Issue& i) { return i.node == a.update && i.setting == "age_particles"; }));
}

// bug: a long data chain recursed without a limit, and a strip capacity above 2^32 was cast undefined
JAGE_TEST(graph_compile, data_depth_and_strip_capacity_have_limits) {
    Effect e;
    std::string prev = e.node("Add");
    for (int i = 0; i < 300; ++i) {
        const std::string next = e.node("Add");
        e.wire(prev, "out", next, "a");
        prev = next;
    }
    const std::string size = e.block(e.init, "SetAttribute", R"({"attribute": "size"})");
    e.wire(prev, "out", size, "value");
    const Program deep = build(e.g, false);
    JAGE_CHECK(std::any_of(deep.issues.begin(), deep.issues.end(), [](const Issue& i) { return i.message.find("deeper than 256") != std::string::npos; }));
    Effect s;
    std::string error;
    JAGE_CHECK(set_setting(s.g, s.init, "data", Value("strips"), error) && set_setting(s.g, s.init, "strip_count", Value(16777216), error));
    const Program strips = build(s.g, false);
    JAGE_CHECK(strips.systems[0].capacity == 16777216u && std::any_of(strips.issues.begin(), strips.issues.end(), [&](const Issue& i) { return i.node == s.init && i.setting == "strip_count"; }));
}

// integer constants fold with the run time's wrap
JAGE_TEST(graph_compile, integer_constants_fold_with_wrap) {
    Effect e;
    std::string error;
    JAGE_CHECK(add_attribute(e.g, "tag", "uint", error));
    const std::string a = e.node("Inline", R"({"type": "uint"})"), b = e.node("Inline", R"({"type": "uint"})"), add = e.node("Add");
    e.input(a, "value", R"({"value": [4000000000]})");
    e.input(b, "value", R"({"value": [1000000000]})");
    e.wire(a, "value", add, "a");
    e.wire(b, "value", add, "b");
    const std::string tag = e.block(e.init, "SetAttribute", R"({"attribute": "tag"})");
    e.wire(add, "out", tag, "value");
    const Program p = build(e.g);
    JAGE_CHECK(std::any_of(p.constants.begin(), p.constants.end(), [](const Constant& c) { return c.type.base == Base::Uint && c.value == std::vector<double>{705032704}; }));
}
