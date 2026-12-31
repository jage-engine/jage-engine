#pragma once
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"

#include "object_brush_points.hpp"

// The files of the object brush's sets, assets/paint/<name>.paint.json (manual 14, "Paint Objects").
namespace jage::editor {
class Session;
class FilePlan;
}
namespace jage::editor::brush {

[[nodiscard]] bool good_set_name(std::string_view name, std::string& error);
[[nodiscard]] std::string set_path(std::string_view name);                    // below the project
[[nodiscard]] std::string sets_folder(const Session& s);                      // on the disk, empty without a project
// Every set of a folder as its file says now; on any thread.
struct SetFiles {
    std::vector<std::string> names;              // sorted, with those that do not load
    std::map<std::string, PaintSet> sets;
    std::map<std::string, std::string> refused;  // and why
};
[[nodiscard]] SetFiles read_sets(const std::string& folder);
[[nodiscard]] Entry entry_of(std::string_view prefab, Kind kind);             // with the rules this kind begins with, whatever the name says
[[nodiscard]] Entry entry_of(std::string_view prefab);                        // of the kind its name says; along the ground where the name says it lies
[[nodiscard]] Kind kind_of_prefab(std::string_view path) noexcept;            // by what its name says, else a bush
[[nodiscard]] core::json::Value entry_json(const Entry& e);
// The fields named in `fields` over the ones `e` has; a field no entry has, or a value out of its range, is refused.
[[nodiscard]] bool change_entry(const core::json::Value& fields, Entry& e, std::string& error);
[[nodiscard]] core::json::Value set_json(const PaintSet& set);
[[nodiscard]] bool read_set(std::string_view text, PaintSet& out, std::string& error);
[[nodiscard]] bool load_set(const Session& s, std::string_view name, PaintSet& out, std::string& error);
[[nodiscard]] bool plan_set(const Session& s, const PaintSet& set, bool fresh, FilePlan& plan, std::string& error);  // fresh: no file of that name may be there
[[nodiscard]] bool plan_set_removal(const Session& s, std::string_view name, FilePlan& plan, std::string& error);

}  // namespace jage::editor::brush
