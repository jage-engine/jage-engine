// `jage new`, project.new and `jage project`: a project folder from a project template (manual 39), what a project says of itself (manual 14).
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/packages.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/engine_pin.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/progress.hpp"
#include "jage/editor/asset_create.hpp"
#include "jage/editor/project_update.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/templates.hpp"
#include "jage/editor/tour.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/termination.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/host.hpp"
#include "jage/ui/markup.hpp"

namespace jage::editor {
namespace {

constexpr std::string_view kPlaceholder = "__NAME__";        // the code's name
constexpr std::string_view kTitlePlaceholder = "__TITLE__";  // what a person reads
constexpr std::string_view kCredits = "ui/credits.json";  // below assets; a template's own one stays before the framework starter's
constexpr std::string_view kDescriptor = "template.json";
constexpr std::string_view kThumbnail = "template.png";
constexpr double kDegrees = 3.14159265358979323846 / 180.0;

bool valid_name(std::string_view name) {
    if (name.empty() || name.size() > 64) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!letter && (i == 0 || !((c >= '0' && c <= '9') || c == '_'))) return false;
    }
    return true;
}

std::string name_rule(std::string_view name) {
    std::string s = "a project name is letters, digits and underscores and starts with a letter (it names the assembly and the namespace; the title players see is player.product_name in project.json)";
    return name.empty() ? s : s + ": " + std::string(name);
}

// the folder or the nearest of its parents that exists, when that is a file; "" otherwise
std::string file_in_the_way(const std::string& root) {
    for (std::string d = root; !d.empty();) {
        if (platform::exists(d)) return platform::is_directory(d) ? std::string() : d;
        const std::string up(platform::parent_path(d));
        if (up == d) break;
        d = up;
    }
    return {};
}

// whether a project makes the files of this folder at its root again
bool made_again(std::string_view folder) {
    for (std::string_view rest = scene::kProjectIgnore; !rest.empty(); rest.remove_prefix(rest.find('\n') + 1))
        if (const std::string_view line = rest.substr(0, rest.find('\n')); line.ends_with('/') && line.substr(0, line.size() - 1) == folder) return true;
    return false;
}

// every file below a folder, the hidden ones included, as paths relative to it, without what a project and its C# build make again
bool list_files(const std::string& dir, const std::string& rel, std::vector<std::string>& out, std::string& error) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) { error = "cannot read the folder " + dir + " to its end"; return false; }
    const bool code = std::ranges::any_of(entries, [](const platform::FileInfo& e) { return !e.directory && e.name.ends_with(".csproj"); });
    for (const platform::FileInfo& e : entries) {
        if (e.name == ".DS_Store" || e.name == ".git") continue;
        if (e.directory && ((rel.empty() && made_again(e.name)) || (!e.name.starts_with('.') && assets::csharp_build_leaves_out(e.name, true, code)))) continue;
        if (e.link) { error = "a template cannot contain a link: " + platform::join(dir, e.name); return false; }
        const std::string path = rel.empty() ? e.name : rel + "/" + e.name;
        if (!e.directory) out.push_back(path);
        else if (!list_files(platform::join(dir, e.name), path, out, error)) return false;
    }
    return true;
}

// every path below a folder without what git keeps for itself, and in `unread` the folders among them that did not list to their end; false when `dir` did not
bool list_tree(const std::string& dir, const std::string& rel, std::set<std::string>& out, std::set<std::string>& unread) {
    std::vector<platform::FileInfo> entries;
    const bool whole = platform::list_directory(dir, entries);
    for (const platform::FileInfo& e : entries) {
        if (rel.empty() && e.name == ".git") continue;
        const std::string path = rel.empty() ? e.name : rel + "/" + e.name;
        out.insert(path);
        if (e.directory && !list_tree(platform::join(dir, e.name), path, out, unread)) unread.insert(path);
    }
    return whole;
}

// the paths a folder had before a call wrote into it
struct Before {
    std::set<std::string> paths, unread;
    [[nodiscard]] bool may_hold(const std::string& path) const {
        return paths.contains(path) || std::ranges::any_of(unread, [&](const std::string& folder) { return path.size() > folder.size() && path[folder.size()] == '/' && path.starts_with(folder); });
    }
};

// what a failed call wrote goes again, the deepest paths first: the folder is as it was and a second try starts clean
void remove_written(const std::string& root, bool existed, const Before& before) {
    if (!existed) { (void)platform::remove_directory(root); return; }
    std::set<std::string> after, unread;
    (void)list_tree(root, "", after, unread);
    for (auto it = after.rbegin(); it != after.rend(); ++it) {
        if (before.may_hold(*it)) continue;
        const std::string path = platform::join(root, *it);
        if (platform::is_directory(path)) (void)platform::remove_directory(path);
        else (void)platform::remove_file(path);
    }
}

