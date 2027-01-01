// source: own, manual 14 "Editor code"
#include "editor_code.hpp"

#include <algorithm>
#include <limits>
#include "jage/core/profiler.hpp"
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
    ++revision;
    s.touch("profiler");
    if (const auto& why = response.find("error")->as_string(); !why.empty()) return reported ? CommandResult::refusal(why) : CommandResult::fail(why);
    response.erase("error");
    return CommandResult::success(std::move(response));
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
    } else {
        const auto result = code.invoke(*this, "stop", {});
        if (!result.ok) log(core::Severity::Error, "extension", result.error);
        code.previous = std::exchange(code.active, 0);
        code.collected.reset();
        code.entries.clear();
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
    if (!s.extensions_allowed()) {
        const char* why = s.no_extensions || !s.project_code_open() ? "Editor extensions are off for this session."
            : "Editor extensions are off for this folder. Use --trust-extensions or extension.trust to allow them.";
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
    const auto result = code.invoke(s, enable ? "enable" : "disable", {{"name", Value(name)}});
    if (!result.ok) return result;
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
