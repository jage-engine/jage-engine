#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/content_hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/unsaved_work.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/terrain/edit.hpp"
#include "jage/terrain/files_behind.hpp"
#include "writes_behind.hpp"

// Unsaved terrain strokes and their write-behind queue (manual 42, "Unsaved terrain" and "Writes behind the frame").
namespace jage::editor {

// A `scope` is a world, a document of one, or empty for every world.
class TerrainUnsaved {
public:
    struct State {
        bool present = false;
        core::Sha256 hash{};  // zero for an absent file
        [[nodiscard]] bool operator==(const State&) const = default;
    };
    struct Entry {
        std::string path;                 // below the project
        std::vector<std::string> worlds;  // whose edits wrote it; a layer table may belong to several
        std::string copy;                 // full path of the kept file, empty when the file was absent
        State original, last, next;       // at the last save; before and after the last write
        std::string back;                 // full path of `last` while the last write may be cut off, empty when absent or the original
        bool outside = false;             // another program changed it between two strokes
        bool latest = false;              // the last write touched it
        bool copy_written = true;         // false while the kept copy of a pending write is not yet on disk
    };
    struct Left { std::int64_t wall_ns = 0; std::uint64_t edits = 0; std::string what; };
    struct Restored { std::string path; std::uint64_t before = 0, after = 0; };
    enum class UndoPending : std::uint8_t { AlreadyOnDisk, Cancelled, Error };

    // Finds what processes that are gone left below the project's cache and holds it, so one editor offers it.
    explicit TerrainUnsaved(const scene::Project& project);
    ~TerrainUnsaved();
    TerrainUnsaved(const TerrainUnsaved&) = delete;
    TerrainUnsaved& operator=(const TerrainUnsaved&) = delete;

    // Writes an edit: with `late` copies, record and files run on a background job while terrain readers see the new bytes.
    [[nodiscard]] bool write(std::string_view world, const terrain::StrokeEdit& edit, bool after, std::string& error, bool late = false, std::uint64_t* out_step = nullptr);
    // The same write in the parts that let it run beside the frame, called in this order: `prepare` and `put` from any thread, the others from
    // the session's. `prepare` waits for the earlier writes of the edit's chunks; a write that fails leaves every file as it was.
    class Write;
    [[nodiscard]] bool prepare(std::string_view world, const terrain::StrokeEdit& edit, bool after, Write& out, std::string& error) const;
    [[nodiscard]] bool begin_write(Write& w, std::string& error);
    [[nodiscard]] static bool put(Write& w, std::string& error);
    void end_write(Write& w, bool ok);
    // Takes a waiting or failed pending step out of the queue on undo without touching disk.
    [[nodiscard]] UndoPending undo_pending(std::uint64_t step_id, std::string& error);

    std::function<bool(std::string& error)> before_kept;   // tests: asked before Kept::put writes copies and record
    std::function<bool(std::string& error)> before_files;  // tests: asked before FileWrites::commit replaces files
    std::function<bool(std::span<const std::string> paths, std::string& error)> before_files_paths;
    bool behind = false;  // set while a drag or region apply runs in the window

    [[nodiscard]] bool settle(std::string_view scope, std::string& error, bool retry_failed = true) const { return writes_.settle(scope, error, retry_failed); }
    [[nodiscard]] bool settle(std::string& error) const { return settle({}, error); }
    [[nodiscard]] bool has_failures() const noexcept { return writes_.has_failures(); }
    [[nodiscard]] bool idle(std::string_view scope = {}) const { return writes_.idle(scope); }
    [[nodiscard]] bool failed_chunk(std::string_view chunk_dir_full, std::string& reason) const;
    [[nodiscard]] std::vector<WritesBehind::Failure> failures(std::string_view scope = {}) const { return writes_.failures(scope); }
    [[nodiscard]] std::vector<std::string> pending_outside(std::string_view scope = {}) const;

    // Retries failed writes for `scope`; with `overwrite_outside` keeps foreign files via FileTransaction before writing.
    [[nodiscard]] bool retry(std::string_view scope, const FileTransactionHost& host, bool overwrite_outside, std::string& error);
    // Saves pending/failed stroke files as copies in `folder` (or a KeptStore entry when `folder` is empty).
    [[nodiscard]] bool save_pending_copies(std::string_view scope, const FileTransactionHost& host, std::string_view folder,
                                           std::string& out_id, std::string& out_folder, std::vector<std::string>& out_files, std::string& error);

    [[nodiscard]] std::size_t count(std::string_view scope = {}) const;
    [[nodiscard]] std::string describe(std::string_view scope = {}) const;
    [[nodiscard]] std::vector<std::string> changed_outside(std::string_view scope = {}) const;
    [[nodiscard]] bool save(std::string_view scope, std::string& error, const FileTransactionHost* host = nullptr, bool overwrite_outside = false);
    [[nodiscard]] bool check_discard(std::string_view scope, bool overwrite_outside, std::string& error) const;
    [[nodiscard]] bool discard(std::string_view scope, const FileTransactionHost& host, bool overwrite_outside, std::string& error);

