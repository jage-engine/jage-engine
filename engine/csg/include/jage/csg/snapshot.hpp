#pragma once
#include <cstdint>

#include "jage/csg/body.hpp"
#include "jage/ecs/section_bytes.hpp"
#include "jage/ecs/snapshot.hpp"

// CSG results in world snapshots (manual 34, "Snapshots"): a CsgBody's log and what it applied, and which combines had a result.
namespace jage::csg {

// ecs::capture and sim::capture add it for a world with a CsgBody or a CsgCombine; it comes back before physics' section.
constexpr std::uint32_t kSnapshotSection = ecs::snapshot_tag("CSGB");
constexpr std::uint32_t kSnapshotSectionVersion = 2;  // 2: the layout of a body's pictures; a version 1 section reads as Legacy

// A collider's arrays in a section; the reader gives it the version of its content and refuses a point that is not finite and an index beyond the vertices.
void write_collider(ecs::SectionWriter& out, const ColliderShapes& collider);
[[nodiscard]] bool read_collider(ecs::SectionReader& in, ColliderShapes& collider);

}  // namespace jage::csg
