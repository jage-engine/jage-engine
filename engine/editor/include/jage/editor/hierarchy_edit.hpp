#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/scene/document.hpp"
#include "jage/ui/element.hpp"
#include "jage/ui/menu.hpp"

// How a person edits the entities of the Hierarchy: selection, drag to reparent and reorder, rename in place, the context menu
// (manual 14, "Editing in the Hierarchy"). The panel builds the rows; attach gives a row its behaviour.
namespace jage::editor {

class Session;

// The given entities without those below another one of them, in the document's order.
[[nodiscard]] std::vector<scene::LocalId> topmost(const scene::Document& doc, const std::vector<scene::LocalId>& ids);

// Why entities of one open scene cannot move into another, empty when they can; what their references say comes with the move.
[[nodiscard]] std::string scene_move_refusal(Session& s, std::string_view from, std::string_view to);

// The entity hierarchy.reveal asked for last; the count moves with every call.
[[nodiscard]] std::uint64_t hierarchy_reveal(Session& s, scene::LocalId& id);
void reveal_for_rename(Session& s, scene::LocalId id);  // shows the entity's row with its name open for typing
[[nodiscard]] bool take_reveal_rename(Session& s);      // whether the last reveal asked for that, once

class HierarchyEdit {
public:
    struct Row {
        std::string id;              // the entity's local id
        std::string document;        // its scene; empty: the active one
        bool children = false, open = false;  // it has children, and they are shown
        float indent = 0;            // where its name starts, in points
    };
    std::function<void()> changed;                     // asks the panel to rebuild
    std::function<void(std::string_view, const core::json::Value&)> choose;  // takes a command the menu's person is asked a parameter for
    std::function<void(const std::string& id)> unfold;  // opens a row the pointer rests on during a drag
    std::function<bool(const std::string& id, bool open, bool branch)> fold;  // folds or unfolds a row, with `branch` all below it; false: it stands so already
    std::vector<std::string> order;                     // the ids of the shown rows of the active scene from top to bottom
    std::function<void(std::vector<scene::LocalId>&)> active_order;  // lazy order lookup avoiding per-frame 50k string copies

    void attach(Session& s, ui::Element& row, const Row& r);
    void attach_list(Session& s, ui::Element& list);  // keys, the empty space below the rows
    [[nodiscard]] const std::string& renaming() const noexcept { return renaming_; }  // the row that holds a name field now
    [[nodiscard]] bool name_waits() const noexcept { return focus_name_; }            // its field was not focused yet
    // The name field in place of a row's label; the panel calls it for the row renaming() names.
    void build_name_field(Session& s, ui::Element& row, std::string_view name);
    void focus_name_field(ui::Element& list);  // after a rebuild
    void rename(Session& s, const std::string& id);

private:
    void select(Session& s, const std::string& id, bool shift, bool ctrl);
    void activate(Session& s, const std::string& document);
    [[nodiscard]] std::vector<ui::MenuItem> menu(Session& s, const std::string& id);
    bool key(Session& s, const ui::KeyboardEvent& k);
    void drop(Session& s, const ui::DragEvent& e, const std::string& parent, const std::string& before);
    std::string renaming_, anchor_, name_, clicked_, clicked_document_;
    std::int64_t clicked_at_ = 0;
    bool focus_name_ = false;
};

}  // namespace jage::editor