std::string replace_all(std::string text, std::string_view from, std::string_view to) {
    for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) text.replace(at, from.size(), to);
    return text;
}

// the files whose text names the project; anything else is copied byte for byte
bool is_text(std::string_view path) {
    const std::string_view ext = platform::extension(path);
    for (const std::string_view e : {".json", ".cs", ".md", ".xml", ".uss", ".txt", ".csproj", ".props", ".targets", ".slang", ".yml"})
        if (ext == e) return true;
    return platform::file_name(path) == ".gitignore";
}

// the title as it stands in a file's language: inside the quotes of JSON and C#, or in markup
std::string title_in(std::string_view path, const std::string& title) {
    const std::string_view ext = platform::extension(path);
    if (ext == ".xml" || ext == ".csproj" || ext == ".props" || ext == ".targets") return ui::escape_markup(title);
    if (ext != ".json" && ext != ".cs") return title;
    const std::string quoted = core::json::write_line(core::json::Value(title));
    return quoted.substr(1, quoted.rfind('"') - 1);
}

// a string member of a descriptor, with `non_empty` one that holds a character
bool string_member(const core::json::Value& v, std::string_view key, std::string& out, std::string& error, bool non_empty) {
    const core::json::Value* m = v.find(key);
    if (m == nullptr || m->type() != core::json::Type::String || (non_empty && m->as_string().empty())) {
        error = "its member " + std::string(key) + " is no " + (non_empty ? "non-empty " : "") + "string";
        return false;
    }
    out = m->as_string();
    return true;
}

bool strings_member(const core::json::Value& v, std::string_view key, std::vector<std::string>& out, std::string& error) {
    const core::json::Value* m = v.find(key);
    bool ok = m != nullptr && m->type() == core::json::Type::Array;
    if (ok)
        for (const core::json::Value& e : m->as_array()) {
            if (e.type() != core::json::Type::String) { ok = false; break; }
            out.push_back(e.as_string());
        }
    if (!ok) error = "its member " + std::string(key) + " is no list of strings";
    return ok;
}

bool read_camera(const core::json::Value& v, Camera& c, std::string& error) {
    double values[7] = {};
    const char* names[7] = {"x", "y", "z", "yaw", "pitch", "fov", "focus"};
    for (int i = 0; i < 7; ++i) {
        const core::json::Value* m = v.find(names[i]);
        if (m == nullptr || !m->is_number()) { error = std::string("its editor_camera has no number ") + names[i]; return false; }
        values[i] = m->as_double();
    }
    c.x = static_cast<float>(values[0]);
    c.y = static_cast<float>(values[1]);
    c.z = static_cast<float>(values[2]);
    c.yaw = static_cast<float>(values[3] * kDegrees);
    c.pitch = static_cast<float>(values[4] * kDegrees);
    c.fov = static_cast<float>(values[5]);
    c.focus = static_cast<float>(values[6]);
    if (!(c.fov > 0.0f && c.fov < 180.0f) || !(c.focus > 0.0f)) { error = "its editor_camera needs a fov between 0 and 180 degrees and a focus above 0"; return false; }
    return true;
}

bool read_descriptor(const std::string& folder, const std::string& text, ProjectTemplate& t, std::string& error) {
    core::json::Value v;
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe)) { error = "it is no JSON (line " + std::to_string(pe.line) + ": " + pe.message + ")"; return false; }
    if (v.type() != core::json::Type::Object) { error = "it is no JSON object"; return false; }
    const core::json::Value* format = v.find("format");
    const core::json::Value* version = v.find("version");
    if (format == nullptr || format->type() != core::json::Type::String || format->as_string() != "jage-template") { error = "its format is not jage-template"; return false; }
    if (version == nullptr || version->type() != core::json::Type::Int || version->as_int() != 1) { error = "its version is not 1, the one this engine reads"; return false; }
    if (!string_member(v, "id", t.id, error, true) || !string_member(v, "title", t.title, error, true) || !string_member(v, "description", t.description, error, false)) return false;
    if (t.id != platform::file_name(folder)) { error = "its id " + t.id + " is not its folder's name"; return false; }
    const core::json::Value* order = v.find("order");
    if (order == nullptr || order->type() != core::json::Type::Int) { error = "its member order is no integer"; return false; }
    t.order = order->as_int();
    if (!strings_member(v, "tags", t.tags, error) || !strings_member(v, "platforms", t.platforms, error)) return false;
    if (const core::json::Value* cam = v.find("editor_camera")) {
        if (cam->type() != core::json::Type::Object) { error = "its member editor_camera is no object"; return false; }
        if (!read_camera(*cam, t.camera, error)) return false;
        t.has_camera = true;
    }
    if (const core::json::Value* tour = v.find("tour")) {
        if (tour->type() != core::json::Type::Array) { error = "its member tour is no list"; return false; }
        for (const core::json::Value& s : tour->as_array()) {
            TemplateTourStep step;
            if (s.type() != core::json::Type::Object || !string_member(s, "anchor", step.anchor, error, true) || !string_member(s, "title", step.title, error, true) ||
                !string_member(s, "text", step.text, error, true)) {
                error = "a step of its tour: " + error;
                return false;
            }
            t.tour.push_back(std::move(step));
        }
    }
    return true;
}

