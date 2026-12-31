// The VFX graph document and its edit operations: the input's first line is a document, every further line one operation.
#include <string>

#include "fuzz.hpp"
#include "jage/core/json.hpp"
#include "jage/vfx/graph.hpp"
#include "jage/vfx/graph_tools.hpp"

namespace {

bool round_trips(const jage::vfx::graph::Graph& g) {
    const std::string bytes = g.write();
    jage::vfx::graph::Graph again;
    std::string error;
    return jage::vfx::graph::read_graph(bytes, again, error) && again.write() == bytes;
}

int run(std::span<const std::uint8_t> input) {
    const std::string text(reinterpret_cast<const char*>(input.data()), input.size());
    const std::size_t line = text.find('\n');
    jage::vfx::graph::Graph graph;
    std::string error;
    if (!jage::vfx::graph::read_graph(text.substr(0, line), graph, error)) return 0;
    (void)jage::vfx::graph::validate(graph);
    (void)jage::vfx::graph::systems(graph);
    if (!round_trips(graph)) return 1;
    std::size_t at = line;
    for (int ops = 0; at != std::string::npos && ops < 64; ++ops) {
        const std::size_t end = text.find('\n', at + 1);
        jage::core::json::Value op;
        jage::core::json::ParseError pe;
        if (!jage::core::json::parse(text.substr(at + 1, end == std::string::npos ? std::string::npos : end - at - 1), op, pe)) { at = end; continue; }
        jage::core::json::Value result;
        if (jage::vfx::graph::apply_edit(graph, op, result, error) && !round_trips(graph)) return 1;
        at = end;
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    using jage::core::json::Value;
    namespace vg = jage::vfx::graph;
    std::vector<jage::fuzz::Bytes> out;
    out.push_back(jage::fuzz::bytes_of(jage::core::json::write_line(vg::new_graph("empty").to_json())));
    out.push_back(jage::fuzz::bytes_of(jage::core::json::write_line(vg::new_graph("blocks", vg::GraphKind::Block).to_json())));
    vg::Graph g = vg::new_graph("sparks");
    std::string error, spawn, init, update, quad, id, gpu, child, out2, trig, add;
    const Value none;
    if (vg::add_context(g, "Spawn", 0, 0, none, spawn, error) && vg::add_context(g, "Initialize", 0, 1, none, init, error) && vg::add_context(g, "Update", 0, 2, none, update, error) &&
        vg::add_context(g, "OutputQuad", 0, 3, none, quad, error) && vg::connect_flow(g, spawn, 0, init, 0, error) && vg::connect_flow(g, init, 0, update, 0, error) &&
        vg::connect_flow(g, update, 0, quad, 0, error) && vg::add_block(g, spawn, "ConstantRate", -1, none, id, error) && vg::add_block(g, init, "PositionSphere", -1, none, id, error) &&
        vg::add_block(g, init, "AttributeFromCurve", -1, none, id, error) && vg::add_block(g, update, "Turbulence", -1, none, id, error) &&
        vg::add_block(g, update, "TriggerEventOnDie", -1, none, trig, error) && vg::add_context(g, "GPUEvent", 1, 0, none, gpu, error) && vg::add_context(g, "Initialize", 1, 1, none, child, error) &&
        vg::add_context(g, "OutputQuad", 1, 2, none, out2, error) && vg::connect_flow(g, trig, 0, gpu, 0, error) && vg::connect_flow(g, gpu, 0, child, 0, error) &&
        vg::connect_flow(g, child, 0, out2, 0, error) && vg::add_property(g, "gradient", "Heat", id, error) && vg::set_tier(g, "low", child, "enabled", Value(false), error) &&
        vg::add_node(g, "Add", -1, 0, none, add, error)) {
        std::string ops = jage::core::json::write_line(g.to_json());
        ops += R"({"op": "connect", "from": [")" + add + R"(", "out"], "to": [")" + child + R"(", "max_lifetime"]})" "\n";
        ops += R"({"op": "connect_flow", "from": [")" + spawn + R"(", 0], "to": [")" + child + R"(", 0]})" "\n";
        ops += R"({"op": "duplicate", "nodes": [")" + update + R"("], "dx": 5})" "\n";
        ops += R"({"op": "batch", "ops": [{"op": "add_node", "kind": "Sine"}, {"op": "connect", "from": [")" + add + R"(", "out"], "to": ["$0", "x"]}]})" "\n";
        out.push_back(jage::fuzz::bytes_of(ops));
    }
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(vfx_graph, run, seeds);
