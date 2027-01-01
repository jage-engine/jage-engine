// The reach of an MCP caller's paths: the open project, the server's roots and the rule on cli.* tools (manual 14, "What an MCP caller reaches").
#include <algorithm>
#include <array>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

namespace jage::editor {
namespace {
constinit thread_local const McpRoots* t_roots = nullptr;

std::string refused(std::string why) {
    core::emit(core::Severity::Warning, "editor", why);
    return why;
}
std::string keyed(std::string_view key, std::string_view value) { return (key.empty() ? std::string() : std::string(key) + ": ") + platform::detail::quoted(value); }
bool below(const platform::ResolvedRoot& root, std::string_view value, std::string& full, std::string& relative) {
    std::string error;
    return root.relative_of(value, relative, error) && root.inside(relative, full, error, platform::FolderItself::Allowed);
}
std::string_view folders_for(Reach reach) {
    return reach == Reach::Write ? "the open project, the start project and the --allow folders"
                                 : "the open project, the start project, the --allow and --allow-read folders and the engine's docs and templates";
}
std::string outside(std::string_view key, std::string_view value, Reach reach) {
    return keyed(key, value) + " lies outside the folders this MCP server may " + (reach == Reach::Write ? "write" : "read") + ": " + std::string(folders_for(reach));
}
// below the open project or a root of this call for `reach`, without a diagnostic
bool in_roots(const Session& s, std::string_view value, Reach reach, std::string& full) {
    std::string relative;
    if (const std::shared_ptr<const platform::ResolvedRoot> root = s.resolved_root(); root != nullptr && below(*root, value, full, relative)) return true;
    if (const McpRoots* roots = t_roots; roots != nullptr) {
        for (const auto& r : roots->write)
            if (r != nullptr && below(*r, value, full, relative)) return true;
        if (reach == Reach::Read)
            for (const auto& r : roots->read)
                if (r != nullptr && below(*r, value, full, relative)) return true;
    }
    full.clear();
    return false;
}
std::string parent_segment(std::string_view key, std::string_view value) { return keyed(key, value) + " has a '..' segment, which a path of an MCP caller never has; name the folder itself"; }
std::string backslash(std::string_view key, std::string_view value) { return keyed(key, value) + " holds a backslash, which is a letter of the name on this system and which a path of an MCP caller never has here; separate names with '/'"; }

// free text, never read as a path
bool text_key(std::string_view key) noexcept {
    constexpr std::array<std::string_view, 13> kText = {"text", "body", "note", "title", "message", "query", "description", "summary", "comment", "label", "filter", "search", "words"};
    return std::find(kText.begin(), kText.end(), key) != kText.end();
}
// a program or tool folder, which its command refuses in any value (caller_program_allowed)
bool program_key(std::string_view key) noexcept { return key == "blender" || exporter_tool_folder(key); }
bool contains_any(std::string_view text, std::span<const std::string_view> words) noexcept {
    return std::any_of(words.begin(), words.end(), [text](std::string_view w) { return text.find(w) != std::string_view::npos; });
}
bool path_key(std::string_view key) noexcept {
    constexpr std::array<std::string_view, 20> kPath = {"file", "path", "dir", "folder", "out", "manifest", "log", "csproj", "archive", "recording",
                                                        "flight", "csv", "image", "shipped", "snapshot", "dataset", "store", "keystore", "source", "template"};
    return contains_any(key, kPath);
}
bool path_doc(std::string_view doc) noexcept {
    constexpr std::array<std::string_view, 9> kPath = {"file", "folder", "director", "path", ".png", ".json", ".csv", "recording", "manifest"};
    return contains_any(doc, kPath);
}
bool write_key(std::string_view key) noexcept { return key.starts_with("out") || key.ends_with("_out") || key == "folder"; }
bool write_doc(std::string_view doc) noexcept {
    constexpr std::array<std::string_view, 3> kWrite = {"to write", "writes", "the output"};
    return contains_any(doc, kWrite);
}
const CommandParam* param_of(const EditorCommand* c, std::string_view key) {
    if (c == nullptr) return nullptr;
    const auto it = std::find_if(c->params.begin(), c->params.end(), [key](const CommandParam& p) { return p.name == key; });
    return it != c->params.end() ? &*it : nullptr;
}
std::string refusal_in(const Session& s, std::string_view key, const core::json::Value& v, bool path_like, Reach reach) {
    using core::json::Type;
    if (v.type() == Type::String) {
        const std::string& text = v.as_string();
        if (path_like && platform::has_parent_segment(text)) return refused(parent_segment(key, text));
        if (platform::is_absolute(text) && platform::backslash_in_name(text)) return refused(backslash(key, text));
        std::string full;
        if (!platform::is_absolute(text) || in_roots(s, text, reach, full)) return {};
        if (reach == Reach::Write && in_roots(s, text, Reach::Read, full)) return refused(keyed(key, text) + " lies in a folder this MCP server may only read; it writes in " + std::string(folders_for(Reach::Write)));
        return refused(keyed(key, text) + " lies outside the folders this MCP server may reach: " + std::string(folders_for(Reach::Read)));
    }
    if (v.type() == Type::Array) {
        for (const core::json::Value& x : v.as_array())
            if (std::string why = refusal_in(s, key, x, path_like, reach); !why.empty()) return why;
        return {};
    }
    if (v.type() == Type::Object) {
        for (const auto& [member, x] : v.as_object()) {
            if (text_key(member) || program_key(member)) continue;
            if (std::string why = refusal_in(s, member, x, path_like || path_key(member), write_key(member) ? Reach::Write : reach); !why.empty()) return why;
        }
    }
    return {};
}
bool tool_folder_option(std::string_view arg) noexcept {
    if (!arg.starts_with("--")) return false;
    arg.remove_prefix(2);
    return exporter_tool_folder(arg.substr(0, arg.find('=')));
}
}  // namespace

bool exporter_tool_folder(std::string_view option) noexcept { return option == "sdk" || option == "jdk"; }

McpRootsScope::McpRootsScope(const McpRoots* roots) noexcept : outer_(t_roots) { t_roots = roots; }
McpRootsScope::~McpRootsScope() { t_roots = outer_; }
const McpRoots* mcp_roots() noexcept { return t_roots; }

CallerMarks CallerMarks::current() {
    CallerMarks out;
    out.call_ = platform::CallMarks::current();
    if (t_roots != nullptr) out.roots_ = std::make_shared<const McpRoots>(*t_roots);
    return out;
}

CallerMarks CallerMarks::of_play() const {
    CallerMarks out = *this;
    out.call_ = call_.of_play();
    return out;
}

std::string mcp_code_refusal(std::string_view tool, std::string_view what) {
    if (t_roots == nullptr || !t_roots->no_code) return {};
    return refused(std::string(tool) + " " + std::string(what) + "; this MCP server was started with --no-code");
}

std::string mcp_code_refusal(std::string_view tool) {
    if (t_roots == nullptr || !t_roots->no_code) return {};
    core::CodeUse use = core::CodeUse::None;
    if (tool.starts_with("cli.")) {
        if (const core::Command* c = core::find_command(tool.substr(4)); c != nullptr) use = c->code;
    } else if (const EditorCommand* c = find_editor_command(tool); c != nullptr) {
        use = c->code;
    }
    return use == core::CodeUse::None ? std::string() : mcp_code_refusal(tool, "runs project code");
}

std::string resume_refusal(const Session& s, std::string_view tool, bool paused) {
    return paused || !s.paused() ? std::string() : mcp_code_refusal(tool, "resumes the game, which is project code");
}

bool caller_path(const Session& s, std::string_view key, std::string_view value, Reach reach, std::string& full, std::string& error) {
    full.clear();
    if (!mcp_call()) { full = std::string(value); return true; }
    if (value.empty()) { error = refused((key.empty() ? std::string() : std::string(key) + ": ") + "a path is required"); return false; }
    if (platform::has_parent_segment(value)) { error = refused(parent_segment(key, value)); return false; }
    if (platform::backslash_in_name(value)) { error = refused(backslash(key, value)); return false; }
    if (!platform::is_absolute(value)) {
        if (project_path(s, key, value, full, error)) return true;
        error = refused(std::move(error));
        return false;
    }
    if (in_roots(s, value, reach, full)) return true;
    error = refused(outside(key, value, reach));
    return false;
}

bool caller_program(const Session& s, std::string_view key, std::string_view value, std::string& full, std::string& error) {
    if (!caller_path(s, key, value, Reach::Read, full, error)) return false;
    if (std::string written; !mcp_call() || !in_roots(s, full, Reach::Write, written)) return true;
    error = refused(keyed(key, value) + " lies in a folder an MCP caller may write, so it is not started: the program's folder goes to --mcp-allow-read of the editor, --allow-read of jage mcp");
    return false;
}

bool mcp_write_target(const Session& s, std::string_view key, std::string_view value, std::shared_ptr<const platform::ResolvedRoot>& root, std::string& relative,
                      std::string& error) {
    root.reset();
    relative.clear();
    if (platform::has_parent_segment(value)) { error = refused(parent_segment(key, value)); return false; }
    if (platform::backslash_in_name(value)) { error = refused(backslash(key, value)); return false; }
    std::string full;
    std::vector<std::shared_ptr<const platform::ResolvedRoot>> candidates{s.resolved_root()};
    if (const McpRoots* roots = t_roots; roots != nullptr) candidates.insert(candidates.end(), roots->write.begin(), roots->write.end());
    for (const auto& r : candidates)
        if (r != nullptr && platform::is_absolute(value) && below(*r, value, full, relative)) { root = r; return true; }
    error = refused(outside(key, value, Reach::Write));
    return false;
}

std::string mcp_argument_refusal(const Session& s, std::string_view tool, const core::json::Value& args) {
    if (!mcp_call() || args.type() != core::json::Type::Object) return {};
    const EditorCommand* c = find_editor_command(s, tool);
    for (const auto& [key, v] : args.as_object()) {
        if (text_key(key) || program_key(key)) continue;
        const CommandParam* p = param_of(c, key);
        if (p != nullptr && p->names_id && v.type() == core::json::Type::String) continue;
        const bool path_like = path_key(key) || (p != nullptr && path_doc(p->doc));
        const Reach reach = write_key(key) || (p != nullptr && write_doc(p->doc)) ? Reach::Write : Reach::Read;
        if (std::string why = refusal_in(s, key, v, path_like, reach); !why.empty()) return std::string(tool) + " is refused: " + why;
    }
    return {};
}

platform::Confinement mcp_child_confinement(const Session& s) {
    platform::Confinement out;
    const auto add = [](std::vector<std::string>& folders, const std::shared_ptr<const platform::ResolvedRoot>& r) {
        if (r == nullptr) return;
        if (std::string f = r->resolved(); !f.empty() && std::find(folders.begin(), folders.end(), f) == folders.end()) folders.push_back(std::move(f));
    };
    add(out.folders, s.resolved_root());
    if (const McpRoots* roots = t_roots; roots != nullptr) {
        for (const auto& r : roots->write) add(out.folders, r);
        for (const auto& r : roots->read) add(out.read, r);
        out.no_code = roots->no_code;
        out.game = roots->game.game;
        out.game_folders = roots->game.game_folders;
    }
    return out;
}

std::string mcp_cli_refusal(const Session& s, const core::Command& entry, std::span<const std::string_view> args, const std::string* project) {
    if (!mcp_call()) return {};
    const std::string_view command = entry.name;
    const std::string tool = "cli." + std::string(command);
    if (core::starts_another_engine(command, args))
        return refused(tool + " exec is refused for an MCP caller: it puts another engine in this server's place; run jage engine exec in a terminal, or start that engine's own MCP server");
    if (core::wants_help(args)) return {};
    if (command == "project" && std::ranges::find(args, std::string_view("update")) != args.end())
        if (std::string why = mcp_code_refusal(tool, "update compiles the project's C#, which is project code"); !why.empty()) return why;
    if (command == "edit" || command == "editor" || command == "editor-restart" || command == "mcp")
        return refused(tool + " is refused for an MCP caller: it starts an editor session or server of its own, which only the starter of this server may start");
    for (const std::string_view arg : args)
        if (tool_folder_option(arg))
            return refused(tool + " " + std::string(arg) + " is refused: an MCP caller names no tool folder; the platform module, ANDROID_HOME or JAVA_HOME give it");
    if (project != nullptr && project->empty()) return refused(tool + " is refused: it runs in the editor's open project, and none is open; open a project in the editor first");
    const std::vector<std::string> folders = mcp_child_confinement(s).folders;
    if (folders.empty()) return refused(tool + " is refused: an MCP caller runs the command line in an open project or an --allow folder, and this server has neither");
    const std::string_view base = project != nullptr ? std::string_view(*project) : std::string_view();
    if (std::string why = platform::confined_argument_refusal(args, folders, base, &entry); !why.empty()) return refused(tool + " is refused: " + why);
    return {};
}

}  // namespace jage::editor
