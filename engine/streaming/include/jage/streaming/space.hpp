#pragma once
#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/streaming/convert.hpp"

JAGE_FP_STRICT_BEGIN

// The box of a graph chunk and what of its objects the box has to hold (manual 41, "The box of a graph chunk").
namespace jage::streaming {

// An object of a document: its position, and the box of its own mesh in world space when it has one.
struct Extent {
    scene::LocalId id;  // of the document; an instance's for what its prefab holds
    std::string name;
    double at[3]{};
    bool mesh = false;
    double min[3]{}, max[3]{};
};
// The box of the mesh of an entity of `doc` in the entity's space; false for one without a mesh or with one nobody knows.
using MeshBox = std::function<bool(const scene::Document& doc, const scene::Entity& entity, double min[3], double max[3])>;

// The placed objects at and below `of` (empty: the whole document). With `mesh`, an instance's inner objects are among them, through
// `load`. Left out: an object without a transform in its chain, and one a WorldPosition places on the Earth.
void extents(const scene::Document& doc, std::span<const scene::LocalId> of, PrefabSource& prefabs, const scene::PrefabLoader& load, const MeshBox& mesh, std::vector<Extent>& out);

// A box and the object that stands at each of its sides.
struct SpaceReach {
    bool any = false;
    double min[3]{}, max[3]{};
    std::string low[3], high[3];
    void add(const double lo[3], const double hi[3], std::string_view object);
};
[[nodiscard]] SpaceReach reach_of(std::span<const Extent> objects);  // of their positions
// Where `reach` leaves the box, in one line with the objects and the numbers; empty when it stays inside.
[[nodiscard]] std::string outside_text(const SpaceReach& reach, const double min[3], const double max[3]);

// The most a box grows by one step along an axis: twice its length, or this many metres more for a short one.
inline constexpr double kSpaceStep = 32;
// Free metres a box gets around what it grows for: whoever stands beside an object stands in its chunk.
inline constexpr double kSpaceMargin = 2;
// What of `objects` counts for a box, measured from the box as it is: an object's mesh, else its position, as long as the step allows it.
struct SpaceFit {
    SpaceReach held;                     // of what counts
    std::vector<std::size_t> away;  // objects of which not even the position counts
    std::vector<std::size_t> hulls; // objects whose mesh is too large to count
};
[[nodiscard]] SpaceFit space_fit(std::span<const Extent> objects, const double min[3], const double max[3]);

}  // namespace jage::streaming

JAGE_FP_STRICT_END
