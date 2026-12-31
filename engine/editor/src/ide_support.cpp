// What a code editor gets for each kind of a project's files beside C# (manual 14, "Code editors").
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/code_files.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/scripting/host.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::editor {
namespace {
scripting::IdeSupport shader_support(const std::string&, std::string_view) {
    namespace json = core::json;
    const std::string library = shaders::engine_library_path();
    const std::string_view shown = "${workspaceFolder}/cache/code/shaders";
    json::Array folders, macros;
    // the folders a compile of a project's shader searches, in its order
    for (const std::string& folder : shaders::library_search_paths({})) folders.emplace_back(platform::join(shown, platform::file_name(folder)));
    folders.emplace_back(shown);
    for (std::string& define : shaders::common_defines()) macros.emplace_back(std::move(define));
    scripting::IdeSupport out;
    out.extensions = {"shader-slang.slang-language-extension"};
    out.settings.emplace_back("slang.additionalSearchPaths", std::move(folders));
    out.settings.emplace_back("slang.predefinedMacros", std::move(macros));
    out.folders.emplace_back("shaders", library);
    return out;
}

// a path as a glob pattern that names exactly it
std::string glob_of(std::string_view path) {
    std::string out;
    for (const char c : path) { if (std::string_view("*?[]{}\\").find(c) != std::string_view::npos) out.push_back('\\'); out.push_back(c); }
    return out;
}
// the project's files below `below` that `reads` takes, relative to the project, in one order on every system
void files_read(const std::string& project, const std::string& below, bool (*reads)(std::string_view, std::string_view), std::vector<std::string>& out) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(platform::join(project, below), entries)) return;
    std::ranges::sort(entries, {}, &platform::FileInfo::name);
    for (const platform::FileInfo& e : entries) {
        const std::string at = below + "/" + e.name;
        std::string text;
        if (e.name.starts_with('.') || e.link) continue;
        if (e.directory) files_read(project, at, reads, out);
        else if (reads(at, {}) && platform::read_text(platform::join(project, at), text) && !text.empty() && reads(at, text)) out.push_back(at);
    }
}
std::string code_file(const core::CodeFile& f) { return "cache/code/" + std::string(f.path); }

// a rule as markup_support writes it: our schema for one file below assets; one with a pattern for several is a person's own
bool rule_of_ours(const core::json::Value& entry) {
    const core::json::Value* pattern = entry.find("pattern");
    const core::json::Value* schema = entry.find("systemId");
    if (pattern == nullptr || schema == nullptr || pattern->type() != core::json::Type::String || schema->type() != core::json::Type::String) return false;
    const std::string_view text = pattern->as_string();
    if (!text.starts_with("**/assets/") || std::ranges::none_of(core::code_files(), [&](const core::CodeFile& f) { return f.use == core::CodeFileUse::PlainSchema && code_file(f) == schema->as_string(); })) return false;
    for (std::size_t i = 10; i < text.size(); ++i) {
        if (text[i] == '\\') ++i;
        else if (std::string_view("*?[]{}").find(text[i]) != std::string_view::npos) return false;
    }
    return true;
}

// Markup finds its schema through the catalog by its namespace. One that names none gets a rule of its own, since a rule for many files would win
// over the catalog and over the schemas of other XML files.
scripting::IdeSupport markup_support(const std::string& project, std::string_view) {
    namespace json = core::json;
    scripting::IdeSupport out;
    out.extensions = {"redhat.vscode-xml"};
    for (const core::CodeFile& f : core::code_files()) {
        if (f.use == core::CodeFileUse::Catalog) out.settings.emplace_back("xml.catalogs", json::Array{json::Value(code_file(f))});
        if (f.use != core::CodeFileUse::PlainSchema || f.reads == nullptr) continue;
        std::vector<std::string> files;
        files_read(project, "assets", f.reads, files);
        json::Array rules;
        for (const std::string& file : files) rules.emplace_back(json::Object{{"pattern", json::Value("**/" + glob_of(file))}, {"systemId", json::Value(code_file(f))}});
        out.outdated.emplace_back("xml.fileAssociations", &rule_of_ours);
        if (!rules.empty()) out.settings.emplace_back("xml.fileAssociations", std::move(rules));
    }
    return out;
}
scripting::IdeSupport style_support(const std::string&, std::string_view) {
    namespace json = core::json;
    scripting::IdeSupport out;
    out.settings.emplace_back("files.associations", json::Object{{"*.uss", json::Value("css")}});
    for (const core::CodeFile& f : core::code_files()) if (f.use == core::CodeFileUse::StyleData) out.settings.emplace_back("css.customData", json::Array{json::Value(code_file(f))});
    return out;
}
// The task that lists the mistakes of the screens. A team shares tasks.json, so the program stands in the settings of this machine.
scripting::IdeSupport check_support(const std::string&, std::string_view program) {
    namespace json = core::json;
    scripting::IdeSupport out;
    if (program.empty()) return out;
    out.renew = true;
    out.settings.emplace_back("jage.program", program);
    json::Value pattern(json::Object{{"regexp", json::Value("^(.+?):(\\d+):(\\d+): (error|warning): (.*)$")}, {"file", json::Value(1)}, {"line", json::Value(2)}, {"column", json::Value(3)}, {"severity", json::Value(4)}, {"message", json::Value(5)}});
    json::Value matcher(json::Object{{"owner", json::Value("jage-ui")}, {"source", json::Value("jage")}, {"fileLocation", json::Value(json::Array{json::Value("autoDetect"), json::Value("${workspaceFolder}")})}, {"pattern", std::move(pattern)}});
    out.tasks.emplace_back(json::Object{{"label", json::Value("JAGE: check screens")}, {"type", json::Value("process")}, {"command", json::Value("${config:jage.program}")}, {"args", json::Value(json::Array{json::Value("ui"), json::Value("check"), json::Value(".")})},
                                        {"options", json::Value(json::Object{{"cwd", json::Value("${workspaceFolder}")}})}, {"problemMatcher", std::move(matcher)}});
    return out;
}

