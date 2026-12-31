// source: own, manual 15 "Cluster list buffers"
#pragma once
#include <cstdint>
#include <span>

#include "jage/renderer/reflection_probes.hpp"

namespace jage::renderer {

// What cluster_cull.slang reads, as the camera block and the record buffers hold it.
struct ClusterInputs {
    const float* view = nullptr;        // the camera block's view, column-major
    const float* projection = nullptr;  // its projection, column-major
    float viewport[4] = {};             // width, height, near, far
    float cluster[4] = {};              // x, y, z counts, w the temporal pad
    float position[3] = {};             // the camera's position
    std::uint32_t main_light = 0;       // record index + 1, 0 none
    std::span<const float> lights;      // 16 floats a light (LightData)
    std::uint32_t light_count = 0;
    std::span<const GpuReflectionProbe> probes;
    std::uint32_t probe_count = 0;
    bool rotation = false;
    std::uint32_t light_limit = 0;      // the push word: the cap, bit 31 additional lights Disabled
    bool share_pass = false;
    bool fold = false;                  // csFold rather than csMain
};

// cluster_cull.slang's lists for clusters [first, end) on the CPU: the same words into the light lists (kClusterStride a cluster)
// and the probe lists (kMaxVisibleReflectionProbes + 1 a cluster).
void cluster_lists_cpu(const ClusterInputs& in, std::span<std::uint32_t> light_lists, std::span<std::uint32_t> probe_lists, std::uint32_t first, std::uint32_t end) noexcept;

}  // namespace jage::renderer
