#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/registry.hpp"

namespace jage::scene {
class Project;
struct LeftOutFiles;

// The one loader of a project's settings (manual 11, "Project settings in every host"): each process that runs a project calls it.
enum class ProjectHost : std::uint8_t { Editor = 1, Play = 2, Built = 4, Server = 8, ScriptTest = 16 };
inline constexpr ProjectHost kProjectHosts[] = {ProjectHost::Editor, ProjectHost::Play, ProjectHost::Built, ProjectHost::Server, ProjectHost::ScriptTest};
inline constexpr std::uint8_t kDrawingHosts = 7;   // the editor, jage play and a built client
inline constexpr std::uint8_t kPlayerHosts = 14;   // jage play, a built client and a server
inline constexpr std::uint8_t kClientHosts = 23;   // every host but a server
inline constexpr std::uint8_t kAllHosts = 31;
[[nodiscard]] std::string_view project_host_name(ProjectHost host) noexcept;

// What a loader reads. Without a project every loader puts the engine's own values back.
struct ProjectLoad {
    ProjectHost host = ProjectHost::Play;
    const Project* project = nullptr;
    std::string_view family;      // the build family of the run, "" for the desktop's
    core::json::Value settings;   // the project's settings with its profile's over them
    // The value under a dotted path ("physics.gravity"), null without one.
    [[nodiscard]] const core::json::Value* find(std::string_view path) const;
};

struct ProjectLoader {
    std::string_view name;
    std::span<const std::string_view> covers;  // the keys it honours: "physics.gravity", or a section's name for all of its keys
    std::uint8_t hosts;                        // the hosts that honour them
    std::string_view note;                     // why the other hosts do not; for a row without `load`, the one reader its hosts share
    void (*load)(const ProjectLoad&, std::vector<std::string>& issues);
    core::json::Value (*effective)();          // what the process runs with now, by the covered names
};
extern core::Registry<ProjectLoader> project_loader_registry;
#define JAGE_PROJECT_LOADER(...) JAGE_REGISTER(::jage::scene::project_loader_registry, ::jage::scene::ProjectLoader{__VA_ARGS__})

// Runs every loader of `host`, the settings of `profile` over the project's; the texts of what a loader refuses. `owner` is whoever runs the project.
[[nodiscard]] std::vector<std::string> load_project(ProjectHost host, const Project& project, std::string_view profile = {}, std::string_view family = {}, const void* owner = nullptr);
// Gives the engine's own values back; with an owner only while the values are the ones it loaded, so that another's stay.
void unload_project(const void* owner = nullptr);
// time.base_rate_hz of a project, `otherwise` where it names no rate the engine runs.
[[nodiscard]] std::uint32_t project_base_rate(const Project& project, std::uint32_t otherwise);
// The host load_project ran for last, empty after unload_project.
[[nodiscard]] std::optional<ProjectHost> loaded_project_host();
// What the build this process plays the shader census of leaves out (jage play --left-out): the player and the scripts load no scene of it. Set once the project is open.
void set_left_out_files(LeftOutFiles files);
[[nodiscard]] const LeftOutFiles& left_out_files() noexcept;
// Why the project at `folder` gives a run under `host` no scene `name`: the build left it out, or no document has the name.
[[nodiscard]] std::string missing_scene_text(std::string_view folder, std::string_view name, std::optional<ProjectHost> host);
// The registered keys of project.json's settings no loader row names: one of them is honoured by no rule of any host.
[[nodiscard]] std::vector<std::string> uncovered_project_settings();
// What this process runs with: its host, `settings` by dotted key as the loaders of the host answer them, every row and the uncovered keys.
[[nodiscard]] core::json::Value effective_project_settings();
// Writes them to the file JAGE_PROJECT_SETTINGS_REPORT names, once a host runs the project; nothing without the switch.
void report_project_settings();

}  // namespace jage::scene