    [[nodiscard]] std::vector<Left> recoverable() const;
    [[nodiscard]] std::vector<std::string> left_changed_outside() const;
    [[nodiscard]] bool recover(bool keep, const FileTransactionHost& host, bool overwrite_outside, std::string& error);
    [[nodiscard]] std::vector<Restored> take_restored() { return std::exchange(restored_, {}); }
    [[nodiscard]] std::string take_kept() { return std::exchange(kept_, {}); }

private:
    using Entries = std::map<std::string, Entry>;
    struct Record {
        explicit Record(std::string p) : path(std::move(p)) {}
        std::mutex mutex;
        std::string path;
        std::unique_ptr<platform::AppendFile> file;
        bool has_whole = false;
        std::uint64_t max_edits = 0;
        std::uint32_t max_copies = 0;
        [[nodiscard]] bool rewrite(const std::string& text, std::uint64_t edits, std::uint32_t copies, std::string& error);
        [[nodiscard]] bool append_entries(std::int64_t wall_ns, std::uint64_t edits, std::uint32_t copies, const Entries& entries, std::string& error);
    };
    struct Set {
        std::string folder;
        std::unique_ptr<platform::FileLock> lock;
        std::shared_ptr<Record> record;
        std::int64_t wall_ns = 0;
        std::uint64_t edits = 0;
        std::uint32_t copies = 0;
        Entries entries;
    };
    struct Kept {
        std::vector<std::pair<std::string, std::shared_ptr<const std::vector<std::uint8_t>>>> copies;
        std::shared_ptr<Record> record;
        std::int64_t wall_ns = 0;
        std::uint64_t edits = 0;
        std::uint32_t copy_count = 0;
        Entries written;
        std::vector<std::string> spent;
        [[nodiscard]] bool put(std::string& error);
    };
    struct PrevEntry {
        std::string path;
        std::optional<Entry> before;
    };
    struct Pending {
        std::uint64_t id = 0;
        std::string world;
        terrain::FileWrites files;
        Kept kept;
        std::atomic<bool> kept_done{false};
        std::atomic<bool> committed{false};
        std::vector<PrevEntry> prev_entries;
        std::vector<std::string> new_copies;
    };
public:
    class Write {
        friend class TerrainUnsaved;
        std::shared_ptr<Pending> pending = std::make_shared<Pending>();
        std::vector<std::string> paths, chunks;                 // below the project, and the chunks they stand in
        std::vector<std::pair<State, State>> states;            // of each file, before and after
        std::function<bool(std::string&, bool&, std::vector<std::string>&)> run;
        std::uint64_t edits_before = 0;
        std::uint32_t copies_before = 0;
        bool had_record = false;
    };

private:
    struct Put {
        std::string path, copy;
        std::optional<core::ContentHash> now;
        std::uint64_t before = 0, after = 0;
    };

    [[nodiscard]] bool begin(std::string& error);
    [[nodiscard]] bool full_path(const std::string& relative, std::string& full, std::string& error) const;
    [[nodiscard]] bool state_of(const std::string& relative, State& out, std::vector<std::uint8_t>* bytes, std::string& error) const;
    static core::json::Value line_of(std::int64_t wall_ns, std::uint64_t edits, std::uint32_t copies, const Entries& entries, bool whole);
    [[nodiscard]] bool write_record(Set& set, std::string& error) const;
    [[nodiscard]] bool read_record(Set& set) const;
    [[nodiscard]] bool plan_write(std::string_view world, const terrain::StrokeEdit& edit, bool after, bool wait, Write& out, std::string& error) const;
    [[nodiscard]] bool note(Write& w, std::string& error);
    void prune_pending();
    [[nodiscard]] bool cross_scope_pending(std::string_view scope) const;
    [[nodiscard]] Entries covered(std::string_view scope) const;
    [[nodiscard]] bool outside(const Entry& e) const;
    [[nodiscard]] bool plan(const Entries& entries, std::vector<Put>& out, std::string& error) const;
    [[nodiscard]] bool allowed(const Entries& entries, std::string_view scope, bool overwrite_outside, std::string& error) const;
    [[nodiscard]] bool restore(const Entries& entries, const FileTransactionHost& host, const std::string& title, std::string& error);
    [[nodiscard]] bool remove_entries(const Entries& gone, std::string& error);
    [[nodiscard]] static bool drop(Set& set);
    [[nodiscard]] static std::string what(const Entries& entries);
    static void lay_over(Entries& older, const Entries& newer);
    [[nodiscard]] Entries left_entries() const;
    [[nodiscard]] bool finish_cut_write(Set& set, const Entries& newer, std::string& error) const;

    const scene::Project& project_;
    std::string root_, refused_;
    Set own_;
    std::vector<Set> left_;
    std::shared_ptr<std::mutex> commit_mutex_ = std::make_shared<std::mutex>();
    mutable WritesBehind writes_{"A terrain stroke is"};
    std::map<std::uint64_t, std::shared_ptr<Pending>> pending_;
    std::vector<Restored> restored_;
    std::string kept_;
};

void add_terrain_unsaved(Session& session);
TerrainUnsaved* terrain_unsaved(Session& session);

}  // namespace jage::editor
