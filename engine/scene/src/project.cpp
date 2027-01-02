#include "jage/core/project_json.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_lock.hpp"

#include "jage/core/diagnostics.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/document.hpp"

#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

#include <algorithm>
#include <charconv>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <span>
#include <thread>
#include <utility>

namespace jage::scene {

namespace {
constexpr std::string_view kTopLevelKeys[] = {"format", "version", "name", "id", "documents", "packages", "dependencies", "release_key", "engine", "stores", "settings", "profiles"};
constexpr std::string_view kDocumentKeys[] = {"name", "kind", "path", "boot", "persistent", "ship", "ship_development"};
constexpr std::string_view kProfileKeys[] = {"name", "settings"};

// A project id: 128 random bits as 32 lowercase hex digits.
bool new_project_id(std::string& id, std::string& error) {
    std::array<std::uint8_t, 16> bytes{};
    if (!platform::secure_random(bytes)) { error = "no secure random source for the project's id"; return false; }
    constexpr char kHex[] = "0123456789abcdef";
    id.clear();
    for (const std::uint8_t b : bytes) { id += kHex[b >> 4]; id += kHex[b & 15]; }
    return true;
}

bool is_project_id(const core::json::Value* v) { return v != nullptr && v->type() == core::json::Type::String && !v->as_string().empty(); }
}  // namespace

namespace detail {
namespace {
std::atomic<ProjectReader> project_reader{nullptr};
struct ProjectWatch {
    std::mutex mutex;
    std::string folder;
    std::weak_ptr<ProjectRevision> revision;
};
ProjectWatch& project_watch() {
    static auto* watch = new ProjectWatch();
    return *watch;
}
}  // namespace

void set_project_reader(ProjectReader reader) { project_reader.store(reader, std::memory_order_release); }

std::shared_ptr<const Project> read_project_for_run(std::string_view folder, std::string& error) {
    if (const auto reader = project_reader.load(std::memory_order_acquire)) {
        error.clear();
        auto project = reader(folder, error);
        if (project || !error.empty()) return project;
    }
    auto project = std::make_shared<Project>();
    return project->open(folder, error) ? project : nullptr;
}

std::shared_ptr<ProjectRevision> watch_project_file(std::string_view folder) {
    auto revision = std::make_shared<ProjectRevision>(0);
    auto& watch = project_watch();
    const std::lock_guard lock(watch.mutex);
    watch.folder = folder;
    watch.revision = revision;
    return revision;
}

void project_file_changed(std::string_view folder) {
    const auto full = platform::absolute_path(folder);
    auto& watch = project_watch();
    const std::lock_guard lock(watch.mutex);
    if (full != watch.folder) return;
    if (const auto revision = watch.revision.lock()) revision->fetch_add(1, std::memory_order_release);
}
}  // namespace detail

JAGE_SETTINGS_SECTION_ANY("default_licence");
JAGE_SETTINGS_SECTION_ANY("localization");
JAGE_SETTINGS_SECTION_ANY("view");
JAGE_SETTINGS_SECTION_ANY("editor_extensions");

// A document name folds to itself under the host's rules (so aux or a\b refuse on Windows only); a world's is one folder name.
bool document_name_ok(std::string_view name, std::string_view kind, std::string& why) {
    std::string folded;
    if (!platform::fold_relative(name, folded, why)) return false;
    if (folded != name) { why = "is not in its folded form (" + platform::detail::quoted(folded) + ")"; return false; }
    if (kind == "world" && name.find('/') != std::string_view::npos) { why = "names a world with a \"/\", which is no folder name"; return false; }
    return true;
}

void Project::set_folder(std::string_view folder) {
    folder_ = platform::normalize(folder);
    root_ = std::make_shared<const platform::ResolvedRoot>(folder_);
    cache_ = std::make_shared<const platform::ResolvedRoot>(root_, "cache");
}

bool Project::create(std::string_view folder, std::string_view name, std::string& error) {
    const std::string root = platform::normalize(folder);
    if (!platform::create_directories(root)) { error = "cannot create " + root; return false; }
    Project p;
    p.set_folder(root);
    // a folder that holds a project already is written under its project lock, as every save is
    ProjectLock lock;
    if (platform::exists(platform::join(root, "project.json")) && !lock.acquire(root, "a creation of project.json", error)) {
        if (lock.busy()) error = "another writer of the project runs on " + root + ": " + lock.holder() + "; project.json is not written, run this again when it ends";
        return false;
    }
    std::string full;
    for (const char* d : {"scenes", "prefabs", "assets", "source", "cache"})
        if (!p.root_->inside(d, full, error) || !platform::create_directories(full)) { error = "cannot create " + platform::join(root, d) + (error.empty() ? "" : ": " + error); return false; }
    if (!p.root_->write_file(".gitignore", std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(kProjectIgnore.data()), kProjectIgnore.size()), full, error)) { error = "cannot write .gitignore"; return false; }
    p.name_ = std::string(name);
    std::string id;
    if (!new_project_id(id, error)) return false;
    p.carried_.resize(std::size(core::kCarriedProjectMembers));
    p.carried_[core::kProjectIdMember] = core::json::Value(id);
    if (!p.add_document("main", "scene", true, false, &error)) return false;
    Document main;
    main.set_name("main");
    std::vector<Issue> issues;
    if (!p.save_document("main", main, issues, error)) { error = "cannot write the main scene: " + error; return false; }
    core::json::Object settings;
    settings.emplace_back("default_licence", core::json::Value("proprietary"));
    p.settings_ = core::json::Value(std::move(settings));
    for (const char* prof : {"desktop", "mobile", "server"}) p.profiles_.push_back(Profile{prof, core::json::Value(core::json::Object{})});
    return p.write_project(error);
}

