// Per-user editor preferences, live colour/viewport/tool defaults, and customizable keyboard shortcuts.
#include "jage/editor/preferences.hpp"
#include "jage/platform/confine.hpp"
#include "jage/editor/launch.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/tour.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/ui/window_host.hpp"

namespace jage::editor {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kPrefsStateKey = "editor.preferences";

#ifdef __APPLE__
constexpr bool kMacShortcuts = true;
#else
constexpr bool kMacShortcuts = false;
#endif

Value obj(std::initializer_list<std::pair<const char*, Value>> fields) {
    Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return Value(std::move(o));
}

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Thread-safe mirror of the keys in effect, so stateless tooltip helpers reflect a change immediately.
struct ActiveKeyMirror {
    std::mutex mutex;
    std::shared_ptr<const KeyTable> keys;
};

ActiveKeyMirror& active_key_mirror() {
    static ActiveKeyMirror mirror;
    return mirror;
}

const KeyTable& default_keys() {
    static const KeyTable keys({}, {});
    return keys;
}

std::string shortcut_in(const KeyTable& keys, std::string_view command, std::string_view place) {
    for (std::string_view at = place;; at = at.substr(0, at.find('/') == std::string_view::npos ? 0 : at.find('/'))) {
        if (const KeyRow* r = keys.find(at, command); r != nullptr && (at.empty() || !r->keys.empty())) return r->keys;
        if (at.empty()) return {};
    }
}

bool parse_color_value(const Value& v, std::array<float, 3>& out) noexcept {
    if (v.type() == Type::String) return parse_hex_color_rgb(v.as_string(), out);
    if (v.type() == Type::Array && v.as_array().size() >= 3) {
        const Array& a = v.as_array();
        if (!a[0].is_number() || !a[1].is_number() || !a[2].is_number()) return false;
        out[0] = std::clamp(static_cast<float>(a[0].as_double()), 0.0f, 1.0f);
        out[1] = std::clamp(static_cast<float>(a[1].as_double()), 0.0f, 1.0f);
        out[2] = std::clamp(static_cast<float>(a[2].as_double()), 0.0f, 1.0f);
        return true;
    }
    return false;
}

// The points of a curve, [pressure of the pen, pressure of the brush] each, to the fourth decimal.
double fourth(float v) { return std::round(static_cast<double>(v) * 1e4) / 1e4; }
Value points_of(const platform::PressureCurve& curve) {
    core::json::Array out;
    for (const platform::PressurePoint& p : curve) out.emplace_back(core::json::Array{Value(fourth(p.raw)), Value(fourth(p.curved))});
    return Value(std::move(out));
}
bool read_points(const Value& v, platform::PressureCurve& out, std::string& why) {
    out.clear();
    why = "a pressure curve is an array of points, each [pressure of the pen, pressure of the brush] from 0 to 1";
    if (v.type() != Type::Array) return false;
    for (const Value& p : v.as_array()) {
        if (p.type() != Type::Array || p.as_array().size() != 2 || !p.as_array()[0].is_number() || !p.as_array()[1].is_number()) return false;
        out.push_back({static_cast<float>(p.as_array()[0].as_double()), static_cast<float>(p.as_array()[1].as_double())});
    }
    return platform::pressure_curve_fits(out, why);
}
constexpr std::string_view kPenKey = "pen_pressure.";  // and the tablet's key
Value pen_curves_of(const UserPreferences& p) {
    Object out;
    for (const auto& [tablet, curve] : p.pen_curves) out.emplace_back(tablet, obj({{"name", Value(curve.name)}, {"points", points_of(curve.points)}}));
    return Value(std::move(out));
}

void read_into_prefs(const Value& root, UserPreferences& p) {
    p = UserPreferences{};
    if (root.type() != Type::Object) return;
    if (const Value* gen = root.find("general"); gen != nullptr && gen->type() == Type::Object) {
        if (const Value* v = gen->find("autosave_enabled"); v != nullptr && v->type() == Type::Bool) p.autosave_enabled = v->as_bool();
        if (const Value* v = gen->find("autosave_interval"); v != nullptr && v->is_number()) p.autosave_interval = std::clamp(static_cast<float>(v->as_double()), 1.0f, 600.0f);
    }
    if (const Value* sv = root.find("scene_view"); sv != nullptr && sv->type() == Type::Object) {
        if (const Value* v = sv->find("fly_speed"); v != nullptr && v->is_number()) {
            p.fly_speed = std::clamp(static_cast<float>(v->as_double()), 0.1f, 1000.0f);
            p.fly_speed_chosen = true;
        }
        if (const Value* v = sv->find("fly_fast_multiplier"); v != nullptr && v->is_number()) p.fly_fast_multiplier = std::clamp(static_cast<float>(v->as_double()), 1.0f, 10.0f);
        if (const Value* v = sv->find("fly_acceleration"); v != nullptr && v->type() == Type::Bool) p.fly_acceleration = v->as_bool();
        if (const Value* v = sv->find("snap_enabled"); v != nullptr && v->type() == Type::Bool) p.snap_enabled = v->as_bool();
        if (const Value* v = sv->find("snap_world"); v != nullptr && v->type() == Type::Bool) p.snap_world = v->as_bool();
        if (const Value* v = sv->find("snap_move"); v != nullptr && v->is_number()) p.snap_move = std::clamp(static_cast<float>(v->as_double()), 0.01f, 100.0f);
        if (const Value* v = sv->find("snap_rotate"); v != nullptr && v->is_number()) p.snap_rotate = std::clamp(static_cast<float>(v->as_double()), 1.0f, 180.0f);
        if (const Value* v = sv->find("snap_scale"); v != nullptr && v->is_number()) p.snap_scale = std::clamp(static_cast<float>(v->as_double()), 0.01f, 10.0f);
    }
    if (const Value* col = root.find("colours"); col != nullptr && col->type() == Type::Object) {
        if (const Value* v = col->find("selection_outline")) (void)parse_color_value(*v, p.selection_outline);
        if (const Value* v = col->find("gizmo_x")) (void)parse_color_value(*v, p.gizmo_x);
        if (const Value* v = col->find("gizmo_y")) (void)parse_color_value(*v, p.gizmo_y);
        if (const Value* v = col->find("gizmo_z")) (void)parse_color_value(*v, p.gizmo_z);
        if (const Value* v = col->find("grid")) (void)parse_color_value(*v, p.grid);
    }
    if (const Value* ext = root.find("external_tools"); ext != nullptr && ext->type() == Type::Object) {
        if (const Value* v = ext->find("code_editor"); v != nullptr && v->type() == Type::String && (known_ide(v->as_string()) || v->as_string() == kOwnEditor)) p.code_editor = v->as_string();
        if (const Value* v = ext->find("code_editor_path"); v != nullptr && v->type() == Type::String) p.own_editor.program = v->as_string();
        if (const Value* v = ext->find("code_editor_arguments"); v != nullptr && v->type() == Type::String) p.own_editor.arguments = v->as_string();
        if (const Value* v = ext->find("code_editor_terminal"); v != nullptr && v->type() == Type::Bool) p.own_editor.terminal = v->as_bool();
        if (p.code_editor == kOwnEditor && p.own_editor.program.empty()) p.code_editor = "auto";
        if (const Value* v = ext->find("blender_path"); v != nullptr && v->type() == Type::String) p.blender_path = v->as_string();
    }
    if (const Value* pens = root.find("pen_pressure"); pens != nullptr && pens->type() == Type::Object) {
        for (const auto& [tablet, v] : pens->as_object()) {
            const Value* const points = v.type() == Type::Object ? v.find("points") : nullptr;
            const Value* const name = v.type() == Type::Object ? v.find("name") : nullptr;
            PenCurve curve{name != nullptr && name->type() == Type::String ? name->as_string() : tablet, {}};
            std::string none;
            if (points != nullptr && read_points(*points, curve.points, none) && !curve.points.empty()) p.pen_curves[tablet] = std::move(curve);
        }
    }
    if (const Value* keys = root.find("keys"); keys != nullptr && keys->type() == Type::Object) {
        for (const auto& [k, v] : keys->as_object()) {
            if (v.type() != Type::String) continue;
            if (v.as_string().empty()) {
                p.key_overrides[k] = "";
            } else {
                ui::Shortcut sc;
                if (parse_shortcut(v.as_string(), sc)) p.key_overrides[k] = shortcut_text(sc, false);
            }
        }
    }
    if (const Value* set = root.find("shortcuts"); set != nullptr && set->type() == Type::Object)
        if (const Value* v = set->find("set"); v != nullptr && v->type() == Type::String && v->as_string() != kEditorKeySet) p.key_set = v->as_string();
}

// What the settings read as in a file that names each of them; "keys" holds the known commands and mouse actions alone.
Value values_of(const UserPreferences& p) {
    Object sv{
        {"fly_fast_multiplier", Value(static_cast<double>(p.fly_fast_multiplier))},
        {"fly_acceleration", Value(p.fly_acceleration)},
        {"snap_enabled", Value(p.snap_enabled)},
        {"snap_world", Value(p.snap_world)},
        {"snap_move", Value(static_cast<double>(p.snap_move))},
        {"snap_rotate", Value(static_cast<double>(p.snap_rotate))},
        {"snap_scale", Value(static_cast<double>(p.snap_scale))},
    };
    if (p.fly_speed_chosen) sv.emplace_back("fly_speed", Value(static_cast<double>(p.fly_speed)));
    Object tools{{"code_editor", Value(p.code_editor)}, {"blender_path", Value(p.blender_path)}};
    if (!p.own_editor.program.empty()) tools.emplace_back("code_editor_path", Value(p.own_editor.program));
    if (!p.own_editor.arguments.empty()) tools.emplace_back("code_editor_arguments", Value(p.own_editor.arguments));
    if (p.own_editor.terminal) tools.emplace_back("code_editor_terminal", Value(*p.own_editor.terminal));
    Object keys;
    for (const auto& [k, v] : p.key_overrides) {
        std::string_view place, action;
        split_key_id(k, place, action);
        if (key_action_known(action)) keys.emplace_back(k, Value(v));
    }
    Object set;
    if (!p.key_set.empty()) set.emplace_back("set", Value(p.key_set));
    return obj({
        {"general", obj({{"autosave_enabled", Value(p.autosave_enabled)}, {"autosave_interval", Value(static_cast<double>(p.autosave_interval))}})},
        {"scene_view", Value(std::move(sv))},
        {"colours", obj({
            {"selection_outline", Value(color_to_hex(p.selection_outline))},
            {"gizmo_x", Value(color_to_hex(p.gizmo_x))},
            {"gizmo_y", Value(color_to_hex(p.gizmo_y))},
            {"gizmo_z", Value(color_to_hex(p.gizmo_z))},
            {"grid", Value(color_to_hex(p.grid))},
        })},
        {"external_tools", Value(std::move(tools))},
        {"pen_pressure", pen_curves_of(p)},
        {"keys", Value(std::move(keys))},
        {"shortcuts", Value(std::move(set))},
    });
}

using Held = std::optional<Value>;  // empty: the file does not have it
bool same(const Held& a, const Held& b) { return a.has_value() == b.has_value() && (!a || core::json::write(*a) == core::json::write(*b)); }
Held value_at(const Value& doc, std::string_view section, std::string_view key) {
    const Value* in = doc.find(section);
    const Value* v = in != nullptr && in->type() == Type::Object ? in->find(key) : nullptr;
    return v != nullptr ? Held(*v) : std::nullopt;
}

// ---- the file ----
std::string user_data_dir_readonly() {
    auto folder = [](const std::string& root) { return platform::join(root, platform::kEngineFolder); };
    if (const std::string root = platform::user_data_root_override(); !root.empty()) return folder(root);
#if defined(_WIN32)
    std::string appdata;
    if (platform::get_env("APPDATA", appdata) && !appdata.empty()) return folder(platform::normalize(appdata));
    return {};
#elif defined(__APPLE__)
    std::string home;
    if (!platform::get_env("HOME", home) || home.empty()) home = "/tmp";
    return folder(platform::join(home, "Library/Application Support"));
#else
    std::string xdg;
    if (platform::get_env("XDG_DATA_HOME", xdg) && !xdg.empty()) return folder(xdg);
    std::string home;
    if (!platform::get_env("HOME", home) || home.empty()) home = "/tmp";
    return folder(platform::join(home, ".local/share"));
#endif
}

std::string own_file() {
    const std::string dir = user_data_dir_readonly();
    return dir.empty() ? std::string() : platform::join(dir, "editor-preferences.json");
}
// The file lies in the engine's own folder of the user, which a held caller reaches for its settings alone.
struct OwnFile { platform::EngineRootAccess access{platform::EngineRoot::EditorState, own_file(), platform::EngineFolderOnly{}}; };
// A value to lay over the file as it is when it is written: what another editor or a shell wrote there stays.
// With `turns` it is an undo or a redo: a file that holds something else than `from` was set again since and keeps that.
struct FileValue { std::string section, key; Held to, from = {}; bool turns = false; };
bool lay(Value& doc, const FileValue& v) {
    if (v.turns && !same(value_at(doc, v.section, v.key), v.from)) return false;
    Value* in = doc.find(v.section);
    if (in == nullptr || in->type() != Type::Object) {
        if (!v.to) return true;
        doc.set(v.section, Value(Object{}));
        in = doc.find(v.section);
    }
    if (v.to) in->set(v.key, *v.to); else (void)in->erase(v.key);
    return true;
}
struct WriteEnd { bool over = false; std::string error; };
struct FileWrite {
    std::vector<FileValue> values;
    std::shared_ptr<WriteEnd> end;
    std::function<void(Session&, const std::string& error)> failed = {};
    CallerMarks caller = CallerMarks::current();  // it is written as the one who asked for it
    std::vector<std::string> left = {};           // the settings the file had newer values of
};
// Reads the file, lays the values over it and writes it; on any thread.
struct WriteJob {
    std::string path;
    std::vector<FileWrite> writes;
    std::string named = core::mcp_call() ? std::string(platform::file_name(path)) : path;  // a client is told no folder of the user
    Value doc = Value(Object{});
    std::string error = {};
    void run() {
        const OwnFile own{};
        std::string text;
        if (platform::exists(path)) {
            core::json::ParseError why;
            if (!platform::read_text(path, text)) error = "cannot read " + named;
            else if (!core::json::parse(text, doc, why) || doc.type() != Type::Object)
                error = "refusing to overwrite unreadable preferences file " + named + " (" + (why.message.empty() ? std::string("its root is no JSON object") : why.message) + "); repair or remove it first";
        } else if (platform::refused_by_confinement()) error = "cannot read " + named;
        if (!error.empty()) return;
        for (FileWrite& w : writes) {
            w.left.clear();
            for (const FileValue& v : w.values) if (!lay(doc, v)) w.left.push_back(v.section + "." + v.key);
        }
        const std::string next = core::json::write(doc) + "\n";
        if (next == text) return;
        (void)platform::make_folder_of(path);
        if (!platform::write_text(path, next)) error = "cannot write " + named;
    }
};

struct PreferencesState final : CommandState {
    PreferencesState() = default;
    PreferencesState(const PreferencesState&) = delete;
    PreferencesState& operator=(const PreferencesState&) = delete;
    ~PreferencesState() override {  // the session ends while writes wait behind another
        for (FileWrite& w : waiting) {
            const CallerMarksScope as_asked(w.caller);
            WriteJob last{path, {std::move(w)}};
            last.run();
        }
    }
    UserPreferences prefs;          // what `file` says
    std::shared_ptr<const KeyTable> keys;  // of `prefs`
    PreferencesUiState ui;
    Value file{Object{}};           // the file as it was read last, with the values that wait for their write
    std::string path;
    std::string seeded_ide = "auto";  // the choice of a user whose file names no code editor yet
    std::vector<FileWrite> waiting;
    std::shared_ptr<const WriteEnd> newest;  // of the write asked for last
    bool loaded = false;
    std::uint64_t revision = 1;
};

std::string user_state_file_readonly() {
    std::string named;
    if (platform::get_env("JAGE_EDITOR_STATE", named) && !named.empty()) return named;
    const std::string dir = user_data_dir_readonly();
    return dir.empty() ? std::string() : platform::join(dir, "editor-state.json");
}

void read_file(PreferencesState& st) {
    const std::map<std::string, std::string> own = std::move(st.prefs.key_overrides);
    const std::string set = std::move(st.prefs.key_set);
    read_into_prefs(st.file, st.prefs);
    if (!value_at(st.file, "external_tools", "code_editor")) st.prefs.code_editor = st.seeded_ide;
    if (st.keys == nullptr || own != st.prefs.key_overrides || set != st.prefs.key_set) st.keys = std::make_shared<const KeyTable>(st.prefs.key_overrides, st.prefs.key_set);
    const std::lock_guard lock(active_key_mirror().mutex);
    active_key_mirror().keys = st.keys;
}

void load_disk_into(PreferencesState& st) {
    const OwnFile own{};
    const std::string path = user_preferences_file();
    st.loaded = true;
    st.path = path;
    st.file = Value(Object{});
    st.prefs = UserPreferences{};
    st.keys = nullptr;
    const bool there = platform::exists(path);
    // a look the caller's confinement refused says nothing of the file: nothing of it is kept, and the next one looks again
    if (!there && platform::refused_by_confinement()) { st.loaded = false; return; }
    if (there) {
        std::string text;
        Value parsed;
        core::json::ParseError perr;
        if (!platform::read_text(path, text)) {
            if (platform::refused_by_confinement()) { st.loaded = false; return; }
            core::emit(core::Severity::Warning, "editor", "preferences: cannot read " + path);
        } else if (!core::json::parse(text, parsed, perr) || parsed.type() != Type::Object) {
            core::emit(core::Severity::Warning, "editor", "preferences: corrupt file " + path + ": " + (perr.message.empty() ? std::string("its root is no JSON object") : perr.message));
        } else {
            st.file = std::move(parsed);
        }
    }
    // a user from before this file chose the code editor in editor-state.json
    if (!value_at(st.file, "external_tools", "code_editor")) {
        const std::string state_path = user_state_file_readonly();
        if (!state_path.empty() && platform::exists(state_path)) {
            UserState user;
            std::string err;
            if (user.load(err) && known_ide(user.ide())) st.seeded_ide = user.ide();
        }
    }
    read_file(st);
}

PreferencesState& prefs_state(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state(kPrefsStateKey);
    if (slot == nullptr) slot = std::make_unique<PreferencesState>();
    auto& st = static_cast<PreferencesState&>(*slot);
    if (!st.loaded) load_disk_into(st);
    return st;
}

const PreferencesState* find_prefs_state(const Session& s) noexcept {
    return static_cast<const PreferencesState*>(s.find_command_state(kPrefsStateKey));
}

// ---- commands -------------------------------------------------------------------------------

CommandResult cmd_prefs_open(Session& s, const CommandArgs& a) {
    PreferencesUiState& ui = preferences_ui_state(s);
    const std::string page = lower_ascii(a.str("page"));
    if (!page.empty()) {
        if (page != "general" && page != "scene" && page != "colours" && page != "pen" && page != "tools" && page != "keys") {
            return CommandResult::fail("page is general, scene, colours, pen, tools or keys");
        }
        ui.active_page = page;
    }
    ui.conflict_message.clear();
    ui.status_message.clear();
    s.window_request = "show:preferences";
    s.touch("window");
    return CommandResult::success(obj({{"panel", Value("preferences")}, {"page", Value(ui.active_page)}}));
}

// All settings as a caller hears them: an MCP client learns no path outside the project, only whether a Blender and a code editor of the person's own are chosen.
Value told_preferences(Session& s, bool client) {
    Value all = preferences_to_json(s);
    if (!client) { all.set("file", Value(user_preferences_file())); return all; }
    if (Value* tools = all.find("external_tools"); tools != nullptr) {
        (void)tools->erase("blender_path");
        tools->set("blender_path_set", Value(!user_preferences(s).blender_path.empty()));
        for (const std::string_view own : {"code_editor_path", "code_editor_arguments"}) (void)tools->erase(own);
        tools->set("code_editor_path_set", Value(!user_preferences(s).own_editor.program.empty()));
    }
    return all;
}

// A client before a window hears of a change once the file has it; a person's window goes on.
CommandResult told_when_written(Session& s, std::function<CommandResult(Session&)> answer) {
    const std::shared_ptr<const WriteEnd> end = prefs_state(s).newest;
    if (end == nullptr || end->over || !s.client_beside()) return answer(s);
    CommandResult r = CommandResult::success(obj({{"running", Value("Preferences")}}));
    r.later = [end, answer = std::move(answer)](Session& to, CommandResult& out) {
        if (!end->over) return false;
        out = end->error.empty() ? answer(to) : CommandResult::fail(end->error);
        return true;
    };
    return r;
}

CommandResult cmd_prefs_get(Session& s, const CommandArgs& a) {
    const std::string key = a.str("key");
    if (key.empty()) return CommandResult::success(told_preferences(s, core::mcp_call()));
    if (key == "external_tools.blender_path" && core::mcp_call()) return CommandResult::fail(key + " is a path of the user outside the project, which an MCP caller is not told; prefs.get without a key says whether one is set (blender_path_set)");
    if ((key == "external_tools.code_editor_path" || key == "external_tools.code_editor_arguments") && core::mcp_call()) return CommandResult::fail(key + " may name a path of the user outside the project, which an MCP caller is not told; prefs.get without a key says whether a program is set (code_editor_path_set)");
    Value val;
    std::string error;
    if (!preference_get(s, key, val, error)) return CommandResult::fail(error);
    const bool per_project = key == "general.focus_on_play";
    return CommandResult::success(obj({
        {"key", Value(key)},
        {"value", std::move(val)},
        {"scope", Value(per_project ? "project" : "user")},
    }));
}

// A tablet's curve, and every tablet that drew since the start or has a curve.
CommandResult told_pen(Session& s, const std::string& tablet) {
    const UserPreferences& p = user_preferences(s);
    const std::vector<platform::PenTablet> seen = platform::pen_tablets();
    core::json::Array all;
    const auto tell = [&](const std::string& key, const std::string& name, bool drew) {
        const auto set = p.pen_curves.find(key);
        all.emplace_back(obj({{"tablet", Value(key)}, {"name", Value(name)}, {"seen", Value(drew)}, {"points", points_of(set != p.pen_curves.end() ? set->second.points : platform::PressureCurve{})}}));
    };
    for (const platform::PenTablet& t : seen) tell(t.key, t.name, true);
    for (const auto& [key, curve] : p.pen_curves) if (std::ranges::none_of(seen, [&](const platform::PenTablet& t) { return t.key == key; })) tell(key, curve.name, false);
    const auto set = p.pen_curves.find(tablet);
    return CommandResult::success(obj({{"tablet", Value(tablet)}, {"points", points_of(set != p.pen_curves.end() ? set->second.points : platform::PressureCurve{})}, {"tablets", Value(std::move(all))}}));
}

CommandResult cmd_prefs_pen(Session& s, const CommandArgs& a) {
    const std::string asked = a.str("tablet");
    const std::string tablet = asked.empty() ? platform::pen_tablet(preferences_ui_state(s).pen_last).key : asked;
    if (const Value* const points = a.get("points"); points != nullptr) {
        platform::PressureCurve curve;
        std::string error;
        if (!read_points(*points, curve, error) || !set_pen_curve(s, tablet, std::move(curve), error)) return CommandResult::fail(error);
    }
    return told_when_written(s, [tablet](Session& in) { return told_pen(in, tablet); });
}

CommandResult cmd_prefs_set(Session& s, const CommandArgs& a) {
    const std::string key = a.str("key");
    if (key.empty()) return CommandResult::fail("key is required");
    const Value* val = a.get("value");
    if (val == nullptr) return CommandResult::fail("value is required");
    std::string error;
    if (key == "external_tools.blender_path" && val->type() == Type::String && !caller_program_allowed("prefs.set", key, val->as_string(), error)) return CommandResult::fail(error);
    if (!preference_set(s, key, *val, error)) return CommandResult::fail(error);
    return told_when_written(s, [key](Session& in) {
        Value current;
        std::string none;
        (void)preference_get(in, key, current, none);
        const bool per_project = key == "general.focus_on_play";
        return CommandResult::success(obj({
            {"key", Value(key)},
            {"value", std::move(current)},
            {"scope", Value(per_project ? "project" : "user")},
        }));
    });
}

// The `place` a call names, empty for everywhere; none when it names none.
bool asked_place(const CommandArgs& a, std::string& named, std::optional<std::string_view>& place, std::string& error) {
    if (a.get("place") == nullptr) return true;
    named = a.str("place");
    if (named == "everywhere") named.clear();
    place = named;
    if (known_key_place(named)) return true;
    error = "no panel or mode " + named + "; a place is everywhere";
    for (const KeyPlace& p : key_places()) if (!p.id.empty()) error += ", " + p.id;
    return false;
}

CommandResult cmd_keys_list(Session& s, const CommandArgs& a) {
    (void)prefs_state(s);
    std::string error;
    const std::string key_filter_raw = a.str("key");
    ui::Shortcut filter;
    if (!key_filter_raw.empty() && !parse_shortcut(key_filter_raw, filter)) return CommandResult::fail("invalid shortcut filter: " + key_filter_raw);
    std::optional<std::string_view> place;
    std::string named;
    if (!asked_place(a, named, place, error)) return CommandResult::fail(error);
    Array rows;
    for (const ShortcutRow& r : shortcut_rows(s, a.str("query"), key_filter_raw.empty() ? nullptr : &filter, place)) {
        if (a.flag("modified_only") && !r.modified) continue;
        Value row = obj({
            {"command", Value(std::string(r.action))},
            {"title", Value(std::string(r.title))},
            {"category", Value(std::string(r.category))},
            {"place", Value(r.place)},
            {"kind", Value(r.mouse ? "mouse" : "key")},
            {"shortcut", Value(r.shortcut)},
            {"default_shortcut", Value(r.set_shortcut)},
            {"label", Value(r.label)},
            {"modified", Value(r.modified)},
        });
        if (!r.taken_by.empty()) row.set("taken_by", Value(r.taken_by));
        rows.push_back(std::move(row));
    }
    return CommandResult::success(obj({{"set", Value(std::string(key_set_in_use(s)))}, {"count", Value(static_cast<std::int64_t>(rows.size()))}, {"keys", Value(std::move(rows))}}));
}

CommandResult told_binding(Session& s, const std::string& cmd, const std::string& place) {
    if (cmd.empty()) return CommandResult::success(obj({{"reset", Value("all")}, {"place", Value(place)}}));
    const KeyRow* row = key_table(s).find(place, cmd);
    const std::string bound = row != nullptr ? row->keys : std::string();
    return CommandResult::success(obj({{"command", Value(cmd)}, {"place", Value(place)}, {"shortcut", Value(bound)}, {"label", Value(shortcut_label(bound))}}));
}

CommandResult told_sets(Session& s) {
    const std::string_view in_use = key_set_in_use(s);
    Array sets{obj({{"set", Value(std::string(kEditorKeySet))}, {"title", Value("Editor")}, {"doc", Value("the editor's own keys")}, {"in_use", Value(in_use == kEditorKeySet)}})};
    for (const KeySet& k : key_set_registry.all())
        sets.push_back(obj({{"set", Value(std::string(k.id))}, {"title", Value(std::string(k.title))}, {"doc", Value(std::string(k.doc))}, {"in_use", Value(in_use == k.id)}}));
    Value out = obj({{"in_use", Value(std::string(in_use))}, {"sets", Value(std::move(sets))}});
    if (const std::string& chosen = user_preferences(s).key_set; !chosen.empty() && chosen != in_use) out.set("missing", Value(chosen));
    Array problems;
    for (std::string& p : key_set_problems()) problems.emplace_back(std::move(p));
    if (!problems.empty()) out.set("problems", Value(std::move(problems)));
    return CommandResult::success(std::move(out));
}

CommandResult cmd_keys_sets(Session& s, const CommandArgs&) {
    (void)prefs_state(s);
    return told_sets(s);
}

CommandResult cmd_keys_use(Session& s, const CommandArgs& a) {
    const std::string set = a.str("set");
    if (set.empty()) return CommandResult::fail("set is required (shortcuts.sets lists them)");
    std::string error;
    if (!use_key_set(s, set, error)) return CommandResult::fail(error);
    return told_when_written(s, [](Session& in) { return told_sets(in); });
}

CommandResult cmd_keys_bind(Session& s, const CommandArgs& a) {
    const std::string cmd = a.str("command");
    if (cmd.empty()) return CommandResult::fail("command is required");
    const Value* sc_val = a.get("shortcut");
    if (sc_val == nullptr || sc_val->type() != Type::String) return CommandResult::fail("shortcut string is required (empty string to unbind)");
    std::string error, place;
    std::optional<std::string_view> at;
    if (!asked_place(a, place, at, error) || !bind_command_shortcut(s, cmd, sc_val->as_string(), error, nullptr, nullptr, place)) return CommandResult::fail(error);
    return told_when_written(s, [cmd, place](Session& in) { return told_binding(in, cmd, place); });
}

CommandResult cmd_colours_reset(Session& s, const CommandArgs&) {
    std::string error;
    if (!reset_colour_preferences(s, error)) return CommandResult::fail(error);
    return told_when_written(s, [client = core::mcp_call()](Session& in) { return CommandResult::success(told_preferences(in, client)); });
}

CommandResult cmd_keys_reset(Session& s, const CommandArgs& a) {
    const std::string cmd = a.str("command");
    std::string error, place;
    std::optional<std::string_view> at;
    if (!asked_place(a, place, at, error) || !reset_command_shortcut(s, cmd, error, at)) return CommandResult::fail(error);
    return told_when_written(s, [cmd, place](Session& in) { return told_binding(in, cmd, place); });
}

constexpr CommandParam kPrefsOpen[] = {{"page", "string", "initial page: general, scene, colours, pen, tools or keys", false}};
constexpr CommandParam kPrefsPen[] = {
    {"tablet", "string", "key of the tablet from the answer's tablets (default: the one that drew last; pen: a pen whose tablet the system does not name)", false},
    {"points", "array", "the curve: [pressure of the pen, pressure of the brush] from 0 to 1, rising in the first; [] takes the pressure as it is; without it the curve is shown", false},
};
constexpr CommandParam kPrefsGet[] = {{"key", "string", "dotted preference key (omit to read all)", false}};
constexpr CommandParam kPrefsSet[] = {
    {"key", "string", "dotted preference key (e.g. general.autosave_interval, colours.grid, general.focus_on_play)", true},
    {"value", "any", "new value matching the preference type", true},
};
constexpr CommandParam kKeysList[] = {
    {"query", "string", "filter by command name, title, category, place or shortcut text", false},
    {"key", "string", "filter by exact bound shortcut (e.g. Cmd+S)", false},
    {"modified_only", "bool", "only return customized bindings", false},
    {"place", "string", "every action as it is there: everywhere, a panel's id or <panel>/<mode> (omit for everywhere and each panel's own keys)", false},
};
constexpr CommandParam kKeysUse[] = {{"set", "string", "set name from shortcuts.sets; editor is the editor's own", true}};
constexpr CommandParam kKeysBind[] = {
    {"command", "string", "editor command name (e.g. scene.save) or mouse action (e.g. camera.orbit)", true},
    {"shortcut", "string", "new shortcut (e.g. Cmd+Shift+S, for a mouse action Alt+Left Mouse) or empty string to unbind", true},
    {"place", "string", "a panel's id or <panel>/<mode>: the keys work there alone (omit for everywhere)", false},
};
constexpr CommandParam kKeysReset[] = {
    {"command", "string", "command name to reset (omit to reset all shortcuts)", false},
    {"place", "string", "the place it is reset in, or without a command the one to reset (omit for everywhere, without a command for all places)", false},
};

}  // namespace