ProjectTemplate empty_template() {
    ProjectTemplate t;
    t.id = "empty";
    t.title = "Empty project";
    t.description = "A camera and a sun, nothing else.";
    t.order = 90;
    t.builtin = true;
    return t;
}

bool find_template(std::string_view id, ProjectTemplate& out, std::string& error) {
    if (!valid_template_id(id)) { error = "no project template " + std::string(id) + ": a template id is lower-case letters, digits, - and _"; return false; }
    const std::vector<ProjectTemplate> all = project_templates();
    std::string ids;
    for (const ProjectTemplate& t : all) {
        if (t.id == id) { out = t; return true; }
        ids += (ids.empty() ? "" : ", ") + t.id;
    }
    error = "no project template " + std::string(id) + ": the templates are " + ids + " (share/jage/templates of an installed engine, templates/ of a checkout)";
    return false;
}

// the camera and the sun of File > New Scene: without a camera the first Play is black
scene::Document empty_scene() {
    scene::Document main;
    main.set_name("main");
    populate_default_scene(main);
    return main;
}

struct ProjectFiles {
    std::vector<std::pair<std::string, std::string>> files;
    assets::Manifest starter;
    bool empty = false;
    bool framework = false;
};

bool plan_files(ProjectFiles& plan, const ProjectTemplate& t, std::string_view name, std::string& error) {
    plan.empty = t.builtin;
    if (t.builtin) {
        for (const char* f : {".gitignore", "project.json", "scenes/main/scene.json"}) plan.files.emplace_back(std::string(), f);
        const scene::Document main = empty_scene();
        for (const scene::LocalId id : main.roots()) plan.files.emplace_back(std::string(), "scenes/main/objects/" + id.str() + ".json");
    } else {
        std::vector<std::string> files;
        if (!list_files(t.folder, "", files, error)) return false;
        for (const std::string& f : files)
            if (f != kDescriptor && f != kThumbnail) plan.files.emplace_back(platform::join(t.folder, f), replace_all(f, kPlaceholder, name));
    }
    if (!plan.framework || t.framework) return true;
    const std::string folder = share_path("framework-starter");
    if (folder.empty() || !plan.starter.load(platform::join(folder, "assets.manifest.json")) || plan.starter.entries().empty()) {
        error = "cannot read share/jage/framework-starter/assets.manifest.json";
        return false;
    }
    std::set<std::string> paths;
    for (const auto& file : plan.files) paths.insert(file.second);
    if (t.builtin) plan.files.emplace_back(std::string(), "assets.manifest.json");
    std::vector<std::string> starter;
    if (!list_files(folder, "", starter, error)) return false;
    for (const auto& path : starter) {
        if (path == "assets.manifest.json" || (path == "source/Game.cs" && !t.builtin)) continue;
        if (path == "assets/" + std::string(kCredits) && paths.contains(path)) continue;
        if (paths.contains(path)) { error = "the template and framework both supply " + path; return false; }
        plan.files.emplace_back(platform::join(folder, path), path);
    }
    return true;
}

// a new project names the engine that makes it (manual 28, "The engine a project is made with")
bool pin_new_project(const std::string& root, std::string& error) {
    const core::EnginePin pin = core::current_engine_pin();
    scene::Project made;
    return !pin.present || (made.open(root, error) && made.pin_engine(pin, error));
}

constexpr std::string_view kCancelled = "cancelled";
constexpr std::string_view kProgressStopped = "stopped: nothing reads the progress records any more";

// collects every folder (parent before child) and file below `dir`, sorted, as relative paths
bool list_stage_tree(const std::string& dir, const std::string& rel, std::vector<std::string>& dirs, std::vector<std::string>& files, std::string& error) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) { error = "cannot read the folder " + dir + " to its end"; return false; }
    std::sort(entries.begin(), entries.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name < b.name; });
    for (const platform::FileInfo& e : entries) {
        const std::string path = rel.empty() ? e.name : rel + "/" + e.name;
        if (e.directory) {
            dirs.push_back(path);
            if (!list_stage_tree(platform::join(dir, e.name), path, dirs, files, error)) return false;
        } else {
            files.push_back(path);

        }
    }
    return true;
}

bool copy_staged_file(const std::string& from, const std::string& to, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(from, bytes) || !platform::write_file(to, bytes)) { error = "cannot write " + to; return false; }
    return true;
}

