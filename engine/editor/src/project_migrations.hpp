#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/content_hash.hpp"
#include "jage/core/json.hpp"

namespace jage::scene {
class Project;
}

namespace jage::editor {

struct StagedFile {
    std::string from, path;                    // the staged file, and its place below the project
    std::optional<core::ContentHash> read_as;  // of the file it was made from, none for a new one
};
struct ProjectMigrations {
    std::vector<StagedFile> files;
    std::vector<std::pair<std::string, core::ContentHash>> removals;  // object files a document no longer has, as they were read
    std::vector<std::string> migrated, materials, notes;
};

// Runs every migration of the project's files on a copy below `staging` and names what differs; writes nothing outside `staging`.
[[nodiscard]] bool stage_project_migrations(const scene::Project& project, const core::json::Value& project_json, const std::string& staging, ProjectMigrations& out,
                                            std::string& error);

// The workflows of the project's repository that install another engine than `commit` by an ENGINE_COMMIT of their own.
[[nodiscard]] std::vector<std::string> workflows_of_other_engines(std::string_view project, std::string_view commit);

}  // namespace jage::editor
