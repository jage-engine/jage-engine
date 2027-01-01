#pragma once
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/session.hpp"
#include "jage/ui/menu.hpp"

// The menu bar's table over the command registry: a row's title, shortcut, check mark and refusal come from its command (manual 14, "Menus").
namespace jage::editor {

struct EditorCommand;

// What a row stands for beside one command: a list of them, one per scene, panel, tool and so on.
enum class MenuList : std::uint8_t { None, Scenes, Worlds, Panels, Tools, Guides, ScriptKinds, CodeEditors, Effects, Objects, Layouts, DrawModes, Systems, SceneTools, Gizmos };

struct MenuRow {
    std::string_view menu;     // "File", a submenu as "File/Open Scene"
    std::string_view command;  // empty: a line between two groups
    MenuList list = MenuList::None;
    std::string_view params{};  // JSON
    std::string_view title{};   // empty: the command's title
};

[[nodiscard]] std::span<const std::string_view> menu_bar() noexcept;  // File, Edit, Entity, View, Play, Tools, Window, Help
[[nodiscard]] std::span<const MenuRow> menu_rows() noexcept;

// Runs a command a row or an overlay chose.
using CommandChoice = std::function<void(std::string_view command, const core::json::Value& params)>;
[[nodiscard]] std::vector<ui::MenuItem> menu_items(Session& s, const DockLayout& layout, std::string_view menu, const CommandChoice& choose);
[[nodiscard]] std::string tools_menu_state(const Session& s);  // moves when the open Tools menu needs other rows

// Why the command cannot run now, empty when it can: the grey rows of the menus and the palette.
[[nodiscard]] std::string command_refusal(Session& s, const EditorCommand& command);
[[nodiscard]] bool entities_copied(Session& s);  // entity.copy filled this side's clipboard (editor_commands.cpp)
[[nodiscard]] std::string shortcut_label(std::string_view shortcut);  // in this platform's spelling

// The one parameter a person is asked for when a command runs without it: typed, chosen from a list, or through the system's dialog.
enum class AskKind : std::uint8_t { Text, List, Folder, ModelFile, Files };
struct CommandAsk {
    std::string_view command, param;
    AskKind kind;
    std::string_view hint;
};
[[nodiscard]] const CommandAsk* command_ask(std::string_view command) noexcept;
[[nodiscard]] const CommandAsk* command_ask(std::string_view command, const core::json::Value& given) noexcept;  // the first of the command's that `given` lacks

[[nodiscard]] const CommandAsk* command_ask(const Session& s, std::string_view command, const core::json::Value& given = {}) noexcept;

// The scenes and worlds of the project as the Open Scene submenu and the toolbar list them: scenes first, each kind by name.
struct SceneChoice {
    std::string name;
    bool world = false, open = false, active = false, dirty = false;
};
[[nodiscard]] std::vector<SceneChoice> scene_choices(Session& s);

// The Import Model dialog, then model.import with its questions (assets_panel.cpp).
void import_model_dialog(Session& s);
// The chooser for every kind the project imports, then asset.import into the Project window's open folder with its question.
void import_files_dialog(Session& s);
// The same for the pictures of texture sets, then textureset.import with its questions.
void texture_set_dialog(Session& s);
// Starts listing the project's [Tool] methods for the Tools menu, off the UI thread in an editor with a frame loop (tool_editor_commands.cpp).
[[nodiscard]] bool start_tool_listing(Session& s, std::string& error);

}  // namespace jage::editor
