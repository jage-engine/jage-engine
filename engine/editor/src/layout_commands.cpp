// Per-user named dock layouts and layout/maximise commands (manual 14, "Docking and layouts").
#include "edit_step.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"

#include <algorithm>
#include <cctype>
#include <utility>
#include <memory>

namespace jage::editor {

constinit core::Registry<LayoutEntry> layout_registry{"editor layouts", "editor", [](const LayoutEntry& l) noexcept { return l.id; }};

namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string trim_copy(std::string_view s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a])) != 0) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])) != 0) --b;
    return std::string(s.substr(a, b - a));
}

bool read_layouts_doc(Value& out, std::string& error) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::EditorState, platform::join(platform::engine_data_directory(), "editor-layouts.json"), platform::EngineFolderOnly{});
    out = Value(Object{});
    const std::string path = layouts_file();
    if (!platform::exists(path)) return true;
    std::string raw;
    if (!platform::read_text(path, raw)) { error = "cannot read " + path; return false; }
    core::json::ParseError perr;
    if (!core::json::parse(raw, out, perr) || out.type() != core::json::Type::Object) {
        error = "invalid JSON in " + path;
        out = Value(Object{});
        return false;
    }
    return true;
}

bool write_layouts_doc(const Value& doc, std::string& error) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::EditorState, platform::join(platform::engine_data_directory(), "editor-layouts.json"), platform::EngineFolderOnly{});
    const std::string path = layouts_file();
    (void)platform::make_folder_of(path);
    if (!platform::write_text(path, core::json::write(doc) + "\n")) {
        error = "cannot write " + path;
        return false;
    }
    return true;
}

DockLayout current_layout_of(Session& s) {
    if (s.sync_layout_hook) s.sync_layout_hook();
    DockLayout l(s);
    if (!s.layout.is_null()) (void)l.from_json(s.layout);
    return l;
}

// A layout put in place of the one before, one undo step when they differ. What a person arranged since is what a turn leaves behind.
void step_layout(Session& s, std::string title, const Value& before, std::string was_active) {
    if (core::json::write(before) == core::json::write(s.layout) && was_active == s.active_layout) return;
    struct Side { Value layout; std::string name; };
    const auto sides = std::make_shared<std::pair<Side, Side>>(Side{before, std::move(was_active)}, Side{s.layout, s.active_layout});
    step_by(s, std::move(title), [sides](Session& at, bool redone) {
        (redone ? sides->first : sides->second) = Side{current_layout_of(at).to_json(), at.active_layout};
        const Side& to = redone ? sides->second : sides->first;
        at.layout = to.layout;
        at.active_layout = to.name;
        at.window_request = "layout_apply:" + to.name;
        at.touch("window");
    });
}

Array layout_names_array() {
    Array arr;
    const std::vector<std::string> saved = saved_layout_names();
    for (const std::string& n : saved) arr.emplace_back(n);
    for (const LayoutEntry& l : layout_registry.all()) if (std::find(saved.begin(), saved.end(), l.title) == saved.end()) arr.emplace_back(std::string(l.title));
    return arr;
}

