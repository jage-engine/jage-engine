#pragma once
#include <cstdint>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/geo.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/sim/sim.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::geo {

using scene::WorldPosition;
using scene::WorldSpace;

// Float positions are relative to `ecef` (level frame in Geodetic, engine axes in Flat).
struct WorldOrigin {
    schema::Vec3d ecef{6378137.0, 0, 0};
    schema::Vec3d frame_ecef{};         // the authored frame, written with ecef before the start; unset (0, 0, 0) is refused
    schema::EntityRef focus{};         // the entity the origin follows (own ship, camera); 0: fixed
    double shift_distance = 1000;      // metres; float resolution at 1 km is 61 micrometres
    std::uint64_t shifts = 0;          // how often the origin moved
    std::uint64_t shifted_at = 0;      // the base step of the last move
    schema::Vec3d request{};           // a host's target for the next step
    bool requested = false;
    WorldSpace space = WorldSpace::Geodetic;
};

void link_components() noexcept;  // keeps the registrations in static-library links

[[nodiscard]] core::geo::LocalFrame origin_frame(const WorldOrigin& o) noexcept;
[[nodiscard]] schema::Vec3 to_render(const core::geo::LocalFrame& origin, const core::Vec3d& ecef) noexcept;
[[nodiscard]] core::Quatd local_rotation(const core::geo::LocalFrame& origin, const WorldPosition& p) noexcept;
[[nodiscard]] WorldPosition from_geodetic(const core::geo::Geodetic& g, double heading_deg = 0) noexcept;  // heading clockwise from north
// A frame_ecef a world can anchor to: finite and not the centre of the Earth (manual 18, "The authored frame").
[[nodiscard]] bool authored_frame(const schema::Vec3d& frame_ecef) noexcept;
[[nodiscard]] core::geo::Geodetic geodetic(const WorldPosition& p) noexcept;
// Main-thread origin rebase without stepping Simulation (manual 26, "Development annotations"); false without an authored frame.
[[nodiscard]] bool rebase_origin_immediate(ecs::World& world, const core::Vec3d& target_ecef);

struct OriginShift {
    std::uint64_t step = 0;
    // true: a restored or forked snapshot changed the origin; its transforms already match it
    bool restored = false;
    WorldSpace space = WorldSpace::Geodetic;
    core::geo::LocalFrame from, to;
    [[nodiscard]] core::Vec3d map(const core::Vec3d& old_local) const noexcept;       // a position
    [[nodiscard]] core::Vec3d map_direction(const core::Vec3d& old_local) const noexcept;
    [[nodiscard]] core::Quatd rotation() const noexcept;                               // old axes into new axes
    // column-major float matrix of `map`: m[col * 4 + row]
    void matrix(float out[16]) const noexcept;
};
using OriginListener = void (*)(const OriginShift& shift, void* user);

constexpr std::string_view kFloatingOriginHost = "geo-floating-origin";

// The object must outlive the Simulation's runs.
class FloatingOrigin {
public:
    FloatingOrigin(sim::Simulation& sim, const core::Vec3d& start = core::Vec3d{6378137.0, 0, 0}, double shift_distance = 1000, WorldSpace space = WorldSpace::Geodetic);
    [[nodiscard]] static std::unique_ptr<FloatingOrigin> flat(sim::Simulation& sim, const core::Vec3d& start = core::Vec3d{0.0, 0.0, 0.0}, double shift_distance = 1000);
    ~FloatingOrigin();
    FloatingOrigin(const FloatingOrigin&) = delete;
    FloatingOrigin& operator=(const FloatingOrigin&) = delete;

    [[nodiscard]] bool valid() const noexcept { return ok_; }  // false when a system was refused (error in error())
    [[nodiscard]] const std::string& error() const noexcept JAGE_LIFETIMEBOUND { return error_; }
    [[nodiscard]] ecs::World& world() noexcept { return world_; }
    [[nodiscard]] ecs::Entity entity() const;
    [[nodiscard]] WorldOrigin state() const;
    [[nodiscard]] WorldSpace space() const noexcept { return space_; }
    [[nodiscard]] core::geo::LocalFrame frame() const;
    // Between steps, main thread; a direct write of WorldOrigin::ecef needs sync_transforms().
    void request(const core::Vec3d& ecef);
    void set_focus(ecs::Entity e);
    void set_shift_distance(double metres);
    std::uint32_t add_listener(OriginListener fn, void* user);
    void remove_listener(std::uint32_t id);
    void sync_transforms();

private:
    static void origin_system(ecs::World& w, const sim::Tick& t, void* user);
    static void transform_system(ecs::World& w, ecs::ChunkView& v, const sim::Tick& t, void* user);
    void write_chunk(ecs::ChunkView& v) const;
    static void stamp(ecs::World& w, ecs::Entity e);

    sim::Simulation& sim_;
    ecs::World& world_;
    std::unique_ptr<ecs::Query> origins_, positioned_, loose_;  // loose_: roots without a WorldPosition, carried rigidly by a move
    struct Listener { std::uint32_t id; OriginListener fn; void* user; };
    std::vector<Listener> listeners_;
    std::uint32_t next_listener_ = 1;
    // prepared by geo-origin for geo-transforms of the same step (values the main thread prepares before a phase)
    core::geo::LocalFrame frame_;
    core::Vec3d origin_ecef_{};
    WorldSpace space_ = WorldSpace::Geodetic;
    core::Vec3d announced_{};  // the origin the listeners were last told about (host state: compared with the world each step)
    std::uint64_t restores_ = 0;  // the world's snapshot restores seen: a changed origin without one was written by hand
    std::uint64_t shifts_ = 0;    // the WorldOrigin's shifts seen: a changed origin with more of them was moved, and mapped, outside a step
    bool have_origin_ = false;
    bool ok_ = true;
    std::string error_;
};

// Karney's GeodTest.dat format (zenodo 32156); errors in metres, degrees at 111319.49 m per degree.
struct TestSetResult {
    std::size_t lines = 0;
    double inverse_distance = 0, inverse_azimuth = 0, direct = 0, direct_back = 0;
    std::size_t worst_line = 0;  // 1-based line of the largest of the four
    std::string error;           // a malformed line
    [[nodiscard]] double worst() const noexcept;
};
[[nodiscard]] TestSetResult run_test_set(std::string_view text);
[[nodiscard]] bool read_test_set(std::string_view path, std::string& text, std::string& error);

struct OriginProbeResult {
    std::uint64_t steps = 0;
    double separation = 0;          // metres between the ships
    double far_error_fixed = 0;     // first half: worst |float Transform - exact position| of the far ship, metres
    double far_error_floating = 0;  // second half, after the shift
    double camera_relative = 0;     // second half: worst error of the far ship relative to the camera, as the view sees it
    double step_error = 0;          // second half: worst error of the float per-step motion against the exact 1 mm steps
    double rotation_error = 0;      // second half: worst angle between the float rotation and the exact one, radians
    std::uint64_t shifts = 0;
    std::uint64_t shift_step = 0;
    std::uint64_t listener_calls = 0;
    bool simulation_identical = false;  // equals the runs without a floating origin and with other shifts
    [[nodiscard]] bool passed() const noexcept;
};
[[nodiscard]] OriginProbeResult measure_floating_origin(std::uint64_t steps = 600, double separation = 200000, bool flat = false);
void link_ships_scenario() noexcept;

}  // namespace jage::geo

JAGE_SCHEMA_TRAITS_NAMED(jage::geo::WorldOrigin, "WorldOrigin");

JAGE_FP_STRICT_END
