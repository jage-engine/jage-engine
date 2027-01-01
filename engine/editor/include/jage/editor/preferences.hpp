#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/key_sets.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/pen.hpp"
#include "jage/platform/window.hpp"
#include "jage/ui/shortcut.hpp"

namespace jage::editor {

// How the pressure of one tablet's pen is taken, and the name it had when that was set.
struct PenCurve { std::string name; platform::PressureCurve points; };

struct UserPreferences {
    // General (per user)
    bool autosave_enabled = true;
    float autosave_interval = 5.0f;

    // Scene view (per user defaults)
    float fly_speed = 5.0f;
    bool fly_speed_chosen = false;
    float fly_fast_multiplier = 3.0f;
    bool fly_acceleration = true;
    bool snap_enabled = false;
    bool snap_world = false;
    float snap_move = 0.25f;
    float snap_rotate = 15.0f;
    float snap_scale = 0.1f;

    // Colours (RGB 0..1, per user, applied live)
    std::array<float, 3> selection_outline = {1.0f, 0.55f, 0.10f};
    std::array<float, 3> gizmo_x = {0.92f, 0.28f, 0.25f};
    std::array<float, 3> gizmo_y = {0.45f, 0.85f, 0.25f};
    std::array<float, 3> gizmo_z = {0.25f, 0.50f, 0.98f};
    std::array<float, 3> grid = {0.75f, 0.75f, 0.75f};

    // External tools (per user)
    std::string code_editor = "auto";  // kOwnEditor: the program of own_editor
    OwnEditor own_editor;              // stays while another editor is chosen
    std::string blender_path;

    std::map<std::string, PenCurve> pen_curves;  // by PenTablet::key; a tablet that is not here gives its pressure as it is

    // The person's own keys over every set: key_id(place, action) -> shortcut string ("" means explicitly unbound).
    std::map<std::string, std::string> key_overrides;
    std::string key_set;  // empty: the editor's own; stays when its library is not in this editor
};

// One point of the stroke in the Pen page's field, from the field's corner.
struct PenTry { float x = 0, y = 0, raw = 0; bool pen = false; };

struct PreferencesUiState {
    std::string active_page = "general";  // general, scene, colours, pen, tools, keys
    std::string pen_shown;                // the tablet of the Pen page; empty: the one that drew last
    std::uint32_t pen_last = 0;           // its id
    std::vector<PenTry> pen_stroke;       // the last one drawn in the page's field
    bool pen_draws = false;               // it goes on: the page is not made anew under it
    std::string key_search;
    bool key_filter_listening = false;
    std::string key_filter_shortcut;
    std::string rebinding_command;  // or a mouse action
    std::string rebinding_place;
    std::string key_place = "*";    // the place the list is held to; "*": all
    std::string conflict_message;
    std::string status_message;
};

// Path of the per-user editor preferences JSON file (beside editor-state.json; JAGE_EDITOR_PREFS overrides).
[[nodiscard]] std::string user_preferences_file();

// The settings in effect, read once with the session. A change writes its own values over the file as it is then, beside the frames of a window.
[[nodiscard]] const UserPreferences& user_preferences(const Session& s);
[[nodiscard]] std::uint64_t user_preferences_revision(const Session& s);
void apply_user_preferences_to_session(Session& s, bool apply_autosave_enabled = true);
[[nodiscard]] bool reset_colour_preferences(Session& s, std::string& error);
// The pressure every brush gets for a pen's own: WindowHostHooks::pressure. Notes the tablet as the one that drew last.
[[nodiscard]] float pen_pressure(Session& s, std::uint32_t tablet, float raw);
// The curve of a tablet by its key, one undo step; no points: its pressure as it is.
[[nodiscard]] bool set_pen_curve(Session& s, std::string_view tablet, platform::PressureCurve points, std::string& error);
[[nodiscard]] std::string pen_shown(Session& s);  // the key of the tablet the Pen page shows

// Read and write settings by dotted key.
[[nodiscard]] bool preference_get(Session& s, std::string_view key, core::json::Value& out, std::string& error);
[[nodiscard]] bool preference_set(Session& s, std::string_view key, const core::json::Value& value, std::string& error);
[[nodiscard]] core::json::Value preferences_to_json(Session& s);
// A program of the person's own as the code editor, one undo step; an empty one forgets it. For the editor's windows alone: no command leads here, and one of a client is refused.
[[nodiscard]] bool use_own_editor(Session& s, const OwnEditor& own, std::string& error);
// Another program with what the person set for the one before when both are the same editor, else with the form of its name.
[[nodiscard]] bool choose_own_editor(Session& s, std::string_view program, std::string& error);

// The shortcut of a command in `place`: its own there, else the one of everywhere. The second asks for the session changed last.
[[nodiscard]] std::string command_shortcut(const Session& s, std::string_view command, std::string_view place = {});
[[nodiscard]] std::string command_shortcut_active(std::string_view command, std::string_view place = {});
// Commands and mouse actions with their keys whose name, title, category, place or shortcut holds `query`, bound to `key` when one is given.
// Without `place` each one everywhere and those with keys of their own in a panel; with one every action as it is there.
struct ShortcutRow {
    std::string_view action, title, category;
    std::string place, place_title, shortcut, label, set_shortcut, taken_by;
    bool mouse = false, modified = false;
};
[[nodiscard]] std::vector<ShortcutRow> shortcut_rows(const Session& s, std::string_view query, const ui::Shortcut* key, std::optional<std::string_view> place = std::nullopt);
[[nodiscard]] bool find_shortcut_conflict(Session& s, std::string_view command, const ui::Shortcut& sc, std::string& conflict_id, std::string& conflict_title, std::string_view place = {});
[[nodiscard]] bool bind_command_shortcut(Session& s, std::string_view command, std::string_view shortcut_str, std::string& error, std::string* conflict_id = nullptr, std::string* conflict_title = nullptr, std::string_view place = {});
// Without a command every own change goes, with `place` those of that place alone.
[[nodiscard]] bool reset_command_shortcut(Session& s, std::string_view command, std::string& error, std::optional<std::string_view> place = std::nullopt);

// Hex colour helpers ("#rrggbb").
[[nodiscard]] std::string color_to_hex(const std::array<float, 3>& rgb);
[[nodiscard]] bool parse_hex_color_rgb(std::string_view hex, std::array<float, 3>& out) noexcept;

// Interactive Preferences UI state and key-capture hooks (used by EditorApp::host_event and PreferencesPanel).
[[nodiscard]] PreferencesUiState& preferences_ui_state(Session& s);
[[nodiscard]] bool preferences_capturing_key(Session& s);
[[nodiscard]] bool preferences_handle_key(Session& s, const platform::Event& e);
[[nodiscard]] bool preferences_capturing_mouse(Session& s);  // the keys waited for are a mouse action's
void preferences_take_mouse(Session& s, const ui::Shortcut& press);

// Panel factory (preferences_panel.cpp).
[[nodiscard]] std::unique_ptr<Panel> make_preferences_panel();
// The list of code editors with the person's own program at its end; a choice takes effect at once, the first own program is asked for.
void fill_code_editor_list(Session& s, ui::Element& dropdown);

}  // namespace jage::editor
