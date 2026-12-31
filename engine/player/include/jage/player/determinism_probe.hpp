#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace jage::player {

// One determinism group result from --determinism-probe (1-worker and 4-worker hash parity).
struct DeterminismProbeEntry {
    std::string group;
    std::uint64_t hash = 0;
    bool ok = false;
    std::string error;
};

struct DeterminismProbeReport {
    bool ok = false;
    std::vector<DeterminismProbeEntry> entries;
};

// Runs the five determinism groups (physics, sim, ecs, geo, vfx) across 1 and 4 workers.
[[nodiscard]] DeterminismProbeReport run_determinism_probe();

// Runs the determinism probe, emits one diagnostic line per group, and returns 0 on match or 1 on mismatch.
[[nodiscard]] int emit_determinism_probe();

}  // namespace jage::player
