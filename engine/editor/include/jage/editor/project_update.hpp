#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/engine_pin.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/file_transaction.hpp"

namespace jage::editor {

struct ProjectStatusReport {
    std::string project;
    core::EnginePin pinned;
    core::EnginePin running;
    core::EnginePinCheck check;
    bool installed = false;
    std::string installed_folder;
    [[nodiscard]] core::json::Value json() const;
    [[nodiscard]] std::string text() const;
};

struct ProjectCSharpFinding {
    std::string file;
    std::int64_t line = 0;
    std::string message;
};

struct ProjectPatchPrediction {
    std::string platform;
    std::uint64_t runtime_bytes = 0;
    bool runtime_available = false;
    std::uint64_t content_bytes = 0;
    bool content_available = false;
    std::uint64_t budget = 0;
    std::vector<std::string> notes;
};

struct ProjectUpdateOptions {
    std::string project;
    bool dry_run = false;
    bool skip_csharp = false;
    std::string override_home;
    std::function<void()> staged;  // asked once everything is staged, before the first file of the project changes
};

struct ProjectUpdateReport {
    core::EnginePin from;
    core::EnginePin to;
    bool dry_run = false;
    std::vector<FileTransaction::Recovered> recovered;  // half-finished steps of an earlier editor, taken back before the update read a file, dry run and refusal included
    std::vector<std::string> migrated;
    std::vector<std::string> materials;  // the physics material documents the migration wrote, below the project
    std::vector<std::string> notes;      // what a migration completed or could not keep as it was, and workflows that install another engine
    std::vector<ProjectCSharpFinding> csharp;
    std::vector<ProjectPatchPrediction> patch;
    bool csharp_failed = false;
    [[nodiscard]] core::json::Value json() const;
    [[nodiscard]] std::string text() const;
};

// Reads only project.json and compares its engine pin against the running engine.
[[nodiscard]] bool project_status(std::string_view folder, ProjectStatusReport& out, std::string& error,
                                  std::string_view override_home = {});

// Migrates a project through existing ladders into staging, checks C#, predicts patch cost and puts the staged files, the removals and the new pin in place
// as one file transaction (manual 14, "File transactions"): a failure or a kill in the middle leaves the project as it was.
[[nodiscard]] bool project_update(const ProjectUpdateOptions& options, ProjectUpdateReport& out, std::string& error);

// CLI entry points dispatched from `jage project status` and `jage project update`.
[[nodiscard]] int cmd_project_status(std::span<const std::string_view> args);
[[nodiscard]] int cmd_project_update(std::span<const std::string_view> args);

}  // namespace jage::editor
