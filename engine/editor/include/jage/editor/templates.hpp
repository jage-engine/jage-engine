#pragma once
// Project templates (manual 39, "Templates"): the folders below share/jage/templates that hold template.json and project.json, and the built-in `empty`.
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/editor/session.hpp"

namespace jage::editor {

// One step of a template's tour: the anchor it points at, its title and its text.
struct TemplateTourStep {
    std::string anchor, title, text;
};

// A template's descriptor, `template.json` (format jage-template, version 1).
struct ProjectTemplate {
    std::string id, title, description;
    std::int64_t order = 0;
    std::vector<std::string> tags, platforms;
    std::string folder;     // the template's folder; empty for a built-in one
    std::string thumbnail;  // template.png beside the descriptor; empty for a built-in one
    bool builtin = false;
    bool framework = false;  // its project.json enables the framework: it brings its own menus, and --framework adds nothing
    bool has_camera = false;
    Camera camera;  // editor_camera, its yaw and pitch in radians as the session holds them
    std::vector<TemplateTourStep> tour;
};

// share/jage/templates of an installed engine, or of a build tree (a link to templates/ of the checkout); empty when there is none.
[[nodiscard]] std::string templates_folder();
// Reads one template folder's descriptor; false with the reason when it is no template or its descriptor does not hold.
[[nodiscard]] bool read_template(std::string_view folder, ProjectTemplate& out, std::string& error);
// Every template this engine has, `empty` among them, sorted by order and then id; a folder whose descriptor does not hold is left out with a warning.
[[nodiscard]] std::vector<ProjectTemplate> project_templates();
// The same for the templates below one folder.
[[nodiscard]] std::vector<ProjectTemplate> project_templates(std::string_view root);

// A project's name as it was typed, without the spaces at its ends, which nobody sees.
[[nodiscard]] std::string_view typed_name(std::string_view text JAGE_LIFETIMEBOUND) noexcept;

// Use a listed id or a path with a separator to a template folder.
// What `jage new --check` answers: whether new_project would start, why not, and which of the template's files exist in the folder.
struct NewProjectCheck {
    bool ok = false;
    std::string error;
    std::vector<std::string> conflicts;  // relative to the folder, sorted
};
// The checks new_project runs before it writes; writes nothing.
[[nodiscard]] NewProjectCheck check_new_project(std::string_view folder, std::string_view name, std::string_view template_id, bool framework = false);

}  // namespace jage::editor
