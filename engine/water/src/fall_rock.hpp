#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/water/fall.hpp"

// How a drawn fall meets the rock (manual 37, "Waterfalls"): the static colliders behind it as a face, and the ways of its water down that face.
namespace jage::water::detail {

// The rock's surface in the fall's own frame: metres across, metres below the edge, metres out along the fall's way.
struct RockFace {
    static constexpr float kNone = -1e6f;  // no rock there
    double left = 0, step = 0.5, drop = 0.4;
    std::uint32_t columns = 0, rows = 0;
    std::vector<float> out;
    std::uint64_t key = 0;
    [[nodiscard]] double at(double across, double down) const noexcept;
};

// Asks the physics world for the face a few rays a frame, once more every few seconds for rock that streams in or moves, and at once for
// a fall whose way has changed; the face it has stays until the next is whole.
class RockScan {
public:
    static constexpr std::uint32_t kRays = 192, kRest = 240;  // a frame, and frames between two scans
    // The newest whole face, null until one is read or without a static collider; each place as far out as the rock round it.
    const RockFace* read(const ecs::World& world, const Fall& fall);

private:
    RockFace now_, next_;
    std::uint64_t way_ = 0;
    std::uint32_t row_ = 0, column_ = 0, rest_ = 0;
    bool any_ = false, whole_ = false, again_ = false;  // again_: its way changed under the running scan
};

// A place where water strikes a ledge: metres across, below the edge and out, and how fast it strikes.
struct Ledge { double across = 0, down = 0, out = 0, hit = 0; };

// Where the water of one layer goes that leaves the edge `across` metres from its middle.
struct WaterWay {
    struct Step { double seconds = 0, across = 0, down = 0, out = 0, v_across = 0, v_down = 0, v_out = 0, torn = 0; bool air = true; };  // torn: by the rock, beyond what its thickness does
    std::vector<Step> steps;
};
struct WaterStart {
    double across = 0, down = 0, launch = 0, aside = 0;  // metres from the edge's middle and below it, metres a second over it and to the side
    double fans = 0;                                     // metres a second squared the air it tears through spreads it to the side
    double clings = 0;                                   // 1 for water that stays on the rock, 0 for water that bounces off it
    bool drops = false;                                  // single drops once the sheet has come apart: the air holds them back
};
[[nodiscard]] WaterWay water_way(const Fall& fall, const RockFace& face, const WaterStart& start, double closed, std::uint64_t seed, std::vector<Ledge>* struck);
// Metres below the edge the sheet of a fall has come apart at, by its thickness there; the fastest its drops of three millimetres fall.
[[nodiscard]] double whole_until(const Fall& fall) noexcept;
inline constexpr double kDropSpeed = 9;
// The strongest places of all that was struck, apart from each other.
[[nodiscard]] std::array<Ledge, 4> strongest(const std::vector<Ledge>& struck);

}  // namespace jage::water::detail
