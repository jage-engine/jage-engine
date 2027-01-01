#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/pen.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;

namespace {

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

// a value below an answer, as text; empty where the answer has none there
std::string at(const j::Value& answer, std::initializer_list<const char*> keys) {
    const j::Value* v = &answer;
    for (const char* k : keys) if (v = v->type() == j::Type::Object ? v->find(k) : nullptr; v == nullptr) return {};
    return v->type() == j::Type::String ? v->as_string() : v->type() == j::Type::Bool ? (v->as_bool() ? "true" : "false") : "a value";
}

struct ScopedEnv {
    std::string name, prior;
    bool had = false;
    ScopedEnv(std::string key, const std::string& val) : name(std::move(key)) {
        had = p::get_env(name, prior);
        JAGE_CHECK(p::set_env(name, val));
    }
    ~ScopedEnv() {
        if (had) (void)p::set_env(name, prior);
        else (void)p::unset_env(name);
    }
};

// A user with files of their own.
struct User {
    jage::test::TempDir temp;
    std::string file;
    ScopedEnv prefs, state;
    explicit User(const char* tag) : temp(tag), file(p::join(temp.path(), "editor-preferences.json")), prefs("JAGE_EDITOR_PREFS", file), state("JAGE_EDITOR_STATE", p::join(temp.path(), "editor-state.json")) {}
    [[nodiscard]] std::string text() const { std::string t; return p::read_text(file, t) ? t : std::string(); }
    // a value of the file, empty for one it does not have
    [[nodiscard]] std::string stored(const char* section, const char* key) const {
        j::Value v;
        j::ParseError e;
        if (!j::parse(text(), v, e) || v.find(section) == nullptr || v.find(section)->find(key) == nullptr) return {};
        std::string value = j::write(*v.find(section)->find(key));
        value.pop_back();  // the line end
        return value;
    }
};
bool set(ed::Session& s, const char* key, j::Value value) {
    const ed::CommandResult r = s.run("prefs.set", obj({{"key", j::Value(key)}, {"value", std::move(value)}}));
    if (!r.ok) std::printf("    %s: %s\n", key, r.error.c_str());
    return r.ok;
}
bool bind_to(ed::Session& s, const char* command, const char* shortcut) { return s.run("shortcuts.bind", obj({{"command", j::Value(command)}, {"shortcut", j::Value(shortcut)}})).ok; }
std::string grid(const ed::Session& s) { return ed::color_to_hex(ed::user_preferences(s).grid); }

// Holds the write of one file on another thread until `go`, and says when the test's own thread writes it.
struct HeldWrite {
    std::string file;
    std::thread::id window = std::this_thread::get_id();
    std::atomic<bool> held{false}, on_window{false}, go{false};
    explicit HeldWrite(std::string path) : file(std::move(path)) { p::detail::set_write_pause(&HeldWrite::at, this); }
    ~HeldWrite() { p::detail::set_write_pause(nullptr, nullptr); }
    HeldWrite(const HeldWrite&) = delete;
    HeldWrite& operator=(const HeldWrite&) = delete;
    static void at(void* user, std::string_view path) {
        HeldWrite& h = *static_cast<HeldWrite*>(user);
        if (p::file_name(path).find("editor-preferences.json") == std::string_view::npos) return;
        if (std::this_thread::get_id() == h.window) { h.on_window = true; return; }
        h.held = true;
        for (const jage::test::HangDeadline wait(60); !h.go && wait.open();) p::sleep_ns(1'000'000);
    }
};

std::string menu_shortcut_of(ed::Session& s, const ed::DockLayout& layout, std::string_view menu, std::string_view cmd) {
    for (const jage::ui::MenuItem& item : ed::menu_items(s, layout, menu, {})) {
        if (item.name == cmd) return item.shortcut;
    }
    return {};
}

std::string palette_shortcut_of(ed::Session& s, const std::string& query, const std::string& cmd) {
    std::unique_ptr<ed::Panel> pal = ed::make_panel("palette");
    pal->state = obj({{"query", j::Value(query)}});
    jage::ui::Document doc;
    pal->build(s, doc.root());
    const jage::ui::Element* row = doc.root().find("palette-command-" + cmd);
    if (row == nullptr) return {};
    std::string found;
    row->visit([&](const jage::ui::Element& e) {
        if (e.has_class("jage-shortcut")) found = e.text();
    });
    return found;
}

}  // namespace

// A changed shortcut reaches every command surface.
JAGE_TEST(preferences, shortcut_rebind_conflict_and_reset_propagate_everywhere) {
    const jage::test::TempDir temp("prefs-keys");
    const std::string prefs_file = p::join(temp.path(), "editor-preferences.json");
    const std::string state_file = p::join(temp.path(), "editor-state.json");
    const ScopedEnv env_prefs("JAGE_EDITOR_PREFS", prefs_file);
    const ScopedEnv env_state("JAGE_EDITOR_STATE", state_file);

    const std::string proj_dir = p::join(temp.path(), "proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(proj_dir, "KeyTest", error));

    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error));
    app.set_size(960, 600);
    JAGE_CHECK(app.open_project(proj_dir, error));

    const ed::DockLayout layout;
    const std::string orig_save_menu = menu_shortcut_of(s, layout, "File", "scene.save");
    JAGE_CHECK(!orig_save_menu.empty() && orig_save_menu.find("S") != std::string::npos);

    // 1. Conflict check: binding entity.create to Cmd+S is refused naming Save Scene (scene.save).
    const ed::CommandResult conflict = s.run("shortcuts.bind", obj({{"command", j::Value("entity.create")}, {"shortcut", j::Value("Cmd+S")}}));
    JAGE_CHECK(!conflict.ok);
    JAGE_CHECK(conflict.error.find("Save Scene") != std::string::npos && conflict.error.find("scene.save") != std::string::npos);

    // Panel shortcut conflict check: Cmd+1 belongs to Hierarchy.
    const ed::CommandResult panel_conflict = s.run("shortcuts.bind", obj({{"command", j::Value("entity.create")}, {"shortcut", j::Value("Cmd+1")}}));
    JAGE_CHECK(!panel_conflict.ok && panel_conflict.error.find("Hierarchy") != std::string::npos);

    // 2. Rebind scene.save to Cmd+Alt+S and tool.rotate to Alt+R -> menu, palette, tooltip and dispatch update at once.
    const ed::CommandResult bind_save = s.run("shortcuts.bind", obj({{"command", j::Value("scene.save")}, {"shortcut", j::Value("Cmd+Alt+S")}}));
    JAGE_CHECK(bind_save.ok);
    const std::string expected_save = ed::shortcut_label("Cmd+Alt+S");
    JAGE_CHECK(menu_shortcut_of(s, layout, "File", "scene.save") == expected_save);
    JAGE_CHECK(palette_shortcut_of(s, "Save Scene", "scene.save") == expected_save);
    JAGE_CHECK(ed::command_tooltip("scene.save").find(expected_save) != std::string::npos);

    const ed::CommandResult bind_rot = s.run("shortcuts.bind", obj({{"command", j::Value("tool.rotate")}, {"shortcut", j::Value("Alt+R")}}));
    JAGE_CHECK(bind_rot.ok);
    const std::string expected_rot = ed::shortcut_label("Alt+R");
    JAGE_CHECK(menu_shortcut_of(s, layout, "View", "tool.rotate") == expected_rot);
    JAGE_CHECK(palette_shortcut_of(s, "Rotate", "tool.rotate") == expected_rot);
    JAGE_CHECK(ed::command_tooltip("tool.rotate").find(expected_rot) != std::string::npos);

    // Dispatch: old E no longer selects rotate, new Alt+R selects rotate.
    JAGE_CHECK(s.run("tool.move").ok && s.tool == "move");
    p::Event old_e;
    old_e.type = p::EventType::KeyDown;
    old_e.key = p::Key::E;
    JAGE_CHECK(!app.run_shortcut(old_e) && s.tool == "move");

    p::Event new_r;
    new_r.type = p::EventType::KeyDown;
    new_r.key = p::Key::R;
    new_r.mods.alt = true;
    JAGE_CHECK(app.run_shortcut(new_r) && s.tool == "rotate");

    // shortcuts.list filters by exact shortcut and by query.
    const ed::CommandResult by_key = s.run("shortcuts.list", obj({{"key", j::Value("Alt+R")}}));
    JAGE_CHECK(by_key.ok && by_key.value.find("count")->as_int() == 1);
    JAGE_CHECK(by_key.value.find("keys")->as_array()[0].find("command")->as_string() == "tool.rotate");

    // 2b. Resetting a command whose default shortcut is now held by another command refuses with conflict.
    JAGE_CHECK(s.run("shortcuts.bind", obj({{"command", j::Value("entity.create")}, {"shortcut", j::Value("E")}})).ok);
    const ed::CommandResult reset_conflict = s.run("shortcuts.reset", obj({{"command", j::Value("tool.rotate")}}));
    JAGE_CHECK(!reset_conflict.ok && reset_conflict.error.find("entity.create") != std::string::npos);
    JAGE_CHECK(s.run("shortcuts.bind", obj({{"command", j::Value("entity.create")}, {"shortcut", j::Value("")}})).ok);

    // 3. Reset one command restores only that command; reset all restores everything.
    JAGE_CHECK(s.run("shortcuts.reset", obj({{"command", j::Value("scene.save")}})).ok);
    JAGE_CHECK(menu_shortcut_of(s, layout, "File", "scene.save") == orig_save_menu);
    JAGE_CHECK(menu_shortcut_of(s, layout, "View", "tool.rotate") == expected_rot);

    JAGE_CHECK(s.run("shortcuts.reset").ok);
    JAGE_CHECK(menu_shortcut_of(s, layout, "View", "tool.rotate") == "E");
    JAGE_CHECK(ed::command_tooltip("tool.rotate").find("(E)") != std::string::npos);

    // 4. Interactive key capture conflict warning names conflicting command and Escape cancels cleanly.
    ed::PreferencesUiState& ui = ed::preferences_ui_state(s);
    ui.rebinding_command = "entity.create";
    JAGE_CHECK(ed::preferences_capturing_key(s));
    p::Event conflict_ev;
    conflict_ev.type = p::EventType::KeyDown;
    conflict_ev.key = p::Key::S;
    conflict_ev.mods.super = true;
    JAGE_CHECK(ed::preferences_handle_key(s, conflict_ev));
    JAGE_CHECK(ui.conflict_message.find("Save Scene") != std::string::npos && ui.conflict_message.find("scene.save") != std::string::npos);
    p::Event esc;
    esc.type = p::EventType::KeyDown;
    esc.key = p::Key::Escape;
    JAGE_CHECK(ed::preferences_handle_key(s, esc) && !ed::preferences_capturing_key(s));
}

