#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>
#include <unordered_set>

#include "jage/core/json.hpp"
#include "jage/scene/document.hpp"
#include "jage/schema/types.hpp"

// The Scene view's helper wires (manual 14, "Helpers"): whose are drawn and which kinds, kept with the preferences of the project.
namespace jage::editor {

class Session;

enum class HelperKind : std::uint8_t { Colliders, Water, Zones, Splines, Ar, Chunks, Cells, Traversal };
struct HelperKindInfo { std::string_view id, title; bool on; };
inline constexpr std::array<HelperKindInfo, 8> kHelperKinds{{
    {"colliders", "Colliders", true}, {"water", "Water and Buoyancy", true}, {"zones", "Weather Zones", true}, {"splines", "Splines", true}, {"ar", "AR Routes", true}, {"chunks", "Chunk Outlines", false},
    {"cells", "Cells and Portals", true}, {"traversal", "Traversal Query", true}}};

inline constexpr std::array<bool, kHelperKinds.size()> kHelperDefaults = [] {
    std::array<bool, kHelperKinds.size()> on{};
    for (std::size_t i = 0; i < on.size(); ++i) on[i] = kHelperKinds[i].on;
    return on;
}();

enum class HelperShow : std::uint8_t { Selected, All, None };  // of the selected objects and their children, of every object, none
inline constexpr std::array<std::string_view, 3> kHelperShows{"selected", "all", "none"};

struct Helpers {
    HelperShow show = HelperShow::Selected;
    std::array<bool, kHelperKinds.size()> on = kHelperDefaults;
    std::uint64_t revision = 0;  // moves with every change
};

[[nodiscard]] bool helper_kind_on(const Session& s, HelperKind kind);  // the kind is on and not everything is off
// The kind's wires of this entity are drawn. A streamed world's chunk outlines belong to no entity: helper_kind_on.
[[nodiscard]] bool helper_shown(const Session& s, HelperKind kind, const scene::Document& doc, scene::LocalId id, const std::unordered_set<std::uint32_t>* selection = nullptr);
void set_helper_kind(Session& s, HelperKind kind, bool on);
[[nodiscard]] core::json::Value helpers_to_json(const Helpers& h);
void helpers_from_json(Helpers& h, const core::json::Value& v);

// The last traversal.query's probes as line pairs (manual 32, "Traversal"), drawn while the kind is on; null without one.
struct TraversalOverlay { std::vector<schema::Vec3> lines; bool refused = false; };
[[nodiscard]] const TraversalOverlay* traversal_overlay(Session& s);

}  // namespace jage::editor
