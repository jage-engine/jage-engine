#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/platform/stall_clock.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/residency.hpp"

// The ground a game's first step needs in a streamed world (manual 26, "The ground of the first step").
namespace jage::player {

inline constexpr double kStartGroundMetres = 30;      // around a source: its own chunk and those that begin within it
inline constexpr double kStartGroundIdleSeconds = 20;  // without any progress, then the start is stuck and missing neighbours hold it no longer

inline constexpr double kStartGroundSaysSeconds = 5;   // a longer hold says once what it waits for

enum class GroundState : std::uint8_t { Ready, Waiting, Failed };
struct StartGround {
    std::uint32_t needed = 0, active = 0;     // units of the chunks around the sources; `active`: their colliders are in the world
    std::vector<std::uint32_t> own, around;   // their colliders are not: the units under a source, the others
    std::vector<std::uint32_t> lost;          // units under a source that cannot be read, decoded or bound
    std::vector<std::uint32_t> picture;       // units of the cells around the sources whose rows are not in: nothing waits for them but a curtain
    [[nodiscard]] GroundState state() const noexcept { return !lost.empty() ? GroundState::Failed : own.empty() && around.empty() ? GroundState::Ready : GroundState::Waiting; }
};
// Of what the sources' activate rings bring in, not a unit without a package, of a layer that is off, or a failed neighbour. `pose`: where a
// host starts the play, a source's place, as a Transform has it. `bodies`: chunks_under_bodies, neighbours where a ring asks for them. No chunk at the start: ready.
[[nodiscard]] StartGround start_ground(const ecs::World& world, const streaming::Residency& residency, const streaming::WorldIndex& index, ecs::Query& sources, std::span<const std::uint32_t> bodies, const std::optional<schema::Vec3>& pose);
// The chunks under the characters and dynamic bodies of `world`, before its first chunk is in: those of the always loaded document.
[[nodiscard]] std::vector<std::uint32_t> chunks_under_bodies(ecs::World& world, const streaming::WorldIndex& index);
// Waiting: the chunks it waits for; Failed: the first one's name and reason; Ready: empty.
[[nodiscard]] std::string start_ground_text(const StartGround& ground, const streaming::Residency& residency, const streaming::WorldIndex& index);
[[nodiscard]] std::string start_ground_names(const std::vector<std::uint32_t>& units, const streaming::WorldIndex& index);  // the first four
// Metres in x and z from a point of the authored grid to a chunk: to its cell, or to what of its content reaches out of it.
[[nodiscard]] double start_ground_distance(const streaming::ChunkRecord& chunk, const streaming::GridLookup& grid, const schema::Vec3d& at) noexcept;
// How many cells around its own are looked at for it.
[[nodiscard]] std::int32_t start_ground_cells(double cell, std::int32_t activate_radius) noexcept;

// The time a start stands still: `progress` is any number that moves while something is read, bound, derived or activated.
class StartGroundClock {
public:
    [[nodiscard]] double idle_seconds(std::int64_t now_ns, std::uint64_t progress) noexcept;
    [[nodiscard]] bool stuck(std::int64_t now_ns, std::uint64_t progress) noexcept { return idle_seconds(now_ns, progress) >= kStartGroundIdleSeconds; }

private:
    platform::StallClock idle_{0, platform::StallClock::kFramePollNs};
    std::uint64_t progress_ = 0;
    bool begun_ = false;
};

}  // namespace jage::player
