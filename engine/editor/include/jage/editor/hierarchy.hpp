#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/session.hpp"

// The Hierarchy's rows as plain data in display order: a head per open scene and streamed world, the entities below it (manual 14, "Open scenes").
namespace jage::editor {

struct HierarchyRow {
    enum class Kind : std::uint8_t { Scene, World, Entity };
    Kind kind = Kind::Entity;
    std::string document;  // the scene; a world's head names the world document
    scene::LocalId id;     // an entity's
    scene::LocalId parent;
    int depth = 0;
    std::string name;
    bool children = false, folded = false;
    bool active = false;    // of the active scene; a world's head: it holds that scene
    bool unsaved = false;   // a head: edits its file does not have
    bool enabled = true, selected = false, primary = false;  // an entity's
    bool ancestor = false;  // kept visible only as an ancestor of a search match
    bool prefab = false;
    std::string csg;        // "Combine", or a brush's operation
    std::size_t loaded = 0, units = 0;  // a world's head: its resident chunks and all of them
    [[nodiscard]] bool head() const noexcept { return kind != Kind::Entity; }
    // The row element's name: "scene-<document>", "row-<id>" in the active scene, "row-<document>:<id>" in another one (ids repeat between scenes).
    [[nodiscard]] std::string element() const { return head() ? "scene-" + document : active ? "row-" + id.str() : "row-" + document + ":" + id.str(); }
    [[nodiscard]] std::string fold_key() const { return head() ? "scene:" + document : document + ":" + id.str(); }
};

struct HierarchyHeadInfo {
    HierarchyRow::Kind kind = HierarchyRow::Kind::Scene;
    std::string document;
    std::string name;
    bool active = false;
    bool unsaved = false;
    std::size_t loaded = 0, units = 0;
};

// Compact trivially-copyable row for 50k+ entity virtual lists (zero heap strings per entity).
struct HierarchyFlatRow {
    scene::LocalId id;
    scene::LocalId parent;
    std::uint16_t doc_index = 0;
    std::uint16_t depth = 0;
    HierarchyRow::Kind kind = HierarchyRow::Kind::Entity;
    std::uint8_t flags = 0;  // 1: children, 2: folded, 4: enabled, 8: ancestor, 16: active
    [[nodiscard]] bool head() const noexcept { return kind != HierarchyRow::Kind::Entity; }
    [[nodiscard]] bool has_children() const noexcept { return (flags & 1u) != 0; }
    [[nodiscard]] bool folded() const noexcept { return (flags & 2u) != 0; }
    [[nodiscard]] bool enabled() const noexcept { return (flags & 4u) != 0; }
    [[nodiscard]] bool ancestor() const noexcept { return (flags & 8u) != 0; }
    [[nodiscard]] bool active() const noexcept { return (flags & 16u) != 0; }
    void set_folded(bool f) noexcept { flags = f ? static_cast<std::uint8_t>(flags | 2u) : static_cast<std::uint8_t>(flags & ~2u); }
};

struct HierarchyFlatList {
    std::vector<HierarchyHeadInfo> heads;
    std::vector<HierarchyFlatRow> rows;
};

// `view` is the panel's state: "collapsed" and "expanded" hold fold keys. The active scene starts open and the others folded, so the heads of
// the open scenes stay together. With a filter, case-insensitive matches and their ancestor parents show, folded or not.
[[nodiscard]] std::vector<HierarchyRow> hierarchy_rows(Session& s, const core::json::Value& view, std::string_view filter);
void hierarchy_flat_rows(Session& s, const core::json::Value& view, std::string_view filter, HierarchyFlatList& out);
[[nodiscard]] std::unordered_set<std::uint64_t> hierarchy_collapsed_ids(std::string_view document, const core::json::Value& view);
void hierarchy_subtree_rows(const OpenDocument& d, std::uint16_t doc_index, scene::LocalId root, std::uint16_t root_depth, bool root_enabled, bool active,
                            const std::unordered_set<std::uint64_t>& collapsed, std::vector<HierarchyFlatRow>& out);
// A world's resident chunks as its head shows them; false without a streamed world in the view.
[[nodiscard]] bool world_chunks(Session& s, std::size_t& loaded, std::size_t& units);
[[nodiscard]] std::string chunks_text(std::size_t loaded, std::size_t units);  // "12 of 240 chunks"

}  // namespace jage::editor
