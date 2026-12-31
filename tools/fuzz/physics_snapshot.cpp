// The physics section of a world snapshot (manual 35, "Snapshots"): the input is the PHYS section beside the world section of the parser
// tests' scene; the restore refuses it, applies it or restores cold, and the world steps on either way.
#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/snapshot.hpp"
#include "snapshot_cases.hpp"

namespace e = jage::ecs;
namespace p = jage::physics;

namespace {

void build(e::World& w) {
    std::string error;
    JAGE_FUZZ_REQUIRE(p::cases::build_scene(w, error));
}

std::vector<std::uint8_t> world_section(const e::World& w) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_FUZZ_REQUIRE(e::capture_world(w, bytes, error));
    return bytes;
}

int run(std::span<const std::uint8_t> input) {
    e::World w;
    build(w);
    std::vector<e::SnapshotSection> sections;
    sections.push_back(e::SnapshotSection{e::kWorldSection, e::kWorldSectionVersion, world_section(w)});
    sections.push_back(e::SnapshotSection{p::kSnapshotSection, p::kSnapshotSectionVersion, std::vector<std::uint8_t>(input.begin(), input.end())});
    std::string error;
    const std::shared_ptr<const e::Snapshot> snapshot = e::Snapshot::open(e::build_snapshot(sections), error);
    JAGE_FUZZ_REQUIRE(snapshot != nullptr);
    const std::uint64_t before = p::state_hash(w);
    if (!e::restore(w, *snapshot, error)) JAGE_FUZZ_REQUIRE(p::state_hash(w) == before);
    for (int s = 0; s < 3; ++s) p::step(w, 1.0f / 60);
    p::release(w);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    e::World w;
    build(w);
    std::vector<std::uint8_t> bytes;
    std::string error;
    std::vector<jage::fuzz::Bytes> out;
    if (e::capture(w, bytes, error)) {
        const std::shared_ptr<const e::Snapshot> snapshot = e::Snapshot::open(std::move(bytes), error);
        if (snapshot != nullptr) {
            const std::span<const std::uint8_t> phys = snapshot->section(p::kSnapshotSection);
            out.emplace_back(phys.begin(), phys.end());
            for (std::size_t d = 0; d < static_cast<std::size_t>(p::cases::Damage::Count); ++d) {
                std::vector<std::uint8_t> bad = p::cases::damaged(phys, static_cast<p::cases::Damage>(d));
                JAGE_FUZZ_REQUIRE(!bad.empty() && !std::equal(bad.begin(), bad.end(), phys.begin(), phys.end()));
                out.push_back(std::move(bad));
            }
        }
    }
    p::release(w);
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(physics_snapshot, run, seeds);
