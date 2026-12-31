#pragma once
#include <algorithm>
#include <cstddef>
#include <string_view>
#include <utility>
#include "jage/core/json.hpp"

namespace jage::core {

// The members of project.json a save of the editor takes from the file on disk, so it keeps what the CLI or a build wrote (manuals 45 and 28).
inline constexpr std::string_view kCarriedProjectMembers[] = {"packages", "dependencies", "id", "release_key", "engine", "stores"};
inline constexpr std::size_t kProjectIdMember = 2, kProjectReleaseKeyMember = 3;
static_assert(kCarriedProjectMembers[kProjectIdMember] == "id" && kCarriedProjectMembers[kProjectReleaseKeyMember] == "release_key");

// Places a carried member at its one position, immediately before `settings`; a null value removes it.
inline void set_project_member(json::Value& project, std::string_view key, json::Value value) {
    project.erase(key);
    if (value.is_null()) return;
    auto& rows = project.as_object();
    auto at = std::ranges::find(rows, std::string("settings"), &json::Object::value_type::first);
    rows.insert(at, {std::string(key), std::move(value)});
}
inline void set_project_engine(json::Value& project, json::Value engine) { set_project_member(project, "engine", std::move(engine)); }
inline void set_project_packages(json::Value& project, json::Value packages) { set_project_member(project, "packages", std::move(packages)); }
inline void set_project_dependencies(json::Value& project, json::Value dependencies) { set_project_member(project, "dependencies", std::move(dependencies)); }

}
