#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/window.hpp"
#include "jage/ui/shortcut.hpp"

namespace jage::editor {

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
    std::string code_editor = "auto";
    std::string blender_path;

    // Keybinding overrides: command name -> shortcut string ("" means explicitly unbound).
    std::map<std::string, std::string> key_overrides;
};

struct PreferencesUiState {
    std::string active_page = "general";  // general, scene, colours, tools, keys
    std::string key_search;
    bool key_filter_listening = false;
    std::string key_filter_shortcut;
    std::string rebinding_command;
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

// Read and write settings by dotted key.
[[nodiscard]] bool preference_get(Session& s, std::string_view key, core::json::Value& out, std::string& error);
[[nodiscard]] bool preference_set(Session& s, std::string_view key, const core::json::Value& value, std::string& error);
[[nodiscard]] core::json::Value preferences_to_json(Session& s);

// Effective shortcut for a command (user override if present, otherwise command table default).
[[nodiscard]] std::string command_shortcut(const Session& s, std::string_view command);
[[nodiscard]] std::string command_shortcut_active(std::string_view command);
// Every command with its binding whose name, title, category or shortcut holds `query`, bound to `key` when one is given.
struct ShortcutRow {
    const EditorCommand* command = nullptr;
    std::string shortcut, label;
    bool modified = false;
};
[[nodiscard]] std::vector<ShortcutRow> shortcut_rows(const Session& s, std::string_view query, const ui::Shortcut* key);
[[nodiscard]] bool find_shortcut_conflict(Session& s, std::string_view command, const ui::Shortcut& sc, std::string& conflict_id, std::string& conflict_title);
[[nodiscard]] bool bind_command_shortcut(Session& s, std::string_view command, std::string_view shortcut_str, std::string& error, std::string* conflict_id = nullptr, std::string* conflict_title = nullptr);
[[nodiscard]] bool reset_command_shortcut(Session& s, std::string_view command, std::string& error);

// Hex colour helpers ("#rrggbb").
[[nodiscard]] std::string color_to_hex(const std::array<float, 3>& rgb);
[[nodiscard]] bool parse_hex_color_rgb(std::string_view hex, std::array<float, 3>& out) noexcept;

// Interactive Preferences UI state and key-capture hooks (used by EditorApp::host_event and PreferencesPanel).
[[nodiscard]] PreferencesUiState& preferences_ui_state(Session& s);
[[nodiscard]] bool preferences_capturing_key(Session& s);
[[nodiscard]] bool preferences_handle_key(Session& s, const platform::Event& e);

// Panel factory (preferences_panel.cpp).
[[nodiscard]] std::unique_ptr<Panel> make_preferences_panel();

}  // namespace jage::editor
