#include "jage/scene/project_loader.hpp"

#include <cmath>
#include <mutex>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/sim/sim.hpp"

namespace jage::scene {
using core::json::Object;
using core::json::Type;
using core::json::Value;

constinit core::Registry<ProjectLoader> project_loader_registry{"project loaders", "scene", [](const ProjectLoader& l) noexcept { return l.name; }};

namespace {

std::mutex& mutex() { static auto* m = new std::mutex(); return *m; }
struct Loaded { ProjectHost host; const void* owner; };
std::optional<Loaded>& current() { static std::optional<Loaded> l; return l; }

void lay_over(Value& base, const Value& over) {
    if (base.type() != Type::Object || over.type() != Type::Object) { base = over; return; }
    for (const auto& [key, value] : over.as_object()) {
        if (Value* own = base.find(key)) lay_over(*own, value);
        else base.set(key, value);
    }
}

constexpr std::string_view kTimeKeys[] = {"base_rate_hz", "maximum_particle_step_s"};
JAGE_SETTINGS_SECTION("time", kTimeKeys);

std::uint32_t rate_of(const Value* v) {
    const double rate = v != nullptr && v->is_number() ? std::round(v->as_double()) : 0;
    return rate >= 1 && rate <= sim::kMaxBaseHz ? static_cast<std::uint32_t>(rate) : 0;
}
void load_base_rate(const ProjectLoad& p, std::vector<std::string>& issues) {
    const Value* v = p.find("time.base_rate_hz");
    const std::uint32_t hz = rate_of(v);
    if (v != nullptr && hz == 0) issues.emplace_back("time.base_rate_hz is a number of steps a second from 1 to 1000000");
    sim::set_project_base_hz(hz);
}
Value effective_base_rate() { return Value(Object{{"time.base_rate_hz", Value(static_cast<std::int64_t>(sim::project_base_hz()))}}); }
constexpr std::string_view kBaseRate[] = {"time.base_rate_hz"};
JAGE_PROJECT_LOADER("time", kBaseRate, kAllHosts, "", &load_base_rate, &effective_base_rate);

constexpr std::string_view kLocalization[] = {"localization"};
JAGE_PROJECT_LOADER("localization", kLocalization, static_cast<std::uint8_t>(ProjectHost::Editor),
                    "it names the folder the editor's Localisation window opens; every host reads the terms of localization/", nullptr, nullptr);
constexpr std::string_view kView[] = {"view"};
JAGE_PROJECT_LOADER("view", kView, static_cast<std::uint8_t>(ProjectHost::Editor),
                    "the Scene view of a new project starts in 2D or 3D with it; a run of the project has no Scene view", nullptr, nullptr);
constexpr std::string_view kEditorExtensions[] = {"editor_extensions"};
JAGE_PROJECT_LOADER("editor_extensions", kEditorExtensions, static_cast<std::uint8_t>(ProjectHost::Editor),
                    "the editor checks required tools on project open", nullptr, nullptr);
constexpr std::string_view kLicence[] = {"default_licence"};
JAGE_PROJECT_LOADER("default_licence", kLicence, 0, "nothing reads it while a project runs", nullptr, nullptr);

}  // namespace

std::string_view project_host_name(ProjectHost host) noexcept {
    switch (host) {
        case ProjectHost::Editor: return "editor";
        case ProjectHost::Play: return "play";
        case ProjectHost::Built: return "built";
        case ProjectHost::Server: return "server";
        case ProjectHost::ScriptTest: return "script-test";
    }
    return "";
}

const Value* ProjectLoad::find(std::string_view path) const {
    const Value* at = &settings;
    while (at != nullptr && !path.empty()) {
        const std::size_t dot = path.find('.');
        at = at->type() == Type::Object ? at->find(path.substr(0, dot)) : nullptr;
        path = dot == std::string_view::npos ? std::string_view() : path.substr(dot + 1);
    }
    return at;
}

std::vector<std::string> load_project(ProjectHost host, const Project& project, std::string_view profile, std::string_view family, const void* owner) {
    ProjectLoad p{host, &project, family, project.settings().type() == Type::Object ? project.settings() : Value(Object{})};
    for (const Profile& pr : project.profiles()) if (!profile.empty() && pr.name == profile && pr.settings.type() == Type::Object) lay_over(p.settings, pr.settings);
    std::vector<std::string> issues;
    for (const ProjectLoader& l : project_loader_registry.all())
        if (l.load != nullptr && (l.hosts & static_cast<std::uint8_t>(host)) != 0) l.load(p, issues);
    const std::lock_guard lock(mutex());
    current() = Loaded{host, owner};
    return issues;
}

void unload_project(const void* owner) {
    std::optional<Loaded> was;
    {
        const std::lock_guard lock(mutex());
        if (owner != nullptr && current() && current()->owner != owner) return;
        was = std::exchange(current(), std::nullopt);
    }
    if (!was) return;
    const ProjectLoad none{was->host, nullptr, {}, Value(Object{})};
    std::vector<std::string> ignored;
    for (const ProjectLoader& l : project_loader_registry.all())
        if (l.load != nullptr && (l.hosts & static_cast<std::uint8_t>(was->host)) != 0) l.load(none, ignored);
}

std::uint32_t project_base_rate(const Project& project, std::uint32_t otherwise) {
    const Value* time = project.settings().type() == Type::Object ? project.settings().find("time") : nullptr;
    const std::uint32_t hz = time != nullptr && time->type() == Type::Object ? rate_of(time->find("base_rate_hz")) : 0;
    return hz != 0 ? hz : otherwise;
}

std::optional<ProjectHost> loaded_project_host() {
    const std::lock_guard lock(mutex());
    return current() ? std::optional<ProjectHost>(current()->host) : std::nullopt;
}

namespace {
LeftOutFiles& left_out() { static auto* l = new LeftOutFiles(); return *l; }
}  // namespace

void set_left_out_files(LeftOutFiles files) { left_out() = std::move(files); }
const LeftOutFiles& left_out_files() noexcept { return left_out(); }

std::string missing_scene_text(std::string_view folder, std::string_view name, std::optional<ProjectHost> host) {
    const std::string scene(name);
    if (Project whole; !left_out().empty()) {
        std::string error;
        const DocumentEntry* d = whole.open(folder, error) ? whole.document(name) : nullptr;
        if (d != nullptr && left_out().lists(d->path + "/")) return "the build leaves the scene " + scene + " out as development-only (project.json documents, ship_development)";
    }
    if (host == ProjectHost::Built)
        return "no scene document " + scene + " in this build: it left the scene out as development-only or not shipped (project.json documents, ship_development and ship), or the project has none of that name";
    return "no scene document " + scene + " in the project";
}

std::vector<std::string> uncovered_project_settings() {
    const auto covered = [](std::string_view key) {
        for (const ProjectLoader& l : project_loader_registry.all())
            for (const std::string_view c : l.covers) if (key == c || (key.starts_with(c) && key.substr(c.size()).starts_with('.'))) return true;
        return false;
    };
    std::vector<std::string> out;
    for (const core::SettingsSection& s : core::settings_section_registry.all()) {
        if (covered(s.name)) continue;
        if (s.keys.empty()) out.emplace_back(s.name);
        for (const std::string_view k : s.keys) if (std::string key = std::string(s.name) + "." + std::string(k); !covered(key)) out.push_back(std::move(key));
    }
    return out;
}

Value effective_project_settings() {
    const std::optional<ProjectHost> host = loaded_project_host();
    Object settings, rows;
    for (const ProjectLoader& l : project_loader_registry.all()) {
        const bool here = host && (l.hosts & static_cast<std::uint8_t>(*host)) != 0;
        if (l.effective != nullptr && here) {
            Value own = l.effective();
            for (auto& [key, value] : own.as_object()) settings.emplace_back(key, std::move(value));
        }
        core::json::Array covers, hosts;
        for (const std::string_view c : l.covers) covers.emplace_back(std::string(c));
        for (const ProjectHost h : kProjectHosts) if ((l.hosts & static_cast<std::uint8_t>(h)) != 0) hosts.emplace_back(std::string(project_host_name(h)));
        rows.emplace_back(std::string(l.name), Value(Object{{"covers", Value(std::move(covers))}, {"hosts", Value(std::move(hosts))},
                                                             {"loaded", Value(l.load != nullptr)}, {"note", Value(std::string(l.note))}}));
    }
    core::json::Array uncovered;
    for (std::string& key : uncovered_project_settings()) uncovered.emplace_back(std::move(key));
    Object o;
    o.emplace_back("host", Value(host ? std::string(project_host_name(*host)) : std::string()));
    o.emplace_back("settings", Value(std::move(settings)));
    o.emplace_back("rows", Value(std::move(rows)));
    o.emplace_back("uncovered", Value(std::move(uncovered)));
    return Value(std::move(o));
}

void report_project_settings() {
    std::string file;
    if (!platform::get_fault_switch("JAGE_PROJECT_SETTINGS_REPORT", file) || file.empty() || !loaded_project_host()) return;
    if (!platform::write_text(file, core::json::write(effective_project_settings()) + "\n")) core::emit(core::Severity::Error, "scene", "the project settings report cannot be written to " + file);
}

}  // namespace jage::scene