LeftOutFiles LeftOutFiles::of(std::vector<std::string> paths, const Project& project) {
    LeftOutFiles out{std::move(paths)};
    std::ranges::sort(out.paths);
    std::vector<std::string> kept;
    for (const DocumentEntry& d : project.documents())
        if (std::string folder = d.path + "/"; !out.lists(folder) && out.has(folder)) kept.push_back(std::move(folder));
    std::ranges::sort(kept);
    out.kept = std::move(kept);
    return out;
}

bool LeftOutFiles::lists(std::string_view path) const { return std::binary_search(paths.begin(), paths.end(), path, std::less<>{}); }

bool LeftOutFiles::has(std::string_view file) const {
    if (file.ends_with('/')) {
        if (std::ranges::any_of(kept, [&](const std::string& folder) { return folder.starts_with(file); })) return false;
    } else if (lists(file)) return true;
    bool out = false;
    for (std::size_t slash = file.find('/'); slash != std::string_view::npos; slash = file.find('/', slash + 1)) {
        const std::string_view folder = file.substr(0, slash + 1);
        if (lists(folder)) out = true;
        else if (std::binary_search(kept.begin(), kept.end(), folder, std::less<>{})) out = false;
    }
    return out;
}

void LeftOutFiles::take_from(Project& project) const {
    if (!empty()) std::erase_if(project.documents(), [&](const DocumentEntry& d) { return lists(d.path + "/"); });
}

bool ProjectDrives::there(std::string& error) const {
    for (const Place& p : places) {
        std::string now;
        if (!platform::volume_of(p.folder, now)) { error = "the drive with " + p.folder + " is not there"; return false; }
        if (p.volume.empty() || now.empty() || now == p.volume) continue;
        error = p.folder + " lies on another drive than the project that is open: its own is not there";
        return false;
    }
    return true;
}

void Project::take_drives() {
    drives_ = {};
    std::string target;
    std::vector<std::string> folders{folder_};
    if (cache_outside(target)) folders.push_back(target);
    for (std::string& f : folders) if (std::string volume; platform::volume_of(f, volume)) drives_.places.push_back({std::move(f), std::move(volume)});
}

bool Project::open(std::string_view folder, std::string& error) {
    set_folder(folder);
    if (!read_project(error)) return false;
    take_drives();
    return true;
}

bool Project::open(std::shared_ptr<const platform::ResolvedRoot> root, std::string& error) {
    if (root == nullptr) { error = "no project folder"; return false; }
    folder_ = platform::normalize(root->as_given());
    root_ = std::move(root);
    cache_ = std::make_shared<const platform::ResolvedRoot>(root_, "cache");
    if (!read_project(error)) return false;
    take_drives();
    return true;
}

struct Project::Sealed {
    std::mutex mutex;
    std::uint64_t revision = ~std::uint64_t{0};
    std::vector<std::string> taken;
    std::deque<DocumentEntry> documents;  // never shrinks: an entry handed out stays valid
};

namespace {
// The documents of one sealed part of project.json; a name the project already has or a path that leaves it refuses the part.
bool read_document_part(const platform::ResolvedRoot& root, std::string_view relative, std::vector<DocumentEntry>& out, std::string& error) {
    std::string text, file;
    if (!root.inside(relative, file, error) || !platform::read_text(file, text)) { error = std::string(relative) + " does not read" + (error.empty() ? "" : ": " + error); return false; }
    core::json::Value v;
    core::json::ParseError err;
    if (!core::json::parse(text, v, err)) { error = std::string(relative) + ": " + err.message; return false; }
    const core::json::Value* docs = v.find("documents");
    if (docs == nullptr || docs->type() != core::json::Type::Array) { error = std::string(relative) + " has no array 'documents'"; return false; }
    for (const core::json::Value& d : docs->as_array()) {
        DocumentEntry e;
        if (const auto* x = d.find("name")) e.name = x->as_string();
        if (const auto* x = d.find("kind")) e.kind = x->as_string();
        if (const auto* x = d.find("path")) e.path = x->as_string();
        if (const auto* x = d.find("boot")) e.boot = x->as_bool();
        if (const auto* x = d.find("persistent")) e.persistent = x->as_bool();
        const auto* ship_val = d.find("ship");
        if (ship_val != nullptr) e.ship = ship_val->as_bool();
        if (const auto* x = d.find("ship_development")) e.ship_development = x->as_bool();
        if (ship_val == nullptr && e.ship_development) e.ship = false;
        std::string full, why;
        if (!document_name_ok(e.name, e.kind, why)) { error = std::string(relative) + ": document name " + platform::detail::quoted(e.name) + ": " + why; return false; }
        if (!root.inside(e.path, full, why)) { error = std::string(relative) + ": document " + e.name + ": " + why; return false; }
        out.push_back(std::move(e));
    }
    return true;
}
}  // namespace

