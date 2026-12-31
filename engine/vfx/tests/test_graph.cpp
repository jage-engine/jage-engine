// The VFX graph document (manual 49): library rows, canonical bytes, flow rules, refused edits, validation.
#include <algorithm>
#include <clocale>
#include <cstdio>
#include <set>
#include <string>

#include "jage/core/hash.hpp"

#include "jage/test/test.hpp"
#include "jage/vfx/graph.hpp"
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

bool op(Graph& g, std::string_view text, std::string* id = nullptr) {
    Value result;
    std::string error;
    const bool ok = apply_edit(g, parse(text), result, error);
    if (id != nullptr && ok && result.find("id") != nullptr) *id = result.find("id")->as_string();
    return ok;
}

// spawn -> initialize -> update -> quad, with blocks, an operator chain, a property, a custom attribute and a tier override
struct Fire {
    Graph g = new_graph("fire");
    std::string spawn, init, update, quad, rate, color, gravity, prop, prop_node, mul, noise, curve;
    Fire() {
        JAGE_CHECK(op(g, R"({"op": "add_context", "kind": "Spawn", "x": 0, "y": 0})", &spawn));
        JAGE_CHECK(op(g, R"({"op": "add_context", "kind": "Initialize", "x": 0, "y": 200, "settings": {"capacity": 2048, "space": "world"}})", &init));
        JAGE_CHECK(op(g, R"({"op": "add_context", "kind": "Update", "x": 0, "y": 400})", &update));
        JAGE_CHECK(op(g, R"({"op": "add_context", "kind": "OutputQuad", "x": 0, "y": 600, "settings": {"blend": "additive"}})", &quad));
        JAGE_CHECK(op(g, R"({"op": "connect_flow", "from": [")" + spawn + R"(", 0], "to": [")" + init + R"(", 0]})"));
        JAGE_CHECK(op(g, R"({"op": "connect_flow", "from": [")" + init + R"(", 0], "to": [")" + update + R"(", 0]})"));
        JAGE_CHECK(op(g, R"({"op": "connect_flow", "from": [")" + update + R"(", 0], "to": [")" + quad + R"(", 0]})"));
        JAGE_CHECK(op(g, R"({"op": "add_block", "context": ")" + spawn + R"(", "kind": "ConstantRate"})", &rate));
        JAGE_CHECK(op(g, R"({"op": "set_input", "node": ")" + rate + R"(", "port": "rate", "value": {"value": [64]}})"));
        JAGE_CHECK(op(g, R"({"op": "add_block", "context": ")" + init + R"(", "kind": "SetAttribute", "settings": {"attribute": "color"}})", &color));
        JAGE_CHECK(op(g, R"({"op": "set_input", "node": ")" + color + R"(", "port": "value", "value": {"value": [1, 0.5, 0.1]}})"));
        JAGE_CHECK(op(g, R"({"op": "add_block", "context": ")" + update + R"(", "kind": "Gravity"})", &gravity));
        JAGE_CHECK(op(g, R"({"op": "add_property", "type": "float", "name": "Flow"})", &prop));
        JAGE_CHECK(op(g, R"({"op": "add_node", "kind": "Property", "x": -300, "y": 0, "settings": {"property": ")" + prop + R"("}})", &prop_node));
        JAGE_CHECK(op(g, R"({"op": "add_node", "kind": "Multiply", "x": -150, "y": 0})", &mul));
        JAGE_CHECK(op(g, R"({"op": "connect", "from": [")" + prop_node + R"(", "value"], "to": [")" + mul + R"(", "a"]})"));
        JAGE_CHECK(op(g, R"({"op": "connect", "from": [")" + mul + R"(", "out"], "to": [")" + rate + R"(", "rate"]})"));
        JAGE_CHECK(op(g, R"({"op": "add_node", "kind": "Noise", "x": -150, "y": 100})", &noise));
        JAGE_CHECK(op(g, R"({"op": "connect", "from": [")" + mul + R"(", "out"], "to": [")" + noise + R"(", "frequency"]})"));
        JAGE_CHECK(op(g, R"({"op": "add_node", "kind": "SampleCurve", "x": -150, "y": 200})", &curve));
        JAGE_CHECK(op(g, R"({"op": "add_attribute", "name": "heat", "type": "float"})"));
        JAGE_CHECK(op(g, R"({"op": "set_tier", "row": "low", "node": ")" + init + R"(", "key": "capacity", "value": 512})"));
    }
};

}  // namespace

JAGE_TEST(graph, library_rows_are_consistent) {
    std::set<std::string> names;
    const Graph empty;
    int contexts = 0, blocks = 0, operators = 0;
    for (const NodeKind& k : node_kinds()) {
        JAGE_CHECK(names.insert(k.kind).second);
        JAGE_CHECK(!k.title.empty() && !k.category.empty());
        if (k.node_class == NodeClass::Context) { ++contexts; JAGE_CHECK(k.context != ContextKind::None); }
        if (k.node_class == NodeClass::Block) { ++blocks; JAGE_CHECK(k.contexts != 0); }
        if (k.node_class == NodeClass::Operator) ++operators;
        for (const auto* ports : {&k.inputs, &k.outputs})
            for (const PortSpec& p : *ports) {
                std::string error;
                JAGE_CHECK(!p.name.empty());
                JAGE_CHECK(value_fits(p.type, p.value, error));
            }
        for (const SettingSpec& s : k.settings) {
            JAGE_CHECK(!s.name.empty());
            std::string error;
            if (!s.value.is_null()) JAGE_CHECK(setting_valid(empty, k, s.name, s.value, error));
        }
        Node n;
        n.id = "n1";
        n.kind = k.kind;
        n.settings = default_settings(k);
        NodePorts ports;
        std::string error;
        const bool resolvable = k.kind != "Property" && k.kind != "Subgraph" && k.kind != "SubgraphBlock";
        JAGE_CHECK(node_ports(empty, n, ports, error) == resolvable);
        if (k.node_class == NodeClass::Block && k.flow_outputs > 0) JAGE_CHECK(k.category == "Trigger");
    }
    JAGE_CHECK(contexts == 10 && blocks >= 50 && operators >= 80);
    JAGE_CHECK(find_standard_attribute("position")->type == PortType::Position);
    JAGE_CHECK(find_standard_attribute("spawnCount")->read_only);
    JAGE_CHECK(standard_attributes().size() == 29);
    const Value lib = library_json();
    JAGE_CHECK(lib.find("contexts")->as_array().size() == 10);
    JAGE_CHECK(lib.find("attributes")->as_array().size() == 29);
}

