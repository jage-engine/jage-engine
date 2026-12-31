#pragma once
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/package.hpp"
#include "jage/streaming/residency.hpp"

// The streaming harnesses' seeds: a 2 x 2 world of 64 m cells with terrain, a start region behind teleporters and a vegetation layer,
// generated into the harness's scratch folder and indexed with the engine's own builder.
namespace jage::fuzz::streaming_seeds {

// The seed world as the pack builder holds it: the build result whose terrain block a unit's slot points into, its index and grid.
struct World {
    scene::Project project;
    streaming::BuildResult built;
    streaming::WorldIndex index;
    scene::WorldGrid grid;
};

inline bool world(std::string_view harness, World& w) {
    physics::link_physics_components();
    streaming::link_streaming_components();
    const std::string folder = platform::join(scratch_directory(harness), "world");
    (void)platform::remove_directory(folder);
    scene::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = scene::Distribution{4, 4, 4, 4, 13};
    spec.colliders = scene::Distribution{2, 2, 2, 2, 7};
    spec.terrain = 5;
    spec.start_region = "start";
    spec.teleporters = 1;
    spec.vegetation = 2;
    scene::WorldReport report;
    std::string error;
    if (!scene::generate_synthetic_world(folder, spec, report, error) || !w.project.open(folder, error) || !streaming::build_world_index(w.project, "world", {}, w.built, error) ||
        !streaming::WorldIndex::parse(w.built.bytes, w.index, error)) {
        std::fprintf(stderr, "%.*s: the seed world does not build: %s\n", static_cast<int>(harness.size()), harness.data(), error.c_str());
        return false;
    }
    w.grid = streaming::index_grid(w.index);
    return true;
}

// Every present unit baked through its unit slot as the pack builder bakes it (terrain block and apron included); empty, with the
// reason on stderr, when one refuses: a seed set that lost a chunk no longer covers the reader.
template <typename Bake>
std::vector<Bytes> packages(std::string_view harness, const World& w, Bake&& bake) {
    std::vector<Bytes> out;
    std::uint32_t terrain = 0;
    for (std::uint32_t k = 0; k < w.index.unit_count(); ++k) {
        if (!w.index.unit_present(k)) continue;
        const streaming::ChunkSlot slot = streaming::unit_slot(w.index, k, w.grid, w.built);
        if (slot.terrain != nullptr) ++terrain;
        Bytes bytes;
        std::vector<scene::Issue> issues;
        std::string dir, why;
        if (!w.project.scene_path("world/" + w.index.unit_name(k), "", dir, why) || !bake(dir, slot, bytes, issues)) {
            std::fprintf(stderr, "%.*s: unit %s does not bake: %s\n", static_cast<int>(harness.size()), harness.data(), w.index.unit_name(k).c_str(), issues.empty() ? "no issue" : issues.front().text().c_str());
            return {};
        }
        out.push_back(std::move(bytes));
    }
    if (out.size() < 4 || terrain == 0) {
        std::fprintf(stderr, "%.*s: the seed world gave %zu packages, %u of them with terrain\n", static_cast<int>(harness.size()), harness.data(), out.size(), terrain);
        return {};
    }
    return out;
}

// Bytes on 16 bytes, as a package read gives them.
inline std::vector<std::uint8_t> aligned(std::span<const std::uint8_t> input) { return std::vector<std::uint8_t>(input.begin(), input.end()); }

}  // namespace jage::fuzz::streaming_seeds