const DocumentEntry* Project::sealed_document(std::string_view name, std::string_view path) const noexcept {
    if (sealed_ == nullptr || root_ == nullptr) return nullptr;
    Sealed& s = *sealed_;
    const std::lock_guard lock(s.mutex);
    if (const std::uint64_t revision = platform::mount_revision(folder_); revision != s.revision) {
        s.revision = revision;
        for (const std::string& pack : platform::sealed_parts(folder_)) {
            if (std::find(s.taken.begin(), s.taken.end(), pack) != s.taken.end()) continue;
            s.taken.push_back(pack);
            const std::string relative = "sealed/" + pack + "/project.json";
            if (!platform::exists(platform::join(folder_, relative))) continue;
            std::vector<DocumentEntry> part;
            std::string error;
            bool read = read_document_part(*root_, relative, part, error);
            const auto named = [](const auto& list, const std::string& n) { return std::any_of(list.begin(), list.end(), [&](const DocumentEntry& x) { return x.name == n; }); };
            for (std::size_t i = 0; read && i < part.size(); ++i)
                if (named(documents_, part[i].name) || named(s.documents, part[i].name)) { error = relative + " names document " + part[i].name + ", which the project already has"; read = false; }
            if (!read) { core::emit(core::Severity::Error, "scene", error + ": the documents of pack " + pack + " stay unknown"); continue; }
            for (DocumentEntry& e : part) s.documents.push_back(std::move(e));
        }
    }
    for (const DocumentEntry& e : s.documents) if ((!name.empty() && e.name == name) || (!path.empty() && e.path == path)) return &e;
    return nullptr;
}

bool Project::read_project(std::string& error) {
    JAGE_PROFILE_ZONE("scene.project.open", "scene");
    std::string text, file;
    if (!root_->inside("project.json", file, error) || !platform::read_text(file, text)) { error = "no project.json in " + folder_ + (error.empty() ? "" : ": " + error); return false; }
    core::json::Value v;
    core::json::ParseError err;
    {
        JAGE_PROFILE_ZONE("scene.project.parse", "scene");
        if (!core::json::parse(platform::without_utf8_bom(text), v, err)) { error = "project.json: " + err.message; return false; }
    }
    // the place of "engine" holds in every version of the file, so a newer one still says which engine to install
    core::EnginePin pin;
    std::string pin_error;
    if (!core::parse_engine_pin(v, pin, pin_error)) pin = core::EnginePin{};
    core::note_project_engine(pin);
    if (std::string newer; core::newer_format(v, "jage-project", newer)) { error = platform::join(folder_, "project.json") + ": " + newer; return false; }
    if (const auto* n = v.find("name")) name_ = n->as_string();
    unknown_structure_.clear();
    core::unknown_object_members(v, "", kTopLevelKeys, unknown_structure_);
    documents_.clear();
    if (const auto* docs = v.find("documents")) for (const core::json::Value& d : docs->as_array()) {
        core::unknown_object_members(d, "documents[" + std::to_string(documents_.size()) + "]", kDocumentKeys, unknown_structure_);
        DocumentEntry e;
        if (const auto* x = d.find("name")) e.name = x->as_string();
        if (const auto* x = d.find("kind")) e.kind = x->as_string();
        if (const auto* x = d.find("path")) e.path = x->as_string();
        if (const auto* x = d.find("boot")) e.boot = x->as_bool();
        if (const auto* x = d.find("persistent")) e.persistent = x->as_bool();
        const auto* ship_val = d.find("ship");
        if (ship_val != nullptr) e.ship = ship_val->as_bool();
        if (const auto* x = d.find("ship_development")) e.ship_development = x->as_bool();
        if (ship_val == nullptr && e.ship_development) e.ship = false;
        std::string full, why;
        if (!document_name_ok(e.name, e.kind, why)) { error = "project.json: document name " + platform::detail::quoted(e.name) + ": " + why; documents_.clear(); return false; }
        if (!root_->inside(e.path, full, why)) { error = "project.json: document " + e.name + ": " + why; documents_.clear(); return false; }
        documents_.push_back(std::move(e));
    }
    engine_ = core::EnginePin{};
    if (!core::parse_engine_pin(v, engine_, error)) return false;
    if (const auto* s = v.find("settings")) settings_ = *s;
    sealed_ = platform::read_only_root(folder_).empty() ? nullptr : std::make_shared<Sealed>();
    stores_ = v.find("stores") != nullptr ? *v.find("stores") : core::json::Value();
    carried_.clear();
    for (const std::string_view key : core::kCarriedProjectMembers) carried_.push_back(v.find(key) != nullptr ? *v.find(key) : core::json::Value());
    profiles_.clear();
    if (const auto* ps = v.find("profiles")) for (const core::json::Value& pr : ps->as_array()) { core::unknown_object_members(pr, "profiles[" + std::to_string(profiles_.size()) + "]", kProfileKeys, unknown_structure_); Profile p; if (const auto* x = pr.find("name")) p.name = x->as_string(); if (const auto* x = pr.find("settings")) p.settings = *x; profiles_.push_back(std::move(p)); }
    return true;
}

std::string_view Project::id() const noexcept JAGE_LIFETIMEBOUND {
    return core::kProjectIdMember < carried_.size() && is_project_id(&carried_[core::kProjectIdMember]) ? std::string_view(carried_[core::kProjectIdMember].as_string()) : std::string_view();
}