JAGE_TEST(graph, edits_write_canonical_bytes_that_round_trip) {
    Fire f;
    const std::string bytes = f.g.write();
    Graph back;
    std::string error;
    JAGE_CHECK(read_graph(bytes, back, error));
    JAGE_CHECK(back.write() == bytes);
    // the same document with its arrays reversed and its setting keys reordered reads to the same bytes
    Value v = parse(bytes);
    for (const char* key : {"nodes", "edges", "flow", "contexts", "attributes"}) {
        Array& a = v.find(key)->as_array();
        std::reverse(a.begin(), a.end());
    }
    for (Value& n : v.find("nodes")->as_array())
        if (Value* s = n.find("settings")) std::reverse(s->as_object().begin(), s->as_object().end());
    Graph shuffled;
    JAGE_CHECK(shuffled.from_json(v, error));
    JAGE_CHECK(shuffled.write() == bytes);
    JAGE_CHECK(bytes.find("\"format\": \"jage-vfxgraph\"") != std::string::npos);
    JAGE_CHECK(systems(f.g).size() == 1 && systems(f.g)[0].update == f.update && systems(f.g)[0].outputs.size() == 1);
}

JAGE_TEST(graph, numbers_are_written_as_the_shortest_text_of_a_float) {
    JAGE_CHECK(canonical_number(static_cast<double>(0.1f)) == 0.1);
    JAGE_CHECK(canonical_number(3.0) == 3.0);
    JAGE_CHECK(canonical_number(-0.0) == 0.0);
    Graph g = new_graph("n");
    std::string id, error;
    JAGE_CHECK(add_node(g, "Add", 0.1f, 2.0f, Value(), id, error));
    JAGE_CHECK(set_input(g, id, "a", parse(R"({"value": [0.100000001490116119384765625]})"), error));
    const std::string bytes = g.write();
    JAGE_CHECK(bytes.find("0.1") != std::string::npos);
    JAGE_CHECK(bytes.find("0.10000000") == std::string::npos);
    JAGE_CHECK(g.nodes[0].inputs.at("a").numbers[0] == 0.1);
    Graph back;
    JAGE_CHECK(read_graph(bytes, back, error) && back.write() == bytes);
}

JAGE_TEST(graph, flow_rules_refuse_each_violation) {
    Fire f;
    std::string error, ev, gpu, init2, out2, trig, oe;
    JAGE_CHECK(add_context(f.g, "Event", 0, 0, Value(), ev, error));
    JAGE_CHECK(add_context(f.g, "GPUEvent", 0, 0, Value(), gpu, error));
    JAGE_CHECK(add_context(f.g, "Initialize", 0, 0, Value(), init2, error));
    JAGE_CHECK(add_context(f.g, "OutputQuad", 0, 0, Value(), out2, error));
    JAGE_CHECK(add_context(f.g, "OutputEvent", 0, 0, Value(), oe, error));
    JAGE_CHECK(add_block(f.g, f.update, "TriggerEventOnDie", -1, Value(), trig, error));
    const std::string before = f.g.write();
    struct Bad { std::string from; int fs; std::string to; int ts; std::string_view reason; };
    const Bad bad[] = {
        {f.init, 0, f.spawn, 0, "feeds an Update or outputs"},          // Initialize into Spawn
        {f.quad, 0, init2, 0, "has no flow output"},                    // outputs have no flow output
        {ev, 0, f.update, 0, "feeds Spawn, Initialize or OutputEvent"}, // Event into Update
        {f.init, 0, out2, 0, "hang under the Update"},                  // output under an Initialize that has an Update
        {f.spawn, 0, gpu, 0, "feeds Spawn, Initialize or OutputEvent"}, // GPUEvent fed by a context
        {trig, 0, f.init, 0, "trigger block feeds a GPUEvent"},
        {f.spawn, 0, f.spawn, 0, "does not feed itself"},
        {ev, 0, f.spawn, 5, "has no flow input"},
        {f.update, 0, init2, 0, "an Update feeds outputs"},
    };
    for (const Bad& b : bad) {
        std::string e;
        JAGE_CHECK(!connect_flow(f.g, b.from, b.fs, b.to, b.ts, e));
        JAGE_CHECK(e.find(b.reason) != std::string::npos);
        JAGE_CHECK(f.g.write() == before);
    }
    // an Initialize takes CPU spawn events or GPU events, never both
    JAGE_CHECK(connect_flow(f.g, trig, 0, gpu, 0, error));
    JAGE_CHECK(connect_flow(f.g, gpu, 0, init2, 0, error));
    std::string e;
    JAGE_CHECK(!connect_flow(f.g, ev, 0, init2, 0, e) && e.find("never both") != std::string::npos);
    // a GPUEvent feeds one Initialize
    JAGE_CHECK(!connect_flow(f.g, gpu, 0, f.init, 0, e) && e.find("one Initialize") != std::string::npos);
    // a system that loops back to itself through GPU events
    std::string update2, trig2, gpu2;
    JAGE_CHECK(add_context(f.g, "Update", 0, 0, Value(), update2, error));
    JAGE_CHECK(connect_flow(f.g, init2, 0, update2, 0, error));
    JAGE_CHECK(add_block(f.g, update2, "TriggerEventAlways", -1, Value(), trig2, error));
    JAGE_CHECK(add_context(f.g, "GPUEvent", 0, 0, Value(), gpu2, error));
    JAGE_CHECK(connect_flow(f.g, trig2, 0, gpu2, 0, error));
    JAGE_CHECK(!connect_flow(f.g, gpu2, 0, init2, 0, e) && e.find("one Initialize") == std::string::npos && e.find("cycle") != std::string::npos);
    // a second Update for one Initialize, a second parent for an output
    std::string update3;
    JAGE_CHECK(add_context(f.g, "Update", 0, 0, Value(), update3, error));
    JAGE_CHECK(!connect_flow(f.g, f.init, 0, update3, 0, e) && e.find("one Update") != std::string::npos);
    JAGE_CHECK(!connect_flow(f.g, update2, 0, f.quad, 0, e) && e.find("one parent") != std::string::npos);
    JAGE_CHECK(connect_flow(f.g, f.spawn, 0, oe, 0, error));
}