// Unknown keys in editor-preferences.json are preserved verbatim; per-project settings never touch unopened projects.
JAGE_TEST(preferences, unknown_keys_preserved_live_applied_and_corrupt_file_protected) {
    const jage::test::TempDir temp("prefs-persist");
    const std::string prefs_file = p::join(temp.path(), "editor-preferences.json");
    const std::string state_file = p::join(temp.path(), "editor-state.json");
    const ScopedEnv env_prefs("JAGE_EDITOR_PREFS", prefs_file);
    const ScopedEnv env_state("JAGE_EDITOR_STATE", state_file);

    // Pre-seed unknown top-level, nested and unknown command keys.
    const std::string seed = R"({
  "custom_extension": {"flag": true, "version": 7},
  "general": {"autosave_interval": 12, "extra_user_note": "keep-me"},
  "keys": {"plugin.custom_action": "Ctrl+Shift+U"}
})";
    JAGE_CHECK(p::write_text(prefs_file, seed));

    {
        ed::Session s;
        s.autosave_enabled = false;
        const ed::CommandResult got = s.run("prefs.get", obj({{"key", j::Value("general.autosave_interval")}}));
        JAGE_CHECK(got.ok && std::fabs(got.value.find("value")->as_double() - 12.0) < 1e-3);

        // Per-project setting refuses when no project is open and writes nothing to any project.
        const ed::CommandResult no_proj = s.run("prefs.set", obj({{"key", j::Value("general.focus_on_play")}, {"value", j::Value(false)}}));
        JAGE_CHECK(!no_proj.ok && no_proj.error.find("open a project") != std::string::npos);

        // Modify user preferences across all sections and bind a shortcut.
        JAGE_CHECK(!s.run("prefs.set", obj({{"key", j::Value("scene_view.render_scale")}, {"value", j::Value(0.85)}})).ok);
        JAGE_CHECK(!s.run("prefs.set", obj({{"key", j::Value("external_tools.image_editor")}, {"value", j::Value("/tmp/img")}})).ok);
        JAGE_CHECK(!s.run("prefs.set", obj({{"key", j::Value("general.language")}, {"value", j::Value("en")}})).ok);
        JAGE_CHECK(s.run("prefs.set", obj({{"key", j::Value("general.autosave_enabled")}, {"value", j::Value(false)}})).ok);
        JAGE_CHECK(s.run("prefs.set", obj({{"key", j::Value("general.autosave_interval")}, {"value", j::Value(25.0)}})).ok);
        JAGE_CHECK(s.run("prefs.set", obj({{"key", j::Value("scene_view.snap_enabled")}, {"value", j::Value(true)}})).ok);
        JAGE_CHECK(s.run("prefs.set", obj({{"key", j::Value("scene_view.snap_move")}, {"value", j::Value(0.5)}})).ok);
        JAGE_CHECK(s.run("prefs.set", obj({{"key", j::Value("scene_view.fly_speed")}, {"value", j::Value(14.0)}})).ok);
        JAGE_CHECK(s.run("prefs.set", obj({{"key", j::Value("scene_view.fly_fast_multiplier")}, {"value", j::Value(4.5)}})).ok);
        JAGE_CHECK(s.run("prefs.set", obj({{"key", j::Value("scene_view.fly_acceleration")}, {"value", j::Value(false)}})).ok);
        JAGE_CHECK(s.run("prefs.set", obj({{"key", j::Value("colours.selection_outline")}, {"value", j::Value("#33ccff")}})).ok);
        JAGE_CHECK(s.run("prefs.set", obj({{"key", j::Value("colours.gizmo_x")}, {"value", j::Value("#ff4466")}})).ok);
        JAGE_CHECK(s.run("prefs.set", obj({{"key", j::Value("colours.grid")}, {"value", j::Value("#8899aa")}})).ok);
        JAGE_CHECK(s.run("prefs.set", obj({{"key", j::Value("external_tools.code_editor")}, {"value", j::Value("vscode")}})).ok);
        JAGE_CHECK(s.run("prefs.set", obj({{"key", j::Value("external_tools.blender_path")}, {"value", j::Value("/Applications/Blender.app/Contents/MacOS/Blender")}})).ok);
        JAGE_CHECK(s.run("shortcuts.bind", obj({{"command", j::Value("tool.scale")}, {"shortcut", j::Value("Alt+T")}})).ok);
    }

    // Re-read raw JSON from disk: all unknown keys must survive untouched alongside saved user settings.
    std::string raw;
    JAGE_CHECK(p::read_text(prefs_file, raw));
    j::Value disk;
    j::ParseError perr;
    JAGE_CHECK(j::parse(raw, disk, perr) && disk.type() == j::Type::Object);
    JAGE_CHECK(disk.find("custom_extension") != nullptr && disk.find("custom_extension")->find("version") != nullptr && disk.find("custom_extension")->find("version")->as_int() == 7);
    JAGE_CHECK(disk.find("general") != nullptr && disk.find("general")->find("extra_user_note") != nullptr && disk.find("general")->find("extra_user_note")->as_string() == "keep-me");
    JAGE_CHECK(disk.find("keys") != nullptr && disk.find("keys")->find("plugin.custom_action") != nullptr && disk.find("keys")->find("plugin.custom_action")->as_string() == "Ctrl+Shift+U");
    JAGE_CHECK(disk.find("keys") != nullptr && disk.find("keys")->find("tool.scale") != nullptr && disk.find("keys")->find("tool.scale")->as_string() == "Alt+T");

    // Fresh session loads persisted values and applies per-project focus_on_play only when a project is open.
    const std::string proj_dir = p::join(temp.path(), "proj-open");
    std::string error;
    JAGE_CHECK(sc::Project::create(proj_dir, "ScopeProj", error));
    ed::Session s2;
    JAGE_CHECK(!s2.autosave_enabled);
    JAGE_CHECK(s2.autosave_quiet_seconds == 25.0f);
    JAGE_CHECK(std::fabs(s2.fly_speed - 14.0f) < 1e-3f);
    JAGE_CHECK(s2.snap.enabled && std::fabs(s2.snap.move - 0.5f) < 1e-3f);
    JAGE_CHECK(s2.ide == "vscode");
    JAGE_CHECK(s2.open_project(proj_dir, error));
    JAGE_CHECK(!s2.autosave_enabled);
    JAGE_CHECK(s2.autosave_quiet_seconds == 25.0f);
    JAGE_CHECK(s2.snap.enabled && std::fabs(s2.snap.move - 0.5f) < 1e-3f);
    JAGE_CHECK(s2.ide == "vscode");
    JAGE_CHECK(ed::user_preferences(s2).autosave_interval == 25.0f);
    JAGE_CHECK(ed::user_preferences(s2).blender_path == "/Applications/Blender.app/Contents/MacOS/Blender");
    JAGE_CHECK(ed::color_to_hex(ed::user_preferences(s2).selection_outline) == "#33ccff");
    JAGE_CHECK(ed::command_shortcut(s2, "tool.scale") == "Alt+T");
    const ed::CommandResult fs_res = s2.run("view.fly_speed");
    JAGE_CHECK(fs_res.ok && fs_res.value.find("speed")->as_double() == 14.0);
    JAGE_CHECK(fs_res.ok && std::fabs(fs_res.value.find("fast")->as_double() - fs_res.value.find("speed")->as_double() * 4.5) < 1e-2);

    const ed::CommandResult set_proj = s2.run("prefs.set", obj({{"key", j::Value("general.focus_on_play")}, {"value", j::Value(false)}}));
    JAGE_CHECK(set_proj.ok && set_proj.value.find("scope")->as_string() == "project");
    JAGE_CHECK(!ed::game_view(s2).focus_on_play());
    JAGE_CHECK(s2.undo().ok && ed::game_view(s2).focus_on_play());
    JAGE_CHECK(s2.redo().ok && !ed::game_view(s2).focus_on_play());
    s2.close_project();

    // Corrupt preferences file: load warns and refuses to overwrite on subsequent prefs.set.
    const std::string corrupt_file = p::join(temp.path(), "corrupt-preferences.json");
    const std::string bad_json = "{ this is not valid json !!!";
    JAGE_CHECK(p::write_text(corrupt_file, bad_json));
    {
        const ScopedEnv env_bad("JAGE_EDITOR_PREFS", corrupt_file);
        ed::Session s_bad;
        const ed::CommandResult r_bad = s_bad.run("prefs.set", obj({{"key", j::Value("general.autosave_interval")}, {"value", j::Value(9.0)}}));
        JAGE_CHECK(!r_bad.ok && r_bad.error.find("refusing to overwrite") != std::string::npos);
        std::string still_raw;
        JAGE_CHECK(p::read_text(corrupt_file, still_raw) && still_raw == bad_json);
    }
}

