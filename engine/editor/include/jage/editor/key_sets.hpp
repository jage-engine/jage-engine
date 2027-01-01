#pragma once
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/registry.hpp"
#include "jage/ui/element.hpp"
#include "jage/ui/shortcut.hpp"

// Keys by place and by set (manual 14, "Key sets"): a place is empty for everywhere, a panel's id, or "<panel>/<mode>".
namespace jage::editor {

class Session;

// The keys of an editor command or a mouse action in one place: "N", "Ctrl+K", "Alt+Left Mouse", "S+Right Mouse"; empty: none there.
struct KeyBinding { std::string_view place, action, keys; };

// Keys a library gives its panels in the editor's own set.
struct PanelKeys { std::string_view name; std::span<const KeyBinding> keys; };
extern core::Registry<PanelKeys> panel_keys_registry;

// A set a person switches to. It names the keys that differ; the others are those of the editor's own set.
struct KeySet { std::string_view id, title, doc; std::span<const KeyBinding> keys; };
extern core::Registry<KeySet> key_set_registry;
inline constexpr std::string_view kEditorKeySet = "editor";

// What a mouse button does in a panel: the panel asks pointer_action at the press. `keys`: everywhere in the editor's own set, empty for none.
struct MouseAction { std::string_view id, title, category, keys, doc; };
extern core::Registry<MouseAction> mouse_action_registry;

// A mode a panel names in Panel::key_mode, so keys can belong to it alone. `place` is "<panel>/<mode>".
struct KeyMode { std::string_view place, title; };
extern core::Registry<KeyMode> key_mode_registry;

struct KeyPlace { std::string id, title; };
[[nodiscard]] std::vector<KeyPlace> key_places();  // everywhere, each panel and its modes
[[nodiscard]] std::string key_place_title(std::string_view place);
[[nodiscard]] bool known_key_place(std::string_view place);

// An action's keys in one place, with the set in use and the person's own changes applied.
struct KeyRow {
    std::string place;
    std::string_view action;
    std::string keys;      // in effect; empty: none
    std::string set_keys;  // without the person's own change
    std::string taken_by;  // the action that has its keys here: an own change goes before the set, the set before the editor's own
    ui::Shortcut chord;    // of `keys`
    bool mouse = false;
    bool modified = false;  // the person's own change says something else than the set
};

// Every key in effect. One chord has one action in a place.
class KeyTable {
public:
    // `own`: the person's changes by key_id, an empty value for no key.
    KeyTable(const std::map<std::string, std::string>& own, std::string_view set);
    [[nodiscard]] std::span<const KeyRow> rows() const noexcept { return rows_; }  // by place, then action
    [[nodiscard]] const KeyRow* find(std::string_view place, std::string_view action) const noexcept;
    // The command of a key pressed while `panel` in `mode` has the focus: the mode's first, then the panel's, then the one of everywhere.
    [[nodiscard]] const KeyRow* pressed(std::string_view panel, std::string_view mode, const ui::Shortcut& chord) const noexcept;
    // The mouse action of a press: of the chords whose held keys are all down the one that names the most, the nearest place first.
    [[nodiscard]] const KeyRow* mouse(std::string_view panel, std::string_view mode, const ui::Shortcut& press) const noexcept;
    // `key` alone is held for the mouse in that panel or mode, so it runs nothing there.
    [[nodiscard]] bool holds(std::string_view panel, std::string_view mode, const ui::Shortcut& key) const noexcept;
    // Who has `chord` in exactly this place, other than `action`; null when it is free.
    [[nodiscard]] const KeyRow* taken(std::string_view place, std::string_view action, const ui::Shortcut& chord) const noexcept;

private:
    std::vector<KeyRow> rows_;
};
[[nodiscard]] std::string key_id(std::string_view place, std::string_view action);  // "<place>:<action>", the action alone for everywhere
void split_key_id(std::string_view id, std::string_view& place, std::string_view& action) noexcept;
[[nodiscard]] bool key_action_known(std::string_view action) noexcept;  // an editor command or a mouse action
[[nodiscard]] std::string key_action_title(std::string_view action);
// Why `action` cannot have `chord`: a command runs on a key, a mouse action on a mouse button; empty when it can.
[[nodiscard]] std::string key_kind_refusal(std::string_view action, const ui::Shortcut& chord);
// What is wrong with the keys libraries bring: an unknown place or action, keys that do not parse or fit, two actions on one chord. Empty in a correct program.
[[nodiscard]] std::vector<std::string> key_set_problems();

[[nodiscard]] const KeyTable& key_table(const Session& s);
[[nodiscard]] std::string_view key_set_in_use(const Session& s);  // kEditorKeySet when the chosen one is not in this editor
[[nodiscard]] bool use_key_set(Session& s, std::string_view id, std::string& error);  // one undo step; own changes stay

// Where the keys go: the panel with the focus, else the one pressed last, its mode, and the key held down. The shell keeps it.
struct KeyFocus { std::string panel, mode, held; };
[[nodiscard]] KeyFocus& key_focus(Session& s);
// The mouse action of a press ("down") in a panel; empty for none.
[[nodiscard]] std::string_view pointer_action(Session& s, std::string_view panel, std::string_view mode, const ui::PointerEventRef& press);

}  // namespace jage::editor

#define JAGE_EDITOR_KEYS(...) JAGE_REGISTER(::jage::editor::panel_keys_registry, ::jage::editor::PanelKeys{__VA_ARGS__})
#define JAGE_EDITOR_KEY_SET(...) JAGE_REGISTER(::jage::editor::key_set_registry, ::jage::editor::KeySet{__VA_ARGS__})
#define JAGE_EDITOR_MOUSE_ACTION(...) JAGE_REGISTER(::jage::editor::mouse_action_registry, ::jage::editor::MouseAction{__VA_ARGS__})
#define JAGE_EDITOR_KEY_MODE(...) JAGE_REGISTER(::jage::editor::key_mode_registry, ::jage::editor::KeyMode{__VA_ARGS__})
