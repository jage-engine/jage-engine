// source: own, manual 14 "Editor code"
#include "editor_code.hpp"

#include <algorithm>
#include <atomic>
#include <limits>
#include "jage/core/profiler.hpp"
#include "jage/core/mcp_caller.hpp"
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
    const std::uint8_t* assembly;
    std::int32_t size;
};

void receive(void* user, const char* answer, std::int32_t length) {
    if (length > 0) static_cast<std::string*>(user)->assign(answer, static_cast<std::size_t>(length));
}

bool dispatch(const Value& request, Value& response, std::string& error, std::span<const std::uint8_t> bytes = {}) {
    const std::string text = core::json::write(request);
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        error = "the editor extension request is too large";
        return false;
    }
    std::string answer;
    const Exchange exchange{text.data(), static_cast<std::int32_t>(text.size()), &answer, &receive, bytes.data(), static_cast<std::int32_t>(bytes.size())};
    const std::string_view input(reinterpret_cast<const char*>(&exchange), sizeof(exchange));
    std::int32_t result = 0;
    if (!scripting::clr_call(editor_assembly(), kHost, "Run", input, result, error)) return false;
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

EditorCode::Package* EditorCode::package(std::int32_t handle) {
    for (auto& p : packages) if (p.handle == handle && p.loaded) return &p;
    return nullptr;
}

void EditorCode::merge_entries() {
    entries.clear();
    for (const auto& p : packages) if (p.loaded) entries.insert(entries.end(), p.entries.begin(), p.entries.end());
    entries.insert(entries.end(), project_entries.begin(), project_entries.end());
}

void EditorCode::rebuild(Session& s) {
    merge_entries();
    sections.clear();
    update_commands(s);
    update_windows(s);
    update_drawers(s);
    ++revision;
}

CommandResult EditorCode::invoke(Session& s, std::string_view action, Object args, std::int32_t handle, std::span<const std::uint8_t> bytes) {
    if (!handle) {
        const auto name = std::ranges::find(args, "name", &Object::value_type::first);
        if (name != args.end()) for (const auto& row : entries)
            if (row.find("name")->as_string() == name->second.as_string()) handle = static_cast<std::int32_t>(row.find("unit")->as_int());
    }
    auto* p = package(handle);
    if (!p && (!active || handle != active || s.edit_schemas().empty() || s.edit_schemas().front().clr != active))
        return CommandResult::fail("No editor extensions are loaded. Check extension.trust and build the scripts.");
    if (action != "stop" && !s.extensions_allowed()) return CommandResult::fail("Enable editor extensions for this project first.");
    const scripting::UnitScope scope(0, p ? std::string_view(p->name) : platform::file_name(path), p ? 0 : s.edit_schemas().front().steps_owner);
    if (action == "start") {
        Object taken;
        for (const auto& row : entries)
            taken.emplace_back(row.find("name")->as_string(), *row.find("source"));
        args.emplace_back("taken", Value(std::move(taken)));
        args.emplace_back("source", Value(p ? p->name : "editor/"));
        args.emplace_back("folder", Value(platform::absolute_path(s.project_folder())));
        args.emplace_back("disabled", Value(disabled));
    }
    args.emplace_back("handle", Value(handle));
    args.emplace_back("action", Value(action));
    Value response;
    std::string error;
    if (!dispatch(Value(std::move(args)), response, error, bytes)) return CommandResult::fail(std::move(error));
    auto& rows = response.find("extensions")->as_array();
    bool reported = false;
    for (auto& row : rows) {
        count(row);
        if (row.find("report")->as_bool()) {
            reported = true;
            s.log(core::Severity::Error, "extension", row.find("name")->as_string() + " stopped. Fix the script and rebuild.\n" + row.find("fault")->as_string());
        }
        row.erase("report");
        row.set("unit", Value(handle));
        row.set("scope", Value(p ? "editor" : "project"));
        row.set("source", Value(p ? p->name : "editor/"));
    }
    (p ? p->entries : project_entries) = std::move(rows);
    merge_entries();
    response.erase("extensions");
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
    std::size_t index;
    bool failed = false;

    static void run(const GizmoChunk& input, GizmoWriter& output) {
        auto& self = *static_cast<Drawer*>(input.context);
        auto& s = self.session;
        auto& code = editor_code(s);
        auto* p = code.package(self.unit);
        if ((!p && (code.active != self.unit || s.edit_schemas().empty())) || !s.extensions_allowed() || self.index >= code.entries.size()) {
            self.failed = true;
            return;
        }
        const scripting::UnitScope scope(0, p ? std::string_view(p->name) : platform::file_name(code.path), p ? 0 : s.edit_schemas().front().steps_owner);
        Call call{&input, &output, self.unit, self.slot};
        if (!scripting::managed_call(self.draw, &call)) {
            self.failed = true;
            (void)code.invoke(s, "reject", {{"name", Value(self.name)}, {"reason", Value("Drawer unavailable. Rebuild the editor project.")}});
            return;
        }
        auto& row = code.entries[self.index];
        *row.find("calls") = Value(call.calls);
        *row.find("time_ns") = Value(call.ns);
        *row.find("bytes") = Value(call.bytes);
        auto& saved = (p ? p->entries : code.project_entries)[static_cast<std::size_t>(self.slot)];
        *saved.find("calls") = Value(call.calls);
        *saved.find("time_ns") = Value(call.ns);
        *saved.find("bytes") = Value(call.bytes);
        count(row);
    }
};