bool move_or_copy_tree(const std::string& stage_root, const std::string& dest_root, const std::vector<std::string>& dirs,
                       const std::vector<std::string>& files, bool move_files, std::string& error) {
    for (const std::string& d : dirs) {
        const std::string dst = platform::join(dest_root, d);
        if (!platform::create_directories(dst)) { error = "cannot write " + dst; return false; }
    }
    for (const std::string& f : files) {
        const std::string src = platform::join(stage_root, f);
        const std::string dst = platform::join(dest_root, f);
        const std::string parent(platform::parent_path(dst));
        if (!parent.empty() && !platform::create_directories(parent)) { error = "cannot write " + dst; return false; }
        if (move_files && platform::rename(src, dst)) continue;
        if (!copy_staged_file(src, dst, error)) return false;
    }
    return true;
}

constexpr std::string_view kStagePrefix = ".jage-new-";  // <folder>/.jage-new-<pid>-<n>, a confined call's staging folder

// Removes the staging folders that ended processes left in `folder`.
void sweep_stages(const std::string& folder) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(folder, entries)) return;
    for (const platform::FileInfo& e : entries) {
        if (!e.directory || e.link || !e.name.starts_with(kStagePrefix)) continue;
        const std::string_view rest = std::string_view(e.name).substr(kStagePrefix.size());
        std::uint32_t owner = 0;
        const auto [end, bad] = std::from_chars(rest.data(), rest.data() + rest.size(), owner);
        if (bad == std::errc{} && end != rest.data() + rest.size() && *end == '-' && !platform::process_alive(owner)) (void)platform::remove_directory(platform::join(folder, e.name));
    }
}

// Where a project is written before it stands in `root`: the process's temp folder, so a killed run leaves nothing there; a confined call's own folder.
class Stage {
public:
    explicit Stage(const std::string& root) {
        const platform::Confinement* const held = platform::confinement();
        if (held == nullptr) {
            path_ = temp_.emplace("jage-new", true, platform::kTempPrefix, false).path();
            return;
        }
        const std::string target = platform::absolute_path(root);
        std::string in(platform::parent_path(target)), why;
        while (!platform::is_directory(in) && platform::parent_path(in).size() < in.size()) in = std::string(platform::parent_path(in));
        in_target_ = !platform::inside_folders(in, held->folders, why);
        if (in_target_) in = target;
        sweep_stages(in);
        static std::atomic<std::uint32_t> made{0};
        path_ = platform::join(in, std::string(kStagePrefix) + std::to_string(platform::current_process_id()) + "-" + std::to_string(made.fetch_add(1, std::memory_order_relaxed)));
        (void)platform::create_directories(path_);
    }
    ~Stage() { if (!temp_ && platform::is_directory(path_)) (void)platform::remove_directory(path_); }
    Stage(const Stage&) = delete;
    Stage& operator=(const Stage&) = delete;
    [[nodiscard]] const std::string& path() const noexcept JAGE_LIFETIMEBOUND { return path_; }
    [[nodiscard]] bool in_target() const noexcept { return in_target_; }

private:
    std::optional<platform::ScopedTempDir> temp_;
    std::string path_;
    bool in_target_ = false;
};

// Moves a finished staging directory into `root`: atomic rename for a new folder, validated move into an existing folder.
bool commit_staged_project(const std::string& stage_root, const std::string& root, bool existed, std::string& error) {
    if (!existed) {
        const std::string parent(platform::parent_path(root));
        if (!parent.empty() && !platform::exists(parent) && !platform::create_directories(parent)) { error = "cannot create " + parent; return false; }
        if (platform::rename(stage_root, root)) return true;
        // cross-volume fallback: assemble into a sibling on the target volume, then rename atomically
        const std::string sibling = platform::temp_sibling(root);
        std::vector<std::string> dirs, files;
        if (!list_stage_tree(stage_root, "", dirs, files, error)) return false;
        if (!platform::create_directories(sibling) || !move_or_copy_tree(stage_root, sibling, dirs, files, false, error) || !platform::rename(sibling, root)) {
            if (error.empty()) error = "cannot write " + root;
            (void)platform::remove_directory(sibling);
            return false;
        }
        return true;
    }
    std::vector<std::string> dirs, files;
    if (!list_stage_tree(stage_root, "", dirs, files, error)) return false;
    for (const std::string& d : dirs) {
        const std::string dst = platform::join(root, d);
        if (platform::exists(dst) && !platform::is_directory(dst)) { error = "cannot write " + dst; return false; }
    }
    for (const std::string& f : files) {
        const std::string dst = platform::join(root, f);
        if (platform::exists(dst)) { error = "exists: " + dst; return false; }
    }
    return move_or_copy_tree(stage_root, root, dirs, files, true, error);
}