std::string_view Project::release_key() const noexcept JAGE_LIFETIMEBOUND {
    return core::kProjectReleaseKeyMember < carried_.size() && carried_[core::kProjectReleaseKeyMember].type() == core::json::Type::String ? std::string_view(carried_[core::kProjectReleaseKeyMember].as_string()) : std::string_view();
}

// Changes project.json as the file is now, so every member another writer put in it stays; that writer is waited for, a bounded time.
bool Project::change_file(std::string_view what, const std::function<bool(core::json::Value& project, bool& changed)>& change, std::string& error) {
    if (root_ == nullptr) { error = "no project folder"; return false; }
    constexpr int kWaitSeconds = 30;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(kWaitSeconds);
    ProjectLock lock;
    for (bool told = false; !lock.acquire(folder_, "the project's " + std::string(what) + " in project.json", error);) {
        if (!lock.busy()) return false;
        if (std::chrono::steady_clock::now() >= until) {
            error = "another writer of the project runs on " + folder_ + ": " + lock.holder() + "; project.json gets no " + std::string(what) + " after " + std::to_string(kWaitSeconds) + " s of waiting, run this again when it ends";
            return false;
        }
        if (!told) core::emit(core::Severity::Info, "scene", "waiting up to " + std::to_string(kWaitSeconds) + " s for " + lock.holder() + " to give " + folder_ + " its project " + std::string(what));
        told = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    error.clear();
    std::string text, file;
    core::json::Value v;
    core::json::ParseError err;
    if (!root_->inside("project.json", file, error) || !platform::read_text(file, text)) { error = "cannot read project.json in " + folder_ + (error.empty() ? "" : ": " + error); return false; }
    if (!core::json::parse(platform::without_utf8_bom(text), v, err) || v.type() != core::json::Type::Object) { error = "project.json: " + (err.message.empty() ? std::string("no object") : err.message); return false; }
    bool changed = false;
    if (!change(v, changed)) return false;
    const std::string written = core::json::write(v) + "\n";
    if (changed && !root_->write_file("project.json", std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(written.data()), written.size()), file, error)) { error = "cannot write project.json" + (error.empty() ? "" : ": " + error); return false; }
    if (changed) detail::project_file_changed(folder_);
    carried_.resize(std::size(core::kCarriedProjectMembers));
    for (const std::size_t i : {core::kProjectIdMember, core::kProjectReleaseKeyMember}) carried_[i] = v.find(core::kCarriedProjectMembers[i]) != nullptr ? *v.find(core::kCarriedProjectMembers[i]) : core::json::Value();
    return true;
}

bool Project::give_id(std::string& error, bool fresh) {
    if (root_ != nullptr && !fresh && !id().empty()) return true;
    return change_file("id", [&](core::json::Value& v, bool& changed) {
        if (!fresh && is_project_id(v.find("id"))) return true;
        std::string id;
        if (!new_project_id(id, error)) return false;
        v.erase("id");
        v.erase("release_key");  // the key of the project this one was made from
        auto& rows = v.as_object();
        rows.insert(std::ranges::find(rows, std::string("documents"), &core::json::Object::value_type::first), {std::string("id"), core::json::Value(id)});
        changed = true;
        return true;
    }, error);
}

bool Project::give_release_key(std::string_view public_hex, std::string& error) {
    return change_file("release key", [&](core::json::Value& v, bool& changed) {
        if (v.find("release_key") != nullptr) return true;
        core::set_project_member(v, "release_key", core::json::Value(std::string(public_hex)));
        changed = true;
        return true;
    }, error);
}

bool Project::pin_engine(const core::EnginePin& pin, std::string& error) {
    const bool done = change_file("engine", [&](core::json::Value& v, bool& changed) {
        core::set_project_engine(v, core::engine_pin_json(pin));
        if (const auto* version = v.find("version"); version == nullptr || !version->is_number() || version->as_int() < core::kProjectFormatVersion) v.set("version", core::json::Value(core::kProjectFormatVersion));
        changed = true;
        return true;
    }, error);
    if (done) engine_ = pin;
    return done;
}

std::vector<std::string> Project::unknown_keys() const {
    std::vector<core::UnknownKey> found = unknown_structure_;
    core::unknown_settings_keys(settings_, "settings", false, found);
    for (std::size_t i = 0; i < profiles_.size(); ++i) core::unknown_settings_keys(profiles_[i].settings, "profiles[" + std::to_string(i) + "].settings", true, found);
    std::vector<std::string> texts;
    for (const core::UnknownKey& k : found) texts.push_back(core::unknown_key_text("project.json", k));
    return texts;
}

bool Project::save(std::string& error) const {
    std::string holder;
    return save(error, holder);
}

bool Project::save(std::string& error, std::string& holder) const {
    holder.clear();
    if (root_ == nullptr) { error = "no project folder"; return false; }
    ProjectLock lock;
    if (!lock.acquire(folder_, "a save of project.json", error)) {
        if (lock.busy()) {
            holder = lock.holder();
            error = "another writer of the project runs on " + folder_ + ": " + holder + "; project.json is not saved, save again when it ends";
        }
        return false;
    }
    return write_project(error);
}

bool Project::names_other_engine(std::string& why) const {
    core::EnginePin pin;
    core::EnginePinCheck check;
    // a file that is missing or does not read is for the save's other checks
    if (std::string unread; !platform::read_project_engine_pin(folder_, pin, unread) || !pin.present) return false;
    return !platform::judge_project_engine_pin(folder_, "editor", false, check, why);
}