JAGE_TEST(graph, refused_edits_change_nothing) {
    Fire f;
    const std::string before = f.g.write();
    const std::string refused[] = {
        R"({"op": "add_context", "kind": "Gravity"})",
        R"({"op": "add_block", "context": ")" + f.spawn + R"(", "kind": "Gravity"})",
        R"({"op": "add_block", "context": ")" + f.init + R"(", "kind": "NoSuchBlock"})",
        R"({"op": "add_block", "context": ")" + f.init + R"(", "kind": "SetAttribute", "index": 9})",
        R"({"op": "add_block", "context": ")" + f.init + R"(", "kind": "SetAttribute", "settings": {"attribute": "nothing"}})",
        R"({"op": "add_block", "context": ")" + f.init + R"(", "kind": "SetAttribute", "settings": {"composition": "screen"}})",
        R"({"op": "add_node", "kind": "Initialize"})",
        R"({"op": "connect", "from": [")" + f.mul + R"(", "out"], "to": [")" + f.prop_node + R"(", "value"]})",
        R"({"op": "connect", "from": [")" + f.noise + R"(", "noise"], "to": [")" + f.mul + R"(", "b"]})",
        R"({"op": "connect", "from": [")" + f.mul + R"(", "out"], "to": [")" + f.curve + R"(", "curve"]})",
        R"({"op": "connect", "from": [")" + f.noise + R"(", "noise"], "to": [")" + f.curve + R"(", "time", 2]})",
        R"({"op": "connect", "from": [")" + f.mul + R"(", "out"], "to": [")" + f.mul + R"(", "b"]})",
        R"({"op": "set_input", "node": ")" + f.rate + R"(", "port": "rate", "value": {"curve": [[0, 1, 0, 0]]}})",
        R"({"op": "set_input", "node": ")" + f.rate + R"(", "port": "nope", "value": {"value": [1]}})",
        R"({"op": "set_setting", "node": ")" + f.init + R"(", "key": "capacity", "value": 0})",
        R"({"op": "set_setting", "node": ")" + f.init + R"(", "key": "colour", "value": 1})",
        R"({"op": "remove_property", "property": "Flow"})",
        R"({"op": "add_property", "type": "float", "name": "Flow"})",
        R"({"op": "add_attribute", "name": "position", "type": "float"})",
        R"({"op": "remove_attribute", "name": "position"})",
        R"({"op": "set_tier", "row": "console", "node": ")" + f.init + R"(", "key": "capacity", "value": 1})",
        R"({"op": "set_tier", "row": "low", "node": ")" + f.gravity + R"(", "key": "enabled", "value": false})",
        R"({"op": "set_tier", "row": "low", "node": ")" + f.quad + R"(", "key": "capacity", "value": 1})",
        R"({"op": "move_block", "block": ")" + f.gravity + R"(", "context": ")" + f.spawn + R"("})",
        R"({"op": "remove_node", "node": "n999"})",
        R"({"op": "frobnicate"})",
        R"({"op": "batch", "ops": [{"op": "add_node", "kind": "Add"}, {"op": "add_node", "kind": "Nope"}]})",
    };
    for (const std::string& text : refused) {
        Value result;
        std::string error;
        JAGE_CHECK(!apply_edit(f.g, parse(text), result, error));
        JAGE_CHECK(!error.empty());
        JAGE_CHECK(f.g.write() == before);
    }
}

JAGE_TEST(graph, edits_keep_the_document_consistent) {
    Fire f;
    std::string error;
    // a context takes its blocks, edges and tier overrides with it
    JAGE_CHECK(remove_node(f.g, f.init, error));
    JAGE_CHECK(f.g.find_node(f.color) == nullptr && f.g.tiers.empty());
    JAGE_CHECK(std::none_of(f.g.flow.begin(), f.g.flow.end(), [&](const FlowEdge& e) { return e.to_node == f.init || e.from_node == f.init; }));
    // a setting change drops the ports it removes, with their edges
    Fire h;
    JAGE_CHECK(set_setting(h.g, h.color, "random", Value("uniform"), error));
    JAGE_CHECK(connect(h.g, PortRef{h.noise, "noise"}, PortRef{h.color, "max"}, error));
    JAGE_CHECK(set_setting(h.g, h.color, "random", Value("off"), error));
    JAGE_CHECK(h.g.input_edge(h.color, "max") == nullptr);
    // a value equal to the port default is not stored
    JAGE_CHECK(set_input(h.g, h.rate, "rate", parse(R"({"value": [10]})"), error));
    JAGE_CHECK(h.g.find_node(h.rate)->inputs.empty());
    // blocks move within and across contexts that take them
    std::string pos;
    JAGE_CHECK(add_block(h.g, h.init, "PositionSphere", 0, Value(), pos, error));
    JAGE_CHECK(h.g.find_context(h.init)->blocks.front() == pos);
    JAGE_CHECK(move_block(h.g, pos, h.update, -1, error));
    JAGE_CHECK(h.g.find_context(h.update)->blocks.back() == pos);
    // a batch is one edit: all its operations or none
    Value result;
    JAGE_CHECK(apply_edit(h.g, parse(R"({"op": "batch", "ops": [{"op": "add_node", "kind": "Add"}, {"op": "add_node", "kind": "Sine"}]})"), result, error));
    JAGE_CHECK(result.find("results")->as_array().size() == 2);
    JAGE_CHECK(edit_ops().size() == 26);
}

