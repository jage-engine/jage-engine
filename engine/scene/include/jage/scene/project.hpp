#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/engine_pin.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/platform/file.hpp"

namespace jage::platform { class ResolvedRoot; }

namespace jage::scene {

class Document;
struct FolderTexts;
struct Issue;

// The project folder; git tracks everything outside cache/.
struct DocumentEntry {
    std::string name, kind /* scene, prefab or world */, path /* relative directory */;
    bool boot = false, persistent = false;
    bool ship = true;  // a build ships the scene (project.json "ship": false leaves it out); the boot and persistent scenes always ship
    bool ship_development = false;  // ships only in --development builds (never boot or persistent)
};
struct Profile { std::string name; core::json::Value settings; };
// What of a project is made again from it, its folders with a slash, as the .gitignore that Project::create writes names them.
inline constexpr std::string_view kProjectIgnore = "cache/\nbuilds/\n.vscode/settings.json\n";

class Project;

namespace detail {
// The running project's change signal, independent of the Project instance that saved it.
using ProjectRevision = std::atomic<std::uint64_t>;
[[nodiscard]] std::shared_ptr<ProjectRevision> watch_project_file(std::string_view folder);
void project_file_changed(std::string_view folder);
using ProjectReader = std::shared_ptr<const Project> (*)(std::string_view folder, std::string& error);
void set_project_reader(ProjectReader reader);
[[nodiscard]] std::shared_ptr<const Project> read_project_for_run(std::string_view folder, std::string& error);
}  // namespace detail

// The files a build leaves out, sorted, by their path below the project (a package's asset by its path in the game); a folder ends in '/'.
struct LeftOutFiles {
    std::vector<std::string> paths;
    std::vector<std::string> kept{};  // sorted: the folders of the project's other documents below a left-out one ("dev/arena" beside "dev")
    [[nodiscard]] static LeftOutFiles of(std::vector<std::string> paths, const Project& project);
    [[nodiscard]] bool empty() const noexcept { return paths.empty(); }
    [[nodiscard]] bool lists(std::string_view path) const;  // the path itself, no folder above it
    [[nodiscard]] bool has(std::string_view file) const;  // by the nearest folder; a folder only when nothing below it is kept
    void take_from(Project& project) const;  // the project lists no left-out document any more
};

// The rule for a document's name (open and add_document): it folds to itself under the host's form; a world's is one folder name.
[[nodiscard]] bool document_name_ok(std::string_view name, std::string_view kind, std::string& why);

// Paths below the project are checked through its resolved roots as manual 11, "Paths of a project", lists.
using FileHashes = std::map<std::string, std::uint64_t>;  // document.hpp

// The drives a project was opened on. When one is taken off, its path may be a plain folder of the drive below: nothing is written there.
struct ProjectDrives {
    struct Place { std::string folder, volume; };
    std::vector<Place> places;  // the project's folder, and the one cache/ links to
    [[nodiscard]] bool there(std::string& error) const;  // any thread
};

// The file step that runs in a project's folder, or the last one that ran: its process notes it in `running.lock` when it takes that.
struct FileStepNow {
    bool running = false;
    std::uint32_t process = 0;   // 0: a step without a note
    std::string title;           // "Save"
    std::string last_elsewhere;  // the last step of another process than this one, no two alike: it moves when one ran since the last look
    std::int64_t started_ns = 0;  // wall time of the step
    [[nodiscard]] bool elsewhere() const noexcept;  // it runs, in another process
    [[nodiscard]] std::string text() const;         // "Save" of another program (process 12)
};
[[nodiscard]] FileStepNow file_step_now(std::string_view folder);  // any thread, without a wait

// Snapshot of cache/recovery/kept taken after confirming no editor file step is open (manual 14, "File transactions").
struct FileStepSnapshot {
    struct Entry {
        std::string id;
        std::string journal_state;
        std::int64_t journal_modified_ns = 0;
        std::uint64_t journal_size = 0;
        std::int64_t kept_wall_ns = 0;
        bool operator==(const Entry&) const = default;
    };
    std::string folder;
    std::vector<Entry> entries;
    std::string last_step;  // FileStepNow::last_elsewhere: a step that passed whole leaves no entry
};

// Waits for any living editor file step in `folder` without holding a lock that blocks saves, then records `snapshot`.
// Fails immediately when an open step was left by a dead process (naming it and how to take it back), or after `wait_ms`.
[[nodiscard]] bool begin_project_read(std::string_view folder, FileStepSnapshot& snapshot, std::string& error, std::int64_t wait_ms = 30'000);

// Checks whether an editor file step is open, was left open by a dead process, or ran since `snapshot` was taken.
// Returns true when no step ran; false populates sorted `changed` document/file names, `error` and optional `dead_step`.
[[nodiscard]] bool end_project_read(const FileStepSnapshot& snapshot, std::vector<std::string>& changed, std::string& error, bool* dead_step = nullptr);

class Project {
public:
    [[nodiscard]] static bool create(std::string_view folder, std::string_view name, std::string& error);  // the folder layout plus an empty main scene
    // Refuses a project.json whose document paths leave the project, naming the entry.
    [[nodiscard]] bool open(std::string_view folder, std::string& error);
    // The same on a root a holder already shares (the bound project of the script services), so no second instance is made.
    [[nodiscard]] bool open(std::shared_ptr<const platform::ResolvedRoot> root, std::string& error);
    // Under the project lock (ProjectLock) from reading the carried members to the write; another writer refuses it naming that writer.
    [[nodiscard]] bool save(std::string& error) const;
    // The same; `holder`, when another writer holds the lock: its note, and nothing is written (a caller that must not wait queues the save).
    [[nodiscard]] bool save(std::string& error, std::string& holder) const;
    // The folder as opened: display and messages only; a path below it goes through resolved_root().
    // project.json as save() writes it (a build's shipped copy writes it elsewhere).
    [[nodiscard]] std::string text() const;
    [[nodiscard]] std::string_view folder() const noexcept JAGE_LIFETIMEBOUND { return folder_; }
    [[nodiscard]] std::string_view name() const noexcept JAGE_LIFETIMEBOUND { return name_; }
    void set_name(std::string_view name) { name_ = std::string(name); }
    // What a person reads for the project: settings.player.product_name, else the name, which is the code's.
    [[nodiscard]] std::string title() const;
    // project.json "id": the project's identity a build folder's marker names, the same after a move or a copy; empty before one is given.
    [[nodiscard]] std::string_view id() const noexcept JAGE_LIFETIMEBOUND;
    // Writes an id into project.json under the project lock when it has none, or a new one with `fresh` (a project made from a template).
    [[nodiscard]] bool give_id(std::string& error, bool fresh = false);
    // project.json "release_key": the public half of the project's own release key (manual 28); empty before the first release build.
    [[nodiscard]] std::string_view release_key() const noexcept JAGE_LIFETIMEBOUND;
    // Writes it as give_id does; where another writer gave the project one meanwhile, that one stays and release_key() answers it.
    [[nodiscard]] bool give_release_key(std::string_view public_hex, std::string& error);
    // project.json "engine": the engine the project is pinned to (manual 28); `present` false without one.
    [[nodiscard]] const core::EnginePin& engine() const noexcept JAGE_LIFETIMEBOUND { return engine_; }
    // Writes the pin as give_id does and raises an older format version to this engine's.
    [[nodiscard]] bool pin_engine(const core::EnginePin& pin, std::string& error);
    // Whether project.json on disk names an engine that does not open the project, as `why` says: another engine took it meanwhile, and
    // no save of this one writes the file then (JAGE_ENGINE_PIN=ignore lifts it as for an open).
    [[nodiscard]] bool names_other_engine(std::string& why) const;
    // The project folder and its cache/ (its own root; manual 28), resolved on first use; null before open or create.
    [[nodiscard]] std::shared_ptr<const platform::ResolvedRoot> resolved_root() const noexcept { return root_; }
    [[nodiscard]] std::shared_ptr<const platform::ResolvedRoot> cache_root() const noexcept { return cache_; }
    // A path below cache/, checked by cache_root(); cache/ itself is made through the project root when it is missing.
    [[nodiscard]] bool cache_file(std::string_view relative, std::string& full, std::string& error) const;
    [[nodiscard]] const ProjectDrives& drives() const noexcept JAGE_LIFETIMEBOUND { return drives_; }  // as open found them; cache_file refuses while one is not there
    // True with the target when cache/ is a link that resolves outside the project (allowed, warned once at open).
    [[nodiscard]] bool cache_outside(std::string& target) const;
    // The documents of project.json; a built game's sealed parts (manual 28, "Sealed parts") answer document() and document_by_path() besides.
    [[nodiscard]] const std::vector<DocumentEntry>& documents() const noexcept JAGE_LIFETIMEBOUND { return documents_; }
    [[nodiscard]] std::vector<DocumentEntry>& documents() noexcept JAGE_LIFETIMEBOUND { return documents_; }
    [[nodiscard]] const DocumentEntry* document(std::string_view name) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const DocumentEntry* document_by_path(std::string_view path) const noexcept JAGE_LIFETIMEBOUND;
    // False, with the reason in `error` when given, for a name document_name_ok refuses.
    [[nodiscard]] bool add_document(std::string_view name, std::string_view kind, bool boot = false, bool persistent = false, std::string* error = nullptr, std::string_view explicit_path = {});
    bool remove_document(std::string_view name);
    // The folder of a document relative to the project, folded: scenes/<name>, prefabs/<name>, <world path>/chunks/<key> for "<world>/<key>"; no disk.
    [[nodiscard]] bool scene_relative(std::string_view name, std::string& relative, std::string& error) const;
    // The document's folder, or a fixed child of it, checked below the project root now.
    [[nodiscard]] bool scene_path(std::string_view name, std::string_view child, std::string& full, std::string& error, platform::FolderItself itself = platform::FolderItself::Allowed) const;
    [[nodiscard]] bool document_path(const DocumentEntry& e, std::string_view child, std::string& full, std::string& error) const;
    // A child of a folder this project's root gave out (scene_path, document_path), checked by the root at this call.
    [[nodiscard]] bool below(std::string_view folder, std::string_view child, std::string& full, std::string& error) const;
    // A document folder given as such a full path, read through the bounded Document form; `read` as Document::load's.
    [[nodiscard]] bool load_folder(std::string_view folder, Document& doc, std::vector<Issue>& issues, std::string& error, const FolderTexts* read = nullptr) const;
    // A document by name, read and written through the bounded Document forms.
    [[nodiscard]] bool load_document(std::string_view name, Document& doc, std::vector<Issue>& issues, std::string& error) const;
    [[nodiscard]] bool load_document(std::string_view name, Document& doc, std::vector<Issue>& issues, std::string& error, const std::function<void(std::size_t, std::size_t)>& step) const;
    [[nodiscard]] bool save_document(std::string_view name, const Document& doc, std::vector<Issue>& issues, std::string& error, bool durable = true, FileHashes* written = nullptr) const;
    // A scene, a world (its always-loaded set) or a chunk "<world>/<key>" of a registered world: what a scene flow loads.
    [[nodiscard]] bool loadable(std::string_view name) const noexcept;
    [[nodiscard]] const DocumentEntry* world_of_chunk(std::string_view name, std::string_view& key) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] core::json::Value& settings() noexcept JAGE_LIFETIMEBOUND { return settings_; }
    [[nodiscard]] const core::json::Value& settings() const noexcept JAGE_LIFETIMEBOUND { return settings_; }
    [[nodiscard]] const core::json::Value& stores() const noexcept JAGE_LIFETIMEBOUND { return stores_; }
    [[nodiscard]] const std::vector<Profile>& profiles() const noexcept JAGE_LIFETIMEBOUND { return profiles_; }
    [[nodiscard]] std::vector<Profile>& profiles() noexcept JAGE_LIFETIMEBOUND { return profiles_; }
    // One text for each key of project.json that no reader takes, with its path and the nearest known key (manual 11, "Unknown keys").
    [[nodiscard]] std::vector<std::string> unknown_keys() const;

private:
    void set_folder(std::string_view folder);
    [[nodiscard]] bool read_project(std::string& error);
    void take_drives();
    struct Sealed;
    // The entry a sealed part names, its parts read again when the mount grew; null without one.
    [[nodiscard]] const DocumentEntry* sealed_document(std::string_view name, std::string_view path) const noexcept;
    std::shared_ptr<Sealed> sealed_;  // a built game's only
    [[nodiscard]] bool write_project(std::string& error) const;
    [[nodiscard]] bool change_file(std::string_view what, const std::function<bool(core::json::Value& project, bool& changed)>& change, std::string& error);
    std::string folder_, name_;
    std::shared_ptr<const platform::ResolvedRoot> root_, cache_;
    ProjectDrives drives_;
    std::vector<DocumentEntry> documents_;
    core::json::Value settings_;
    // the members of core::kCarriedProjectMembers as the project was opened, in that order
    std::vector<core::json::Value> carried_;
    core::EnginePin engine_;
    core::json::Value stores_;
    std::vector<Profile> profiles_;
    std::vector<core::UnknownKey> unknown_structure_;
};

}  // namespace jage::scene