void EditorCode::update_drawers(Session& s) {
    std::vector<std::shared_ptr<Drawer>> next;
    std::vector<GizmoDrawer> registrations;
    Drawer::Draw draw = nullptr;
    auto layout = kGizmoLayout;
    std::map<std::int32_t, std::int32_t> slots;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& row = entries[i];
        const auto handle = static_cast<std::int32_t>(row.find("unit")->as_int());
        const auto slot = slots[handle]++;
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
        auto& d = *next.emplace_back(std::make_shared<Drawer>(s, row.find("name")->as_string(), row.find("target")->as_string(), draw, handle, slot, i));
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
        const auto result = code.invoke(*this, "start", {}, code.active);
        code.conflict = result.error;
        if (!result.ok) log(core::Severity::Error, "extension", result.error);
    } else {
        const auto result = code.invoke(*this, "stop", {}, code.active);
        if (!result.ok) log(core::Severity::Error, "extension", result.error);
        code.previous = std::exchange(code.active, 0);
        code.collected.reset();
        code.project_entries.clear();
        code.conflict.clear();
    }
    code.rebuild(*this);
}

namespace {
void collect(Session& s, std::int32_t handle) {
    const auto done = std::make_shared<bool>(false);
    auto work = [handle, done] {
        Value reply;
        std::string why;
        if (dispatch(Value(Object{{"handle", Value(handle)}, {"action", Value("collect")}}), reply, why))
            *done = reply.find("collected")->as_bool();
    };
    auto finish = [done, handle](Session& session) { editor_code(session).collection(handle, *done); };
    if (!s.frame_loop) { work(); finish(s); return; }
    std::string error;
    if (!s.start_background("extension-leave" + std::to_string(handle), {}, work, finish, error, Session::JobPanels::Leave))
        s.log(core::Severity::Error, "extension", error);
}
}  // namespace

void EditorCode::start_packages(Session& s) {
    if (!s.extensions_allowed()) return;
    static std::atomic<std::int32_t> next{-1};
    for (const auto& tool : installed.packages) {
        if (tool.bytes.empty() || !tool.error.empty() || std::ranges::any_of(packages, [&](const Package& p) { return p.loaded && p.name == tool.name; })) continue;
        auto& p = packages.emplace_back();
        p.name = tool.name;
        p.version = tool.version;
        p.path = tool.path;
        p.handle = next.fetch_sub(1);
        p.loaded = true;
        const auto result = invoke(s, "start", {}, p.handle, tool.bytes);
        if (!result.ok) {
            p.error = result.error;
            p.loaded = false;
            s.log(core::Severity::Error, "extension", p.name + ": " + p.error);
            collect(s, p.handle);
        }
    }
    if (!packages.empty()) rebuild(s);
}

void EditorCode::stop_packages(Session& s, std::string_view name) {
    bool changed = false;
    for (auto& p : packages) {
        if (!p.loaded || (!name.empty() && p.name != name)) continue;
        const auto result = invoke(s, "stop", {}, p.handle);
        if (!result.ok) s.log(core::Severity::Error, "extension", result.error);
        p.loaded = false;
        p.entries.clear();
        changed = true;
        collect(s, p.handle);
    }
    if (changed) rebuild(s);
}

void EditorCode::collection(std::int32_t handle, bool done) {
    if (handle < 0) for (auto& p : packages) if (p.handle == handle) p.collected = done;
    if (handle == previous && handle != 0) collected = done;
}

Value EditorCode::list(const Session& s) const {
    Array units;
    for (const auto& p : packages)
        units.emplace_back(Object{{"scope", Value("editor")}, {"name", Value(p.name)}, {"version", Value(p.version)}, {"path", Value(p.path)},
                                  {"unit", Value(p.handle)}, {"loaded", Value(p.loaded)}, {"error", Value(p.error)},
                                  {"collected", p.collected ? Value(*p.collected) : Value()}});
    for (const auto& tool : installed.packages) {
        if (std::ranges::any_of(packages, [&](const Package& p) { return p.name == tool.name && p.version == tool.version; })) continue;
        units.emplace_back(Object{{"scope", Value("editor")}, {"name", Value(tool.name)}, {"version", Value(tool.version)},
                                  {"path", Value(tool.path)}, {"loaded", Value(false)}, {"error", Value(tool.error)}});
    }
    if (!path.empty()) {
        units.emplace_back(Object{{"scope", Value("project")}, {"error", Value(conflict)}, {"path", Value(path)}, {"loaded", Value(active != 0)}, {"loads", Value(loads)}, {"reload_ns", Value(reload_ns)},
                                  {"collected", collected ? Value(*collected) : Value()}});
    }
    if (core::mcp_call()) for (auto& unit : units) unit.erase("path");
    Object out{{"units", Value(std::move(units))}, {"extensions", Value(entries)}, {"allowed", Value(s.extensions_allowed())}};
    out.emplace_back("required", requirements());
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