JAGE_TEST(graph, from_json_names_the_first_problem) {
    Fire f;
    const std::string good = f.g.write();
    struct Case { std::string from, to, reason; };
    const Case cases[] = {
        {"\"version\": 4", "\"version\": 7", "version 7, and this engine"},
        {"\"version\": 4", "\"version\": 0", "does not exist"},
        {"\"format\": \"jage-vfxgraph\"", "\"format\": \"jage-shadergraph\"", "not a jage-vfxgraph document"},
        {"\"id\": \"" + f.rate + "\"", "\"id\": \"" + f.spawn + "\"", "duplicate node id"},
        {"\"kind\": \"Gravity\"", "\"kind\": \"Spawn\"", "is not a block"},
        {"\"blend\": \"additive\"", "\"blend\": \"glow\"", "setting blend: one of"},
        {"\"capacity\": 2048", "\"capacity\": 2048.5", "an integer"},
        {"\"type\": \"float\"", "\"type\": \"double\"", "unknown type 'double'"},
    };
    for (const Case& c : cases) {
        std::string text = good;
        const std::size_t at = text.find(c.from);
        if (at == std::string::npos) std::printf("    not in the document: %s\n", c.from.c_str());
        JAGE_CHECK(at != std::string::npos);
        if (at == std::string::npos) continue;
        text.replace(at, c.from.size(), c.to);
        Graph g;
        std::string error;
        JAGE_CHECK(!read_graph(text, g, error));
        JAGE_CHECK(error.find(c.reason) != std::string::npos);
    }
    for (const char* ref : {"../tex.png", "/abs/tex.png", "C:/tex.png", "a\\b.png", "a//b.png"}) JAGE_CHECK(!asset_reference_valid(ref));
    for (const char* ref : {"0123456789abcdef", "textures/smoke.png"}) JAGE_CHECK(asset_reference_valid(ref));
}

JAGE_TEST(graph, unknown_kinds_stay_in_the_document_and_are_reported) {
    Fire f;
    Value v = f.g.to_json();
    Object unknown;
    unknown.emplace_back("id", Value("u1"));
    unknown.emplace_back("kind", Value("UnityThing"));
    unknown.emplace_back("settings", Value(Object{{"mode", Value("x")}}));
    unknown.emplace_back("inputs", Value(Object{{"strength", parse(R"({"value": [1, 2]})")}}));
    v.find("nodes")->as_array().emplace_back(std::move(unknown));
    for (Value& c : v.find("contexts")->as_array())
        if (c.find("node")->as_string() == f.update) c.find("blocks")->as_array().emplace_back("u1");
    Graph g;
    std::string error;
    JAGE_CHECK(g.from_json(v, error));
    Graph again;
    JAGE_CHECK(read_graph(g.write(), again, error) && again.write() == g.write());
    const std::vector<Issue> issues = validate(g);
    JAGE_CHECK(has_errors(issues));
    JAGE_CHECK(std::any_of(issues.begin(), issues.end(), [](const Issue& i) { return i.kind == IssueKind::Unsupported && i.node == "u1"; }));
    JAGE_CHECK(!has_errors(validate(f.g)));
}

JAGE_TEST(graph, validate_names_nodes_without_a_cpu_form_on_rows_without_the_gpu_path) {
    Fire f;
    std::string error, sample;
    JAGE_CHECK(add_node(f.g, "SampleTexture2D", 0, 0, Value(), sample, error));
    auto no_cpu = [&](std::string_view profile) {
        ValidateOptions o;
        o.profile = profile;
        const auto issues = validate(f.g, o);
        return std::count_if(issues.begin(), issues.end(), [&](const Issue& i) { return i.kind == IssueKind::NoCpuForm && i.node == sample; });
    };
    JAGE_CHECK(no_cpu("mobile") == 1 && no_cpu("web") == 1);
    JAGE_CHECK(no_cpu("desktop") == 0 && no_cpu("low") == 0);
    // a mismatched edge read from a file is an error by node
    Value v = f.g.to_json();
    Array& edges = v.find("edges")->as_array();
    edges.push_back(parse(R"({"from": [")" + f.noise + R"(", "noise"], "to": [")" + f.curve + R"(", "curve"]})"));
    Graph g;
    JAGE_CHECK(g.from_json(v, error));
    const auto mismatch = validate(g);
    JAGE_CHECK(std::any_of(mismatch.begin(), mismatch.end(), [&](const Issue& i) { return i.kind == IssueKind::Error && i.node == f.curve && i.message.find("takes curve") != std::string::npos; }));
    JAGE_CHECK(set_setting(f.g, f.color, "attribute", Value("alive"), error));
    JAGE_CHECK(!has_errors(validate(f.g)));
    JAGE_CHECK(set_setting(f.g, f.color, "attribute", Value("spawnCount"), error));
    const auto issues = validate(f.g);
    JAGE_CHECK(std::any_of(issues.begin(), issues.end(), [&](const Issue& i) { return i.node == f.color && i.message.find("read only") != std::string::npos; }));
}