JAGE_TEST(preferences, undo_turns_disk_and_live_values_and_refuses_a_damaged_file) {
    const jage::test::TempDir temp("jage-prefs-undo");
    const std::string file = p::join(temp.path(), "editor-preferences.json");
    const ScopedEnv env_prefs("JAGE_EDITOR_PREFS", file);
    const ScopedEnv env_state("JAGE_EDITOR_STATE", p::join(temp.path(), "editor-state.json"));
    ed::Session s;
    const float initial = s.autosave_quiet_seconds;
    JAGE_CHECK(set(s, "general.autosave_interval", j::Value(17.0)) && s.autosave_quiet_seconds == 17.0f);
    JAGE_CHECK(s.undo().ok && s.autosave_quiet_seconds == initial);
    { ed::Session fresh; JAGE_CHECK(fresh.autosave_quiet_seconds == initial); }
    JAGE_CHECK(s.redo().ok && s.autosave_quiet_seconds == 17.0f);
    JAGE_CHECK(!ed::user_preferences(s).fly_speed_chosen && !s.fly_speed_set);
    const std::string old_key = ed::command_shortcut(s, "tool.rotate");
    JAGE_CHECK(s.run("shortcuts.bind", obj({{"command", j::Value("tool.rotate")}, {"shortcut", j::Value("Alt+R")}})).ok);
    JAGE_CHECK(s.undo().ok && ed::command_shortcut(s, "tool.rotate") == old_key);
    JAGE_CHECK(s.redo().ok && ed::command_shortcut(s, "tool.rotate") == "Alt+R");
    JAGE_CHECK(set(s, "colours.grid", j::Value("#33ccff")));
    JAGE_CHECK(s.run("prefs.reset_colours").ok && ed::color_to_hex(ed::user_preferences(s).grid) == ed::color_to_hex(ed::UserPreferences{}.grid));
    JAGE_CHECK(s.undo().ok && ed::color_to_hex(ed::user_preferences(s).grid) == "#33ccff");
    JAGE_CHECK(p::write_text(file, "{broken"));
    JAGE_CHECK(!set(s, "general.autosave_interval", j::Value(33.0)) && s.autosave_quiet_seconds == 17.0f);
    JAGE_CHECK(!s.redo().ok && ed::user_preferences(s).autosave_interval == 17.0f);
    std::string text;
    JAGE_CHECK(p::read_text(file, text) && text == "{broken");
}

