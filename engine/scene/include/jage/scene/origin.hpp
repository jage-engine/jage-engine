#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/core/geo.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Scene positions kept across steps or frames under a floating origin (manual 18, "Positions kept across steps").
namespace jage::scene {

// World coordinate-space helpers (manual 18, manual 27).
[[nodiscard]] WorldSpace world_space(const ecs::World& world) noexcept;
void set_world_space(ecs::World& world, WorldSpace space);
// The frame of local coordinates at an origin: level on the Earth in Geodetic, the world's own axes in Flat.
[[nodiscard]] core::geo::LocalFrame frame_at(WorldSpace space, const core::Vec3d& origin) noexcept;
// A frame_ecef a world can anchor to (manual 18, "The authored frame"): Flat worlds are authored in world coordinates.
[[nodiscard]] bool authored_frame(WorldSpace space, const core::Vec3d& frame_ecef) noexcept;
// The answer is kept per thread until the world gains or loses an archetype, so asking per body or per query is cheap.
[[nodiscard]] const SceneOrigin* find_scene_origin(const ecs::World& world) noexcept;
[[nodiscard]] std::uint64_t origin_searches() noexcept;  // how often this thread went over a world's archetypes for its origin or space
[[nodiscard]] schema::Vec3 to_local(const SceneOrigin& origin, const core::Vec3d& world_pos) noexcept;
[[nodiscard]] schema::Vec3 to_local(const core::geo::LocalFrame& level, const core::Vec3d& ecef) noexcept;  // Geodetic, with the origin's frame at hand
[[nodiscard]] schema::Quat to_local_rotation(const SceneOrigin& origin, const WorldPosition& wp) noexcept;
[[nodiscard]] core::Vec3d to_world(const SceneOrigin& origin, schema::Vec3 local_pos) noexcept;
[[nodiscard]] core::Vec3d to_world(const ecs::World& world, schema::Vec3 local_pos) noexcept;  // through its origin, unchanged without one
[[nodiscard]] core::Quatd to_world_rotation(const SceneOrigin& origin, const core::Vec3d& world_pos, schema::Quat local_rot) noexcept;
void sync_world_transforms(ecs::World& world);
// A pose or a direction of the Transform's frame in the world's coordinates and back, the same numbers without an origin: what a component
// keeps across steps, saves or sends, for the frame differs after an origin's move and between a server and its clients.
[[nodiscard]] WorldPosition to_world(const SceneOrigin* origin, schema::Vec3 position, schema::Quat rotation) noexcept;
[[nodiscard]] Transform to_local(const SceneOrigin* origin, const WorldPosition& at) noexcept;  // its scale is 1
[[nodiscard]] schema::Vec3 to_local(const ecs::World& world, const core::Vec3d& world_pos) noexcept;
[[nodiscard]] core::Vec3d to_world_direction(const ecs::World& world, schema::Vec3 local) noexcept;
[[nodiscard]] schema::Vec3 to_local_direction(const ecs::World& world, const core::Vec3d& direction) noexcept;

// A root's place in the world's coordinates: its WorldPosition, else its Transform through the origin; false when it has neither.
[[nodiscard]] bool root_place(const ecs::World& world, ecs::Entity root, WorldPosition& out) noexcept;
// Puts a root there, WorldPosition and Transform together: a Transform alone would be overwritten and never sent.
bool place_root(ecs::World& world, ecs::Entity root, const WorldPosition& at) noexcept;
// The same from a place its Transform would name; false and no change for a WorldPosition in a Geodetic world without an origin.
bool place_root_local(ecs::World& world, ecs::Entity root, schema::Vec3 position, schema::Quat rotation) noexcept;
// Where a body stands in the world's coordinates and a move to such a place that keeps its facing; a child's place is its Transform's.
[[nodiscard]] bool place_of(const ecs::World& world, ecs::Entity entity, schema::Vec3d& out) noexcept;
bool move_to(ecs::World& world, ecs::Entity entity, const schema::Vec3d& at) noexcept;
// The world place of a child whose root stands at a root_place: what its own WorldPosition reads while it is carried.
[[nodiscard]] bool carried_place(const ecs::World& world, ecs::Entity child, WorldPosition& out) noexcept;
// Where the origin of now has a place authored in the world's frame (manual 18, "The authored frame"); false, nothing written, where the two agree.
bool from_authored(const ecs::World& world, const core::Vec3d& authored, schema::Vec3& position, schema::Quat& rotation) noexcept;
// A root just made from authored content, moved there; `exact` is its authored position where the caller has it in doubles.
void place_authored(ecs::World& world, ecs::Entity root, const core::Vec3d* exact = nullptr) noexcept;
// A rigid map of a matrix in place: its basis turned, its translation at `to`.
void map_affine(AffineTransform& a, const core::geo::Mat3d& turn, const core::Vec3d& to) noexcept;
// A root's WorldPosition after a write to its Transform alone; what still reads the same keeps its doubles.
bool follow_transform(ecs::World& world, ecs::Entity root) noexcept;
// Before such a write, in a Flat or Geodetic world: the Transform its WorldPosition names, which a game may have moved since the last
// derivation.
void lead_transform(ecs::World& world, ecs::Entity root) noexcept;
// Both for rows of one chunk of roots, a bit each, in a kernel that writes Transform and WorldPosition and reads SceneOrigin.
void lead_transforms(const ecs::World& world, ecs::ChunkView& chunk, std::span<const std::uint64_t> rows) noexcept;
void follow_transforms(const ecs::World& world, ecs::ChunkView& chunk, std::span<const std::uint64_t> rows) noexcept;

// The frame a world's chunk grid, packages and zone bounds are authored in (manual 18, "The authored frame"): the world's own metres in
// Flat, the level frame of frame_ecef in Geodetic, whatever the origin did since. A lookup with a place in any other frame finds no chunk.
class GridFrame {
public:
    GridFrame() = default;
    explicit GridFrame(const ecs::World& world) noexcept { update(world); }
    void update(const ecs::World& world) noexcept;  // a compare while the origin stands
    [[nodiscard]] bool level() const noexcept { return level_; }  // of a Geodetic origin: from_world changes a place
    [[nodiscard]] core::Vec3d from_local(schema::Vec3 position) const noexcept;     // of a place a Transform names
    [[nodiscard]] core::Vec3d from_world(const core::Vec3d& place) const noexcept;  // of a WorldPosition's or a place_of
    [[nodiscard]] core::Vec3d to_world(const core::Vec3d& authored) const noexcept;
    [[nodiscard]] core::Quatd to_world_rotation(const core::Vec3d& place, schema::Quat authored) const noexcept;  // at that world place

private:
    bool level_ = false, moved_ = false;
    core::Vec3d ecef_{}, frame_{};
    core::geo::LocalFrame now_{}, authored_{};
};

// The rigid map of Transform coordinates from one origin's frame into another's.
struct OriginMap {
    WorldSpace space = WorldSpace::Geodetic;
    core::geo::Mat3d axes{};
    core::Vec3d offset{};
    core::Quatd turn{};
    [[nodiscard]] core::Vec3d point(const core::Vec3d& p) const noexcept;
    [[nodiscard]] schema::Vec3 point(schema::Vec3 p) const noexcept;
    [[nodiscard]] core::Vec3d before(const core::Vec3d& mapped) const noexcept;  // the point that maps there
    [[nodiscard]] schema::Vec3 direction(schema::Vec3 d) const noexcept;
    [[nodiscard]] schema::Quat rotation(schema::Quat q) const noexcept;
};
[[nodiscard]] OriginMap origin_map(WorldSpace space, const core::Vec3d& from, const core::Vec3d& to) noexcept;

// What a subsystem's components keep in Transform coordinates: its follower, registered once per process, maps them when the origin moves.
// Who moves the origin runs them right after the roots, and never after a restore: restored components stand in the restored frame.
using OriginFollower = void (*)(ecs::World& world, const OriginMap& map);
bool add_origin_follower(OriginFollower follower);
void run_origin_followers(ecs::World& world, const OriginMap& map);

// The same for ONE entity whose record is read under another origin than it was written under (manual 33, "Places in a record").
// A mapper maps and names ("Joint.anchor_b") the fields of the types the record wrote, without a map it only names; `child`: it had a parent.
using PlaceMapper = void (*)(ecs::World& world, ecs::Entity entity, std::span<const ecs::TypeId> written, bool child, const OriginMap* map, std::vector<std::string>& names);
bool add_place_mapper(PlaceMapper mapper);
void map_places(ecs::World& world, ecs::Entity entity, std::span<const ecs::TypeId> written, bool child, const OriginMap* map, std::vector<std::string>& names);

// A consumer's watch on the world's SceneOrigin: the origin its kept positions are in and the move since.
class OriginWatch {
public:
    explicit OriginWatch(ecs::World& world);
    ~OriginWatch();
    OriginWatch(const OriginWatch&) = delete;
    OriginWatch& operator=(const OriginWatch&) = delete;