bool Project::write_project(std::string& error) const {
    if (root_ == nullptr) { error = "no project folder"; return false; }
    // asked under the project lock: an update by another engine may have ended while this save waited for it
    if (std::string why; names_other_engine(why)) { error = "project.json is not written, since it names another engine by now: " + why; return false; }
    const std::string text = this->text();
    std::string file;
    if (!root_->write_file("project.json", std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), file, error)) { error = "cannot write project.json" + (error.empty() ? "" : ": " + error); return false; }
    detail::project_file_changed(folder_);
    return true;
}

std::string Project::title() const {
    const core::json::Value* player = settings_.find("player");
    const core::json::Value* product = player != nullptr ? player->find("product_name") : nullptr;
    return product != nullptr && product->type() == core::json::Type::String && !product->as_string().empty() ? product->as_string() : name_;
}

std::string Project::text() const {
    core::json::Object root;
    root.emplace_back("format", core::json::Value("jage-project"));
    root.emplace_back("version", core::json::Value(core::kProjectFormatVersion));
    root.emplace_back("name", core::json::Value(name_));
    core::json::Array docs;
    for (const DocumentEntry& e : documents_) {
        core::json::Object o;
        o.emplace_back("name", core::json::Value(e.name)); o.emplace_back("kind", core::json::Value(e.kind)); o.emplace_back("path", core::json::Value(e.path));
        o.emplace_back("boot", core::json::Value(e.boot)); o.emplace_back("persistent", core::json::Value(e.persistent));
        if (!e.ship) o.emplace_back("ship", core::json::Value(false));
        if (!e.ship && !e.boot && !e.persistent && e.ship_development) o.emplace_back("ship_development", core::json::Value(true));
        docs.emplace_back(std::move(o));
    }
    root.emplace_back("documents", core::json::Value(std::move(docs)));
    std::vector<core::json::Value> carried = carried_;
    carried.resize(std::size(core::kCarriedProjectMembers));
    std::string current_text, current_file, current_error;
    core::json::Value current;
    core::json::ParseError parse_error;
    if (root_ != nullptr && root_->inside("project.json", current_file, current_error) && platform::read_text(current_file, current_text) && core::json::parse(current_text, current, parse_error))
        for (std::size_t i = 0; i < carried.size(); ++i) carried[i] = current.find(core::kCarriedProjectMembers[i]) != nullptr ? *current.find(core::kCarriedProjectMembers[i]) : core::json::Value();
    root.emplace_back("settings", settings_.is_null() ? core::json::Value(core::json::Object{}) : settings_);
    core::json::Array profs;
    for (const Profile& p : profiles_) { core::json::Object o; o.emplace_back("name", core::json::Value(p.name)); o.emplace_back("settings", p.settings); profs.emplace_back(std::move(o)); }
    root.emplace_back("profiles", core::json::Value(std::move(profs)));
    core::json::Value output(std::move(root));
    for (std::size_t i = 0; i < carried.size(); ++i) {
        if (i == core::kProjectIdMember) continue;
        core::set_project_member(output, core::kCarriedProjectMembers[i], std::move(carried[i]));
    }
    // the id stays after the name, where give_id puts it
    if (is_project_id(&carried[core::kProjectIdMember])) {
        auto& rows = output.as_object();
        rows.insert(std::ranges::find(rows, std::string("documents"), &core::json::Object::value_type::first), {std::string("id"), std::move(carried[core::kProjectIdMember])});
    }
    return core::json::write(output) + "\n";
}

const DocumentEntry* Project::document(std::string_view name) const noexcept JAGE_LIFETIMEBOUND {
    for (const DocumentEntry& e : documents_) if (e.name == name) return &e;
    return name.empty() ? nullptr : sealed_document(name, {});
}
const DocumentEntry* Project::document_by_path(std::string_view path) const noexcept JAGE_LIFETIMEBOUND {
    for (const DocumentEntry& e : documents_) if (e.path == path) return &e;
    return path.empty() ? nullptr : sealed_document({}, path);
}
bool Project::remove_document(std::string_view name) {
    const auto it = std::find_if(documents_.begin(), documents_.end(), [&](const DocumentEntry& e) { return e.name == name; });
    if (it == documents_.end()) return false;
    documents_.erase(it);
    return true;
}
bool Project::add_document(std::string_view name, std::string_view kind, bool boot, bool persistent, std::string* error, std::string_view explicit_path) {
    DocumentEntry e;
    e.name = std::string(name); e.kind = std::string(kind); e.boot = boot; e.persistent = persistent;
    // the rule open reads names by: a name that folds to itself, one folder name for a world
    const std::string raw_path = explicit_path.empty() ? (std::string(kind == "prefab" ? "prefabs/" : "scenes/") + e.name) : std::string(explicit_path);
    std::string folded, why;
    if (!document_name_ok(e.name, e.kind, why) || !platform::fold_relative(raw_path, folded, why)) {
        if (error != nullptr) *error = "document " + platform::detail::quoted(name) + ": " + why;
        return false;
    }
    e.path = std::move(folded);
    documents_.push_back(std::move(e));
    return true;
}
const DocumentEntry* Project::world_of_chunk(std::string_view name, std::string_view& key) const noexcept JAGE_LIFETIMEBOUND {
    const std::size_t slash = name.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= name.size() || name.find('/', slash + 1) != std::string_view::npos) return nullptr;
    const DocumentEntry* w = document(name.substr(0, slash));
    if (w == nullptr || w->kind != "world") return nullptr;
    key = name.substr(slash + 1);
    return key == "." || key == ".." ? nullptr : w;
}