bool write_empty_scene(const std::string& stage, std::string& error) {
    std::vector<scene::Issue> issues;
    if (empty_scene().save(platform::join(stage, "scenes/main"), issues)) return true;
    error = "cannot write the main scene: " + (issues.empty() ? std::string("no reason given") : issues.back().text());
    return false;
}

bool write_project(const std::string& stage, const std::string& name, const std::string& title, const ProjectFiles& plan, std::string& error,
                   const NewProjectStep& on_step) {
    const auto emit_step = [&](std::string_view step, std::uint64_t done, std::uint64_t total) {
        if (!on_step || on_step(step, done, total)) return true;
        error = std::string(kCancelled);
        return false;
    };
    const std::uint64_t total = static_cast<std::uint64_t>(plan.files.size());
    if (!emit_step("copy", 0, total)) return false;
    if (plan.empty && (!scene::Project::create(stage, name, error) || !write_empty_scene(stage, error))) return false;
    std::uint64_t done = 0;
    for (const auto& [from, rel] : plan.files) {
        if (!from.empty()) {
            const std::string to = platform::join(stage, rel);
            std::vector<std::uint8_t> bytes;
            if (!platform::read_file(from, bytes)) { error = "cannot read the template's " + rel; return false; }
            if (is_text(from)) {
                const std::string text = replace_all(replace_all(std::string(bytes.begin(), bytes.end()), kPlaceholder, name), kTitlePlaceholder, title_in(from, title));
                bytes.assign(text.begin(), text.end());
            }
            if (!platform::create_directories(platform::parent_path(to)) || !platform::write_file(to, bytes)) { error = "cannot write " + to; return false; }
        }
        if (!emit_step("copy", ++done, total)) return false;
    }
    if (!pin_new_project(stage, error)) return false;
    // a project made from a template is a project of its own: a new id, never the template's
    if (!plan.empty) {
        scene::Project made;
        if (!made.open(stage, error) || !made.give_id(error, true)) return false;
    }
    if (plan.framework) {
        scene::Project project;
        if (!project.open(stage, error)) return false;
        project.settings().set("framework", core::json::Value(true));
        if (!project.save(error)) return false;
    }
    const bool whole = !plan.empty || plan.framework;  // more than what Project::create writes
    if (whole)
        for (const char* d : {"prefabs", "assets"})
            if (!platform::create_directories(platform::join(stage, d))) { error = "cannot create " + platform::join(stage, d); return false; }
    if (!emit_step("project files", 0, 1)) return false;
    // the C# project files come from the code `jage script build` writes them with
    if (whole && !scripting::write_project_files(stage, error)) return false;
    if (!emit_step("project files", 1, 1)) return false;
    if (!emit_step("asset scan", 0, 1)) return false;
    if (whole) {
        // scope the database so every handle on the staging directory closes before rename
        assets::Database db(stage);
        if (!db.open()) { error = "cannot open the project at " + stage; return false; }
        for (const auto& entry : plan.starter.entries()) {
            if (entry.path == kCredits && db.manifest().find_path(entry.path)) continue;
            if (db.manifest().find(entry.id) || db.manifest().find_path(entry.path)) {
                error = "framework asset conflicts with the template: " + entry.path;
                return false;
            }
            db.manifest().add(entry);
        }
        const bool started = jobs::started();
        if (!started) jobs::start();
        db.scan();
        const bool saved = db.save();
        if (!started) jobs::stop();
        if (!saved) { error = "cannot save the asset manifest of " + stage; return false; }
    }
    if (!emit_step("asset scan", 1, 1)) return false;
    return true;
}

// The title a player sees, where the folder's name holds what the code's name cannot.
bool give_title(const std::string& root, const std::string& title, std::string& error) {
    scene::Project project;
    if (!project.open(root, error)) return false;
    const core::json::Value* player = project.settings().find("player");
    core::json::Value titled = player != nullptr && player->type() == core::json::Type::Object ? *player : core::json::Value(core::json::Object{});
    titled.set("product_name", core::json::Value(title));
    project.settings().set("player", std::move(titled));
    return project.save(error);
}

// the checks before any write: the name, the template, a project in the folder, the template's files that exist there
NewProjectCheck check(std::string_view folder, std::string_view name, std::string_view template_id, ProjectFiles& plan, std::string& project_name) {
    NewProjectCheck c;
    const std::string root = platform::normalize(folder);
    // a name the caller gave is held to the rule; without one any folder gives its own, cleaned to what an assembly can be called
    if (!name.empty() && !valid_name(name)) {
        c.error = name_rule(name);
        return c;
    }
    if (const std::string file = file_in_the_way(root); !file.empty()) {
        c.error = file + " is a file, not a folder";
        return c;
    }
    project_name = name.empty() ? scripting::code_name(platform::file_name(root)) : std::string(name);
    ProjectTemplate t;
    if (template_id.find_first_of("/\\") != std::string_view::npos) {
        const std::string dir = platform::absolute_path(template_id);
        if (!platform::confinement_admits_read(dir, c.error) || !read_template(dir, t, c.error)) return c;
        if (!valid_template_id(t.id) || t.id == "empty") { c.error = "invalid project template id: " + t.id; return c; }
    } else if (!find_template(template_id, t, c.error)) return c;
    if (!plan_files(plan, t, project_name, c.error)) return c;
    for (const auto& file : plan.files)
        if (platform::exists(platform::join(root, file.second))) c.conflicts.push_back(file.second);
    std::sort(c.conflicts.begin(), c.conflicts.end());
    if (platform::exists(platform::join(root, "project.json"))) c.error = "a project exists in " + root;
    else if (!c.conflicts.empty()) c.error = "exists: " + platform::join(root, c.conflicts.front());
    c.ok = c.error.empty();
    return c;
}

