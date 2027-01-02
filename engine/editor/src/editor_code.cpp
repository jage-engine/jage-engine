// source: own, manual 14 "Editor code"
#include "editor_code.hpp"

#include <algorithm>
#include <limits>
#include "jage/core/profiler.hpp"
#include "jage/editor/gizmos.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/scripting/managed_call.hpp"
#include "jage/platform/time.hpp"

namespace jage::editor {
using core::json::Array;
using core::json::Object;
using core::json::Value;
namespace {
constexpr std::string_view kHost = "Jage.Editor.EditorRegistration, Jage.Editor";

const std::string& editor_assembly() {
    static const std::string path = scripting::find_script_file("Jage.Editor.dll");
    return path;
}

// The request and answer live only for this call. See EditorRegistration.Exchange.
struct Exchange {
    const char* data;
    std::int32_t length;
    void* user;
    void (*answer)(void*, const char*, std::int32_t);
};

void receive(void* user, const char* answer, std::int32_t length) {
    if (length > 0) static_cast<std::string*>(user)->assign(answer, static_cast<std::size_t>(length));
}

bool dispatch(const Value& request, Value& response, std::string& error) {
    const std::string text = core::json::write(request);
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        error = "the editor extension request is too large";
        return false;
    }
    std::string answer;
    const Exchange exchange{text.data(), static_cast<std::int32_t>(text.size()), &answer, &receive};
    const std::string_view bytes(reinterpret_cast<const char*>(&exchange), sizeof(exchange));
    std::int32_t result = 0;
    if (!scripting::clr_call(editor_assembly(), kHost, "Run", bytes, result, error)) return false;
    if (result != 1) { error = "Cannot run editor extensions: " + answer; return false; }
    core::json::ParseError why;
    if (core::json::parse(answer, response, why) && response.find("extensions") && response.find("error")) return true;
    error = "Jage.Editor returned no extension table. Check the installed engine.";
    return false;
}

void count(const Value& row) {
    const auto name = scripting::name_text(scripting::name_id(row.find("name")->as_string()));
    core::counter(name, "extension-calls", row.find("calls")->as_int());
    core::counter(name, "extension-time-ns", row.find("time_ns")->as_int());
    core::counter(name, "extension-bytes", row.find("bytes")->as_int());
}
}  // namespace

EditorCode& editor_code(Session& s) {
    auto& ptr = s.command_state("editor-code");
    if (!ptr) ptr = std::make_unique<EditorCode>();
    return *static_cast<EditorCode*>(ptr.get());
}

bool prepare_editor_code(std::string& error) {
    std::int32_t result = 0;
    return scripting::clr_call(editor_assembly(), kHost, "Run", {}, result, error);
}

namespace {
CommandResult run_project_command(Session& s, const CommandArgs& args) {
    Array selection;
    for (const auto id : s.selection()) selection.emplace_back(id.str());
    auto answer = editor_code(s).invoke(s, "command", {{"name", Value(args.command)}, {"params", args.params}, {"selection", Value(std::move(selection))}});
    if (!answer.ok) return answer;
    const auto* edits = answer.value.find("edits");
    if (!edits) return CommandResult::fail("No edits returned by the command. Check the installed editor.");
    std::vector<scene::Command> batch;
    for (const Value& edit : edits->as_array()) {
        scene::Command step;
        std::string error;
        if (!scene::Command::from_json(edit, step, error)) return CommandResult::fail(error);
        for (const auto key : {"target", "parent"}) {
            const auto* id = edit.find(key);
            if (id && !id->as_string().empty() && !scene::LocalId::parse(id->as_string()).valid())
                return CommandResult::fail("Invalid entity id for " + std::string(key) + ": " + id->as_string());
        }
        if (step.type == scene::CommandType::SetProperty) {
            const std::string_view path = step.name;
            const auto slash = path.find('/');
            if (slash != path.npos && prefab_build_property_set_commands(s, step.target, path.substr(0, slash), path.substr(slash + 1), step.payload, batch, error)) {
                if (!error.empty()) return CommandResult::fail(error);
                continue;
            }
        }
        batch.push_back(std::move(step));
    }
    const auto count = static_cast<std::int64_t>(edits->as_array().size());
    if (!batch.empty()) {
        const auto result = s.apply(scene::cmd_batch(std::move(batch)));
        if (!result.ok) return CommandResult::fail(result.reason);
    }
    return CommandResult::success(Value(Object{{"edits", Value(count)}}));
}

std::string_view param_type(std::string_view type) {
    if (type == "int") return "integer";
    if (type == "float" || type == "double") return "number";
    return type;
}
}  // namespace

