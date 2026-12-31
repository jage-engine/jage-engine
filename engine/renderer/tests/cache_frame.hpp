#pragma once
#include <cstdio>

#include "jage/renderer/renderer.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/test/test.hpp"

namespace jage::renderer::test {

// Reject the graph after the renderer has declared its passes, or count the work in a frame at rest.
inline void cache_frame(Renderer& renderer, ecs::World& world, const RenderSettings& settings, bool reject) {
    auto& device = renderer.device();
    device.begin_frame();
    rendergraph::Graph graph(device);
    graph.begin();
    const auto color = renderer.render_frame(world, graph, settings);
    JAGE_CHECK(color.valid());
    graph.export_resource(color, rhi::ResourceState::ShaderRead);
    if (reject) {
        rendergraph::PassDesc bad;
        bad.name = "unwritten-read";
        bad.reads = {{graph.create_texture(graph.texture_desc(color)), rendergraph::Access::ShaderRead}};
        bad.side_effects = true;
        bad.execute = [](rendergraph::PassContext&) {};
        (void)graph.add_pass(std::move(bad));
    }
    const bool compiled = graph.compile();
    JAGE_CHECK(compiled == !reject);
    if (compiled) {
        graph.execute();
        int bakes = 0, clears = 0, copies = 0, blits = 0;
        for (const auto& pass : graph.frame_data().passes) {
            if (pass.culled) continue;
            if (pass.name == "sky-map") ++bakes;
            if (pass.name == "probe-atlas-clear") ++clears;
            if (pass.name == "probe-atlas-grow") ++copies;
            if (pass.name.starts_with("probe-atlas-blit-")) ++blits;
        }
        std::printf("    at rest: %d sky bakes, %d atlas clears, %d copies, %d blits\n", bakes, clears, copies, blits);
        JAGE_CHECK(bakes == 0 && clears == 0 && copies == 0 && blits == 0);
    }
    device.end_frame();
    device.wait_idle();
}

}  // namespace jage::renderer::test
