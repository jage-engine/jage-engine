#include "component_source.hpp"

#include <algorithm>
#include <vector>

#include "jage/scripting/component_sources.hpp"
#include "jage/editor/ide.hpp"
#include "jage/platform/file.hpp"
#include "jage/schema/schema.hpp"

namespace jage::editor {
namespace {
struct ComponentSources final : CommandState {
    std::string project;
    std::uint64_t revision = 0, build = 0;
    std::vector<jage::scripting::ComponentSource> found;  // sorted by type
    bool reads = false;  // beside the frames, for a window
    std::string ide, program, label;
};
ComponentSources& component_state(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state("component-sources");
    if (slot == nullptr) slot = std::make_unique<ComponentSources>();
    return static_cast<ComponentSources&>(*slot);  // only this file fills the slot
}
const jage::scripting::ComponentSource* source_in(const std::vector<jage::scripting::ComponentSource>& found, std::string_view type) {
    const auto at = std::ranges::find(found, type, &jage::scripting::ComponentSource::type);
    return at != found.end() ? &*at : nullptr;
}
}  // namespace

bool has_component_source(Session& s, std::string_view type) {
    if (s.project() == nullptr) return false;
    ComponentSources& state = component_state(s);
    const std::string project(s.project()->folder());
    // a script build writes the list, then registers its types and ends
    if (const std::uint64_t revision = schema::registration_revision(), build = s.schema_build(); state.project != project || state.revision != revision || state.build != build) {
        const auto take = [project, revision, build](Session& to, std::vector<jage::scripting::ComponentSource> found) {
            ComponentSources& now = component_state(to);
            now.found = std::move(found);
            now.project = project;
            now.revision = revision;
            now.build = build;
        };
        if (!s.in_window()) take(s, jage::scripting::component_sources(project));
        else if (!state.reads) {
            // the cards show their buttons in the frame after the read
            const auto read = std::make_shared<std::vector<jage::scripting::ComponentSource>>();
            std::string error;
            state.reads = s.start_background("component-sources", "", [read, project] { *read = jage::scripting::component_sources(project); },
                                             [read, take](Session& to) { component_state(to).reads = false; take(to, std::move(*read)); }, error);
        }
    }
    return state.project == project && source_in(state.found, type) != nullptr;
}

bool find_component_source(Session& s, std::string_view type, std::string& file, int& line, std::string& error) {
    const std::string name(type);
    if (s.project() == nullptr) { error = "no project open"; return false; }
    const std::string project(s.project()->folder());
    const std::vector<jage::scripting::ComponentSource> found = jage::scripting::component_sources(project);
    const jage::scripting::ComponentSource* at = source_in(found, type);
    if (at == nullptr) { error = "the project's last script build found no component " + name + ": a component of the engine or of a package has no source here, a new one needs a script build first"; return false; }
    file = platform::join(project, at->file);
    std::string text;
    if (!platform::exists(file)) { error = name + " was declared in " + at->file + ", which is gone: build the scripts to find it again"; return false; }
    if (!platform::read_text(file, text)) { error = "cannot read " + at->file; return false; }
    const std::vector<jage::scripting::ComponentSource> now = jage::scripting::declared_components(text);
    const jage::scripting::ComponentSource* here = source_in(now, type);
    if (here == nullptr) { error = at->file + " declares no component " + name + " any more: build the scripts to find it again"; return false; }
    line = here->line;
    return true;
}

std::string code_editor_label(Session& s) {
    ComponentSources& state = component_state(s);
    if (state.label.empty() || state.ide != s.ide || state.program != s.ide_search.own.program) {
        IdeLaunch plan;
        std::string error;
        const bool found = ide_launch(s.ide, s.ide_search, {}, {}, "source.cs", 1, plan, error);
        const std::string_view id = found || s.ide == kOwnEditor ? std::string_view(plan.ide) : std::string_view(s.ide);
        const std::string name = plan.name.empty() ? std::string(ide_display_name(id)) : plan.name;
        state.ide = s.ide;
        state.program = s.ide_search.own.program;
        state.label = name == ide_display_name("vscode") ? "VS Code" : id == "auto" || id == "system" || id.empty() ? "Code Editor" : name;
    }
    return state.label;
}

std::string edit_source_label(Session& s) { return "Edit in " + code_editor_label(s); }

}  // namespace jage::editor