JAGE_TEST(graph, sub_graphs_resolve_their_ports_through_the_resolver) {
    Graph sub = new_graph("glow", GraphKind::Operator);
    std::string error, id, out;
    JAGE_CHECK(add_property(sub, "float", "Strength", id, error));
    JAGE_CHECK(add_property(sub, "color", "Tint", id, error));
    JAGE_CHECK(add_node(sub, "SubgraphOutput", 0, 0, parse(R"({"outputs": "glow:color;falloff:float"})"), out, error));
    JAGE_CHECK(!add_context(sub, "Spawn", 0, 0, Value(), id, error));
    Fire f;
    std::string node;
    JAGE_CHECK(add_node(f.g, "Subgraph", 0, 0, parse(R"({"graph": "subgraphs/glow.vfxsubgraph.json"})"), node, error));
    const SubgraphResolver resolve = [&](std::string_view ref) { return ref == "subgraphs/glow.vfxsubgraph.json" ? &sub : nullptr; };
    NodePorts ports;
    JAGE_CHECK(node_ports(f.g, *f.g.find_node(node), ports, error, &resolve));
    JAGE_CHECK(ports.inputs.size() == 2 && ports.inputs[1].type == PortType::Color);
    JAGE_CHECK(ports.outputs.size() == 2 && ports.outputs[0].type == PortType::Color && ports.outputs[1].name == "falloff");
    ValidateOptions o;
    JAGE_CHECK(!has_errors(validate(f.g)));
    o.subgraphs = &resolve;
    JAGE_CHECK(!has_errors(validate(f.g, o)));
    const SubgraphResolver none = [](std::string_view) -> const Graph* { return nullptr; };
    o.subgraphs = &none;
    JAGE_CHECK(has_errors(validate(f.g, o)));
    Graph blocks = new_graph("burst", GraphKind::Block);
    JAGE_CHECK(blocks.contexts.size() == 1);
    std::string b;
    JAGE_CHECK(add_block(blocks, blocks.contexts[0].node, "Gravity", -1, Value(), b, error));
    Graph back;
    JAGE_CHECK(read_graph(blocks.write(), back, error) && back.write() == blocks.write());
}

namespace {
bool reads_back(const Graph& g) {
    const std::string bytes = g.write();
    Graph back;
    std::string error;
    return read_graph(bytes, back, error) && back.write() == bytes;
}
}  // namespace

// bug: a negative flow slot and a negative field were accepted and wrote files that did not read back
JAGE_TEST(graph, accepted_edits_always_read_back) {
    Fire f;
    std::string error;
    const std::string before = f.g.write();
    JAGE_CHECK(!connect_flow(f.g, f.spawn, -1, f.init, 0, error));
    JAGE_CHECK(!connect(f.g, PortRef{f.prop_node, "value"}, PortRef{f.noise, "frequency", -7}, error));
    JAGE_CHECK(f.g.write() == before);
    // one whole edge or one edge per field into an input, never both
    JAGE_CHECK(connect(f.g, PortRef{f.noise, "noise"}, PortRef{f.color, "value", 0}, error) && reads_back(f.g));
    JAGE_CHECK(connect(f.g, PortRef{f.noise, "noise"}, PortRef{f.color, "value", 2}, error) && reads_back(f.g));
    JAGE_CHECK(connect(f.g, PortRef{f.noise, "derivatives"}, PortRef{f.color, "value"}, error) && reads_back(f.g));
    JAGE_CHECK(f.g.input_edge(f.color, "value", 0) == nullptr && f.g.input_edge(f.color, "value") != nullptr);
    JAGE_CHECK(connect(f.g, PortRef{f.noise, "noise"}, PortRef{f.color, "value", 1}, error) && reads_back(f.g));
    JAGE_CHECK(f.g.input_edge(f.color, "value") == nullptr && f.g.input_edge(f.color, "value", 1) != nullptr);
    // random edit sequences: every accepted edit leaves a document that reads back to its bytes
    std::uint32_t state = 12345;
    auto next = [&](std::uint32_t n) { state = state * 1664525u + 1013904223u; return n == 0 ? 0u : (state >> 8) % n; };
    const auto kinds = node_kinds();
    int accepted = 0, total = 0;
    for (int step = 0; step < 3000; ++step) {
        Graph& g = f.g;
        if (g.nodes.empty()) break;
        const Node& a = g.nodes[next(static_cast<std::uint32_t>(g.nodes.size()))];
        const Node& b = g.nodes[next(static_cast<std::uint32_t>(g.nodes.size()))];
        const std::string aid = a.id, bid = b.id;
        NodePorts pa, pb;
        std::string why;
        const bool ra = node_ports(g, a, pa, why), rb = node_ports(g, b, pb, why);
        std::string id;
        bool ok = false;
        switch (next(10)) {
            case 0: {
                const NodeKind& k = kinds[next(static_cast<std::uint32_t>(kinds.size()))];
                ok = k.node_class == NodeClass::Operator && k.kind != "Property" ? add_node(g, k.kind, static_cast<float>(next(500)), 0, Value(), id, error)
                   : k.node_class == NodeClass::Context ? add_context(g, k.kind, 0, 0, Value(), id, error)
                   : add_block(g, aid, k.kind, -1, Value(), id, error);
                break;
            }
            case 1: case 2:
                if (ra && rb && !pa.outputs.empty() && !pb.inputs.empty()) {
                    const PortRef from{aid, pa.outputs[next(static_cast<std::uint32_t>(pa.outputs.size()))].key, static_cast<int>(next(5)) - 1};
                    const PortRef to{bid, pb.inputs[next(static_cast<std::uint32_t>(pb.inputs.size()))].key, static_cast<int>(next(5)) - 1};
                    ok = connect(g, from, to, error);
                }
                break;
            case 3: {
                const int from = static_cast<int>(next(3)) - 1, to = static_cast<int>(next(3)) - 1;
                ok = connect_flow(g, aid, from, bid, to, error);
                break;
            }
            case 4: {
                const NodeKind* k = find_kind(a.kind);
                if (k != nullptr && !k->settings.empty()) {
                    const SettingSpec& s = k->settings[next(static_cast<std::uint32_t>(k->settings.size()))];
                    const Value v = !s.choices.empty() ? Value(s.choices[next(static_cast<std::uint32_t>(s.choices.size()))]) : s.value;
                    ok = set_setting(g, aid, s.name, v, error);
                }
                break;
            }
            case 5:
                if (ra && !pa.inputs.empty()) {
                    const PortSpec& p = pa.inputs[next(static_cast<std::uint32_t>(pa.inputs.size()))];
                    ok = set_input(g, aid, p.key, next(2) == 0 ? Value() : port_value_json(p.value), error);
                }
                break;
            case 6: if (next(4) == 0) ok = remove_node(g, aid, error); break;
            case 7: { std::vector<std::string> made; const std::string ids[] = {aid}; ok = duplicate(g, ids, 10, 10, made, error); break; }
            case 8: ok = move_block(g, aid, bid, -1, error); break;
            default: { const std::string ids[] = {aid, bid}; ok = move_nodes(g, ids, 1.5f, -2.25f, error); break; }
        }
        ++total;
        if (!ok) continue;
        ++accepted;
        if (!reads_back(g)) { JAGE_CHECK(false); break; }
    }
    JAGE_CHECK(accepted > 300 && total == 3000);
}