std::string user_preferences_file() {
    std::string named;
    if (platform::get_env("JAGE_EDITOR_PREFS", named) && !named.empty()) return named;
    if (platform::get_env("JAGE_EDITOR_STATE", named) && !named.empty()) {
        return platform::join(std::string(platform::parent_path(named)), "editor-preferences.json");
    }
    const std::string own = own_file();
    return own.empty() ? platform::join(platform::engine_data_directory(), "editor-preferences.json") : own;
}

const UserPreferences& user_preferences(const Session& s) {
    static const UserPreferences kDefaults;
    const PreferencesState* st = find_prefs_state(s);
    return st != nullptr && st->loaded ? st->prefs : kDefaults;
}

std::uint64_t user_preferences_revision(const Session& s) {
    const PreferencesState* st = find_prefs_state(s);
    return st != nullptr && st->loaded ? st->revision : 1;
}

void apply_user_preferences_to_session(Session& s, bool apply_autosave_enabled) {
    const UserPreferences& p = prefs_state(s).prefs;
    if (apply_autosave_enabled) {
        s.autosave_enabled = p.autosave_enabled;
        s.autosave_quiet_seconds = p.autosave_interval;
    }
    if (!s.fly_speed_set) {
        s.fly_speed = p.fly_speed;
        s.fly_speed_set = p.fly_speed_chosen;
    }
    s.snap.enabled = p.snap_enabled;
    s.snap.world = p.snap_world;
    s.snap.move = p.snap_move;
    s.snap.rotate = p.snap_rotate;
    s.snap.scale = p.snap_scale;
    if (known_ide(p.code_editor) || p.code_editor == kOwnEditor) s.ide = p.code_editor;
    s.ide_search.own = p.own_editor;
}

