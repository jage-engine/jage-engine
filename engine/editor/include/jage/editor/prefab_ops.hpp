#pragma once
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/ui/menu.hpp"

// Prefab editor helpers shared by commands, menus, inspector and the hierarchy context menu.
namespace jage::editor {

[[nodiscard]] bool project_has_prefabs(const Session& s) noexcept;
[[nodiscard]] bool prefab_would_cycle(const Session& s, std::string_view owner_prefab_path,
                                      std::string_view candidate_prefab_path, std::string& chain);
struct PrefabOverrideItem {
    std::string path;
    std::string label;
    std::string component;
    std::string field;
    std::string summary;
    bool is_own_component = false;
};

[[nodiscard]] bool prefab_instance_has_overrides(const Session& s, const scene::Entity& entity);
[[nodiscard]] bool prefab_component_has_overrides(const Session& s, const scene::Entity& entity, std::string_view component);
[[nodiscard]] std::vector<PrefabOverrideItem> prefab_instance_overrides(const Session& s, const scene::Entity& entity);
[[nodiscard]] std::string prefab_command_refusal(const Session& s, std::string_view command);
[[nodiscard]] std::map<std::string, core::json::Value> prefab_effective_root_components(
    const Session& s, const scene::Entity& entity, std::map<std::string, core::json::Value>* baseline_out = nullptr);
// Whether the entity has the component, of its own or from its prefab.
[[nodiscard]] bool entity_has(const Session& s, const scene::Entity& entity, std::string_view type);
// The components that place an entity: its own without a prefab, else what the prefab, the instance and its overrides say, written into `room`.
[[nodiscard]] const std::map<std::string, core::json::Value>& placed_components(Session& s, const scene::Entity& entity, std::map<std::string, core::json::Value>& room);
// document_world_matrix with the places that instances take from their prefabs: what the editor asks for an object of an open scene.
[[nodiscard]] scene::Mat4 prefab_world_matrix(Session& s, const scene::Document& doc, scene::LocalId id);
// Appends what gives an entity this Transform: the component, and no override of an instance's old place over it.
void append_transform(std::vector<scene::Command>& batch, const scene::Entity& entity, core::json::Value transform);
[[nodiscard]] bool prefab_build_property_set_commands(const Session& s, scene::LocalId id, std::string_view type, std::string_view field,
                                                      const core::json::Value& value, std::vector<scene::Command>& out, std::string& error);
// The same for an instance of any open scene, Play or not: false when the component is the instance's own or its prefab has none.
[[nodiscard]] bool prefab_property_commands(const Session& s, const scene::Entity& entity, std::string_view type, std::string_view field,
                                            const core::json::Value& value, std::vector<scene::Command>& out, std::string& error);
[[nodiscard]] bool prefab_try_property_set(Session& s, scene::LocalId id, std::string_view type, std::string_view field,
                                           const core::json::Value& value, bool merge, CommandResult& out);
[[nodiscard]] std::vector<ui::MenuItem> prefab_hierarchy_menu_items(Session& s, scene::LocalId id, const CommandChoice& choose);

// A document of its own with the same entities, ids and next id.
[[nodiscard]] scene::Document clone_document(const scene::Document& src);
// What leads a prefab's files from one state of its document to another, for a file step over any number of prefabs.
struct PrefabFileChange {
    std::string name, path;  // the project's document entry
    std::vector<std::pair<scene::LocalId, std::vector<ValueChange>>> roots;  // per object file; empty: nothing differs
};
// Any thread: `before` is the document as its files hold it, `after` the same entities with other components, overrides or values.
[[nodiscard]] bool prefab_file_change(const platform::ResolvedRoot& root, const scene::Document& before, const scene::Document& after, PrefabFileChange& change, std::string& error);
// The change as part of a plan, with the open document of the prefab; one with unsaved edits refuses the step.
void plan_prefab_change(Session& s, FilePlan& plan, PrefabFileChange change);

}  // namespace jage::editor