// bug: a setting that inserts a port moved stored inputs and edges onto another port
JAGE_TEST(graph, setting_changes_keep_inputs_and_edges_on_their_port) {
    Fire f;
    std::string error, block;
    JAGE_CHECK(add_block(f.g, f.init, "AttributeFromCurve", -1, parse(R"({"composition": "blend"})"), block, error));
    JAGE_CHECK(set_input(f.g, block, "blend", parse(R"({"value": [0.7]})"), error));
    JAGE_CHECK(set_setting(f.g, block, "sample", Value("by_speed"), error));
    JAGE_CHECK(f.g.find_node(block)->inputs.at("blend").numbers[0] == 0.7);
    JAGE_CHECK(f.g.find_node(block)->inputs.count("speed_range") == 0);
    JAGE_CHECK(set_setting(f.g, f.color, "composition", Value("blend"), error));
    JAGE_CHECK(connect(f.g, PortRef{f.mul, "out"}, PortRef{f.color, "blend"}, error));
    JAGE_CHECK(set_setting(f.g, f.color, "random", Value("uniform"), error));
    JAGE_CHECK(f.g.input_edge(f.color, "blend") != nullptr && f.g.input_edge(f.color, "max") == nullptr);
    JAGE_CHECK(f.g.find_node(f.color)->inputs.count("value") == 0);
    JAGE_CHECK(reads_back(f.g));
}

// bug: sub-graph nodes could not be wired through the edit operations
JAGE_TEST(graph, sub_graph_nodes_wire_through_the_edit_operations) {
    Graph glow = new_graph("glow", GraphKind::Operator), dim = new_graph("dim", GraphKind::Operator);
    std::string error, id, out;
    JAGE_CHECK(add_property(glow, "float", "Strength", id, error));
    JAGE_CHECK(add_node(glow, "SubgraphOutput", 0, 0, parse(R"({"outputs": "glow:float"})"), out, error));
    JAGE_CHECK(add_property(dim, "color", "Tint", id, error));
    const SubgraphResolver resolve = [&](std::string_view ref) -> const Graph* { return ref == "glow.vfxsubgraph.json" ? &glow : ref == "dim.vfxsubgraph.json" ? &dim : nullptr; };
    Fire f;
    std::string node;
    JAGE_CHECK(add_node(f.g, "Subgraph", 0, 0, parse(R"({"graph": "glow.vfxsubgraph.json"})"), node, error));
    JAGE_CHECK(connect(f.g, PortRef{f.mul, "out"}, PortRef{node, "p1"}, error, &resolve));
    JAGE_CHECK(connect(f.g, PortRef{node, "glow"}, PortRef{f.noise, "octaves"}, error, &resolve));
    JAGE_CHECK(set_input(f.g, node, "p1", parse(R"({"value": [2]})"), error, &resolve));
    JAGE_CHECK(!connect(f.g, PortRef{f.mul, "out"}, PortRef{node, "p1"}, error));
    JAGE_CHECK(set_setting(f.g, node, "graph", Value("dim.vfxsubgraph.json"), error, &resolve));
    JAGE_CHECK(f.g.input_edge(node, "p1") != nullptr && f.g.find_node(node)->inputs.empty());
    JAGE_CHECK(std::none_of(f.g.edges.begin(), f.g.edges.end(), [&](const Edge& e) { return e.from.node == node; }));
    JAGE_CHECK(reads_back(f.g));
}

// bug: a comma locale read "0.1" as 0 and cut every non-integer number of a document and of the library defaults
JAGE_TEST(graph, numbers_read_alike_in_a_comma_locale) {
    const Fire f;
    const std::string bytes = f.g.write();
    const char* comma = nullptr;
    for (const char* name : {"de_DE.UTF-8", "de_DE.utf8", "de_DE", "fr_FR.UTF-8"})
        if (std::setlocale(LC_NUMERIC, name) != nullptr) { comma = name; break; }
    const bool shortest = canonical_number(static_cast<double>(0.1f)) == 0.1;
    Graph back;
    std::string error;
    const bool same = read_graph(bytes, back, error) && back.write() == bytes;
    const NodeKind* sphere = find_kind("PositionSphere");
    const bool defaults = find_port(sphere->inputs, "thickness")->value.numbers[0] == 0.1;
    std::setlocale(LC_NUMERIC, "C");
    JAGE_CHECK(shortest && same && defaults);
    if (comma == nullptr) std::printf("graph.numbers_read_alike_in_a_comma_locale: no comma locale on this machine, checked in C\n");
}

