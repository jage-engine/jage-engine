#pragma once
#include <functional>
#include "jage/core/registry.hpp"
#include "jage/scene/document.hpp"

namespace jage::scene {

class Project;

// One reader per project pass, shared by the scenes and chunks in a build.
using CheckDocument = std::function<void(const Document&, std::vector<Issue>&)>;
struct ProjectCheck {
    std::string_view name;
    CheckDocument (*make)(const Project&);
};
inline constinit core::Registry<ProjectCheck> project_checks{"project checks", "scene", [](const ProjectCheck& c) noexcept { return c.name; }};

class ProjectChecks {
public:
    explicit ProjectChecks(const Project& project) {
        for (const auto& check : project_checks.all()) checks_.push_back(check.make(project));
    }
    void validate(const Document& doc, std::vector<Issue>& issues) const {
        for (const auto& check : checks_) check(doc, issues);
    }
private:
    std::vector<CheckDocument> checks_;
};

struct SourcedIssue {
    Issue issue;
    std::string source = "schema";
};

// The same schema check for a field's Inspector and for the whole document.
void validate_component(const Document& doc, const Entity* owner, const std::string& type, const core::json::Value& value,
                        std::vector<Issue>& issues);

}  // namespace jage::scene
