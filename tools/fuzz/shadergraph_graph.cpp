// The shader graph file: the input is written into the harness's folder and load_graph reads it back; a graph that loads writes and loads again.
#include <string>

#include "fuzz.hpp"
#include "jage/platform/file.hpp"
#include "jage/shadergraph/graph.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    const std::string path = jage::platform::join(jage::fuzz::scratch_directory("shadergraph_graph"), "graph.jagegraph");
    if (!jage::platform::write_file(path, input)) return 0;
    jage::shadergraph::Graph graph;
    std::string error;
    if (!jage::shadergraph::load_graph(path, graph, error)) return 0;
    jage::shadergraph::Graph again;
    return again.from_json(graph.to_json(), error) ? 0 : 1;
}

std::vector<jage::fuzz::Bytes> seeds() { return {jage::fuzz::bytes_of(jage::shadergraph::Graph{}.write())}; }

}  // namespace

JAGE_FUZZ_HARNESS(shadergraph_graph, run, seeds);
