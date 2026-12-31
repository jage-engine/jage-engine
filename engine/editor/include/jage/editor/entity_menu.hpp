#pragma once
#include <array>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "jage/editor/menus.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/document.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/menu.hpp"

// The right button's menu on an entity, the same list in the Hierarchy and the Scene view (manual 14, "The entity menu").
namespace jage::editor {

struct EntityMenu {
    scene::LocalId id;                       // the entity the menu is for, selected already; invalid: the empty ground or list
    std::optional<std::array<float, 3>> at;  // the Scene view: the world point under the pointer, where a created object stands
    CommandChoice choose;                    // takes a command a person is asked a parameter for
    std::function<void()> rename;            // a name field in place; empty: `choose` asks for the name
    std::function<void(scene::LocalId made, bool child)> created;  // after Create Child and Create Empty
};
[[nodiscard]] std::vector<ui::MenuItem> entity_menu_items(Session& s, const EntityMenu& menu);

// The Scene view's menu at a window point of its canvas: picks as a click does, an entity already selected keeps the whole selection.
// `reading`: set while the document of a chunk under the point is read beside the frame, and the menu is empty until then.
[[nodiscard]] std::vector<ui::MenuItem> scene_menu_items(Session& s, const ui::Rect& canvas, float x, float y, const CommandChoice& choose, bool* reading = nullptr);

// The project's own materials an entity's mesh, greybox or carved body draws with, as paths below assets/; a model's and a package's cannot be edited.
[[nodiscard]] std::vector<std::string> editable_materials(Session& s, const scene::Entity& e);

}  // namespace jage::editor