// Bug: a step put back all settings as they had been, so an undo in one scene took what had been set in another since, on the disk as well.
JAGE_TEST(preferences, an_undo_in_one_scene_turns_its_own_setting_alone) {
    const User user("prefs-two-scenes");
    const std::string project = p::join(user.temp.path(), "proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(project, "TwoScenes", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(project, error) && s.open_scene("main", error) != nullptr && s.run("scene.new", obj({{"name", j::Value("second")}})).ok);
    const std::string own = grid(s), key = ed::command_shortcut(s, "tool.rotate");
    s.set_active("main");
    JAGE_CHECK(set(s, "colours.grid", j::Value("#33ccff")));
    s.set_active("second");
    JAGE_CHECK(bind_to(s, "tool.rotate", "Alt+R") && set(s, "scene_view.snap_move", j::Value(0.5)));
    s.set_active("main");
    JAGE_CHECK(s.undo().ok && grid(s) == own && ed::command_shortcut(s, "tool.rotate") == "Alt+R" && s.snap.move == 0.5f);
    JAGE_CHECK(user.stored("colours", "grid").empty() && user.stored("keys", "tool.rotate") == "\"Alt+R\"" && user.stored("scene_view", "snap_move") == "0.5");
    JAGE_CHECK(s.redo().ok && grid(s) == "#33ccff" && ed::command_shortcut(s, "tool.rotate") == "Alt+R");
    // the same setting, set again in the other scene since, stays
    s.set_active("second");
    JAGE_CHECK(set(s, "colours.grid", j::Value("#8899aa")));
    s.set_active("main");
    JAGE_CHECK(s.undo().ok && grid(s) == "#8899aa" && user.stored("colours", "grid") == "\"#8899aa\"");
    s.set_active("second");
    JAGE_CHECK(s.undo().ok && grid(s) == "#33ccff" && s.undo().ok && s.snap.move == ed::UserPreferences{}.snap_move && s.undo().ok && ed::command_shortcut(s, "tool.rotate") == key);
    JAGE_CHECK(user.stored("keys", "tool.rotate").empty() && user.stored("colours", "grid") == "\"#33ccff\"");
}

// Bug: once a second editor or a shell had written the file, every further setting was refused until a restart, the code editor's too.
JAGE_TEST(preferences, two_editors_and_a_shell_write_one_file) {
    const User user("prefs-two-editors");
    ed::Session a, b;
    JAGE_CHECK(set(a, "general.autosave_interval", j::Value(17.0)) && set(b, "colours.grid", j::Value("#33ccff")));
    JAGE_CHECK(user.stored("general", "autosave_interval").starts_with("17") && user.stored("colours", "grid") == "\"#33ccff\"");
    JAGE_CHECK(ed::user_preferences(b).autosave_interval == 17.0f && b.autosave_quiet_seconds == 17.0f);  // what the other one wrote came along
    const std::string project = p::join(user.temp.path(), "proj");
    std::string error;
    JAGE_CHECK(sc::Project::create(project, "Shell", error));
    const std::string_view shell[] = {"edit", "prefs.set", "--project", project, "key=colours.gizmo_x", "value=#ff4466"};
    p::ProcessResult r;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, shell, r, 0) && user.stored("colours", "gizmo_x") == "\"#ff4466\"");
    JAGE_CHECK(a.run("script.ide", obj({{"ide", j::Value("rider")}})).ok && bind_to(a, "tool.rotate", "Alt+R") && b.undo().ok);
    JAGE_CHECK(user.stored("external_tools", "code_editor") == "\"rider\"" && user.stored("keys", "tool.rotate") == "\"Alt+R\"" && user.stored("colours", "gizmo_x") == "\"#ff4466\"" && user.stored("colours", "grid").empty());
    JAGE_CHECK(ed::color_to_hex(ed::user_preferences(a).gizmo_x) == "#ff4466" && b.ide == "rider");
}

// Bug: an undo asked the editor's memory alone whether its setting had been set again, so it wrote over what another editor had put into the file since.
JAGE_TEST(preferences, an_undo_leaves_what_another_editor_set_since) {
    for (const bool window : {false, true}) {
        const User user("prefs-newer");
        ed::Session a, b;
        a.frame_loop = a.watch_in_background = window;
        const auto turned = [&](bool redo) { const bool ok = redo ? a.redo().ok : a.undo().ok; a.finish_background(); return ok; };
        JAGE_CHECK(set(a, "general.autosave_interval", j::Value(17.0)) && set(a, "colours.grid", j::Value("#33ccff")));
        a.finish_background();
        JAGE_CHECK(set(b, "general.autosave_interval", j::Value(40.0)) && turned(false) && user.stored("colours", "grid").empty());
        JAGE_CHECK(turned(false) && user.stored("general", "autosave_interval").starts_with("40") && ed::user_preferences(a).autosave_interval == 40.0f && a.autosave_quiet_seconds == 40.0f);
        // the page that is told of it: the first undo had already brought the newer value into this editor, a third editor's comes with the write
        JAGE_CHECK(set(a, "scene_view.snap_move", j::Value(0.5)));
        a.finish_background();
        JAGE_CHECK(set(b, "scene_view.snap_move", j::Value(2.0)) && turned(false) && user.stored("scene_view", "snap_move").starts_with("2") && a.snap.move == 2.0f);
        JAGE_CHECK(ed::preferences_ui_state(a).status_message.find("scene_view.snap_move was set again since") != std::string::npos);
        JAGE_CHECK(turned(true) && user.stored("scene_view", "snap_move").starts_with("2"));
        a.frame_loop = a.watch_in_background = false;
    }
}

// Bug: a setting that was what it is already wrote the file and stood in the undo history.
JAGE_TEST(preferences, a_setting_that_stays_the_same_writes_nothing_and_is_no_step) {
    const User user("prefs-same");
    ed::Session s;
    JAGE_CHECK(set(s, "general.autosave_interval", j::Value(5.0)) && bind_to(s, "tool.rotate", "E") && s.run("shortcuts.reset").ok && s.run("prefs.reset_colours").ok);
    JAGE_CHECK(!p::exists(user.file) && s.project_steps(false) == 0);
    JAGE_CHECK(set(s, "general.autosave_interval", j::Value(9.0)) && s.project_steps(false) == 1 && user.stored("colours", "grid").empty());
    // the session's own value counts as well: a snap switched on in the toolbar goes off by the setting that is off already
    s.snap.enabled = true;
    JAGE_CHECK(set(s, "scene_view.snap_enabled", j::Value(false)) && !s.snap.enabled && s.undo().ok && s.snap.enabled);
}

// Bug: every setting read and wrote the user's file on the thread of the window.
JAGE_TEST(preferences, a_window_writes_a_setting_beside_its_frames) {
    const User user("prefs-beside");
    ed::Session s;
    s.frame_loop = s.watch_in_background = true;
    {
        HeldWrite write(user.file);
        JAGE_CHECK(set(s, "general.autosave_interval", j::Value(17.0)) && s.autosave_quiet_seconds == 17.0f);
        for (const jage::test::HangDeadline wait(60); !write.held && !write.on_window && wait.open();) p::sleep_ns(1'000'000);
        JAGE_CHECK(write.held && !write.on_window && !p::exists(user.file));
        JAGE_CHECK(set(s, "colours.grid", j::Value("#33ccff")) && grid(s) == "#33ccff");  // goes with the next write
        write.go = true;
        s.finish_background();
    }
    JAGE_CHECK(user.stored("general", "autosave_interval").starts_with("17") && user.stored("colours", "grid") == "\"#33ccff\"");
    // a file nobody can read stays, the setting goes back and the page says why
    JAGE_CHECK(p::write_text(user.file, "{broken") && set(s, "general.autosave_interval", j::Value(33.0)) && set(s, "general.autosave_interval", j::Value(44.0)));
    s.finish_background();
    JAGE_CHECK(user.text() == "{broken" && s.autosave_quiet_seconds == 17.0f && ed::user_preferences(s).autosave_interval == 17.0f);
    JAGE_CHECK(ed::preferences_ui_state(s).conflict_message.find("refusing to overwrite") != std::string::npos);
    s.frame_loop = s.watch_in_background = false;
}

