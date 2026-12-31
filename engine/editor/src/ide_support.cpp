// What a code editor gets for each kind of a project's files beside C# (manual 14, "Code editors").
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/editor/extensions.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/scripting/host.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::editor {
namespace {
scripting::IdeSupport shader_support() {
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

struct Kind { std::string_view ending; scripting::IdeSupport (*support)(); };
constexpr std::array kKinds{Kind{".slang", &shader_support}};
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

bool write_ide_files(const std::string& project, std::string_view ide, std::string_view file, std::string& error) {
    Held held{};
    if (!platform::is_absolute(file) || platform::detail::root_contains(platform::resolved_path(file), platform::resolved_path(project))) note_kind(file, held);
    find_kinds(project, true, held);
    std::vector<scripting::IdeSupport> kinds;
    for (std::size_t i = 0; i < kKinds.size(); ++i) if (held[i]) kinds.push_back(kKinds[i].support());
    return ide == "vscode" || ide == "cursor" ? scripting::write_ide_settings(project, error, kinds, file.ends_with(".cs")) : scripting::link_engine_folders(project, kinds, error);
}

namespace {
// Writes the files again, beside the frames, for a project a code editor was given them for; `say` puts what fails into the Console.
void renew(Session& s, bool say) {
    if (!s.saves_beside()) return;
    const std::string project = s.project_folder();
    const bool code = platform::exists(platform::join(project, ".vscode/extensions.json"));
    const auto linked = [&](const Kind& k) {
        std::string to;
        return std::ranges::any_of(k.support().folders, [&](const auto& f) { return platform::read_directory_link(platform::join(platform::join(project, "cache/code"), f.first), to); });
    };
    if (!code && std::ranges::none_of(kKinds, linked)) return;
    static std::uint64_t asked = 0;
    const auto why = std::make_shared<std::string>();
    std::string refused;
    (void)s.start_background("ide.files " + std::to_string(++asked), "", [project, code, why] { (void)write_ide_files(project, code ? "vscode" : "", {}, *why); },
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