namespace {
constexpr const char* kWriteJob = "preferences";

// The session's own value of a setting, which a toolbar or the project can change without the file; null for one it has none of.
constexpr std::string_view kSessionKeys[] = {
    "general.autosave_enabled", "general.autosave_interval", "scene_view.fly_speed", "scene_view.snap_enabled", "scene_view.snap_world",
    "scene_view.snap_move", "scene_view.snap_rotate", "scene_view.snap_scale", "external_tools.code_editor"};
Value number(float v) { return Value(static_cast<double>(v)); }
Value editor_value(const std::string& ide, const OwnEditor& own) {
    return obj({{"ide", Value(ide)}, {"program", Value(own.program)}, {"arguments", Value(own.arguments)}, {"terminal", own.terminal ? Value(*own.terminal) : Value()}});
}
Value session_value(const Session& s, std::string_view key) {
    if (key == "general.autosave_enabled") return Value(s.autosave_enabled);
    if (key == "general.autosave_interval") return number(s.autosave_quiet_seconds);
    if (key == "scene_view.fly_speed") return obj({{"speed", number(s.fly_speed)}, {"chosen", Value(s.fly_speed_set)}});
    if (key == "scene_view.snap_enabled") return Value(s.snap.enabled);
    if (key == "scene_view.snap_world") return Value(s.snap.world);
    if (key == "scene_view.snap_move") return number(s.snap.move);
    if (key == "scene_view.snap_rotate") return number(s.snap.rotate);
    if (key == "scene_view.snap_scale") return number(s.snap.scale);
    if (key == "external_tools.code_editor") return editor_value(s.ide, s.ide_search.own);
    return Value();
}
Value preferred_value(const UserPreferences& p, std::string_view key) {
    if (key == "general.autosave_enabled") return Value(p.autosave_enabled);
    if (key == "general.autosave_interval") return number(p.autosave_interval);
    if (key == "scene_view.fly_speed") return obj({{"speed", number(p.fly_speed)}, {"chosen", Value(p.fly_speed_chosen)}});
    if (key == "scene_view.snap_enabled") return Value(p.snap_enabled);
    if (key == "scene_view.snap_world") return Value(p.snap_world);
    if (key == "scene_view.snap_move") return number(p.snap_move);
    if (key == "scene_view.snap_rotate") return number(p.snap_rotate);
    if (key == "scene_view.snap_scale") return number(p.snap_scale);
    if (key == "external_tools.code_editor") return editor_value(p.code_editor, p.own_editor);
    return Value();
}
void set_session_value(Session& s, std::string_view key, const Value& v) {
    const auto real = [](const Value& n) { return static_cast<float>(n.as_double()); };
    if (key == "general.autosave_enabled") s.autosave_enabled = v.as_bool();
    if (key == "general.autosave_interval") s.autosave_quiet_seconds = real(v);
    if (key == "scene_view.fly_speed") { s.fly_speed = real(*v.find("speed")); s.fly_speed_set = v.find("chosen")->as_bool(); }
    if (key == "scene_view.snap_enabled") s.snap.enabled = v.as_bool();
    if (key == "scene_view.snap_world") s.snap.world = v.as_bool();
    if (key == "scene_view.snap_move") s.snap.move = real(v);
    if (key == "scene_view.snap_rotate") s.snap.rotate = real(v);
    if (key == "scene_view.snap_scale") s.snap.scale = real(v);
    if (key == "external_tools.code_editor") {
        s.ide = v.find("ide")->as_string();
        const Value& terminal = *v.find("terminal");
        s.ide_search.own = {v.find("program")->as_string(), v.find("arguments")->as_string(), terminal.is_null() ? std::nullopt : std::optional<bool>(terminal.as_bool())};
    }
}

// The values of `file` take effect; a session that went its own way on a setting stays there.
void adopt(Session& s, PreferencesState& st, Value file) {
    if (core::json::write(file) == core::json::write(st.file)) return;
    const UserPreferences old = st.prefs;
    st.file = std::move(file);
    read_file(st);
    for (const std::string_view key : kSessionKeys) {
        const Value was = preferred_value(old, key), now = preferred_value(st.prefs, key);
        if (!same(was, now) && same(session_value(s, key), was)) set_session_value(s, key, now);
    }
    ++st.revision;
    s.touch("tool");
}

void tell_left(Session& s, PreferencesState& st, const FileWrite& w) {
    for (const std::string& key : w.left) {
        st.ui.status_message = "The preference " + key + " was set again since, by another editor or a shell, and stays";
        s.log(core::Severity::Info, "editor", st.ui.status_message);
        s.touch("tool");
    }
}

bool writes_beside(const Session& s) { return s.beside_frame() || s.client_beside(); }

void write_waiting(Session& s);
void end_write(Session& s, WriteJob& job) {
    PreferencesState& st = prefs_state(s);
    if (!job.error.empty() && !st.waiting.empty() && st.waiting.front().caller.same_call(job.writes.front().caller)) {
        // what was set since builds on it: they pass or go back together
        st.waiting.insert(st.waiting.begin(), std::make_move_iterator(job.writes.begin()), std::make_move_iterator(job.writes.end()));
        write_waiting(s);
        return;
    }
    if (job.error.empty()) {  // with what another editor wrote there, and what was set here since
        for (const FileWrite& w : st.waiting) for (const FileValue& v : w.values) (void)lay(job.doc, v);
        adopt(s, st, std::move(job.doc));
        for (const FileWrite& w : job.writes) tell_left(s, st, w);
    } else core::emit(core::Severity::Warning, "editor", "preferences: " + job.error);
    for (std::size_t i = job.writes.size(); i-- > 0;) {
        const FileWrite& w = job.writes[i];
        w.end->over = true;
        w.end->error = job.error;
        if (!job.error.empty() && w.failed) w.failed(s, job.error);
    }
    write_waiting(s);
}
// One write at a time; what one caller sets meanwhile goes with the next.
void write_waiting(Session& s) {
    PreferencesState& st = prefs_state(s);
    if (st.waiting.empty() || s.background_running(kWriteJob)) return;
    const CallerMarks caller = st.waiting.front().caller;
    const CallerMarksScope as_asked(caller);
    const auto others = std::find_if(st.waiting.begin(), st.waiting.end(), [&caller](const FileWrite& w) { return !w.caller.same_call(caller); });
    const auto job = std::make_shared<WriteJob>(WriteJob{st.path, std::vector<FileWrite>(st.waiting.begin(), others)});
    st.waiting.erase(st.waiting.begin(), others);
    std::string error;
    if (writes_beside(s) && s.start_background(kWriteJob, {}, [job] { job->run(); }, [job](Session& in) { end_write(in, *job); }, error)) return;
    job->run();
    end_write(s, *job);
}

// One value of the file a step changes.
struct ValueStep {
    std::string section, key;
    Held was;            // in the file before the step, which its undo puts back
    Held before, after;  // in effect before and after it
};
std::vector<ValueStep> value_steps(const PreferencesState& st, const UserPreferences& next) {
    const Value now = values_of(st.prefs), then = values_of(next);
    std::vector<ValueStep> out;
    const auto note = [&](const std::string& section, const std::string& key) {
        Held before = value_at(now, section, key), after = value_at(then, section, key);
        if (!same(before, after)) out.push_back({section, key, value_at(st.file, section, key), std::move(before), std::move(after)});
    };
    for (const auto& [section, values] : then.as_object()) for (const auto& [key, v] : values.as_object()) note(section, key);
    for (const auto& [section, values] : now.as_object()) for (const auto& [key, v] : values.as_object()) if (!value_at(then, section, key)) note(section, key);
    return out;
}

// A step turns its own values and no others. One that was set again since, in another scene or another editor, stays as it is.
class PreferenceStep final : public scene::UndoEffect, public std::enable_shared_from_this<PreferenceStep> {
public:
    PreferenceStep(Session& s, std::vector<ValueStep> values, std::string_view key, const UserPreferences& next)
        : s_(s), values_(std::move(values)), key_(key), session_before_(session_value(s, key)), session_after_(preferred_value(next, key)) {}
    [[nodiscard]] bool nothing() const { return values_.empty() && same(session_before_, session_after_); }
    bool leads() const noexcept override { return true; }
    std::string_view title() const noexcept override { return "Editor Preferences"; }
    bool undo(std::string& error) override { return turn(false, error); }
    bool redo(std::string& error) override { return turn(true, error); }
    bool turn(bool forward, std::string& error) {
        if (dropped_) return true;
        PreferencesState& st = prefs_state(s_);
        std::vector<FileValue> values = file_values(st, forward, true);
        if (values.empty() && !values_.empty()) return true;
        bool follows = same(session_value(s_, key_), forward ? session_before_ : session_after_);
        if (!values.empty()) {
            FileWrite write{values, std::make_shared<WriteEnd>()};
            if (writes_beside(s_)) {
                write.failed = [self = shared_from_this(), forward](Session&, const std::string& why) { self->take_back(forward, why); };
                st.newest = write.end;
                st.waiting.push_back(std::move(write));
                lay_over(st, values);
                write_waiting(s_);
            } else {
                s_.finish_background_job(kWriteJob);
                WriteJob job{st.path, {std::move(write)}};
                job.run();
                if (!job.error.empty()) { error = job.error; core::emit(core::Severity::Warning, "editor", "preferences: " + error); return false; }
                adopt(s_, st, std::move(job.doc));
                tell_left(s_, st, job.writes.front());
                follows = follows && job.writes.front().left.empty();
            }
        }
        if (follows && !session_after_.is_null()) set_session_value(s_, key_, forward ? session_after_ : session_before_);
        made_ = true;
        s_.touch("tool");
        return true;
    }

private:
    // what the file gets on the way `forward`, without the values somebody set again since
    [[nodiscard]] std::vector<FileValue> file_values(const PreferencesState& st, bool forward, bool tell) const {
        const Value now = values_of(st.prefs);
        std::vector<FileValue> out;
        for (const ValueStep& v : values_) {
            if (same(value_at(now, v.section, v.key), forward ? v.before : v.after)) out.push_back({v.section, v.key, forward ? v.after : v.was, forward ? v.was : v.after, made_});
            else if (tell) s_.log(core::Severity::Info, "editor", "the preference " + v.section + "." + v.key + " was set again since and stays");
        }
        return out;
    }
    void lay_over(PreferencesState& st, const std::vector<FileValue>& values) {
        Value file = st.file;
        for (const FileValue& v : values) (void)lay(file, v);
        adopt(s_, st, std::move(file));
    }
    // the file could not be written: the settings are what they were, and the page says why
    void take_back(bool forward, const std::string& why) {
        PreferencesState& st = prefs_state(s_);
        if (forward || !dropped_) {
            dropped_ = forward;
            if (const std::vector<FileValue> values = file_values(st, !forward, false); !values.empty()) lay_over(st, values);
            if (!session_after_.is_null() && same(session_value(s_, key_), forward ? session_after_ : session_before_)) set_session_value(s_, key_, forward ? session_before_ : session_after_);
        }
        st.ui.conflict_message = why;
        st.ui.status_message.clear();
        s_.touch("tool");
    }
    Session& s_;
    std::vector<ValueStep> values_;
    std::string key_;
    Value session_before_, session_after_;
    bool made_ = false;     // what follows its first turn is an undo or a redo
    bool dropped_ = false;  // it was never written, so there is nothing to take back
};

// Settings that are what they were make no step and no write.
bool finish_preferences(Session& s, const UserPreferences& next, std::string& error, std::string_view key = {}) {
    const auto step = std::make_shared<PreferenceStep>(s, value_steps(prefs_state(s), next), key, next);
    if (step->nothing()) return true;
    error = s.outside_step_refusal();
    if (!error.empty() || !step->redo(error)) return false;
    error = s.add_outside_step(step);
    return error.empty();
}

class FocusStep final : public scene::UndoEffect {
public:
    explicit FocusStep(Session& s) : s_(s), before_(game_view(s).focus_on_play()) {}
    bool undo(std::string& error) override { return set(before_, error); }
    bool redo(std::string& error) override { return set(!before_, error); }
    std::string_view title() const noexcept override { return "Focus on Play"; }
private:
    bool set(bool focus, std::string& error) {
        if (!game_view(s_).configure(obj({{"focus_on_play", Value(focus)}}), error)) return false;
        ++prefs_state(s_).revision;
        s_.touch("game");
        return true;
    }
    Session& s_;
    bool before_;
};

}  // namespace

