#pragma once
// The CSG runtime's tables as records for the snapshot section (body.cpp, brush.cpp, snapshot.cpp).
#include <cstdint>
#include <memory>
#include <vector>

#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"

namespace jage::csg::detail {

// One job's operations with the projection of its cut faces and the body's world frame at that time.
struct Run {
    std::uint32_t operations = 0;
    CutFaces cut{};
    Mat4d to_world{};
};
[[nodiscard]] bool same(const Run& a, const Run& b) noexcept;

// A CsgBody's result by what made it: the log's first `applied` operations in `runs`, then one build of mesh and collider.
struct BodyRecord {
    std::uint64_t entity = 0;
    bool has_source = false, emptied = false;
    CsgShape source{};
    CsgUvLayout source_layout = CsgUvLayout::Legacy;
    std::vector<CsgOperation> log;    // in sequence order from 1; the body of each is the entity
    std::uint32_t applied = 0;
    std::vector<Run> runs;            // their operations add up to `applied`
    std::vector<CsgOperation> held;   // past a gap, by sequence
    CsgColliderMode mode = CsgColliderMode::Exact;
    float smoothing_angle = -1;
    std::shared_ptr<const ColliderShapes> kept;  // Keep or a body that was reset: the collider of an earlier result
};
// A combine with a result; `carried` its collider when its brushes changed since.
struct CombineRecord {
    std::uint64_t entity = 0, built = 0;
    bool failed = false;
    std::shared_ptr<const ColliderShapes> carried;
};

[[nodiscard]] bool has_components(ecs::World& world);  // a CsgBody or a CsgCombine
[[nodiscard]] std::vector<BodyRecord> body_records(ecs::World& world);
[[nodiscard]] std::vector<BodyEvent> pending_events(ecs::World& world);
[[nodiscard]] std::vector<CombineRecord> combine_records(ecs::World& world);
[[nodiscard]] std::shared_ptr<const ColliderShapes> shared_combine_collider(ecs::World& world, ecs::Entity combine);
// The tables as recorded: a result that is still the recorded one stays, another is made again and waited for, one of no record goes.
void restore_bodies(ecs::World& world, std::vector<BodyRecord> records, std::vector<BodyEvent> events);
void restore_combines(ecs::World& world, const std::vector<CombineRecord>& records);

// The version of a collider: a hash of its mode and arrays, never 0.
[[nodiscard]] std::uint64_t content_of(const ColliderShapes& collider) noexcept;
[[nodiscard]] bool finite(const CsgShape& shape) noexcept;
[[nodiscard]] bool finite(const CsgPose& pose) noexcept;

void register_snapshot();

}  // namespace jage::csg::detail