// bug: a context of an unknown kind made the whole document unreadable
JAGE_TEST(graph, unknown_context_kinds_stay_and_are_reported) {
    Fire f;
    std::string error;
    JAGE_CHECK(set_tier(f.g, "low", f.quad, "enabled", Value(false), error));
    std::string text = f.g.write();
    const std::string from = "\"id\": \"" + f.quad + "\",\n      \"kind\": \"OutputQuad\"";
    JAGE_CHECK(text.find(from) != std::string::npos);
    text.replace(text.find(from), from.size(), "\"id\": \"" + f.quad + "\",\n      \"kind\": \"OutputDecal\"");
    Graph g;
    JAGE_CHECK(read_graph(text, g, error));
    JAGE_CHECK(g.write() == text);
    const auto issues = validate(g);
    JAGE_CHECK(std::any_of(issues.begin(), issues.end(), [&](const Issue& i) { return i.kind == IssueKind::Unsupported && i.node == f.quad; }));
}

JAGE_TEST(graph, property_ids_win_over_names_and_unknown_keys_are_refused) {
    Graph g = new_graph("p");
    std::string error, p1, p2, node;
    JAGE_CHECK(add_property(g, "float", "Speed", p1, error));
    JAGE_CHECK(!add_property(g, "float", p1, p2, error));
    JAGE_CHECK(add_property(g, "float", "Size", p2, error));
    JAGE_CHECK(add_node(g, "Property", 0, 0, Value(Object{{"property", Value(p2)}}), node, error));
    JAGE_CHECK(set_property(g, p2, "category", Value("Look"), error) && g.properties[1].category == "Look" && g.properties[0].category.empty());
    JAGE_CHECK(move_property(g, p2, 0, error) && g.properties[0].id == p2);
    for (const std::string& bad : {std::string(R"({"format": "jage-vfxgraph", "version": 1, "edge": []})"),
                                    std::string(R"({"format": "jage-vfxgraph", "version": 1, "nodes": [{"id": "n1", "kind": "Add", "colour": 1}]})"),
                                    std::string(R"({"format": "jage-vfxgraph", "version": 1, "nodes": [{"id": "n1", "kind": "Add", "inputs": {"a": {"value": [1], "unit": "m"}}}]})")}) {
        Graph r;
        JAGE_CHECK(!read_graph(bad, r, error) && error.find("unknown key") != std::string::npos);
    }
    // one spelling per value: a vector3 takes three numbers, a curve at least one key
    Fire f;
    JAGE_CHECK(!set_input(f.g, f.color, "value", parse(R"({"value": [1]})"), error));
    JAGE_CHECK(!set_input(f.g, f.curve, "curve", parse(R"({"curve": []})"), error));
}

JAGE_TEST(graph, copy_paste_duplicate_and_batch_references) {
    Fire f;
    std::string error;
    Value fragment;
    const std::string pick[] = {f.update, f.prop_node, f.mul};
    JAGE_CHECK(copy_nodes(f.g, pick, fragment, error));
    std::vector<std::string> ids;
    JAGE_CHECK(paste(f.g, fragment, 50, 0, {}, ids, error));
    JAGE_CHECK(ids.size() == 4 && f.g.find_node(ids[0])->kind == "Update" && f.g.find_context(ids[0])->blocks.size() == 1);
    JAGE_CHECK(f.g.input_edge(ids[3], "a") != nullptr && f.g.input_edge(ids[3], "a")->from.node == ids[2]);
    JAGE_CHECK(reads_back(f.g));
    // a property the target lacks refuses the paste by name
    Graph other = new_graph("other");
    JAGE_CHECK(!paste(other, fragment, 0, 0, {}, ids, error) && error.find("named Flow") != std::string::npos);
    // a loose block goes back into its context
    const std::string one[] = {f.gravity};
    std::vector<std::string> made;
    JAGE_CHECK(duplicate(f.g, one, 0, 0, made, error) && f.g.context_of(made[0])->node == f.update);
    // a batch names what its earlier operations made
    Value result;
    JAGE_CHECK(apply_edit(f.g, parse(R"({"op": "batch", "ops": [
        {"op": "add_node", "kind": "Add"},
        {"op": "add_node", "kind": "Sine"},
        {"op": "connect", "from": ["$0", "out"], "to": ["$1", "x"]},
        {"op": "duplicate", "nodes": ["$0", "$1"], "dx": 10},
        {"op": "connect", "from": ["$3.0", "out"], "to": ["$1", "x"]}]})"), result, error));
    const Array& r = result.find("results")->as_array();
    JAGE_CHECK(f.g.input_edge(r[1].find("id")->as_string(), "x")->from.node == r[3].find("ids")->as_array()[0].as_string());
    JAGE_CHECK(!apply_edit(f.g, parse(R"({"op": "batch", "ops": [{"op": "connect", "from": ["$4", "out"], "to": ["n1", "x"]}]})"), result, error));
}

JAGE_TEST(graph, validate_follows_operators_to_their_contexts_and_names_ports) {
    Fire f;
    std::string error, get, force;
    JAGE_CHECK(add_node(f.g, "GetAttribute", 0, 0, parse(R"({"attribute": "spawnCount"})"), get, error));
    JAGE_CHECK(add_block(f.g, f.update, "Force", -1, Value(), force, error));
    JAGE_CHECK(connect(f.g, PortRef{get, "value"}, PortRef{force, "drag"}, error));
    const auto issues = validate(f.g);
    JAGE_CHECK(std::any_of(issues.begin(), issues.end(), [&](const Issue& i) { return i.node == get && i.kind == IssueKind::Error && i.setting == "attribute"; }));
    Value v = f.g.to_json();
    v.find("edges")->as_array().push_back(parse(R"({"from": [")" + f.noise + R"(", "noise"], "to": [")" + f.curve + R"(", "curve"]})"));
    Graph g;
    JAGE_CHECK(g.from_json(v, error));
    const auto mismatch = validate(g);
    JAGE_CHECK(std::any_of(mismatch.begin(), mismatch.end(), [&](const Issue& i) { return i.node == f.curve && i.port == "curve"; }));
}