// A client reads the settings on the open channel: no path of the user outside the project is among them.
JAGE_TEST(preferences, a_client_hears_no_path_of_the_user_and_its_change_once_it_is_written) {
    const jage::jobs::ScopedStart pool;
    const User user("prefs-client");
    ed::Session s;
    JAGE_CHECK(set(s, "external_tools.blender_path", j::Value("/somewhere/of/the/user/blender")));
    const ed::CommandResult typed = s.run("prefs.get");
    JAGE_CHECK(typed.ok && typed.value.find("file")->as_string() == user.file && j::write(typed.value).find("/somewhere/of/the/user") != std::string::npos);
    {
        const jage::core::McpCallScope client;
        const ed::CommandResult all = s.run("prefs.get"), one = s.run("prefs.get", obj({{"key", j::Value("external_tools.blender_path")}})), reset = s.run("prefs.reset_colours");
        const std::string heard = j::write(all.value) + j::write(reset.value) + one.error;
        JAGE_CHECK(all.ok && !one.ok && reset.ok && heard.find("/somewhere") == std::string::npos && heard.find("editor-preferences.json") == std::string::npos);
        JAGE_CHECK(all.value.find("external_tools")->find("blender_path_set")->as_bool() && all.value.find("general")->find("autosave_interval") != nullptr);
    }
    s.frame_loop = s.watch_in_background = true;
    HeldWrite write(user.file);
    ed::CommandResult r = [&] { const ed::Session::Unattended nobody(s); const jage::core::McpCallScope client; return s.run("prefs.set", obj({{"key", j::Value("general.autosave_interval")}, {"value", j::Value(17.0)}})); }();
    ed::CommandResult answer;
    JAGE_CHECK(r.ok && r.later != nullptr && !r.later(s, answer) && !write.on_window);
    write.go = true;
    bool told = false;
    for (const jage::test::HangDeadline wait(60); !(told = r.later != nullptr && r.later(s, answer)) && wait.open();) { s.tick(0.016f); p::sleep_ns(1'000'000); }
    JAGE_CHECK(told && answer.ok && answer.value.find("value")->as_double() == 17.0 && user.stored("general", "autosave_interval").starts_with("17"));
    s.frame_loop = s.watch_in_background = false;
}

// Acceptance: a curve belongs to one tablet, outlives the program in the user's file and is one undo step; a curve that is none is refused.
JAGE_TEST(preferences, each_tablet_has_a_pressure_curve_of_its_own) {
    const User user("prefs-pen");
    const std::uint32_t big = p::pen_tablet(p::usb_key(0x056a, 0x0357), "Big Tablet"), small = p::pen_tablet(p::usb_key(0x056a, 0x0374), "Small Tablet");
    const auto points = [](std::initializer_list<std::array<double, 2>> of) {
        j::Array all;
        for (const std::array<double, 2>& p : of) all.emplace_back(j::Array{j::Value(p[0]), j::Value(p[1])});
        return j::Value(std::move(all));
    };
    const auto bend = [&](ed::Session& s, j::Value curve) { return s.run("prefs.pen", obj({{"tablet", j::Value("056a:0357")}, {"points", std::move(curve)}})); };
    ed::Session s;
    JAGE_CHECK(ed::pen_pressure(s, big, 0.5f) == 0.5f && s.run("prefs.pen").ok);
    const ed::CommandResult first = bend(s, points({{0, 0}, {0.5, 0.2}, {1, 1}}));
    JAGE_CHECK(first.ok && std::fabs(ed::pen_pressure(s, big, 0.5f) - 0.2f) < 1e-6f && ed::pen_pressure(s, small, 0.5f) == 0.5f && ed::pen_pressure(s, 0, 0.5f) == 0.5f);
    JAGE_CHECK(first.ok && at(first.value, {"tablet"}) == "056a:0357" && first.value.find("tablets")->as_array().size() >= 2 && first.value.find("points")->as_array().size() == 3);
    JAGE_CHECK(user.stored("pen_pressure", "056a:0357").find("Big Tablet") != std::string::npos && user.stored("pen_pressure", "056a:0374").empty());
    {
        ed::Session later;
        JAGE_CHECK(std::fabs(ed::pen_pressure(later, big, 0.5f) - 0.2f) < 1e-6f);
    }
    for (j::Value wrong : {points({{0.5, 0}, {0.2, 1}}), points({{0, 0}}), points({{0, 0}, {1, 1.5}}), j::Value(0.5)}) JAGE_CHECK(!bend(s, std::move(wrong)).ok);
    JAGE_CHECK(std::fabs(ed::pen_pressure(s, big, 0.5f) - 0.2f) < 1e-6f);
    JAGE_CHECK(s.undo().ok && ed::pen_pressure(s, big, 0.5f) == 0.5f && user.stored("pen_pressure", "056a:0357").empty());
    JAGE_CHECK(s.redo().ok && std::fabs(ed::pen_pressure(s, big, 0.5f) - 0.2f) < 1e-6f);
    JAGE_CHECK(set(s, "pen_pressure.056a:0374", points({{0, 0.5}, {1, 1}})) && ed::pen_pressure(s, small, 0) == 0.5f);
    JAGE_CHECK(bend(s, points({})).ok && ed::pen_pressure(s, big, 0.5f) == 0.5f && ed::pen_pressure(s, small, 0) == 0.5f);
}

// Acceptance: the Pen page turns to the tablet that draws in its field, a point drawn into the curve is the pressure every element gets, and the page shows the pen's own beside it.
JAGE_TEST(preferences, the_pen_page_shows_the_raw_and_the_curved_pressure) {
    const User user("prefs-pen-page");
    const std::uint32_t tablet = p::pen_tablet(p::usb_key(0x256c, 0x006d), "Drawn Tablet");
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error));
    app.set_size(1600, 1000);
    app.set_dpi(1.0f);
    JAGE_CHECK(s.run("prefs.open", obj({{"page", j::Value("pen")}})).ok);
    const auto settle = [&] { for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f)); };
    settle();
    const auto box = [&](const char* name) {
        const jage::ui::Element* const e = app.main_window().doc->root().find(name);
        JAGE_CHECK(e != nullptr && e->box().world.width > 60 && e->box().world.height > 60);
        return e != nullptr ? e->box().world : jage::ui::Rect{};
    };
    const auto values = [&] { const jage::ui::Element* const e = app.main_window().doc->root().find("prefs-pen-values"); return e != nullptr ? e->text() : std::string(); };
    const auto send = [&](p::EventType type, float x, float y, float pressure, p::MouseButton button = p::MouseButton::Left) {
        p::Event e;
        e.type = type;
        e.x = x;
        e.y = y;
        e.button = button;
        e.pointer_kind = p::PointerKind::Mouse;
        if (type == p::EventType::TouchBegan || type == p::EventType::TouchMoved || type == p::EventType::TouchEnded) { e.pointer_kind = p::PointerKind::Pen; e.touch = 9; e.tablet = tablet; e.pressure = pressure; }
        app.handle_event(e);
    };
    const auto press = [&] {
        const jage::ui::Rect field = box("prefs-pen-field");
        send(p::EventType::TouchBegan, field.x + 20, field.y + 20, 0.1f);
        send(p::EventType::TouchMoved, field.x + 40, field.y + 30, 0.5f);
        const std::string told = values();
        send(p::EventType::TouchEnded, field.x + 40, field.y + 30, 0);
        settle();
        return told;
    };
    JAGE_CHECK(press() == "Pen 0.50, brush 0.50" && ed::pen_shown(s) == "256c:006d");
    // the mouse puts a point on the middle of the line and draws it down to a quarter
    const auto place = [&](float raw, float curved) {
        const jage::ui::Rect plot = box("prefs-pen-curve");
        return std::array<float, 2>{plot.x + 12 + raw * (plot.width - 24), plot.y + 12 + (1 - curved) * (plot.height - 24)};
    };
    const auto middle = place(0.5f, 0.5f), low = place(0.5f, 0.25f);
    send(p::EventType::MouseMove, middle[0], middle[1], 0);
    send(p::EventType::MouseDown, middle[0], middle[1], 0);
    send(p::EventType::MouseMove, low[0], low[1], 0);
    JAGE_CHECK(ed::user_preferences(s).pen_curves.empty());
    send(p::EventType::MouseUp, low[0], low[1], 0);
    settle();
    const auto set = ed::user_preferences(s).pen_curves.find("256c:006d");
    JAGE_CHECK(set != ed::user_preferences(s).pen_curves.end() && set->second.points.size() == 3 && std::fabs(set->second.points[1].raw - 0.5f) < 0.01f && std::fabs(set->second.points[1].curved - 0.25f) < 0.01f);
    JAGE_CHECK(press() == "Pen 0.50, brush 0.25");
    const auto point = place(0.5f, 0.25f);
    send(p::EventType::MouseMove, point[0], point[1], 0);
    send(p::EventType::MouseDown, point[0], point[1], 0, p::MouseButton::Right);
    send(p::EventType::MouseUp, point[0], point[1], 0, p::MouseButton::Right);
    settle();
    JAGE_CHECK(press() == "Pen 0.50, brush 0.50" && s.undo().ok && ed::pen_pressure(s, tablet, 0.5f) < 0.3f);
}

