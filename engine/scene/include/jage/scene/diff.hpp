#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/scene/document.hpp"

namespace jage::scene {

// Semantic diff per entity, component and property, matched by stable id, over two documents or two git refs.
struct Change {
    enum Kind : std::uint8_t { EntityAdded, EntityRemoved, Renamed, Reparented, ComponentAdded, ComponentRemoved, PropertyChanged, SingletonChanged, OverrideChanged, ComponentReordered } kind;
    std::string entity;     // resolved name (new name for renames)
    std::uint64_t stable = 0;
    std::string component, field;
    core::json::Value before, after;
};
[[nodiscard]] std::vector<Change> diff(const Document& before, const Document& after);
[[nodiscard]] std::string format_diff(std::span<const Change> changes);
// Loads the scene directory `scene_path` (relative to the repository root) at a git ref into `out`.
[[nodiscard]] bool load_from_git(std::string_view repo, std::string_view ref, std::string_view scene_path, Document& out, std::string& error);

}  // namespace jage::scene
