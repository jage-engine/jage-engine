#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"

// Part composition (manual chapter 32, "Parts"): a shared skeleton dressed from a catalog at runtime; what a part covers hides
// what lies under it, and switching parts never touches the animator, so a walk keeps its phase.
namespace jage::animation {

struct PartMesh { std::string mesh, material; };  // asset ids (16 hex digits)
struct Part {
    std::string id, slot;
    std::vector<std::string> regions;  // the body regions the part is (a bare forearm, a sleeve)
    std::vector<std::string> covers;   // the regions it hides on the parts before it
    std::vector<PartMesh> meshes;
};
// `.parts.json` documents (format "jage-part-catalog").
struct PartCatalog {
    std::string name;
    std::vector<Part> parts;
    std::vector<std::string> defaults;  // what a character wears with no Appearance parts
    [[nodiscard]] const Part* find(std::string_view id) const noexcept JAGE_LIFETIMEBOUND;
};
[[nodiscard]] bool catalog_from_json(const core::json::Value& v, PartCatalog& out, std::string& error);
[[nodiscard]] core::json::Value catalog_to_json(const PartCatalog& c);
void register_catalog(std::uint64_t id, const PartCatalog& catalog);

// The parts a list applies: a later part replaces an earlier one of its slot and hides those whose regions it covers.
struct ResolvedPart { const Part* part = nullptr; bool visible = true; };
[[nodiscard]] std::vector<ResolvedPart> resolve_parts(const PartCatalog& catalog, std::span<const std::string> applied);

// Builds or updates the part entities of a character (children named "part:<id>/<n>" with a MeshRenderer and a SkinnedMesh
// posed by the character's animator); false when its catalog does not load.
bool assemble_appearance(ecs::World& world, ecs::Entity character, std::string& error);

}  // namespace jage::animation
