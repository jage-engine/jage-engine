#include "jage/editor/graph.hpp"

#include <utility>
#include "jage/editor/asset_files.hpp"
#include "jage/editor/session.hpp"

namespace jage::editor::graph {

CommandResult save(Session& s, const CommandArgs& a, const std::string& path, std::optional<core::ContentHash> before,
                   std::string bytes, std::function<CommandResult(Session&)> rest, std::optional<scene::Command> joined) {
    const auto after = core::content_hash(bytes);
    if (before == after) return rest(s);
    FilePlan plan("Edit " + path);
    plan.write("assets/" + path, std::move(bytes), before);
    plan.with(scanned_state(s, plan));
    std::function<std::optional<scene::Command>(const scene::Document&)> make;
    if (joined) make = [joined](const scene::Document&) { return joined; };
    return files_first(s, a.command, a, std::move(plan), [path, before, after, rest = std::move(rest)](Session& to, const scene::Result& r) {
        if (!r.ok) return CommandResult::fail(r.reason);
        auto& edits = to.graphs.files;
        std::erase_if(edits, [](const auto& entry) { return entry.first.expired(); });
        if (before) {
            if (const auto step = to.next_lead(false)) edits.emplace(step, Workspace::Edit{path, *before, after});
        }
        return rest(to);
    }, std::move(make));
}

bool available(Session& s, bool redo, std::string_view path, core::ContentHash current) {
    const auto it = s.graphs.files.find(s.next_lead(redo));
    return it != s.graphs.files.end() && it->second.path == path && current == (redo ? it->second.before : it->second.after);
}

CommandResult restore_file(Session& s, const CommandArgs& a, bool redo, std::string_view path, core::ContentHash current,
                      std::function<CommandResult(Session&)> rest) {
    if (!available(s, redo, path, current)) return CommandResult::fail("No matching asset edit at the top of the session history");
    return turned_first(s, a.command, a, redo, [rest = std::move(rest)](Session& to, const scene::Result& r) { return r.ok ? rest(to) : CommandResult::fail(r.reason); });
}

bool Palette::add(std::string kind, Provider provider) {
    return !kind.empty() && provider && providers_.emplace(std::move(kind), std::move(provider)).second;
}
std::vector<Choice> Palette::choices(std::string_view kind, std::string_view context) const {
    const auto it = providers_.find(kind);
    return it == providers_.end() ? std::vector<Choice>{} : it->second(context);
}

}  // namespace jage::editor::graph
