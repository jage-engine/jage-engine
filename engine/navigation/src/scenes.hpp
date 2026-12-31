// Reference geometry of the probes, the CLI and the tests (manual 47, "Reference scenes").
#pragma once
#include <string_view>
#include <vector>

#include "jage/navigation/navigation.hpp"

namespace jage::navigation::detail {

void add_quad(BakeTriangles& g, Vec3 a, Vec3 b, Vec3 c, Vec3 d, std::uint8_t area = kWalkableArea);
void add_box(BakeTriangles& g, Vec3 lo, Vec3 hi, std::uint8_t area = kWalkableArea);
// A slab rising from `lo` to `hi` along x at the given angle from the floor: a ramp of that slope.
void add_ramp(BakeTriangles& g, float x0, float z0, float z1, float length, float degrees);

// floor (64 m square), wall (a wall with a gap), steps (0.9 m and 1.0 m steps, 45 and 50 degree ramps), bridge (3 x 3 tiles, a deck over the
// ground and a block with two routes of equal cost round it), workload (the 16 cells of `jage physics bench`)
[[nodiscard]] bool reference_scene(std::string_view name, BakeTriangles& out);
[[nodiscard]] const std::vector<std::string_view>& reference_scenes();
// The tile set of a reference scene at the default settings, all its tiles baked.
[[nodiscard]] bool bake_reference(std::string_view name, TileSet& out, std::string& error);

// Agents walking between area-weighted points of a reference scene from a fixed stream, each given a new destination when it arrives or
// finds no path: the load test, the agents probe and `nav bench --agents`.
struct AgentRun {
    std::uint64_t hash = 0;          // ecs::world_hash after the last step
    std::uint32_t arrivals = 0, no_paths = 0;
    std::uint32_t states[7] = {};    // agents per NavAgentState after the last step
    double metres = 0;               // walked by every agent together
    std::vector<double> step_us;     // each step's wall time
};
[[nodiscard]] bool run_agents(std::string_view scene, std::uint32_t agents, std::uint32_t steps, AgentRun& out, std::string& error);

}  // namespace jage::navigation::detail