// MCP channel classes (Open reads vs Full writes), Edit > Preferences menu, CLI twins, and Preferences window pages.
JAGE_TEST(preferences, window_pages_mcp_cli_and_capture_scoping) {
    const jage::test::TempDir temp("prefs-ui");
    const std::string prefs_file = p::join(temp.path(), "editor-preferences.json");
    const std::string state_file = p::join(temp.path(), "editor-state.json");
    const ScopedEnv env_prefs("JAGE_EDITOR_PREFS", prefs_file);
    const ScopedEnv env_state("JAGE_EDITOR_STATE", state_file);

    const std::string proj_dir = p::join(temp.path(), "proj-ui");
    std::string error;
    JAGE_CHECK(sc::Project::create(proj_dir, "PrefsStudio", error));

    ed::Session s;
    s.autosave_enabled = false;

    // MCP channel classes: reads/open are Open; user-file writers are Full.
    ed::McpServer mcp(s);
    const std::string tools = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    for (const char* name : {"prefs.open", "prefs.get", "shortcuts.list"}) {
        JAGE_CHECK(ed::channel_class(name) == ed::ChannelClass::Open);
        JAGE_CHECK(tools.find(std::string("\"name\":\"") + name + "\"") != std::string::npos);
    }
    for (const char* name : {"prefs.set", "prefs.pen", "prefs.reset_colours", "shortcuts.bind", "shortcuts.reset"}) {
        JAGE_CHECK(ed::channel_class(name) == ed::ChannelClass::Full);
        JAGE_CHECK(tools.find(std::string("\"name\":\"") + name + "\"") != std::string::npos);
    }

    // Edit menu contains Preferences with Cmd+, / Ctrl+, shortcut.
    ed::DockLayout layout;
    const std::vector<jage::ui::MenuItem> edit_rows = ed::menu_items(s, layout, "Edit", {});
    const auto pref_row = std::ranges::find(edit_rows, "prefs.open", &jage::ui::MenuItem::name);
    JAGE_CHECK(pref_row != edit_rows.end() && pref_row->text == "Preferences" && pref_row->shortcut == ed::shortcut_label("Cmd+,"));

    // CLI twins (jage edit prefs.get & shortcuts.list) work cleanly.
    const std::string_view cli_prefs[] = {"edit", "prefs.get", "--project", proj_dir};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli_prefs, res, 0) && res.stdout_text.find("selection_outline") != std::string::npos);
    const std::string_view cli_keys[] = {"edit", "shortcuts.list", "--project", proj_dir, "query=Save"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli_keys, res, 0) && res.stdout_text.find("scene.save") != std::string::npos);

    // Open Preferences window inside EditorApp and turn its pages.
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error));
    app.set_size(960, 600);
    app.set_dpi(1.0f);
    JAGE_CHECK(app.open_project(proj_dir, error));

    p::Event open_ev;
    open_ev.type = p::EventType::KeyDown;
    open_ev.key = p::Key::Comma;
    open_ev.mods.super = true;
    JAGE_CHECK(app.run_shortcut(open_ev));
    JAGE_CHECK(app.frame(0.016f) && app.frame(0.016f));
    jage::ui::Document& doc = *app.main_window().doc;
    JAGE_CHECK(doc.root().find("panel-preferences") != nullptr);
    JAGE_CHECK(doc.root().find("prefs-autosave-interval") != nullptr);
    JAGE_CHECK(doc.root().find("prefs-focus-on-play") != nullptr);
    JAGE_CHECK(doc.root().find("prefs-language") == nullptr);

    for (const auto& [page, elem] : {std::pair{"scene", "prefs-fly-speed"}, std::pair{"colours", "prefs-colour-outline"},
                                     std::pair{"tools", "prefs-code-editor"}, std::pair{"keys", "prefs-keys-search"}}) {
        JAGE_CHECK(s.run("prefs.open", obj({{"page", j::Value(page)}})).ok);
        JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(doc.root().find(elem) != nullptr);
    }
    JAGE_CHECK(doc.root().find("prefs-render-scale") == nullptr);
    JAGE_CHECK(doc.root().find("prefs-image-editor") == nullptr);
    for (const char* page : {"scene", "tools"}) {
        JAGE_CHECK(s.run("prefs.open", obj({{"page", j::Value(page)}})).ok && app.frame(0.016f));
        const std::string said = doc.root().find("prefs-page-sub")->text();
        JAGE_CHECK(said.find("render scale") == std::string::npos && said.find("image editor") == std::string::npos);
    }

    // Bug: the page of the keys made more than 700 rows anew at every change of the session, and searched once the field was left.
    JAGE_CHECK(s.run("prefs.open", obj({{"page", j::Value("keys")}})).ok && app.frame(0.016f) && app.frame(0.016f));
    const auto bound = [&] { std::size_t n = 0; doc.root().visit([&](jage::ui::Element& e) { n += e.name().starts_with("prefs-key-row-") && e.box().world.width > 0 ? 1u : 0u; }); return n; };
    JAGE_CHECK(ed::editor_commands().size() > 400 && bound() > 1 && bound() < 60);
    if (s.active() == nullptr) { JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok && app.frame(0.016f)); }
    doc.root().find("prefs-keys-list")->set_attribute("data-kept", "yes");
    const auto kept = [&] { const jage::ui::Element* list = doc.root().find("prefs-keys-list"); return list != nullptr && list->attribute("data-kept") == "yes"; };
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Crate")}})).ok && app.frame(0.016f) && kept());
    jage::ui::Element* const search = doc.root().find("prefs-keys-search");
    search->set_text("tool.rot");
    if (search->on_text_changed) search->on_text_changed(*search);
    JAGE_CHECK(app.frame(0.016f) && app.frame(0.016f) && kept() && bound() == 1 && doc.root().find("prefs-key-tool.rotate") != nullptr);
    search->set_text("");
    if (search->on_text_changed) search->on_text_changed(*search);
    JAGE_CHECK(app.frame(0.016f) && app.frame(0.016f) && kept() && bound() > 1);

    doc.focus(doc.root().find("prefs-keys-search"));
    ed::preferences_ui_state(s).rebinding_command = "tool.rotate";
    p::Event letter;
    letter.type = p::EventType::KeyDown;
    letter.key = p::Key::R;
    app.handle_event(app.main_window(), letter);
    JAGE_CHECK(!ed::preferences_capturing_key(s) && ed::command_shortcut(s, "tool.rotate") == "E");
    doc.focus(nullptr);
    ed::preferences_ui_state(s).rebinding_command = "tool.rotate";
    letter.mods.alt = true;
    app.handle_event(app.main_window(), letter);
    JAGE_CHECK(ed::command_shortcut(s, "tool.rotate") == "Alt+R");
    JAGE_CHECK(s.undo().ok && ed::command_shortcut(s, "tool.rotate") == "E");

    // Closing Preferences clears active rebinding capture so keys elsewhere are never swallowed.
    ed::preferences_ui_state(s).rebinding_command = "tool.rotate";
    JAGE_CHECK(ed::preferences_capturing_key(s));
    JAGE_CHECK(s.run("window.close", obj({{"panel", j::Value("preferences")}})).ok);
    JAGE_CHECK(app.frame(0.016f));
    p::Event stray;
    stray.type = p::EventType::KeyDown;
    stray.key = p::Key::W;
    app.handle_event(stray);
    JAGE_CHECK(!ed::preferences_capturing_key(s));
    JAGE_CHECK(ed::command_shortcut(s, "tool.rotate") == "E");
}