void EditorCode::update_commands(Session& s) {
    const bool had = !commands.empty();
    table.clear();
    commands.clear();
    for (const auto& row : entries) {
        if (row.find("kind")->as_string() != "command" || row.find("state")->as_string() == "disabled") continue;
        if (find_editor_command(row.find("name")->as_string()) != nullptr) {
            s.log(core::Severity::Error, "extension", row.find("name")->as_string() + " is a built-in command. Choose a project prefix.");
            continue;
        }
        auto& cmd = *commands.emplace_back(std::make_unique<Command>());
        cmd.schema = row;
        const auto& name = cmd.schema.find("name")->as_string();
        const auto& title = cmd.schema.find("target")->as_string();
        const auto& params = cmd.schema.find("params")->as_array();
        cmd.hints.reserve(params.size());
        for (const auto& param : params) {
            const auto& key = param.find("name")->as_string();
            const auto& type = param.find("type")->as_string();
            const auto& hint = cmd.hints.emplace_back(key + " (" + type + ")");
            cmd.params.push_back({key, param_type(type), hint, true, false, type == "float"});
            cmd.asks.push_back({name, key, AskKind::Text, hint});
        }
        table.push_back({name, title, "Tools", "", title, cmd.params, run_project_command, true, true, true,
                         core::CodeUse::Runs, UndoAnswer{true, "the command's scene edits"}, true});
    }
    if (!commands.empty()) {
        const auto builtins = editor_commands();
        table.insert(table.end(), builtins.begin(), builtins.end());
        std::ranges::sort(table, {}, &EditorCommand::name);
    }
    if (had || !commands.empty()) s.commands_changed();
}

CommandResult EditorCode::invoke(Session& s, std::string_view action, Object args) {
    if (!active || s.edit_schemas().empty() || s.edit_schemas().front().clr != active)
        return CommandResult::fail("No editor extensions are loaded. Check extension.trust and build the scripts.");
    if (action != "stop" && !s.extensions_allowed()) return CommandResult::fail("Enable editor extensions for this project first.");
    const auto& unit = s.edit_schemas().front();
    const scripting::UnitScope scope(0, platform::file_name(unit.path), unit.steps_owner);
    args.emplace_back("handle", Value(active));
    args.emplace_back("action", Value(action));
    Value response;
    std::string error;
    if (!dispatch(Value(std::move(args)), response, error)) return CommandResult::fail(std::move(error));
    auto& rows = response.find("extensions")->as_array();
    bool reported = false;
    for (auto& row : rows) {
        count(row);
        if (row.find("report")->as_bool()) {
            reported = true;
            s.log(core::Severity::Error, "extension", row.find("name")->as_string() + " stopped. Fix the script and rebuild.\n" + row.find("fault")->as_string());
        }
        row.erase("report");
    }
    entries = std::move(rows);
    response.erase("extensions");
    if (action == "start") { update_commands(s); update_windows(s); }
    ++revision;
    if (action != "inspect" && action != "panel") s.touch("profiler");
    if (const auto& why = response.find("error")->as_string(); !why.empty()) return reported ? CommandResult::refusal(why) : CommandResult::fail(why);
    response.erase("error");
    return CommandResult::success(std::move(response));
}

struct EditorCode::Drawer {
    struct Call {
        const GizmoChunk* input;
        GizmoWriter* output;
        std::int32_t unit, slot;
        std::int64_t calls = 0, ns = 0, bytes = 0;
    };
    static_assert(sizeof(Call) == 48 && offsetof(Call, calls) == 24);
    using Draw = std::int32_t (*)(Call*);
    Session& session;
    std::string name, component;
    Draw draw;
    std::int32_t unit, slot;
    bool failed = false;

    static void run(const GizmoChunk& input, GizmoWriter& output) {
        auto& self = *static_cast<Drawer*>(input.context);
        auto& s = self.session;
        auto& code = editor_code(s);
        if (code.active != self.unit || !s.extensions_allowed() || s.edit_schemas().empty()) {
            self.failed = true;
            return;
        }
        const auto& unit = s.edit_schemas().front();
        const scripting::UnitScope scope(0, platform::file_name(unit.path), unit.steps_owner);
        Call call{&input, &output, self.unit, self.slot};
        if (!scripting::managed_call(self.draw, &call)) {
            self.failed = true;
            (void)code.invoke(s, "reject", {{"name", Value(self.name)}, {"reason", Value("Drawer unavailable. Rebuild the editor project.")}});
            return;
        }
        auto& row = code.entries[static_cast<std::size_t>(self.slot)];
        *row.find("calls") = Value(call.calls);
        *row.find("time_ns") = Value(call.ns);
        *row.find("bytes") = Value(call.bytes);
        count(row);
    }
};