    // True once when the origin moved since the last call: map() then takes positions kept before into the frame of now.
    [[nodiscard]] bool moved();
    [[nodiscard]] bool has_origin() const noexcept { return have_; }
    [[nodiscard]] core::Vec3d origin() const noexcept { return kept_; }
    [[nodiscard]] core::Vec3d frame_origin() const noexcept { return frame_; }
    // The last move came with a snapshot restore: components already hold the restored frame, only side tables map.
    [[nodiscard]] bool restored() const noexcept { return restored_; }
    [[nodiscard]] WorldSpace space() const noexcept { return space_; }
    [[nodiscard]] core::Vec3d map(const core::Vec3d& kept) const noexcept;
    [[nodiscard]] schema::Vec3 map(schema::Vec3 kept) const noexcept;
    [[nodiscard]] schema::Vec3 map_direction(schema::Vec3 kept) const noexcept;
    [[nodiscard]] schema::Quat map_rotation(schema::Quat kept) const noexcept;
    void map_matrix(float m[16]) const noexcept;  // a column-major world matrix

private:
    std::unique_ptr<ecs::Query> query_;
    core::Vec3d kept_{};
    core::Vec3d frame_{};
    WorldSpace space_ = WorldSpace::Geodetic;
    bool have_ = false, restored_ = false;
    const ecs::World* world_ = nullptr;
    std::uint64_t restores_ = 0;
    OriginMap map_;
};

}  // namespace jage::scene

JAGE_FP_STRICT_END