bool Project::loadable(std::string_view name) const noexcept {
    if (const DocumentEntry* e = document(name)) return e->kind == "scene" || e->kind == "world";
    std::string_view key;
    return world_of_chunk(name, key) != nullptr;
}

bool Project::scene_relative(std::string_view name, std::string& relative, std::string& error) const {
    relative.clear();
    std::string rel;
    if (const DocumentEntry* e = document(name)) rel = e->path;
    else if (std::string_view key; const DocumentEntry* w = world_of_chunk(name, key)) rel = w->path + "/chunks/" + std::string(key);
    else rel = "scenes/" + std::string(name);
    if (platform::fold_relative(rel, relative, error)) return true;
    error = "document " + platform::detail::quoted(name) + ": " + error;
    return false;
}

bool Project::scene_path(std::string_view name, std::string_view child, std::string& full, std::string& error, platform::FolderItself itself) const {
    full.clear();
    if (root_ == nullptr) { error = "no project open"; return false; }
    std::string rel;
    if (!scene_relative(name, rel, error)) return false;
    return root_->inside(child.empty() ? rel : rel + "/" + std::string(child), full, error, itself);
}

bool Project::document_path(const DocumentEntry& e, std::string_view child, std::string& full, std::string& error) const {
    full.clear();
    if (root_ == nullptr) { error = "no project open"; return false; }
    return root_->inside(child.empty() ? e.path : e.path + "/" + std::string(child), full, error);
}

bool Project::below(std::string_view folder, std::string_view child, std::string& full, std::string& error) const {
    full.clear();
    if (root_ == nullptr) { error = "no project open"; return false; }
    return root_->below(folder, child, full, error);
}

bool Project::load_folder(std::string_view folder, Document& doc, std::vector<Issue>& issues, std::string& error, const FolderTexts* read) const {
    if (root_ == nullptr) { error = "no project open"; return false; }
    std::string relative;
    if (!root_->relative_of(folder, relative, error)) { issues.push_back(Issue{std::string(folder), "", "", "", "a folder inside the project", error}); return false; }
    const std::size_t before = issues.size();
    if (doc.load(root_, relative, issues, {}, read)) return true;
    const Issue* const why = first_fault(issues, before);
    error = why != nullptr ? why->text() : "cannot load " + std::string(folder);
    return false;
}

bool Project::load_document(std::string_view name, Document& doc, std::vector<Issue>& issues, std::string& error) const { return load_document(name, doc, issues, error, {}); }

bool Project::load_document(std::string_view name, Document& doc, std::vector<Issue>& issues, std::string& error, const std::function<void(std::size_t, std::size_t)>& step) const {
    if (root_ == nullptr) { error = "no project open"; return false; }
    std::string rel;
    if (!scene_relative(name, rel, error)) { issues.push_back(Issue{std::string(name), "", "", "", "a document inside the project", error}); return false; }
    const std::size_t before = issues.size();
    if (doc.load(root_, rel, issues, step)) return true;
    const Issue* const why = first_fault(issues, before);
    error = why != nullptr ? why->text() : "cannot load " + std::string(name);
    return false;
}

bool Project::save_document(std::string_view name, const Document& doc, std::vector<Issue>& issues, std::string& error, bool durable, FileHashes* written) const {
    if (root_ == nullptr) { error = "no project open"; return false; }
    std::string rel;
    if (!scene_relative(name, rel, error)) { issues.push_back(Issue{std::string(name), "", "", "", "a document inside the project", error}); return false; }
    const std::size_t before = issues.size();
    if (doc.save(root_, rel, issues, durable, written)) return true;
    error = issues.size() > before ? issues[before].text() : "cannot save " + std::string(name);
    return false;
}

namespace {

bool probe_lock_busy(const std::string& lock_file) {
    if (!platform::exists(lock_file)) return false;
    platform::FileLock probe;
    bool busy = false;
    if (probe.acquire_shared(lock_file, &busy)) return false;
    return busy;
}

constexpr std::int64_t kLegacyProbeGraceNs = 10'000'000;  // older readers take an exclusive lock to look
constexpr std::string_view kRunningLock = "cache/recovery/kept/running.lock";

bool read_json_object(const std::string& file, core::json::Value& out) {
    std::string text;
    core::json::ParseError pe;
    return platform::read_text(file, text) && core::json::parse(text, out, pe) && out.type() == core::json::Type::Object;
}

// The steps that have begun to change files and are not over, as platform::unfinished_file_step counts them.
std::vector<std::string> list_open_steps(const std::string& kept_dir) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_if_there(platform::join(kept_dir, "open"), entries)) return {"open"};  // unknown counts as open: platform::unfinished_file_step says why
    std::vector<std::string> out;
    for (const platform::FileInfo& f : entries) {
        if (f.directory || f.link) continue;
        const std::string journal = platform::join(platform::join(kept_dir, f.name), "journal.json");
        if (platform::detail::entry_kind(journal) == platform::detail::EntryKind::Missing) continue;  // what cannot be looked at is open
        core::json::Value v;
        const core::json::Value* state = read_json_object(journal, v) ? v.find("state") : nullptr;
        const std::string s = state != nullptr && state->type() == core::json::Type::String ? state->as_string() : std::string();
        if (s != "done" && s != "undone" && s != "rolled back") out.push_back(f.name);
    }
    std::sort(out.begin(), out.end());
    return out;
}