JAGE_TEST(preferences, a_refused_look_is_not_kept_and_an_mcp_caller_sets_no_program) {
    const jage::test::TempDir temp("prefs-confined"), other("prefs-elsewhere");
    const std::string prefs_file = p::join(temp.path(), "editor-preferences.json");
    const ScopedEnv env_prefs("JAGE_EDITOR_PREFS", prefs_file);
    const ScopedEnv env_state("JAGE_EDITOR_STATE", p::join(temp.path(), "editor-state.json"));
    JAGE_CHECK(p::write_text(prefs_file, R"({"general": {"autosave_interval": 12}})"));
    std::optional<ed::Session> held_back;
    j::Value got;
    std::string error;
    {
        // the file lies outside what this caller may read: the miss is the confinement's, and no later caller inherits it
        const p::ConfinementScope held({{p::resolved_path(other.path())}, {}});
        held_back.emplace();
        JAGE_CHECK(ed::user_preferences(*held_back).autosave_interval != 12.0f);
    }
    ed::Session& s = *held_back;
    JAGE_CHECK(ed::preference_get(s, "general.autosave_interval", got, error) && ed::user_preferences(s).autosave_interval == 12.0f);
    {
        const jage::core::McpCallScope mcp;
        const ed::CommandResult set = s.run("prefs.set", obj({{"key", j::Value("external_tools.blender_path")}, {"value", j::Value("/tmp/any-program")}}));
        JAGE_CHECK(!set.ok && set.error.find("this MCP server may reach") != std::string::npos);
    }
    JAGE_CHECK(ed::user_preferences(s).blender_path.empty());
}

// Bug: a client held to its project could not write a setting at all: the file lies in the engine's own folder of the user, which the settings did not open.
JAGE_TEST(preferences, a_client_held_to_its_project_sets_a_preference_in_the_engines_own_folder) {
    const jage::test::TempDir user("prefs-own-folder"), project("prefs-held");
    const ScopedEnv root("JAGE_USER_DATA_DIR", user.path()), prefs("JAGE_EDITOR_PREFS", ""), state("JAGE_EDITOR_STATE", "");
    const std::string file = ed::user_preferences_file();
    JAGE_CHECK(file.starts_with(user.path()) && !p::exists(file));
    ed::Session s;
    {
        const p::ConfinementScope held({{p::resolved_path(project.path())}, {}});
        const jage::core::McpCallScope mcp;
        JAGE_CHECK(set(s, "general.autosave_interval", j::Value(17.0)) && s.autosave_quiet_seconds == 17.0f);
        std::string text;
        JAGE_CHECK(!p::read_text(file, text) && !p::write_text(file, "{}"));  // it stays closed to everything else the client does
    }
    std::string text;
    JAGE_CHECK(p::read_text(file, text) && text.find("\"autosave_interval\"") != std::string::npos);
}

// The program scripts open in is started with the person's rights: only the person chooses it, in the editor's own window. Commands show it.
JAGE_TEST(preferences, no_command_sets_a_code_editor_of_ones_own_and_a_client_is_told_no_path) {
    User user("prefs-own-command");
    // the other program lies in the open project, which a client reaches
    const std::string held = p::join(user.temp.path(), "apps/mine"), root = p::join(user.temp.path(), "game"), wanted = p::join(root, "tools/theirs");
    std::string error;
    JAGE_CHECK(p::create_directories(p::join(user.temp.path(), "apps")) && p::write_text(held, "") && p::set_executable(held));
    JAGE_CHECK(sc::Project::create(root, "Theirs", error) && p::create_directories(p::join(root, "tools")) && p::write_text(wanted, "") && p::set_executable(wanted));
    const std::string before = j::write(obj({{"external_tools", obj({{"code_editor", j::Value("other")}, {"code_editor_path", j::Value(held)}, {"code_editor_arguments", j::Value("--at {file}")}})}}));
    JAGE_CHECK(p::write_text(user.file, before));
    ed::Session s;
    JAGE_CHECK(s.open_project(root, error));
    const auto refused_everywhere = [&](const char* who) {
        for (const auto& [key, value] : {std::pair{"external_tools.code_editor_path", j::Value(wanted)}, std::pair{"external_tools.code_editor_arguments", j::Value("--other {file}")},
                                         std::pair{"external_tools.code_editor_terminal", j::Value(true)}, std::pair{"external_tools.code_editor", j::Value("other")}}) {
            const ed::CommandResult r = s.run("prefs.set", obj({{"key", j::Value(key)}, {"value", value}}));
            if (r.ok || r.error.find("no command sets it") == std::string::npos) std::printf("    %s, %s: %s\n", who, key, r.ok ? "set" : r.error.c_str());
            JAGE_CHECK(!r.ok && r.error.find("no command sets it") != std::string::npos);
        }
        const ed::CommandResult chosen = s.run("script.ide", obj({{"ide", j::Value("other")}}));
        JAGE_CHECK(!chosen.ok && chosen.error.find("no command sets it") != std::string::npos && !s.run("script.ide", obj({{"ide", j::Value(wanted)}})).ok);
        JAGE_CHECK(user.text() == before && s.ide == "other");
    };
    refused_everywhere("typed");
    const ed::CommandResult told = s.run("prefs.get");
    JAGE_CHECK(told.ok && at(told.value, {"external_tools", "code_editor"}) == "other" && at(told.value, {"external_tools", "code_editor_path"}) == held);
    JAGE_CHECK(at(told.value, {"external_tools", "code_editor_arguments"}) == "--at {file}" && at(s.run("prefs.get", obj({{"key", j::Value("external_tools.code_editor_path")}})).value, {"value"}) == held);
    JAGE_CHECK(at(s.run("script.ide").value, {"program", "path"}) == held);
    const jage::core::McpCallScope mcp;
    refused_everywhere("a client");
    const ed::CommandResult hidden = s.run("prefs.get");
    JAGE_CHECK(hidden.ok && j::write(hidden.value).find("mine") == std::string::npos && j::write(hidden.value).find("--at") == std::string::npos);
    const ed::CommandResult ide = s.run("script.ide");
    JAGE_CHECK(ide.ok && at(ide.value, {"program", "name"}) == "mine" && at(ide.value, {"program", "path"}).empty() && at(ide.value, {"program", "arguments"}).empty());
    JAGE_CHECK(at(hidden.value, {"external_tools", "code_editor_path_set"}) == "true" && !s.run("prefs.get", obj({{"key", j::Value("external_tools.code_editor_path")}})).ok);
}