// A ShaderGraphProperty's value port takes the type its setting names and the reference's name; a reference no shader could name is
// refused; an output that names no material, and an OutputMesh that names no mesh, are warned at their node.
JAGE_TEST(graph, a_shader_graph_property_takes_its_type_and_its_output_is_warned_without_a_material) {
    Fire f;
    std::string block, error;
    JAGE_CHECK(add_block(f.g, f.quad, "ShaderGraphProperty", -1, parse(R"({"reference": "_Glow", "type": "vector3"})"), block, error));
    NodePorts ports;
    JAGE_CHECK(node_ports(f.g, *f.g.find_node(block), ports, error) && ports.inputs.size() == 1 && ports.outputs.empty());
    JAGE_CHECK(ports.inputs[0].key == "value" && ports.inputs[0].name == "_Glow" && ports.inputs[0].type == PortType::Vector3);
    JAGE_CHECK(set_setting(f.g, block, "type", parse(R"("color")"), error) && node_ports(f.g, *f.g.find_node(block), ports, error) && ports.inputs[0].type == PortType::Color);
    JAGE_CHECK(set_setting(f.g, block, "type", parse(R"("texture2d")"), error) && node_ports(f.g, *f.g.find_node(block), ports, error) && ports.inputs[0].type == PortType::Texture2D);
    for (const char* bad : {R"("")", R"("2Glow")", R"("_Gl ow")"}) JAGE_CHECK(!set_setting(f.g, block, "reference", parse(bad), error) && f.g.find_node(block)->setting("reference") == "_Glow");
    const auto unnamed = validate(f.g);
    JAGE_CHECK(std::any_of(unnamed.begin(), unnamed.end(), [&](const Issue& i) { return i.node == block && i.kind == IssueKind::Warning && i.message.find("names no material") != std::string::npos; }));
    JAGE_CHECK(set_setting(f.g, f.quad, "material", parse(R"("0000000000007147")"), error));
    const auto named = validate(f.g);
    JAGE_CHECK(std::none_of(named.begin(), named.end(), [&](const Issue& i) { return i.node == block; }));
    std::string mesh;
    JAGE_CHECK(add_context(f.g, "OutputMesh", 1, 3, Value(), mesh, error) && connect_flow(f.g, f.update, 0, mesh, 0, error));
    const auto meshless = validate(f.g);
    JAGE_CHECK(std::any_of(meshless.begin(), meshless.end(), [&](const Issue& i) { return i.node == mesh && i.setting == "mesh" && i.kind == IssueKind::Warning; }));
}

// Bugs: validate warned at every ShaderGraphProperty of a block sub-graph, whose context names no material, and said nothing when a
// second block of one output set the same reference.
JAGE_TEST(graph, a_shader_graph_property_is_warned_in_outputs_only_and_once_per_reference) {
    Graph blocks = new_graph("glow", GraphKind::Block);
    std::string sub, error;
    JAGE_CHECK(add_block(blocks, blocks.contexts[0].node, "ShaderGraphProperty", -1, parse(R"({"reference": "_Glow", "type": "float"})"), sub, error));
    const auto in_blocks = validate(blocks);
    JAGE_CHECK(std::none_of(in_blocks.begin(), in_blocks.end(), [&](const Issue& i) { return i.node == sub; }));
    Fire f;
    std::string first, second;
    JAGE_CHECK(set_setting(f.g, f.quad, "material", parse(R"("0000000000007147")"), error));
    JAGE_CHECK(add_block(f.g, f.quad, "ShaderGraphProperty", -1, parse(R"({"reference": "_Glow", "type": "float"})"), first, error));
    JAGE_CHECK(add_block(f.g, f.quad, "ShaderGraphProperty", -1, parse(R"({"reference": "_Glow", "type": "color"})"), second, error));
    const auto twice = validate(f.g);
    JAGE_CHECK(std::none_of(twice.begin(), twice.end(), [&](const Issue& i) { return i.node == first; }));
    JAGE_CHECK(std::any_of(twice.begin(), twice.end(), [&](const Issue& i) { return i.node == second && i.kind == IssueKind::Warning && i.message.find("replaces it") != std::string::npos; }));
}

// a change of the library changes every stored effect: it is a version step, and this pin fails first
JAGE_TEST(graph, library_is_pinned) {
    const std::string bytes = jage::core::json::write(library_json());
    const std::uint64_t h = jage::core::fnv1a64(bytes);
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(h));
    if (std::string(text) != "c6cc59b2ed8538ba") std::printf("graph.library_is_pinned: library hash %s\n", text);
    JAGE_CHECK(std::string(text) == "c6cc59b2ed8538ba");
}

// OutputMesh rejects six_way shading on both the node and a tier override (meshes carry no guaranteed quad tangent frame).
JAGE_TEST(graph, output_mesh_rejects_six_way_shading) {
    Graph g = new_graph("mesh-six-way");
    std::string init, out, error;
    JAGE_CHECK(add_context(g, "Initialize", 0, 0, Value(), init, error));
    JAGE_CHECK(add_context(g, "OutputMesh", 0, 200, Value(), out, error));
    JAGE_CHECK(connect_flow(g, init, 0, out, 0, error));
    JAGE_CHECK(!set_setting(g, out, "shading", Value("six_way"), error));
    JAGE_CHECK(error.find("six_way requires a quad or strip output") != std::string::npos);
    JAGE_CHECK(!set_tier(g, "low", out, "shading", Value("six_way"), error));
    JAGE_CHECK(error.find("six_way requires a quad or strip output") != std::string::npos);
}