FileStepSnapshot capture_kept_snapshot(std::string_view folder, const FileStepNow& step) {
    FileStepSnapshot snap;
    snap.folder = platform::normalize(folder);
    const std::string kept = platform::join(snap.folder, "cache/recovery/kept");
    snap.last_step = step.last_elsewhere;
    std::vector<platform::FileInfo> dirs;
    if (!platform::list_directory(kept, dirs)) return snap;
    for (const platform::FileInfo& d : dirs) {
        if (!d.directory || d.link || d.name == "open" || d.name == "stuck" || d.name == "owners") continue;
        FileStepSnapshot::Entry e;
        e.id = d.name;
        const std::string entry_dir = platform::join(kept, d.name);
        const std::string journal = platform::join(entry_dir, "journal.json");
        platform::FileInfo jinfo;
        if (platform::stat(journal, jinfo)) {
            e.journal_modified_ns = jinfo.modified_ns;
            e.journal_size = jinfo.size;
            core::json::Value jv;
            if (read_json_object(journal, jv)) {
                if (const core::json::Value* st = jv.find("state"); st != nullptr && st->type() == core::json::Type::String)
                    e.journal_state = st->as_string();
            }
        }
        core::json::Value sv;
        if (read_json_object(platform::join(entry_dir, "state.json"), sv)) {
            if (const core::json::Value* w = sv.find("kept_wall_ns"); w != nullptr && w->is_number())
                e.kept_wall_ns = w->as_int();
        }
        snap.entries.push_back(std::move(e));
    }
    std::sort(snap.entries.begin(), snap.entries.end(), [](const FileStepSnapshot::Entry& a, const FileStepSnapshot::Entry& b) { return a.id < b.id; });
    return snap;
}

void collect_entry_paths(const std::string& kept, const std::string& id, std::set<std::string>& out) {
    const std::string entry_dir = platform::join(kept, id);
    core::json::Value jv;
    if (read_json_object(platform::join(entry_dir, "journal.json"), jv)) {
        if (const core::json::Value* steps = jv.find("steps"); steps != nullptr && steps->type() == core::json::Type::Array) {
            for (const core::json::Value& step : steps->as_array()) {
                if (step.type() != core::json::Type::Object) continue;
                if (const core::json::Value* sp = step.find("path"); sp != nullptr && sp->type() == core::json::Type::String && !sp->as_string().empty())
                    out.insert(platform::normalize(sp->as_string()));
                if (const core::json::Value* to = step.find("to"); to != nullptr && to->type() == core::json::Type::String && !to->as_string().empty())
                    out.insert(platform::normalize(to->as_string()));
            }
        }
    }
    core::json::Value sv;
    if (read_json_object(platform::join(entry_dir, "state.json"), sv)) {
        if (const core::json::Value* doc = sv.find("document"); doc != nullptr && doc->type() == core::json::Type::String && !doc->as_string().empty())
            out.insert(platform::normalize(doc->as_string()));
    }
}

std::string step_details(const FileStepNow& step) {
    std::string details;
    if (!step.title.empty()) details = " (" + step.title + ")";
    if (step.process == 0) return details;
    details += " (process " + std::to_string(step.process);
    if (step.started_ns > 0) {
        char utc[21];
        platform::format_utc(step.started_ns, utc);
        details += ", started ";
        details += utc;
    }
    return details + ")";
}

}  // namespace

bool FileStepNow::elsewhere() const noexcept { return running && process != platform::current_process_id(); }
std::string FileStepNow::text() const { return "\"" + (title.empty() ? std::string("A file step") : title) + "\" of another program" + (process != 0 ? " (process " + std::to_string(process) + ")" : std::string()); }

FileStepNow file_step_now(std::string_view folder) {
    FileStepNow out;
    const std::string lock = platform::join(folder, kRunningLock);
    if (!platform::exists(lock)) return out;
    // the note before the look at the lock: a step that begins in between shows at the next look
    std::string note;
    (void)platform::FileLock::read_note(lock, note);
    out.running = probe_lock_busy(lock);
    if (out.running) { note.clear(); (void)platform::FileLock::read_note(lock, note); }
    if (note.empty()) return out;
    std::string_view lines[4];  // process, number, the last step of another process than that one, title (file_transaction.cpp)
    std::string_view rest = note;
    for (std::string_view& line : lines) {
        const std::size_t end = rest.find('\n');
        line = rest.substr(0, end);
        rest = end == std::string_view::npos ? std::string_view() : rest.substr(end + 1);
    }
    if (!lines[0].empty()) (void)std::from_chars(lines[0].data(), lines[0].data() + lines[0].size(), out.process);
    const std::string_view start = lines[1].substr(0, lines[1].find('.'));
    if (!start.empty()) (void)std::from_chars(start.data(), start.data() + start.size(), out.started_ns);
    out.title = std::string(lines[3]);
    out.last_elsewhere = out.process != platform::current_process_id() ? std::string(lines[0]) + "-" + std::string(lines[1]) : std::string(lines[2]);
    return out;
}

