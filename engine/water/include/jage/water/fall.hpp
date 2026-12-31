#pragma once
#include <cstdint>
#include <memory>
#include <vector>

#include "jage/spline/spline.hpp"
#include "jage/water/water.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
// Waterfalls (manual 37): where a river's spline drops steeply its water leaves the edge and falls; the drawn fall, the
// sampler, the audio and the scripts read this one answer.
namespace jage::water {

// Beside a river whose falls somebody sets; without it a fall has these values.
struct WaterFall {
    bool falls = true;                                         // off: the steep stretch stays the plain ribbon
    schema::Buffer<float, spline::kInlinePoints> water;        // per control point: gain on the water that goes over the edge; empty: 1
    schema::Buffer<float, spline::kInlinePoints> strands;      // per control point: 0 a closed sheet, 1 threads; empty: 0.5
    float foam = 1, spray = 1, mist = 1, wet = 1;              // gains; 0 off
    bool sound = false;                                        // the entity's AudioSource plays from the foot of its nearest fall
};
void link_fall_component() noexcept;

enum class FallPool : std::uint8_t { None = 0, River = 1, Lake = 2, Sea = 3 };
struct FallStep {
    double seconds = 0, distance = 0;  // since the edge; the river's arc length beside it
    core::Vec3d position{}, velocity{}, across{};
    double width = 0, loose = 0;       // metres across; the seconds it has been in the air, forgotten soon after it is back on the rock
    bool air = false;
};
// One fall of a river, in world metres.
struct Fall {
    double lip = 0, foot = 0;                  // the river's arc lengths, in the spline's space
    core::Vec3d edge{}, landing{};             // the middle of the water where it leaves the river and where it arrives
    core::Vec3d along{}, across{};             // level and of length 1: the way over the edge, to its right
    core::Vec3d up{0, 1, 0};                   // the river's own, along which `height` is measured
    double width = 0, width_foot = 0, height = 0, seconds = 0;  // width_foot: the water's own where it lands
    double launch = 0, impact = 0;             // m/s over the edge and at the landing
    double discharge = 0;                      // m2/s: the water over each metre of the edge
    double strands = 0.5, terminal = 30;       // the fastest its clumps fall
    double breaks = 0;                         // metres of thickness at which the sheet comes apart: it thins as it gains speed
    double power = 0;                          // W the water brings down
    double foam = 0, spray = 0, mist = 0, wet = 0;  // the gains times how much the water brings down
    FallPool pool = FallPool::None;
    ecs::Entity pool_body{};                   // the lake or the ocean
    core::Vec3d drift{};                       // the river's own flow behind the landing; a lake's is asked for with pool_drift
    std::uint32_t lip_ring = 0, foot_ring = 0; // of RiverFalls::rings
    std::vector<FallStep> path;                // from the edge to the landing, ascending
    std::uint64_t way = 0;                     // of all its path hangs on but where water ends it: falls of one way differ from the landing on
    std::uint64_t seed = 0;                    // of its pattern: the river's entity and which of its edges it is, wherever they lie
};
struct RiverRing {
    spline::Frame frame;    // in the entity's space, the water's own level
    double speed = 0;       // m/s in the world
    bool ends = false;      // no surface from here to the next ring: the water is in the air
};
struct RiverFalls {
    std::vector<RiverRing> rings;
    std::vector<Fall> falls;
    std::uint64_t ribbon = 0;  // of the river's own surface: its rings, and each way until the sheet takes over
};
// Null for a river without a fall. Kept until something it hangs on changes; any thread between steps.
[[nodiscard]] std::shared_ptr<const RiverFalls> falls_of(ecs::World& world, ecs::Entity river);
// The flow of the water a fall lands in, m/s, as it is now: a lake whose flow changes makes no other fall.
[[nodiscard]] core::Vec3d pool_drift(const ecs::World& world, const Fall& fall);

// The river's frames where it has a surface: up to each edge and on from each foot, in the entity's space.
[[nodiscard]] std::vector<std::vector<spline::Frame>> river_stretches(const RiverFalls& falls);

// Where a fall sounds from for a listener: the nearest point of the line it lands on, and how loud (1 at a megawatt).
struct FallPlace { Vec3 position{}; float loudness = 0, height = 0; };
[[nodiscard]] FallPlace fall_place(const Fall& fall, Vec3 listener) noexcept;
// The nearest fall of a river; false without one.
[[nodiscard]] bool fall_place(ecs::World& world, ecs::Entity river, Vec3 listener, FallPlace& out);

}  // namespace jage::water
JAGE_SCHEMA_TRAITS_NAMED(jage::water::WaterFall, "WaterFall");
JAGE_FP_STRICT_END
