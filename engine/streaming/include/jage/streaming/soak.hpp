#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/scene/project.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The residency soak (manual 41, "The soak"): sources walking and teleporting over a streamed world at a fixed tick rate.
namespace jage::streaming {

struct SoakOptions {
    std::uint32_t sources = 100;
    bool moving = false;
    std::uint64_t ticks = 18000;
    bool paced = true;                    // false: the ticks run back to back, which changes no transition
    double min_speed = 5, max_speed = 40; // m/s, spread evenly over the sources
    std::uint64_t teleport_ticks = 1800;  // each moving source teleports once in this many ticks; 0 never
    std::uint64_t turn_ticks = 150;       // a walking source picks a new heading this often
    std::uint64_t seed = 1;
    std::int64_t read_delay_ns = 0;       // the slow reader: every read waits this long first
    ResidencyProfile profile = ResidencyProfile::server();
    StreamingSource source;               // every source's radii, priority, target and linger
    struct Toggle { std::uint64_t tick = 0; std::uint32_t layer = 0; LayerState state = LayerState::Unloaded; };
    std::vector<Toggle> toggles;          // runtime layer changes, each before its tick's update
};

// A layer toggle: the tick every unit of the layer reached the state (Activated: each unit whose chunk's first layer is activated).
struct ToggleResult {
    std::uint64_t tick = 0, reached = 0;  // reached 0: not within the run
    std::uint32_t layer = 0, units = 0;   // the units that changed state on the way
    LayerState state = LayerState::Unloaded;
    std::int64_t toggle_cpu_ns = 0;       // streaming CPU of the toggle's tick
    std::int64_t max_cpu_ns = 0;          // the largest streaming CPU of a tick until it was reached
};

struct SoakResult {
    core::Sha256 sequence;
    std::uint64_t world_hash = 0;
    ResidencyCounters counters;
    Health health = Health::Ok;
    std::vector<std::int64_t> streaming_cpu_ns;  // update and commit per tick, thread CPU
    std::vector<std::int64_t> commit_cpu_ns;     // of it the commit, the activation's share
    std::vector<std::int64_t> frame_ns;          // the whole tick's work per tick, wall clock, the pacing sleep left out
    std::vector<std::int64_t> idle_cpu_ns;       // the ticks that found the residency settled and left it settled
    // a teleport's chunk activates at exactly t + L, unless it was active or already requested when the source arrived
    std::uint64_t teleports = 0, teleports_exact = 0, teleports_active = 0, teleports_requested = 0, teleports_off = 0;
    std::uint64_t held_ticks = 0;                // source ticks spent held at a failed chunk's border or waiting for a teleport's chunk
    // a graph world: teleports go into graph chunks or before a teleporter, which the source walks to and through (manual 41)
    std::uint64_t interior_visits = 0, portal_arrivals = 0, portal_arrivals_active = 0, portal_arrivals_held = 0;
    std::vector<std::int64_t> crossing_cpu_ns;   // streaming CPU of the ticks after a source went through a teleporter
    std::vector<std::int64_t> recompute_cpu_ns;  // streaming CPU of the ticks whose update computed the wanted set again
    std::vector<ToggleResult> toggles;
    std::vector<LateRecord> late;                // the residency's late log
    double seconds = 0;
};

// Runs the soak on the calling thread, which must be the job system's worker 0.
[[nodiscard]] bool run_soak(const WorldIndex& index, PackageReader reader, const SoakOptions& options, SoakResult& out, std::string& error);
// A world's server packages baked into memory with its version 5 index and verified reader.
struct MemoryWorld {
    std::vector<std::vector<std::uint8_t>> packages;  // by chunk, empty for an absent one
    std::vector<std::uint8_t> index;                  // version 5, the server target
    WorldIndex parsed;
    [[nodiscard]] PackageReader reader() noexcept;
};
// `far_terrain`, when one is given, takes the world's terrain.jagefar, nothing for a world without terrain.
[[nodiscard]] bool bake_memory_world(const scene::Project& project, std::string_view world, MemoryWorld& out, std::string& error, std::vector<std::uint8_t>* far_terrain = nullptr);
// The index again after `packages` changed: section 5 names the bytes as they are now.
[[nodiscard]] bool reindex_memory_world(MemoryWorld& world, std::string& error);

// frame,ms rows, as jage play and serve --frame-times write them.
[[nodiscard]] bool write_frame_times(const std::vector<std::int64_t>& frame_ns, const std::string& path);

}  // namespace jage::streaming

JAGE_FP_STRICT_END