bool begin_project_read(std::string_view folder, FileStepSnapshot& snapshot, std::string& error, std::int64_t wait_ms) {
    snapshot = {};
    const std::string root = platform::normalize(folder);
    const std::string kept = platform::join(root, "cache/recovery/kept");
    const std::string running_lock = platform::join(kept, "running.lock");
    const std::int64_t start_ns = platform::monotonic_ns();
    const std::int64_t limit_ns = std::max<std::int64_t>(0, wait_ms) * 1'000'000;

    for (;;) {
        const bool busy = probe_lock_busy(running_lock);
        const std::vector<std::string> open_ids = list_open_steps(kept);
        if (!busy && open_ids.empty()) {
            FileStepSnapshot first = capture_kept_snapshot(root, file_step_now(root));
            // Re-verify after capturing so a step that began mid-scan is waited for instead of skipped.
            if (!probe_lock_busy(running_lock) && list_open_steps(kept).empty()) {
                const FileStepSnapshot second = capture_kept_snapshot(root, file_step_now(root));
                if (first.entries == second.entries && first.last_step == second.last_step) {
                    snapshot = std::move(first);
                    return true;
                }
            }
            if (platform::monotonic_ns() - start_ns >= limit_ns) {
                error = "a file step of the editor is still changing files in " + root + step_details(file_step_now(root)) + ": wait for it to finish and retry";
                return false;
            }
            platform::sleep_ns(10'000'000);
            continue;
        }
        if (!busy && !open_ids.empty()) {
            // Confirm once after 10 ms to rule out a completion hand-off race before reporting a dead process.
            platform::sleep_ns(10'000'000);
            if (probe_lock_busy(running_lock)) continue;
            const std::vector<std::string> still_open = list_open_steps(kept);
            if (still_open.empty()) continue;
            if (error = platform::unfinished_file_step(root); error.empty()) continue;
            return false;
        }
        if (platform::monotonic_ns() - start_ns >= limit_ns) {
            error = "a file step of the editor is still running in " + root + step_details(file_step_now(root)) + " after waiting " + std::to_string(wait_ms / 1000) + " s: wait for it to finish and retry";
            return false;
        }
        platform::sleep_ns(20'000'000);
    }
}

bool end_project_read(const FileStepSnapshot& snapshot, std::vector<std::string>& changed, std::string& error, bool* dead_step) {
    changed.clear();
    if (dead_step != nullptr) *dead_step = false;
    if (snapshot.folder.empty()) return true;
    const std::string kept = platform::join(snapshot.folder, "cache/recovery/kept");
    const std::string running_lock = platform::join(kept, "running.lock");
    FileStepNow step = file_step_now(snapshot.folder);
    if (step.running && step.last_elsewhere == snapshot.last_step) {
        platform::sleep_ns(kLegacyProbeGraceNs);
        step = file_step_now(snapshot.folder);
    }
    const bool busy = step.running;
    const std::vector<std::string> open_ids = list_open_steps(kept);
    const FileStepSnapshot after = capture_kept_snapshot(snapshot.folder, step);

    if (!busy && open_ids.empty() && after.entries == snapshot.entries && after.last_step == snapshot.last_step) return true;

    std::set<std::string> touched_ids(open_ids.begin(), open_ids.end());
    std::map<std::string, const FileStepSnapshot::Entry*> before_map;
    for (const FileStepSnapshot::Entry& e : snapshot.entries) before_map.emplace(e.id, &e);
    for (const FileStepSnapshot::Entry& e : after.entries) {
        const auto it = before_map.find(e.id);
        if (it == before_map.end() || *it->second != e) touched_ids.insert(e.id);
    }

    std::set<std::string> names;
    for (const std::string& id : touched_ids) collect_entry_paths(kept, id, names);
    changed.assign(names.begin(), names.end());

    if (!busy && !open_ids.empty()) {
        platform::sleep_ns(10'000'000);
        if (!probe_lock_busy(running_lock)) {
            const std::vector<std::string> still_open = list_open_steps(kept);
            if (!still_open.empty()) {
                if (error = platform::unfinished_file_step(snapshot.folder); !error.empty()) {
                    if (dead_step != nullptr) *dead_step = true;
                    return false;
                }
            }
        }
    }

    error = "a file step of the editor ran in " + snapshot.folder + " while it was being read";
    if (busy || after.last_step != snapshot.last_step) error += step_details(step);
    if (!changed.empty()) {
        error += " (changed: ";
        for (std::size_t i = 0; i < changed.size(); ++i) {
            if (i > 0) error += ", ";
            error += changed[i];
        }
        error += ")";
    }
    return false;
}

bool Project::cache_file(std::string_view relative, std::string& full, std::string& error) const {
    full.clear();
    if (root_ == nullptr || cache_ == nullptr) { error = "no project open"; return false; }
    if (!drives_.there(error)) return false;
    if (cache_->resolved().empty()) {
        std::string folder;
        if (!root_->inside("cache", folder, error)) return false;
        if (!platform::create_directories(folder)) { error = "cannot create " + folder; return false; }
    }
    return cache_->inside(relative, full, error);
}

bool Project::cache_outside(std::string& target) const {
    target.clear();
    if (root_ == nullptr || cache_ == nullptr || cache_->state() == platform::RootState::Missing) return false;
    const std::string cache = cache_->resolved();
    if (cache.empty() || cache_->within(*root_)) return false;
    target = cache;
    return true;
}

}  // namespace jage::scene