struct Kind { std::string_view ending; scripting::IdeSupport (*support)(const std::string& project, std::string_view program); };
constexpr std::array kKinds{Kind{".slang", &shader_support}, Kind{".uss", &style_support}, Kind{".uss", &check_support}, Kind{".uxml", &markup_support}, Kind{".uxml", &check_support}, Kind{".xml", &markup_support}, Kind{".xml", &check_support}};
using Held = std::array<bool, kKinds.size()>;

void note_kind(std::string_view file, Held& held) {
    for (std::size_t i = 0; i < kKinds.size(); ++i) held[i] = held[i] || file.ends_with(kKinds[i].ending);
}

// The kinds a folder holds, without what the engine, a build or a tool writes and without what a link leads to.
void find_kinds(const std::string& folder, bool top, Held& held) {
    std::vector<platform::FileInfo> entries;
    if (std::ranges::all_of(held, [](bool h) { return h; }) || !platform::list_directory(folder, entries)) return;
    for (const platform::FileInfo& e : entries) {
        if (e.name.starts_with('.') || e.link) continue;
        if (!e.directory) note_kind(e.name, held);
        else if (e.name != "bin" && e.name != "obj" && !(top && (e.name == "cache" || e.name == "builds"))) find_kinds(platform::join(folder, e.name), false, held);
    }
}
}  // namespace

bool ide_supports(std::string_view file) noexcept {
    return std::ranges::any_of(kKinds, [&](const Kind& k) { return file.ends_with(k.ending); });
}

bool write_ide_files(const std::string& project, std::string_view ide, std::string_view file, std::string_view program, std::string& error) {
    if (!scripting::write_code_files(project, error)) return false;
    Held held{};
    if (!platform::is_absolute(file) || platform::detail::root_contains(platform::resolved_path(file), platform::resolved_path(project))) note_kind(file, held);
    find_kinds(project, true, held);
    std::vector<scripting::IdeSupport> kinds;
    for (std::size_t i = 0; i < kKinds.size(); ++i) if (held[i]) kinds.push_back(kKinds[i].support(project, program));
    return ide == "vscode" || ide == "cursor" ? scripting::write_ide_settings(project, error, kinds, file.ends_with(".cs")) : scripting::link_engine_folders(project, kinds, error);
}

namespace {
// Writes the files again, beside the frames, for a project a code editor was given them for; `say` puts what fails into the Console.
void renew(Session& s, bool say) {
    if (!s.saves_beside()) return;
    const std::string project = s.project_folder();
    const bool code = platform::exists(platform::join(project, ".vscode/extensions.json"));
    const auto written = [&](const core::CodeFile& f) { return platform::exists(platform::join(project, code_file(f))); };
    if (!code && std::ranges::none_of(core::code_files(), written)) return;
    static std::uint64_t asked = 0;
    const auto why = std::make_shared<std::string>();
    std::string refused, program;
    if (!s.tool_program(program, refused)) program.clear();
    (void)s.start_background("ide.files " + std::to_string(++asked), "", [project, program, code, why] { (void)write_ide_files(project, code ? "vscode" : "", {}, program, *why); },
                             [why, say](Session& to) { if (say && !why->empty()) to.log(core::Severity::Warning, "script", *why); }, refused, Session::JobPanels::Leave);
}

// Another engine may have opened the project last, and a file of such a kind may have come while none had it open.
void opened(Session& s) { renew(s, false); }

void files_added(Session& s, std::span<const assets::ChangeEvent> events) {
    if (std::ranges::any_of(events, [](const assets::ChangeEvent& e) { return e.type == assets::ChangeEvent::Added && ide_supports(e.path); })) renew(s, true);
}
}  // namespace
}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_SESSION_HOOK(.name = "ide-files", .project_opened = &opened, .asset_events = &files_added);