int fail(const std::string& message, int code) {
    std::printf("%s\n", message.c_str());
    return code;
}

}  // namespace

std::string_view typed_name(std::string_view text JAGE_LIFETIMEBOUND) noexcept {
    const std::size_t from = text.find_first_not_of(" \t");
    return from == std::string_view::npos ? std::string_view() : text.substr(from, text.find_last_not_of(" \t") - from + 1);
}

bool valid_template_id(std::string_view id) {
    if (id.empty() || id.size() > 64 || id.front() == '-' || id.front() == '_') return false;
    return std::all_of(id.begin(), id.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'; });
}

bool template_camera(std::string_view id, Camera& out, std::string& error) {
    ProjectTemplate t;
    if (!find_template(id, t, error)) return false;
    if (t.has_camera) out = t.camera;
    return true;
}

std::string templates_folder() {
    const std::string folder = share_path("templates");
    return !folder.empty() && platform::is_directory(folder) ? folder : std::string();
}

bool read_template(std::string_view folder, ProjectTemplate& out, std::string& error) {
    const std::string dir = platform::normalize(folder);
    const std::string descriptor = platform::join(dir, kDescriptor);
    if (!platform::exists(descriptor) || !platform::exists(platform::join(dir, "project.json"))) { error = dir + " is no template: it holds no template.json and project.json"; return false; }
    std::string text;
    if (!platform::read_text(descriptor, text)) { error = "cannot read " + descriptor; return false; }
    ProjectTemplate t;
    if (!read_descriptor(dir, text, t, error)) { error = descriptor + ": " + error; return false; }
    t.folder = dir;
    if (const std::string png = platform::join(dir, kThumbnail); platform::exists(png)) t.thumbnail = png;
    if (!platform::read_text(platform::join(dir, "project.json"), text)) { error = "cannot read " + platform::join(dir, "project.json"); return false; }
    core::json::Value project;
    core::json::ParseError pe;
    if (!core::json::parse(text, project, pe) || project.type() != core::json::Type::Object) { error = platform::join(dir, "project.json") + " is no JSON object"; return false; }
    const core::json::Value* settings = project.find("settings");
    const core::json::Value* framework = settings != nullptr && settings->type() == core::json::Type::Object ? settings->find("framework") : nullptr;
    t.framework = framework != nullptr && framework->type() == core::json::Type::Bool && framework->as_bool();
    out = std::move(t);
    return true;
}

std::vector<ProjectTemplate> project_templates() { return project_templates(templates_folder()); }

std::vector<ProjectTemplate> project_templates(std::string_view folder) {
    std::vector<ProjectTemplate> out{empty_template()};
    const std::string root = folder.empty() ? std::string() : platform::normalize(folder);
    std::vector<platform::FileInfo> entries;
    if (!root.empty() && platform::list_directory(root, entries))
        for (const platform::FileInfo& e : entries) {
            const std::string dir = platform::join(root, e.name);
            // a folder without both files is no template and is passed over without a word (templates/project-repo)
            if (!e.directory || !platform::exists(platform::join(dir, kDescriptor)) || !platform::exists(platform::join(dir, "project.json"))) continue;
            ProjectTemplate t;
            std::string error;
            if (e.name == "empty") core::emit(core::Severity::Warning, "editor", dir + " is left out: empty is the built-in template");
            else if (!read_template(dir, t, error)) core::emit(core::Severity::Warning, "editor", "template left out: " + error);
            else out.push_back(std::move(t));
        }
    std::sort(out.begin(), out.end(), [](const ProjectTemplate& a, const ProjectTemplate& b) { return a.order != b.order ? a.order < b.order : a.id < b.id; });
    return out;
}

NewProjectCheck check_new_project(std::string_view folder, std::string_view name, std::string_view template_id, bool framework) {
    ProjectFiles plan;
    plan.framework = framework;
    std::string project_name;
    return check(folder, name, template_id, plan, project_name);
}

bool new_project(std::string_view folder, std::string_view name, std::string_view template_name, std::string& error, bool framework) {
    return new_project(folder, name, template_name, error, NewProjectStep{}, framework);
}

bool new_project(std::string_view folder, std::string_view name, std::string_view template_name, std::string& error,
                 const NewProjectStep& on_step, bool framework, bool interactive) {
    const std::string root = platform::normalize(folder);
    ProjectFiles plan;
    plan.framework = framework;
    std::string project_name;
    const NewProjectCheck c = check(folder, name, template_name, plan, project_name);
    if (!c.ok) { error = c.error; return false; }
    const bool existed = platform::exists(root);
    Before before;
    // what a failed call takes away again is all that is not in this list, nor in a folder nobody could read
    if (existed && !list_tree(root, "", before.paths, before.unread)) { error = "cannot read " + root + " to its end, so nothing was written into it"; return false; }
    const bool own = interactive && !core::mcp_call() && valid_template_id(template_name) &&
                     (!existed || !scripting::project_has_editor_code(root));
    std::string title(name.empty() ? typed_name(platform::file_name(root)) : std::string_view(project_name));
    if (title.find_first_not_of('.') == std::string::npos) title = project_name;
    const Stage stage(root);
    if (!platform::is_directory(stage.path())) {
        error = "cannot create staging folder " + stage.path();
        if (stage.in_target()) remove_written(root, existed, before);
        return false;
    }
    if (!write_project(stage.path(), project_name, title, plan, error, on_step) || !(title == project_name || give_title(stage.path(), title, error))) {
        error = replace_all(std::move(error), stage.path(), root);
        if (stage.in_target()) remove_written(root, existed, before);
        return false;
    }
    if (!commit_staged_project(stage.path(), root, existed || stage.in_target(), error)) {
        error = replace_all(std::move(error), stage.path(), root);
        remove_written(root, existed, before);
        return false;
    }
    if (own) (void)Session::remember_extensions(root, true, true);
    return true;
}

namespace {

core::json::Value strings_json(const std::vector<std::string>& list) {
    core::json::Array a;
    for (const std::string& s : list) a.emplace_back(s);
    return core::json::Value(std::move(a));
}

int print_check(const NewProjectCheck& c) {
    core::json::Object o;
    o.emplace_back("ok", core::json::Value(c.ok));
    o.emplace_back("error", core::json::Value(c.error));
    o.emplace_back("conflicts", strings_json(c.conflicts));
    std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
    return 0;
}

struct TerminationGuard {
    TerminationGuard() { platform::install_termination_handler(); }
    ~TerminationGuard() { platform::restore_termination_handler(); }
};

// stdout is the result's JSON, or progress records under --progress; --check answers with exit 0 whatever it found, -- ends the options
int cmd_new(std::span<const std::string_view> args) {
    std::string name, folder, unknown, template_name = "game";
    bool framework = false, check_only = false, with_progress = false, named = false, options = true;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (options && a == "--") options = false;
        else if (options && a == "--folder" && i + 1 < args.size()) folder = std::string(args[++i]);
        else if (options && a == "--template" && i + 1 < args.size()) template_name = std::string(args[++i]);
        else if (options && a == "--framework") framework = true;
        else if (options && a == "--check") check_only = true;
        else if (options && a == "--progress") with_progress = true;
        else if ((!options || !a.starts_with("--")) && !named) { name = std::string(a); named = true; }
        else if (unknown.empty()) unknown = std::string(a);
    }
    if (check_only && with_progress) return fail("--check and --progress exclude each other", 2);
    if (check_only && !unknown.empty()) return print_check({false, "unknown argument " + unknown, {}});
    if (check_only && name.empty()) return print_check({false, name_rule(name), {}});
    if (!unknown.empty()) return fail("unknown argument " + unknown, 2);
    if (name.empty()) {
        std::fputs(core::usage_text(*core::find_command("new")).c_str(), stdout);
        return 2;
    }
    if (folder.empty()) folder = name;
    if (check_only) return print_check(check_new_project(folder, name, template_name, framework));
    core::Progress progress(with_progress);
    const TerminationGuard termination;
    const std::uint32_t start_term = platform::termination_count();
    bool reader_gone = false;
    const NewProjectStep step = [&](std::string_view stage, std::uint64_t done, std::uint64_t total) {
        if (platform::termination_count() != start_term) return false;
        if (!progress.on()) return true;
        if (!progress.step(stage, done, total)) { reader_gone = true; return false; }
        return true;
    };
    std::string error;
    if (!new_project(folder, name, template_name, error, step, framework)) {
        if (reader_gone) error = std::string(kProgressStopped);
        if (progress.on()) return progress.refuse(error, 1);
        return fail(error, 1);
    }
    core::json::Object o;
    o.emplace_back("project", core::json::Value(platform::normalize(folder)));
    o.emplace_back("name", core::json::Value(name));
    o.emplace_back("template", core::json::Value(template_name));
    core::json::Value result(std::move(o));
    if (progress.on()) return progress.succeed(result);
    std::printf("%s\n", core::json::write(result).c_str());
    return 0;
}

int cmd_templates(std::span<const std::string_view> args) {
    bool json = false;
    for (const std::string_view a : args) {
        if (a == "--json") json = true;
        else return fail("unknown argument " + std::string(a), 2);
    }
    const std::vector<ProjectTemplate> all = project_templates();
    if (!json) {
        for (const ProjectTemplate& t : all) std::printf("%s  %s: %s\n", t.id.c_str(), t.title.c_str(), t.description.c_str());
        return 0;
    }
    core::json::Array list;
    for (const ProjectTemplate& t : all) {
        core::json::Object o;
        o.emplace_back("id", core::json::Value(t.id));
        o.emplace_back("title", core::json::Value(t.title));
        o.emplace_back("description", core::json::Value(t.description));
        o.emplace_back("order", core::json::Value(t.order));
        o.emplace_back("tags", strings_json(t.tags));
        o.emplace_back("platforms", strings_json(t.platforms));
        o.emplace_back("thumbnail", core::json::Value(t.thumbnail));
        o.emplace_back("builtin", core::json::Value(t.builtin));
        o.emplace_back("framework", core::json::Value(t.framework));
        o.emplace_back("folder", core::json::Value(t.folder));
        list.emplace_back(std::move(o));
    }
    core::json::Object root;
    root.emplace_back("templates", core::json::Value(std::move(list)));
    std::printf("%s\n", core::json::write(core::json::Value(std::move(root))).c_str());
    return 0;
}

// stdout is the result's JSON, or a refusal's sentence as its last line
int cmd_project_info(std::span<const std::string_view> args) {
    std::string folder;
    for (const std::string_view a : args) {
        if (a == "--json") continue;
        if (!a.starts_with("--") && folder.empty()) folder = std::string(a);
        else return fail("unknown argument " + std::string(a), 2);
    }
    if (folder.empty()) {
        std::fputs(core::usage_text(*core::find_command("project")).c_str(), stdout);
        return 2;
    }
    scene::Project p;
    std::string error;
    if (!p.open(folder, error)) return fail(error, 1);
    const std::string resolved = platform::resolved_path(folder);
    core::json::Object o;
    o.emplace_back("project", core::json::Value(resolved.empty() ? platform::normalize(folder) : resolved));
    o.emplace_back("name", core::json::Value(std::string(p.name())));
    // a reader finds every member of a pinned engine: "" and 0 where the pin names no commit or no revision
    core::json::Value engine = core::engine_pin_json(p.engine());
    if (p.engine().present && p.engine().commit.empty()) engine.set("commit", core::json::Value(std::string()));
    if (p.engine().present && p.engine().revision == 0) engine.set("revision", core::json::Value(std::int64_t{0}));
    o.emplace_back("engine", std::move(engine));
    std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
    return 0;
}

int cmd_project(std::span<const std::string_view> args) {
    if (!args.empty() && args[0] == "templates") return cmd_templates(args.subspan(1));
    if (!args.empty() && args[0] == "info") return cmd_project_info(args.subspan(1));
    if (!args.empty() && args[0] == "new") return cmd_new(args.subspan(1));
    if (!args.empty() && args[0] == "status") return cmd_project_status(args.subspan(1));
    if (!args.empty() && args[0] == "update") return cmd_project_update(args.subspan(1));
    std::fputs(core::usage_text(*core::find_command("project")).c_str(), stdout);
    return 2;
}

}  // namespace
}  // namespace jage::editor

JAGE_COMMAND("new", "editor", "create a game project from a template: a boot scene, a C# behaviour, an input action, a UI label, a test, an agent guide; --framework adds main, options and pause menus to a template without menus of its own (coop brings its own); --check says whether it would start and writes nothing; after -- the name is read as typed",
             "[--folder <dir>] [--template <id-or-folder>] [--framework] [--check | --progress] [--] <name>", &jage::editor::cmd_new, None,
             {.values = "template", .paths = "folder", .flags = "framework check progress"});
JAGE_COMMAND("project", "editor", "the engine's project templates with their descriptors, a new project from one of them (the code of jage new), what a project says of itself to a program that starts its editor: its resolved folder, its name and the engine its file names (null while it names none), the state of that engine beside this one, and the update that moves the project to this engine, or names it in a project without one; update compiles the project's C#, so a server started with --no-code refuses it",
             "templates [--json] | new [--folder <dir>] [--template <id-or-folder>] [--framework] [--check | --progress] [--] <name> | info <folder> [--json] | status [--project <dir>] [--json] | update [--project <dir>] [--dry-run] [--json]", &jage::editor::cmd_project, None,
             {.values = "template", .paths = "folder project", .flags = "json framework check progress dry-run"});