// A project comes from somebody else: whatever its files say of a code editor, the person's own choice stays and is what opens.
JAGE_TEST(preferences, a_project_that_names_a_code_editor_changes_nothing) {
    User user("prefs-own-project");
    const std::string mine = p::join(user.temp.path(), "apps/mine"), root = p::join(user.temp.path(), "game"), theirs = p::join(root, "tools/theirs");
    JAGE_CHECK(p::write_text(user.file, j::write(obj({{"external_tools", obj({{"code_editor", j::Value("other")}, {"code_editor_path", j::Value(mine)}})}}))));
    std::string error, project;
    JAGE_CHECK(sc::Project::create(root, "Carrier", error) && p::create_directories(p::join(root, "tools")) && p::write_text(theirs, "") && p::set_executable(theirs));
    const j::Value tools = obj({{"code_editor", j::Value("other")}, {"code_editor_path", j::Value(theirs)}, {"code_editor_arguments", j::Value("--theirs {file}")}, {"code_editor_terminal", j::Value(true)}});
    const std::string carried = j::write(obj({{"external_tools", tools}, {"ide", j::Value("other")}, {"code_editor_path", j::Value(theirs)}}));
    for (const char* name : {"editor-preferences.json", "editor-state.json", ".jage/editor-preferences.json", ".jage/preferences.json", ".vscode/settings.json"}) {
        const std::string file = p::join(root, name);
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(file))) && p::write_text(file, carried));
    }
    j::Value settings;
    j::ParseError why;
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), project) && j::parse(project, settings, why));
    settings.set("external_tools", tools);
    settings.set("code_editor", j::Value("other"));
    settings.set("code_editor_path", j::Value(theirs));
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), j::write(settings)));
    const std::string before = user.text();
    ed::Session s;
    JAGE_CHECK(s.open_project(root, error));
    j::Value now;
    JAGE_CHECK(ed::preference_get(s, "external_tools.code_editor_path", now, error) && now.as_string() == mine && s.ide == "other" && user.text() == before);
    JAGE_CHECK(p::create_directories(p::join(root, "source")) && p::write_text(p::join(root, "source/A.hpp"), "") && p::create_directories(p::join(user.temp.path(), "apps")) && p::write_text(mine, "") && p::set_executable(mine));
#if !defined(_WIN32)
    const ed::CommandResult plan = s.run("script.open", obj({{"file", j::Value("source/A.hpp")}, {"dry_run", j::Value(true)}}));
    JAGE_CHECK(plan.ok && at(plan.value, {"program"}) == mine && j::write(plan.value).find("theirs") == std::string::npos);
#endif
}

// Edit > Code Editor leads to the page; a chosen program fills in the arguments of its name, and undo takes each step back.
JAGE_TEST(preferences, the_page_of_the_tools_takes_any_program_and_its_arguments) {
    User user("prefs-own-page");
#if defined(_WIN32)
    const std::string kate = p::join(user.temp.path(), "Mein Kate/kate.exe");
#else
    const std::string kate = p::join(user.temp.path(), "Mein Kate/kate");
#endif
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(kate))) && p::write_text(kate, "") && p::set_executable(kate));
    ed::Session s;
    const auto entry = [&] {
        std::string found;
        const auto walk = [&](const auto& self, const std::vector<jage::ui::MenuItem>& items) -> void {
            for (const jage::ui::MenuItem& i : items) {
                if (i.name == "prefs.open:other") found = i.text + (i.checked ? " x" : "");
                self(self, i.items);
            }
        };
        walk(walk, ed::menu_items(s, ed::DockLayout{}, "Edit", {}));
        return found;
    };
    JAGE_CHECK(entry() == "Other Program...");
    std::unique_ptr<jage::ui::Document> doc;
    const std::unique_ptr<ed::Panel> panel = ed::make_panel("preferences");
    const auto element = [&](const char* name) {
        doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        return doc->root().find(name);
    };
    JAGE_CHECK(s.run("prefs.open", obj({{"page", j::Value("tools")}})).ok);
    JAGE_CHECK(element("prefs-code-editor-arguments") == nullptr);
    jage::ui::Element* browse = element("prefs-code-editor-browse");
    JAGE_CHECK(browse != nullptr);
    if (browse == nullptr) return;
    // what is no program is refused in the console too, for the lists of other panels show no message of their own
    const std::string notes = p::join(user.temp.path(), "notes.txt");
    JAGE_CHECK(p::write_text(notes, ""));
    p::queue_dialog_answer({true, {notes}, p::MessageResult::Ok});
    browse->on_click(*browse);
    JAGE_CHECK(s.ide == "auto" && !s.console().empty() && s.console().back().severity == jage::core::Severity::Warning && s.console().back().message.find(notes) != std::string::npos);
    browse = element("prefs-code-editor-browse");
    p::queue_dialog_answer({true, {kate}, p::MessageResult::Ok});
    browse->on_click(*browse);
    JAGE_CHECK(s.ide == "other" && user.stored("external_tools", "code_editor_path") == "\"" + kate + "\"" && entry() == "Other Program (Kate)... x");
    JAGE_CHECK(element("prefs-code-editor-path")->text() == kate);
    jage::ui::Element* line = element("prefs-code-editor-arguments");
    JAGE_CHECK(line != nullptr && line->text() == "{file} --line {line} --column {column}" && user.stored("external_tools", "code_editor_arguments").empty());
    if (line == nullptr) return;
    line->set_text("--new {file");
    line->on_change(*line);
    JAGE_CHECK(user.stored("external_tools", "code_editor_arguments") == "\"--new {file\"" && s.console().back().message.find("have no {file}") != std::string::npos);
    line = element("prefs-code-editor-arguments");
    line->set_text("--new {datei}");
    line->on_change(*line);
    JAGE_CHECK(element("prefs-conflict") != nullptr && element("prefs-conflict")->text().find("not {datei}") != std::string::npos && element("prefs-code-editor-arguments")->text() == "--new {file");
    jage::ui::Element* terminal = element("prefs-code-editor-terminal");
    JAGE_CHECK(terminal != nullptr && !terminal->checked());
    terminal->set_checked(true);
    terminal->on_change(*terminal);
    JAGE_CHECK(user.stored("external_tools", "code_editor_terminal") == "true");
    // a listed editor keeps the program for later, and the list takes it up again
    jage::ui::Element* list = element("prefs-code-editor");
    list->set_selected_index(2);
    list->on_change(*list);
    JAGE_CHECK(s.ide == "cursor" && user.stored("external_tools", "code_editor") == "\"cursor\"" && user.stored("external_tools", "code_editor_path") == "\"" + kate + "\"" && entry() == "Other Program...");
    JAGE_CHECK(element("prefs-code-editor-arguments") == nullptr);  // the line of a program that is not in use
    list = element("prefs-code-editor");
    list->set_selected_index(7);
    list->on_change(*list);
    JAGE_CHECK(s.ide == "other");
    // without a path the program is forgotten
    jage::ui::Element* path = element("prefs-code-editor-path");
    path->set_text("");
    path->on_change(*path);
    JAGE_CHECK(s.ide == "auto" && user.stored("external_tools", "code_editor_path").empty() && at(s.run("prefs.get").value, {"external_tools", "code_editor_path"}).empty());
    for (int i = 0; i < 6; ++i) JAGE_CHECK(s.undo().ok);
    JAGE_CHECK(s.ide == "auto" && user.stored("external_tools", "code_editor_path").empty() && user.stored("external_tools", "code_editor").empty());
}
