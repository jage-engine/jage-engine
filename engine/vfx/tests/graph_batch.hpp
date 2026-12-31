#pragma once
#include "jage/test/test.hpp"
#include "jage/vfx/graph_gpu.hpp"
#include "jage/vfx/vfx.hpp"
#include <cstdio>
#include <cstring>

namespace jage::vfx::test_graphs {

inline void check_batch(rhi::Device& dev, std::span<const graph::GpuProgram> programs,
                        std::span<const std::vector<GraphProbeFrame>> first, std::span<const GraphProbeResult> expected) {
    std::vector<std::vector<GraphProbeFrame>> inputs(first.begin(), first.end());
    for (const auto& timeline : first) {
        auto& next = inputs.emplace_back(timeline);
        for (auto& f : next) {
            f.seed += 19;
            if (programs.size() > 1 && f.spawn > 1) --f.spawn;
            if (f.sources.size() > 8) f.sources[8] = 0.875f;
            if (f.depth_width) f.depth_view_projection.m[12] += 1.0f;
        }
    }
    std::vector<GraphProbeResult> single(first.size()), both(inputs.size());
    std::string error;
    if (!run_graph_probes(dev, programs, std::span(inputs).subspan(first.size()), single, error) ||
        !run_graph_probes(dev, programs, inputs, both, error)) {
        std::printf("    batch probe failed %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }
    const auto equal = [](const std::vector<float>& a, const std::vector<float>& b) {
        return a.size() == b.size() && (a.empty() || !std::memcmp(a.data(), b.data(), a.size() * sizeof(float)));
    };
    for (std::size_t i = 0; i < both.size(); ++i) {
        const auto& ref = i < first.size() ? expected[i] : single[i - first.size()];
        JAGE_CHECK(equal(ref.state, both[i].state));
        JAGE_CHECK(equal(ref.records, both[i].records));
    }
}
}  // namespace jage::vfx::test_graphs