bool reset_colour_preferences(Session& s, std::string& error) {
    UserPreferences next = prefs_state(s).prefs;
    const UserPreferences defaults;
    next.selection_outline = defaults.selection_outline;
    next.gizmo_x = defaults.gizmo_x;
    next.gizmo_y = defaults.gizmo_y;
    next.gizmo_z = defaults.gizmo_z;
    next.grid = defaults.grid;
    return finish_preferences(s, next, error);
}

std::string color_to_hex(const std::array<float, 3>& rgb) {
    auto byte = [](float v) -> unsigned {
        return static_cast<unsigned>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    char buf[16];
    std::snprintf(buf, sizeof buf, "#%02x%02x%02x", byte(rgb[0]), byte(rgb[1]), byte(rgb[2]));
    return buf;
}

bool parse_hex_color_rgb(std::string_view hex, std::array<float, 3>& out) noexcept {
    if (hex.size() != 7 || hex[0] != '#') return false;
    auto digit = [](char c, unsigned& v) -> bool {
        if (c >= '0' && c <= '9') { v = static_cast<unsigned>(c - '0'); return true; }
        if (c >= 'a' && c <= 'f') { v = static_cast<unsigned>(c - 'a' + 10); return true; }
        if (c >= 'A' && c <= 'F') { v = static_cast<unsigned>(c - 'A' + 10); return true; }
        return false;
    };
    for (std::size_t i = 0; i < 3; ++i) {
        unsigned hi = 0, lo = 0;
        if (!digit(hex[1 + i * 2], hi) || !digit(hex[2 + i * 2], lo)) return false;
        out[i] = static_cast<float>((hi << 4) | lo) / 255.0f;
    }
    return true;
}

float pen_pressure(Session& s, std::uint32_t tablet, float raw) {
    PreferencesState& st = prefs_state(s);
    st.ui.pen_last = tablet;
    if (st.prefs.pen_curves.empty()) return raw;
    const auto set = st.prefs.pen_curves.find(platform::pen_tablet(tablet).key);
    return set != st.prefs.pen_curves.end() ? platform::curved_pressure(set->second.points, raw) : raw;
}

std::string pen_shown(Session& s) {
    const PreferencesUiState& ui = preferences_ui_state(s);
    return ui.pen_shown.empty() ? platform::pen_tablet(ui.pen_last).key : ui.pen_shown;
}

bool set_pen_curve(Session& s, std::string_view tablet, platform::PressureCurve points, std::string& error) {
    for (platform::PressurePoint& p : points) p = {static_cast<float>(fourth(p.raw)), static_cast<float>(fourth(p.curved))};
    if (!platform::pressure_curve_fits(points, error)) return false;
    UserPreferences next = prefs_state(s).prefs;
    const std::string key(tablet);
    if (points.empty()) { next.pen_curves.erase(key); return finish_preferences(s, next, error); }
    PenCurve& curve = next.pen_curves[key];
    if (curve.name.empty()) curve.name = key;
    for (const platform::PenTablet& t : platform::pen_tablets()) if (t.key == key) curve.name = t.name;
    if (key == platform::kPenWithoutTablet) curve.name = platform::pen_tablet(0u).name;
    curve.points = std::move(points);
    return finish_preferences(s, next, error);
}

bool preference_get(Session& s, std::string_view key, Value& out, std::string& error) {
    const UserPreferences& p = prefs_state(s).prefs;
    if (key.starts_with(kPenKey)) {
        const auto set = p.pen_curves.find(std::string(key.substr(kPenKey.size())));
        out = points_of(set != p.pen_curves.end() ? set->second.points : platform::PressureCurve{});
        return true;
    }
    if (key == "general.autosave_enabled") { out = Value(p.autosave_enabled); return true; }
    if (key == "general.autosave_interval") { out = Value(static_cast<double>(p.autosave_interval)); return true; }
    if (key == "general.focus_on_play") { out = Value(game_view(s).focus_on_play()); return true; }
    if (key == "scene_view.fly_speed") { out = Value(static_cast<double>(p.fly_speed)); return true; }
    if (key == "scene_view.fly_fast_multiplier") { out = Value(static_cast<double>(p.fly_fast_multiplier)); return true; }
    if (key == "scene_view.fly_acceleration") { out = Value(p.fly_acceleration); return true; }
    if (key == "scene_view.snap_enabled") { out = Value(p.snap_enabled); return true; }
    if (key == "scene_view.snap_world") { out = Value(p.snap_world); return true; }
    if (key == "scene_view.snap_move") { out = Value(static_cast<double>(p.snap_move)); return true; }
    if (key == "scene_view.snap_rotate") { out = Value(static_cast<double>(p.snap_rotate)); return true; }
    if (key == "scene_view.snap_scale") { out = Value(static_cast<double>(p.snap_scale)); return true; }
    if (key == "colours.selection_outline") { out = Value(color_to_hex(p.selection_outline)); return true; }
    if (key == "colours.gizmo_x") { out = Value(color_to_hex(p.gizmo_x)); return true; }
    if (key == "colours.gizmo_y") { out = Value(color_to_hex(p.gizmo_y)); return true; }
    if (key == "colours.gizmo_z") { out = Value(color_to_hex(p.gizmo_z)); return true; }
    if (key == "colours.grid") { out = Value(color_to_hex(p.grid)); return true; }
    if (key == "external_tools.code_editor") { out = Value(p.code_editor); return true; }
    if (key == "external_tools.code_editor_path") { out = Value(p.own_editor.program); return true; }
    if (key == "external_tools.code_editor_arguments") { out = Value(own_editor_line(p.own_editor)); return true; }
    if (key == "external_tools.code_editor_terminal") { out = Value(own_editor_in_terminal(p.own_editor)); return true; }
    if (key == "external_tools.blender_path") { out = Value(p.blender_path); return true; }
    error = "unknown preference key: " + std::string(key);
    return false;
}

bool preference_set(Session& s, std::string_view key, const Value& value, std::string& error) {
    if (key.starts_with(kPenKey)) {
        platform::PressureCurve curve;
        return read_points(value, curve, error) && set_pen_curve(s, key.substr(kPenKey.size()), std::move(curve), error);
    }
    UserPreferences p = prefs_state(s).prefs;

    // Per-project setting: never writes into an unopened project.
    if (key == "general.focus_on_play") {
        if (value.type() != Type::Bool) { error = "general.focus_on_play is true or false"; return false; }
        if (!s.has_project()) { error = "open a project to change per-project preference general.focus_on_play"; return false; }
        if (game_view(s).focus_on_play() == value.as_bool()) return true;
        error = s.outside_step_refusal();
        if (!error.empty()) return false;
        auto step = std::make_shared<FocusStep>(s);
        if (!step->redo(error)) return false;
        error = s.add_outside_step(std::move(step));
        return error.empty();
    }

    auto require_bool = [&](bool& dst) -> bool {
        if (value.type() != Type::Bool) { error = std::string(key) + " is true or false"; return false; }
        dst = value.as_bool();
        return true;
    };
    auto require_range = [&](float& dst, float lo, float hi) -> bool {
        if (!value.is_number() || !std::isfinite(value.as_double()) || value.as_double() < static_cast<double>(lo) || value.as_double() > static_cast<double>(hi)) {
            char msg[128];
            std::snprintf(msg, sizeof msg, "%.*s is from %g to %g", static_cast<int>(key.size()), key.data(), static_cast<double>(lo), static_cast<double>(hi));
            error = msg;
            return false;
        }
        dst = static_cast<float>(value.as_double());
        return true;
    };
    auto require_color = [&](std::array<float, 3>& dst) -> bool {
        if (!parse_color_value(value, dst)) { error = std::string(key) + " is a hex colour (#rrggbb) or [r, g, b]"; return false; }
        return true;
    };

    if (key == "general.autosave_enabled") {
        if (!require_bool(p.autosave_enabled)) return false;
    } else if (key == "general.autosave_interval") {
        if (!require_range(p.autosave_interval, 1.0f, 600.0f)) return false;
    } else if (key == "scene_view.fly_speed") {
        if (!require_range(p.fly_speed, 0.1f, 1000.0f)) return false;
        p.fly_speed_chosen = true;
    } else if (key == "scene_view.fly_fast_multiplier") {
        if (!require_range(p.fly_fast_multiplier, 1.0f, 10.0f)) return false;
    } else if (key == "scene_view.fly_acceleration") {
        if (!require_bool(p.fly_acceleration)) return false;
    } else if (key == "scene_view.snap_enabled") {
        if (!require_bool(p.snap_enabled)) return false;
    } else if (key == "scene_view.snap_world") {
        if (!require_bool(p.snap_world)) return false;
    } else if (key == "scene_view.snap_move") {
        if (!require_range(p.snap_move, 0.01f, 100.0f)) return false;
    } else if (key == "scene_view.snap_rotate") {
        if (!require_range(p.snap_rotate, 1.0f, 180.0f)) return false;
    } else if (key == "scene_view.snap_scale") {
        if (!require_range(p.snap_scale, 0.01f, 10.0f)) return false;
    } else if (key == "colours.selection_outline") {
        if (!require_color(p.selection_outline)) return false;
    } else if (key == "colours.gizmo_x") {
        if (!require_color(p.gizmo_x)) return false;
    } else if (key == "colours.gizmo_y") {
        if (!require_color(p.gizmo_y)) return false;
    } else if (key == "colours.gizmo_z") {
        if (!require_color(p.gizmo_z)) return false;
    } else if (key == "colours.grid") {
        if (!require_color(p.grid)) return false;
    } else if (key == "external_tools.code_editor_path" || key == "external_tools.code_editor_arguments" || key == "external_tools.code_editor_terminal" ||
               (key == "external_tools.code_editor" && value.type() == Type::String && value.as_string() == kOwnEditor)) {
        error = "a program of your own is chosen in the editor, in Preferences > External Tools: no command sets it";
        return false;
    } else if (key == "external_tools.code_editor") {
        if (value.type() != Type::String || !known_ide(value.as_string())) {
            error = "unknown code editor (auto, vscode, cursor, rider, vs, xcode, system)";
            return false;
        }
        p.code_editor = value.as_string();
    } else if (key == "external_tools.blender_path") {
        if (value.type() != Type::String) { error = "external_tools.blender_path is a string path"; return false; }
        p.blender_path = value.as_string();
    } else {
        error = "unknown preference key: " + std::string(key);
        return false;
    }

    return finish_preferences(s, p, error, key);
}

bool use_own_editor(Session& s, const OwnEditor& own, std::string& error) {
    if (core::mcp_call()) { error = "the program scripts open in is the person's own choice, which no client makes"; return false; }
    if (own.program.empty()) {  // forgotten; what used it goes back to Automatic
        UserPreferences without = prefs_state(s).prefs;
        without.own_editor = {};
        if (without.code_editor == kOwnEditor) without.code_editor = "auto";
        return finish_preferences(s, without, error, "external_tools.code_editor");
    }
    std::string program;
    if (!own_editor_program(own.program, program, error)) return false;
    const EditorForm form = editor_form(own.program);
    OwnEditor next{own.program, own.arguments, own.terminal};
    std::vector<std::string> given;
    if (!fill_argument_line(next.arguments, {"/", "/file", 1, 1}, given, error)) return false;
    // what the name says anyway is not stored, so a later form of it applies
    if (given.empty() || next.arguments == form.arguments) next.arguments.clear();
    if (next.terminal == form.terminal) next.terminal.reset();
    UserPreferences p = prefs_state(s).prefs;
    if (s.ide == kOwnEditor && p.code_editor == kOwnEditor && p.own_editor == next) return true;
    p.code_editor = std::string(kOwnEditor);
    p.own_editor = std::move(next);
    if (!finish_preferences(s, p, error, "external_tools.code_editor")) return false;
    s.log(core::Severity::Info, "script", "scripts open in " + form.name + ": " + own.program);
    if (!own_editor_line(user_preferences(s).own_editor).empty() && own_editor_line(user_preferences(s).own_editor).find("{file}") == std::string::npos)
        s.log(core::Severity::Warning, "script", "the arguments for " + form.name + " have no {file}, so it starts without the script");
    return true;
}

bool choose_own_editor(Session& s, std::string_view program, std::string& error) {
    OwnEditor next = prefs_state(s).prefs.own_editor;
    if (editor_form(next.program).name != editor_form(program).name) next = {};
    next.program = std::string(program);
    return use_own_editor(s, next, error);
}

Value preferences_to_json(Session& s) {
    const UserPreferences& p = prefs_state(s).prefs;
    Value gen = obj({
        {"autosave_enabled", Value(p.autosave_enabled)},
        {"autosave_interval", Value(static_cast<double>(p.autosave_interval))},
        {"focus_on_play", Value(game_view(s).focus_on_play())},
        {"focus_on_play_scope", Value("project")},
    });
    Value sv = obj({
        {"fly_speed", Value(static_cast<double>(p.fly_speed))},
        {"fly_fast_multiplier", Value(static_cast<double>(p.fly_fast_multiplier))},
        {"fly_acceleration", Value(p.fly_acceleration)},
        {"snap_enabled", Value(p.snap_enabled)},
        {"snap_world", Value(p.snap_world)},
        {"snap_move", Value(static_cast<double>(p.snap_move))},
        {"snap_rotate", Value(static_cast<double>(p.snap_rotate))},
        {"snap_scale", Value(static_cast<double>(p.snap_scale))},
    });
    Value col = obj({
        {"selection_outline", Value(color_to_hex(p.selection_outline))},
        {"gizmo_x", Value(color_to_hex(p.gizmo_x))},
        {"gizmo_y", Value(color_to_hex(p.gizmo_y))},
        {"gizmo_z", Value(color_to_hex(p.gizmo_z))},
        {"grid", Value(color_to_hex(p.grid))},
    });
    Value ext = obj({
        {"code_editor", Value(p.code_editor)},
        {"code_editor_path", Value(p.own_editor.program)},
        {"code_editor_arguments", Value(own_editor_line(p.own_editor))},
        {"code_editor_terminal", Value(own_editor_in_terminal(p.own_editor))},
        {"blender_path", Value(p.blender_path)},
    });
    Object keys_obj;
    for (const auto& [k, v] : p.key_overrides) keys_obj.emplace_back(k, Value(v));
    return obj({
        {"general", std::move(gen)},
        {"scene_view", std::move(sv)},
        {"colours", std::move(col)},
        {"external_tools", std::move(ext)},
        {"pen_pressure", pen_curves_of(p)},
        {"keys", Value(std::move(keys_obj))},
        {"shortcuts", obj({{"set", Value(std::string(key_set_in_use(s)))}})},
    });
}

const KeyTable& key_table(const Session& s) {
    const PreferencesState* st = find_prefs_state(s);
    return st != nullptr && st->loaded && st->keys != nullptr ? *st->keys : default_keys();
}

std::string_view key_set_in_use(const Session& s) {
    const KeySet* set = key_set_registry.find(user_preferences(s).key_set);
    return set != nullptr ? set->id : kEditorKeySet;
}

bool use_key_set(Session& s, std::string_view id, std::string& error) {
    if (id != kEditorKeySet && key_set_registry.find(id) == nullptr) {
        error = "unknown key set " + std::string(id) + "; there are " + std::string(kEditorKeySet);
        for (const KeySet& k : key_set_registry.all()) error += ", " + std::string(k.id);
        return false;
    }
    UserPreferences next = prefs_state(s).prefs;
    next.key_set = id == kEditorKeySet ? std::string() : std::string(id);
    return finish_preferences(s, next, error);
}

std::string command_shortcut(const Session& s, std::string_view command, std::string_view place) { return shortcut_in(key_table(s), command, place); }

std::string command_shortcut_active(std::string_view command, std::string_view place) {
    std::shared_ptr<const KeyTable> keys;
    {
        const std::lock_guard lock(active_key_mirror().mutex);
        keys = active_key_mirror().keys;
    }
    return shortcut_in(keys != nullptr ? *keys : default_keys(), command, place);
}

std::vector<ShortcutRow> shortcut_rows(const Session& s, std::string_view query, const ui::Shortcut* key, std::optional<std::string_view> place) {
    const KeyTable& keys = key_table(s);
    const std::string sought = lower_ascii(query);
    std::vector<ShortcutRow> rows;
    const auto add = [&](std::string_view action, std::string_view title, std::string_view category, bool mouse, std::string_view at) {
        if (action == "launcher.open" && launcher_program().empty()) return;
        const KeyRow* k = keys.find(at, action);
        if (key != nullptr && (k == nullptr || k->keys.empty() || !(k->chord == *key))) return;
        ShortcutRow r{action, title, category, std::string(at), key_place_title(at), {}, {}, {}, {}, mouse, false};
        if (k != nullptr) {
            r.shortcut = k->keys;
            r.set_shortcut = k->set_keys;
            r.taken_by = k->taken_by;
            r.modified = k->modified;
            if (!k->keys.empty()) r.label = shortcut_text(k->chord, kMacShortcuts);
        }
        if (!sought.empty() && (lower_ascii(action) + " " + lower_ascii(title) + " " + lower_ascii(category) + " " + lower_ascii(at.empty() ? std::string() : r.place_title) + " " + lower_ascii(r.label) + " " + lower_ascii(r.shortcut)).find(sought) == std::string::npos) return;
        rows.push_back(std::move(r));
    };
    for (const EditorCommand& c : editor_commands()) add(c.name, c.title, c.category, false, place.value_or(std::string_view()));
    for (const MouseAction& m : mouse_action_registry.all()) add(m.id, m.title, m.category, true, place.value_or(std::string_view()));
    if (place) return rows;
    for (const KeyRow& k : keys.rows()) {
        if (k.place.empty()) continue;
        if (const EditorCommand* c = k.mouse ? nullptr : find_editor_command(k.action); c != nullptr) add(c->name, c->title, c->category, false, k.place);
        else if (const MouseAction* m = mouse_action_registry.find(k.action); m != nullptr) add(m->id, m->title, m->category, true, k.place);
    }
    return rows;
}

bool find_shortcut_conflict(Session& s, std::string_view command, const ui::Shortcut& sc, std::string& conflict_id, std::string& conflict_title, std::string_view place) {
    conflict_id.clear();
    conflict_title.clear();
    (void)prefs_state(s);
    if (const KeyRow* other = key_table(s).taken(place, command, sc); other != nullptr) {
        conflict_id = std::string(other->action);
        conflict_title = key_action_title(other->action);
        return true;
    }
    if (!place.empty()) return false;
    for (const PanelInfo& p : panel_infos()) {
        ui::Shortcut other;
        if (!p.shortcut.empty() && parse_shortcut(p.shortcut, other) && other == sc) {
            conflict_id = "window.show:" + std::string(p.id);
            conflict_title = std::string(p.title);
            return true;
        }
    }
    return false;
}

bool bind_command_shortcut(Session& s, std::string_view command, std::string_view shortcut_str, std::string& error, std::string* conflict_id, std::string* conflict_title, std::string_view place) {
    if (!key_action_known(command)) {
        error = "unknown command: " + std::string(command);
        return false;
    }
    if (!known_key_place(place)) {
        error = "no panel or mode " + std::string(place);
        return false;
    }
    UserPreferences next = prefs_state(s).prefs;
    std::string canonical;
    if (!shortcut_str.empty()) {
        ui::Shortcut sc;
        if (!parse_shortcut(shortcut_str, sc)) {
            error = "invalid shortcut: " + std::string(shortcut_str);
            return false;
        }
        if (error = key_kind_refusal(command, sc); !error.empty()) return false;
        std::string cid, ctitle;
        if (find_shortcut_conflict(s, command, sc, cid, ctitle, place)) {
            if (conflict_id != nullptr) *conflict_id = cid;
            if (conflict_title != nullptr) *conflict_title = ctitle;
            error = shortcut_text(sc, kMacShortcuts) + " is already bound to " + ctitle + " (" + cid + ")" + (place.empty() ? std::string() : " in " + key_place_title(place));
            return false;
        }
        canonical = shortcut_text(sc, false);
    }

    // What the set in use gives anyway is no own change, so the file stays minimal.
    const KeyRow* row = key_table(s).find(place, command);
    ui::Shortcut given;
    if (canonical == (row != nullptr && parse_shortcut(row->set_keys, given) ? shortcut_text(given, false) : std::string())) next.key_overrides.erase(key_id(place, command));
    else next.key_overrides[key_id(place, command)] = canonical;

    return finish_preferences(s, next, error);
}

bool reset_command_shortcut(Session& s, std::string_view command, std::string& error, std::optional<std::string_view> place) {
    UserPreferences next = prefs_state(s).prefs;
    if (command.empty()) {
        std::erase_if(next.key_overrides, [&place](const auto& own) {
            std::string_view at, action;
            split_key_id(own.first, at, action);
            return !place || at == *place;
        });
        return finish_preferences(s, next, error);
    }
    if (!key_action_known(command)) {
        error = "unknown command: " + std::string(command);
        return false;
    }
    const std::string_view at = place.value_or(std::string_view());
    ui::Shortcut def_sc;
    std::string cid, ctitle;
    if (const KeyRow* row = key_table(s).find(at, command); row != nullptr && parse_shortcut(row->set_keys, def_sc) && find_shortcut_conflict(s, command, def_sc, cid, ctitle, at)) {
        error = "cannot reset " + std::string(command) + ": default shortcut " + shortcut_text(def_sc, kMacShortcuts) + " is already bound to " + ctitle + " (" + cid + ")";
        return false;
    }
    next.key_overrides.erase(key_id(at, command));
    return finish_preferences(s, next, error);
}

PreferencesUiState& preferences_ui_state(Session& s) {
    return prefs_state(s).ui;
}

bool preferences_capturing_key(Session& s) {
    const PreferencesUiState& ui = preferences_ui_state(s);
    return !ui.rebinding_command.empty() || ui.key_filter_listening;
}

bool preferences_capturing_mouse(Session& s) { return mouse_action_registry.find(preferences_ui_state(s).rebinding_command) != nullptr; }

namespace {
void take_binding(Session& s, const std::string& target, const std::string& keys, const ui::Shortcut& pressed) {
    PreferencesUiState& ui = preferences_ui_state(s);
    const std::string place = ui.rebinding_place;
    const CommandResult result = s.run("shortcuts.bind", obj({{"command", Value(target)}, {"shortcut", Value(keys)}, {"place", Value(place)}}));
    if (!result.ok) {
        ui.conflict_message = result.error;
        ui.status_message.clear();
        s.touch("tool");
        return;
    }
    ui.rebinding_command.clear();
    ui.conflict_message.clear();
    const std::string where = place.empty() ? std::string() : " in " + key_place_title(place);
    ui.status_message = keys.empty() ? "Cleared shortcut for " + target + where : "Bound " + target + " to " + shortcut_text(pressed, kMacShortcuts) + where;
    s.touch("tool");
}
}  // namespace

bool preferences_handle_key(Session& s, const platform::Event& e) {
    if (e.type != platform::EventType::KeyDown) return false;
    PreferencesUiState& ui = preferences_ui_state(s);
    if (ui.rebinding_command.empty() && !ui.key_filter_listening) return false;

    // Escape cancels either rebind capture or key-filter listening.
    if (e.key == platform::Key::Escape) {
        ui.rebinding_command.clear();
        ui.key_filter_listening = false;
        ui.conflict_message.clear();
        s.touch("tool");
        return true;
    }

    // Ignore bare modifier presses while waiting for the actual key.
    if (e.key == platform::Key::LeftShift || e.key == platform::Key::RightShift ||
        e.key == platform::Key::LeftControl || e.key == platform::Key::RightControl ||
        e.key == platform::Key::LeftAlt || e.key == platform::Key::RightAlt ||
        e.key == platform::Key::LeftSuper || e.key == platform::Key::RightSuper) {
        return true;
    }

    ui::Shortcut pressed;
    if (!ui::shortcut_of(e, pressed)) return true;
    const std::string canonical = shortcut_text(pressed, false);
    // a key beside a mouse button waits for the button; Backspace and Delete clear
    if (preferences_capturing_mouse(s) && pressed.key != "backspace" && pressed.key != "delete") return true;

    if (ui.key_filter_listening) {
        ui.key_filter_listening = false;
        ui.key_filter_shortcut = canonical;
        ui.status_message = "Filtered by key: " + shortcut_text(pressed, kMacShortcuts);
        ui.conflict_message.clear();
        s.touch("tool");
        return true;
    }

    const std::string target = ui.rebinding_command;
    // Plain Backspace/Delete without modifiers unbinds the target command.
    const bool unbind = !pressed.ctrl && !pressed.shift && !pressed.alt && (e.key == platform::Key::Backspace || e.key == platform::Key::Delete);
    take_binding(s, target, unbind ? std::string() : canonical, pressed);
    return true;
}

void preferences_take_mouse(Session& s, const ui::Shortcut& press) {
    const std::string target = preferences_ui_state(s).rebinding_command;
    take_binding(s, target, shortcut_text(press, false), press);
}

JAGE_EDITOR_COMMAND("prefs.open", "Preferences", "Edit", "Cmd+,", "opens the Preferences window (General, Scene View, Colours, Pen, External Tools and Keys)", kPrefsOpen, &cmd_prefs_open, false, false, false, None);
JAGE_EDITOR_COMMAND("prefs.get", "Get Preference", "Edit", "", "reads one editor preference by dotted key or returns all user and project preferences", kPrefsGet, &cmd_prefs_get, false, false, false, None);
JAGE_EDITOR_COMMAND("prefs.pen", "Pen Pressure", "Edit", "", "shows or sets the pressure curve of a tablet, which every brush of the editor gets; a recorded stroke keeps the pen's own pressure", kPrefsPen, &cmd_prefs_pen, false, false, false, None);
JAGE_EDITOR_COMMAND("prefs.reset_colours", "Reset Colours", "Edit", "", "restores the Scene view colours in the user preferences", {}, &cmd_colours_reset, false, false, false, None);
JAGE_EDITOR_COMMAND("prefs.set", "Set Preference", "Edit", "", "sets an editor preference (user preferences file, or project preferences for per-project settings when a project is open)", kPrefsSet, &cmd_prefs_set, false, false, false, None);
JAGE_EDITOR_COMMAND("shortcuts.list", "List Shortcuts", "Edit", "", "lists every editor command and mouse action with its place, bound shortcut, the set's shortcut and modified state", kKeysList, &cmd_keys_list, false, false, false, None);
JAGE_EDITOR_COMMAND("shortcuts.bind", "Bind Shortcut", "Edit", "", "binds a shortcut to an editor command or a mouse action, everywhere or in one panel (or unbinds with empty string), refusing conflicts in that place with the conflicting command name", kKeysBind, &cmd_keys_bind, false, false, false, None);
JAGE_EDITOR_COMMAND("shortcuts.reset", "Reset Shortcuts", "Edit", "", "resets one command shortcut, those of a place or all customized shortcuts back to the keys of the set in use", kKeysReset, &cmd_keys_reset, false, false, false, None);
JAGE_EDITOR_COMMAND("shortcuts.sets", "List Key Sets", "Edit", "", "lists the key sets of this editor and the one in use", {}, &cmd_keys_sets, false, false, false, None);
JAGE_EDITOR_COMMAND("shortcuts.use", "Use Key Set", "Edit", "", "switches to a key set; the keys changed by hand stay as they are", kKeysUse, &cmd_keys_use, false, false, false, None);

}  // namespace jage::editor