CommandResult cmd_layout_save(Session& s, const CommandArgs& a) {
    const std::string name = trim_copy(a.str("name"));
    if (name.empty()) return CommandResult::fail("name is required");
    const DockLayout l = current_layout_of(s);
    const Value snapshot = l.to_json();
    std::string error, none;
    Value replaced;
    if (!load_named_layout(name, replaced, none)) replaced = Value();
    if (!save_named_layout(name, snapshot, error)) return CommandResult::fail(error);
    if (core::json::write(replaced) != core::json::write(snapshot))
        step_by(s, "Save Layout " + name, [name, replaced, snapshot, was_active = s.active_layout](Session& at, bool redone) {
            std::string failed;
            Value now;
            if (!load_named_layout(name, now, failed)) now = Value();
            if (core::json::write(now) != core::json::write(redone ? replaced : snapshot)) {
                at.log(core::Severity::Warning, "window", "the layout " + name + " was saved again since and stays");
                return;
            }
            const Value& to = redone ? snapshot : replaced;
            if (!(to.is_null() ? delete_named_layout(name, failed) : save_named_layout(name, to, failed))) at.log(core::Severity::Warning, "window", failed);
            if (at.active_layout == (redone ? was_active : name)) at.active_layout = redone ? name : was_active;
            at.touch("window");
        });
    s.layout = snapshot;
    s.active_layout = name;
    s.touch("window");
    Object o;
    o.emplace_back("name", Value(name));
    o.emplace_back("saved", Value(true));
    o.emplace_back("file", Value(layouts_file()));
    o.emplace_back("layouts", Value(layout_names_array()));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult cmd_layout_load(Session& s, const CommandArgs& a) {
    std::string name = trim_copy(a.str("name"));
    if (name.empty()) return CommandResult::fail("name is required");
    const auto& brought = layout_registry.all();
    const auto library = std::find_if(brought.begin(), brought.end(), [&](const LayoutEntry& l) { return l.id == name || l.title == name; });
    if (library != brought.end()) name = std::string(library->title);
    Value loaded;
    if (name == "Default") {
        DockLayout def;
        loaded = def.to_json();
    } else {
        std::string error;
        core::json::ParseError wrong;
        if (!load_named_layout(name, loaded, error) && (library == brought.end() || !core::json::parse(library->layout, loaded, wrong))) return CommandResult::fail(error);
        DockLayout check(s);
        if (!check.from_json(loaded)) return CommandResult::fail("saved layout '" + name + "' is malformed");
        loaded = check.to_json();
    }
    const Value before = current_layout_of(s).to_json();
    const std::string was_active = s.active_layout;
    s.layout = loaded;
    s.active_layout = name;
    step_layout(s, "Load Layout " + name, before, was_active);
    s.window_request = "layout_apply:" + name;
    s.touch("window");
    Object o;
    o.emplace_back("name", Value(name));
    o.emplace_back("loaded", Value(true));
    o.emplace_back("layout", std::move(loaded));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult cmd_layout_reset(Session& s, const CommandArgs&) {
    DockLayout def;
    Value snapshot = def.to_json();
    const Value before = current_layout_of(s).to_json();
    const std::string was_active = s.active_layout;
    s.layout = snapshot;
    s.active_layout = "Default";
    step_layout(s, "Reset Layout", before, was_active);
    s.window_request = "reset";
    s.touch("window");
    Object o;
    o.emplace_back("name", Value("Default"));
    o.emplace_back("layout", std::move(snapshot));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult cmd_panel_maximise(Session& s, const CommandArgs& a) {
    DockLayout l = current_layout_of(s);
    std::string target = a.str("panel");
    const Value* want_v = a.get("maximised");
    if (want_v != nullptr && want_v->type() != core::json::Type::Bool) return CommandResult::fail("maximised is true or false");
    if (want_v != nullptr && !want_v->as_bool()) {
        (void)l.unmaximise();
    } else if (target.empty() && want_v == nullptr && l.is_maximised()) {
        (void)l.unmaximise();
    } else {
        if (target.empty()) {
            if (s.maximise_target_hook) target = s.maximise_target_hook();
            if (target.empty() || !l.contains(target)) {
                if (l.contains("viewport")) target = "viewport";
                else if (const auto all = l.panels(); !all.empty()) target = all.front();
            }
        }
        if (target.empty()) return CommandResult::fail("no panel to maximise");
        if (panel_info(target, &s) == nullptr) return CommandResult::fail("unknown panel: " + target);
        if (!l.contains(target)) return CommandResult::fail("panel is not open: " + target);
        if (want_v != nullptr && want_v->as_bool()) {
            if (l.maximised() != target && !l.maximise(target)) return CommandResult::fail("cannot maximise " + target);
        } else {
            if (!l.maximise(target)) return CommandResult::fail("cannot maximise " + target);
        }
    }
    s.layout = l.to_json();
    s.window_request = "maximise:" + l.maximised();
    s.touch("window");
    Object o;
    o.emplace_back("maximised", Value(l.is_maximised()));
    o.emplace_back("panel", Value(l.maximised()));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult cmd_window_dock(Session& s, const CommandArgs& a) {
    const std::string panel = a.str("panel"), beside = a.str("beside");
    std::string edge = a.str("edge");
    if (edge.empty()) edge = "tab";
    const PanelInfo* info = panel_info(panel, &s);
    if (info == nullptr || info->overlay) return CommandResult::fail("unknown panel: " + panel);
    DockLayout l = current_layout_of(s);
    if (panel == beside) return CommandResult::fail("panel and beside name the same panel");
    if (!l.contains(beside)) return CommandResult::fail("panel is not open: " + beside);
    DockEdge at = DockEdge::Center;
    if (!parse_dock_edge(edge, at)) return CommandResult::fail("edge is tab, left, right, top or bottom");
    if (!l.dock(panel, beside, at)) return CommandResult::fail("cannot dock " + panel);
    s.layout = l.to_json();
    s.window_request = "dock:" + panel + "\n" + beside + "\n" + edge;
    s.touch("window");
    Object o;
    o.emplace_back("panel", Value(panel));
    o.emplace_back("beside", Value(beside));
    o.emplace_back("edge", Value(edge));
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kDock[] = {
    {"panel", "string", "panel id to dock (window.show lists them)", true},
    {"beside", "string", "an open panel it goes beside", true},
    {"edge", "string", "tab (default), left, right, top or bottom", false},
};
constexpr CommandParam kLayoutName[] = {{"name", "string", "named layout (Default resets to the built-in layout)", true}};
constexpr CommandParam kNone[] = {{"", "", "", false}};
constexpr CommandParam kPanelMaximise[] = {
    {"panel", "string", "panel id to maximise or restore (omit to toggle the hovered or active panel)", false},
    {"maximised", "bool", "explicit true to maximise or false to restore (omit to toggle)", false},
};
}  // namespace

std::string layouts_file() {
    std::string named;
    if (platform::get_env("JAGE_EDITOR_LAYOUTS", named) && !named.empty()) return named;
    std::string state;
    if (platform::get_env("JAGE_EDITOR_STATE", state) && !state.empty()) {
        const std::string dir = std::string(platform::parent_path(state));
        return dir.empty() ? "editor-layouts.json" : platform::join(dir, "editor-layouts.json");
    }
    return platform::join(platform::engine_data_directory(), "editor-layouts.json");
}

std::vector<std::string> saved_layout_names() {
    Value doc;
    std::string ignored;
    if (!read_layouts_doc(doc, ignored)) return {};
    const Value* map = doc.find("layouts");
    if (map == nullptr || map->type() != core::json::Type::Object) return {};
    std::vector<std::string> names;
    for (const auto& [k, v] : map->as_object()) {
        if (!k.empty() && k != "Default" && v.type() == core::json::Type::Object) names.push_back(k);
    }
    std::sort(names.begin(), names.end());
    return names;
}

bool save_named_layout(std::string_view raw_name, const Value& layout_json, std::string& error) {
    const std::string name = trim_copy(raw_name);
    if (name.empty()) { error = "layout name is required"; return false; }
    if (name == "Default") { error = "Default is built in; pick another name"; return false; }
    if (name.size() > 64) { error = "layout name is at most 64 characters"; return false; }
    Value doc;
    if (!read_layouts_doc(doc, error)) return false;
    doc.set("version", Value(static_cast<std::int64_t>(1)));
    Value layouts = doc.find("layouts") != nullptr && doc.find("layouts")->type() == core::json::Type::Object
        ? *doc.find("layouts")
        : Value(Object{});
    layouts.set(name, layout_json);
    doc.set("layouts", std::move(layouts));
    return write_layouts_doc(doc, error);
}

bool load_named_layout(std::string_view raw_name, Value& out_layout, std::string& error) {
    const std::string name = trim_copy(raw_name);
    if (name.empty()) { error = "layout name is required"; return false; }
    Value doc;
    if (!read_layouts_doc(doc, error)) return false;
    const Value* map = doc.find("layouts");
    if (map != nullptr && map->type() == core::json::Type::Object) {
        if (const Value* found = map->find(name); found != nullptr && found->type() == core::json::Type::Object) {
            out_layout = *found;
            return true;
        }
    }
    const std::vector<std::string> avail = saved_layout_names();
    std::string hint = "Default";
    for (const std::string& n : avail) hint += ", " + n;
    error = "unknown layout '" + name + "' (available: " + hint + ")";
    return false;
}

bool delete_named_layout(std::string_view raw_name, std::string& error) {
    const std::string name = trim_copy(raw_name);
    if (name.empty() || name == "Default") { error = "cannot delete Default layout"; return false; }
    Value doc;
    if (!read_layouts_doc(doc, error)) return false;
    const Value* map = doc.find("layouts");
    if (map == nullptr || map->type() != core::json::Type::Object || map->find(name) == nullptr) {
        error = "unknown layout '" + name + "'";
        return false;
    }
    Object kept;
    for (const auto& [k, v] : map->as_object())
        if (k != name) kept.emplace_back(k, v);
    doc.set("layouts", Value(std::move(kept)));
    return write_layouts_doc(doc, error);
}

void link_layout_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("layout.save", "Save Layout", "Window", "", "saves the current dock layout under a name in Window > Layouts", kLayoutName, &cmd_layout_save, false, false, false, None);
JAGE_EDITOR_COMMAND("layout.load", "Load Layout", "Window", "", "restores a saved named dock layout (or Default)", kLayoutName, &cmd_layout_load, false, false, false, None);
JAGE_EDITOR_COMMAND("layout.reset", "Reset Layout to Default", "Window", "", "restores the built-in default dock layout", kNone, &cmd_layout_reset, false, false, false, None);
JAGE_EDITOR_COMMAND("window.dock", "Dock Panel", "Window", "", "docks a panel as a tab beside an open one, or at an edge of its group", kDock, &cmd_window_dock, false, false, false, None);
JAGE_EDITOR_COMMAND("panel.maximise", "Maximise Panel", "Window", "Shift+Space", "toggles maximised view on the hovered, active or named panel and restores the layout on repeat", kPanelMaximise, &cmd_panel_maximise, false, false, false, None);