void EditorCode::update_drawers(Session& s) {
    std::vector<std::shared_ptr<Drawer>> next;
    std::vector<GizmoDrawer> registrations;
    Drawer::Draw draw = nullptr;
    auto layout = kGizmoLayout;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& row = entries[i];
        if (row.find("kind")->as_string() != "gizmo" || row.find("state")->as_string() != "enabled") continue;
        layout = row.find("layout")->as_uint();
        if (layout != kGizmoLayout) break;
        if (!draw) {
            std::int32_t result = 0;
            std::string error;
            const std::string_view bytes(reinterpret_cast<const char*>(&draw), sizeof(draw));
            if (!scripting::clr_call(editor_assembly(), kHost, "ConnectGizmos", bytes, result, error) || !draw || result != 1) {
                s.log(core::Severity::Error, "extension", "Cannot connect gizmo drawers. Rebuild the editor project. " + error);
                return;
            }
        }
        auto& d = *next.emplace_back(std::make_shared<Drawer>(s, row.find("name")->as_string(), row.find("target")->as_string(), draw, active, static_cast<std::int32_t>(i)));
        registrations.push_back({d.name, d.component, Drawer::run, static_cast<float>(row.find("distance")->as_double()),
                                 row.find("volatile")->as_bool(), loads, &d, &d.failed});
    }
    if (drawers.empty() && next.empty() && layout == kGizmoLayout) return;
    if (set_gizmo_drawers(s, registrations, layout)) drawers = std::move(next);
    else s.log(core::Severity::Error, "extension", "Cannot install the gizmo drawers. Check their names and rebuild with this editor.");
}

void Session::call_extensions(bool start) {
    if (editor_game_.empty() || edit_schemas_.empty() || edit_schemas_.front().clr <= 0) return;
    auto& code = editor_code(*this);
    const auto& unit = edit_schemas_.front();
    if (start) {
        code.path = unit.path;
        code.active = unit.clr;
        ++code.loads;
        const auto result = code.invoke(*this, "start", {{"folder", Value(platform::absolute_path(project_folder()))}, {"disabled", Value(code.disabled)}});
        if (!result.ok) log(core::Severity::Error, "extension", result.error);
        else code.update_drawers(*this);
    } else {
        const auto result = code.invoke(*this, "stop", {});
        if (!result.ok) log(core::Severity::Error, "extension", result.error);
        code.previous = std::exchange(code.active, 0);
        code.collected.reset();
        code.entries.clear();
        code.update_drawers(*this);
        code.sections.clear();
        code.update_windows(*this);
        code.update_commands(*this);
        ++code.revision;
    }
}

void EditorCode::collection(std::int32_t handle, bool done) {
    if (handle == previous && handle != 0) collected = done;
}

Value EditorCode::list(const Session& s) const {
    Array units;
    if (!path.empty()) {
        units.emplace_back(Object{{"path", Value(path)}, {"loaded", Value(active != 0)}, {"loads", Value(loads)}, {"reload_ns", Value(reload_ns)},
                                  {"collected", collected ? Value(*collected) : Value()}});
    }
    Object out{{"units", Value(std::move(units))}, {"extensions", Value(entries)}, {"allowed", Value(s.extensions_allowed())}};
    if (const auto reason = s.extension_build_reason(); !reason.empty()) out.emplace_back("reason", Value(std::string(reason)));
    else if (!s.extensions_allowed()) {
        const char* why = s.no_extensions || !s.project_code_open() ? "Editor extensions are off for this session."
            : "Editor extensions are off for this folder. Choose Tools > Trust Editor Extensions or launch with --trust-extensions.";
        out.emplace_back("reason", Value(why));
    }
    return Value(std::move(out));
}

namespace {
CommandResult list_extensions(Session& s, const CommandArgs&) { return CommandResult::success(editor_code(s).list(s)); }

CommandResult switch_extension(Session& s, const CommandArgs& a) {
    auto& code = editor_code(s);
    const std::string name = a.str("name");
    const bool enable = a.command == "extension.enable";
    const auto changed = std::ranges::any_of(code.entries, [&](const Value& row) {
        return row.find("kind")->as_string() == "command" && row.find("name")->as_string() == name && (row.find("state")->as_string() == "disabled") == enable;
    });
    const auto result = code.invoke(s, enable ? "enable" : "disable", {{"name", Value(name)}});
    if (!result.ok) return result;
    if (changed) code.update_commands(s);
    for (const auto& row : code.entries)
        if (row.find("kind")->as_string() == "gizmo" && row.find("name")->as_string() == name) code.update_drawers(s);
    code.sections.erase(name);
    code.update_windows(s);
    std::erase_if(code.disabled, [&name](const Value& item) { return item.as_string() == name; });
    if (!enable) code.disabled.emplace_back(name);
    s.save_preferences_beside();
    return CommandResult::success(code.list(s));
}
constexpr CommandParam kName[] = {{"name", "string", "extension name from extension.list", true}};
constexpr std::span<const CommandParam> kNone{};
}  // namespace
}  // namespace jage::editor

JAGE_EDITOR_COMMAND("extension.list", "List Editor Extensions", "Script", "", "editor tools with state, fault, calls, time and managed bytes, and the unit's load and collection record", jage::editor::kNone, &jage::editor::list_extensions, true, false, false, None);
JAGE_EDITOR_COMMAND("extension.enable", "Enable Editor Extension", "Script", "", "starts a disabled editor extension, keeping the choice for this project", jage::editor::kName, &jage::editor::switch_extension, true, false, false, Runs);
JAGE_EDITOR_COMMAND("extension.disable", "Disable Editor Extension", "Script", "", "stops an editor extension, keeping it off across reloads", jage::editor::kName, &jage::editor::switch_extension, true, false, false, Runs);
