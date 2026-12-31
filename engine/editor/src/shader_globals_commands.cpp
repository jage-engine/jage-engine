// The project's shader global values in the editor (manual 21): read with the project, set and cleared by command, read again when the
// file changes on disk.
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/shader_globals.hpp"
#include "jage/scene/project_lock.hpp"
#include "jage/scripting/bindings.hpp"

namespace jage::editor {

void link_shader_globals_commands() noexcept {}

void Session::set_shader_globals(renderer::ShaderGlobals values) {
    if (values == shader_globals_) return;
    shader_globals_ = std::move(values);
    ++shader_globals_revision_;
    if (project_ != nullptr && scripting::bindings::project_root() == project_->resolved_root()) scripting::bindings::set_project_globals(shader_globals_);
    touch("shader-globals");
}

// A texture the Game view's renderer missed may be imported now: a resting view draws again with it.
void Session::retry_shader_globals() {
    if (project_ != nullptr && scripting::bindings::project_root() == project_->resolved_root() && scripting::bindings::retry_project_globals()) ++shader_globals_revision_;
}

namespace {
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::int64_t kLookEveryNs = 500'000'000;

struct Watched {
    const Session* session = nullptr;
    platform::FileIdentity file{};
    std::int64_t looked_ns = 0;
    std::uint64_t assets = 0;  // the asset index at the last look
};
Watched& watched() {
    static Watched w;
    return w;
}

std::string path_of(Session& s) { return platform::join(s.project()->folder(), renderer::kShaderGlobalsFile); }

void read_file(Session& s) {
    std::vector<std::string> issues;
    renderer::ShaderGlobals values = renderer::read_shader_globals(s.project()->folder(), issues);
    for (const std::string& i : issues) s.log(core::Severity::Warning, "renderer", i);
    s.set_shader_globals(std::move(values));
}
void opened(Session& s) {
    Watched& w = watched();
    w = {&s, {}, platform::monotonic_ns(), 0};
    (void)platform::file_identity(path_of(s), w.file);
    read_file(s);
}
void look(Session& s) {
    Watched& w = watched();
    const std::int64_t now = platform::monotonic_ns();
    if (w.session != &s || !s.has_project() || now - w.looked_ns < kLookEveryNs) return;
    w.looked_ns = now;
    if (const std::uint64_t assets = s.assets_revision() * 1099511628211ull ^ s.asset_change_serial(); std::exchange(w.assets, assets) != assets) s.retry_shader_globals();
    platform::FileIdentity at{};
    (void)platform::file_identity(path_of(s), at);
    if (at == w.file) return;
    w.file = at;
    read_file(s);
}
void closing(Session& s) {
    if (watched().session == &s) watched() = {};
    s.set_shader_globals({});
}

CommandResult listed(Session& s) {
    Object values;
    for (const auto& [name, g] : s.shader_globals()) values.emplace_back(name, renderer::shader_global_json(g));
    Object o;
    o.emplace_back("file", Value(std::string(renderer::kShaderGlobalsFile)));
    o.emplace_back("globals", Value(std::move(values)));
    return CommandResult::success(Value(std::move(o)));
}
// One entry of the file replaced (`value`) or taken out (null), everything else in it as it was; no undo step.
CommandResult write(Session& s, const std::string& name, const Value* value) {
    if (std::string busy = s.outside_step_refusal(); !busy.empty()) return CommandResult::fail(std::move(busy));
    scene::ProjectLock lock;
    std::string error;
    if (!lock.acquire(s.project()->folder(), "shader_globals", error)) return CommandResult::fail(error);
    const std::string path = path_of(s);
    Value document;
    renderer::ShaderGlobals next;
    std::vector<std::string> issues;
    std::string text = renderer::shader_globals_text({});
    std::optional<core::ContentHash> read_as;
    core::json::ParseError where;
    if (std::string raw; !read_guarded_file(s, renderer::kShaderGlobalsFile, raw, read_as, error)) return CommandResult::fail("cannot read " + path + ": " + error);
    else if (read_as.has_value()) text = std::move(raw);
    // a command never writes over a file it cannot read whole
    if (std::string newer; platform::newer_engine_file(path, newer)) return CommandResult::fail(path + ": " + newer);
    if (!renderer::parse_shader_globals(text, next, issues) || !issues.empty() || !core::json::parse(text, document, where)) return CommandResult::fail(issues.front() + ": mend the file first");
    Value& globals = *document.find("globals");
    std::set<std::string_view> names;
    for (const auto& [key, entry] : globals.as_object()) if (!names.insert(key).second) return CommandResult::fail(std::string(renderer::kShaderGlobalsFile) + " has " + std::string(key) + " twice: mend the file first");
    if (value != nullptr) globals.set(name, *value);
    else if (!globals.erase(name)) return CommandResult::fail("the file sets no global of this name");
    next.clear();
    text = core::json::write(document);
    if (!renderer::parse_shader_globals(text, next, issues)) return CommandResult::fail(issues.empty() ? "cannot write " + path : issues.front());
    GuardedOptions opts;
    opts.passing = false;
    opts.allow_play = true;
    if (!write_guarded_file(s, "Update Shader Globals", std::string(renderer::kShaderGlobalsFile), text, read_as, error, opts)) return CommandResult::fail("cannot write " + path + ": " + error);
    lock.release();
    if (watched().session == &s) (void)platform::file_identity(path, watched().file);
    s.set_shader_globals(std::move(next));
    return listed(s);
}

CommandResult list(Session& s, const CommandArgs&) { return listed(s); }
CommandResult set(Session& s, const CommandArgs& a) {
    const Value *name = a.get("name"), *value = a.get("value");
    if (name == nullptr || name->type() != Type::String || name->as_string().empty()) return CommandResult::fail("name is the global's reference, such as _Wind");
    renderer::ShaderGlobal g;
    std::string error;
    if (value == nullptr) return CommandResult::fail("value is missing");
    if (!renderer::parse_shader_global(*value, g, error)) return CommandResult::fail(error);
    return write(s, name->as_string(), value);
}
CommandResult clear(Session& s, const CommandArgs& a) {
    const Value* name = a.get("name");
    if (name == nullptr || name->type() != Type::String) return CommandResult::fail("name is the global whose value goes");
    return write(s, name->as_string(), nullptr);
}

constexpr CommandParam kSet[] = {
    {"name", "string", "the global's reference in the shader graph, such as _Wind", true},
    {"value", "object", "one of {\"float\": n}, {\"vector\": [x, y, z, w]}, {\"vectors\": [[x, y, z, w], ...]} (1 to 1024), {\"matrix\": [16 numbers by rows]}, {\"texture\": \"asset id\"}", true}};
constexpr CommandParam kClear[] = {{"name", "string", "the global whose value goes: it reads the graph's default again", true}};
}  // namespace

JAGE_EDITOR_SESSION_HOOK(.name = "shader-globals", .project_opened = &opened, .tick = &look, .project_closing = &closing);
JAGE_EDITOR_COMMAND("shader_globals.list", "List Shader Globals", "Edit", "", "the project's shader global values (shader-globals.json): what a global holds until a system sets it", {}, &list, true, false, false, None);
JAGE_EDITOR_COMMAND("shader_globals.set", "Set Shader Global", "Edit", "", "gives a shader global its value in the project's file; the Scene view, the Game view and a build read it; no undo step", kSet, &set, true, false, false, None);
JAGE_EDITOR_COMMAND("shader_globals.clear", "Clear Shader Global", "Edit", "", "takes a shader global's value out of the project's file; no undo step", kClear, &clear, true, false, false, None);

}  // namespace jage::editor
