#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/content_hash.hpp"
#include "jage/editor/file_transaction.hpp"

namespace jage::scene { struct Command; }

namespace jage::editor {

class Session;

struct GuardedWrite {
    std::string path;                          // project-relative path
    std::string bytes;                         // new content (unused when remove is true)
    std::optional<core::ContentHash> read_as;  // absent: must not exist; present: must match disk
    bool remove = false;
};

struct GuardedOptions {
    bool undoable = false;     // true: register as an undo step via Session::apply_files
    bool passing = false;      // true (when !undoable): drop the kept entry once applied
    bool replaces = false;     // FilePlan::replaces
    bool allow_play = false;   // allow while play mode runs (still checks drive_away)
    bool scan_assets = false;  // attach scanned_state(s, plan)
    std::string new_folder;    // project-relative folder for make_new_folder when non-empty
    std::vector<std::shared_ptr<FileParticipant>> participants;
    const scene::Command* command = nullptr;
    std::shared_ptr<FileTransaction>* transaction = nullptr;  // out handle when !undoable
    std::string* kept_id = nullptr;                           // out kept entry id when !passing
};

// Reads a project-relative file and computes its ContentHash for write_guarded_file; absent returns true with empty bytes and nullopt hash.
[[nodiscard]] bool read_guarded_file(const Session& s, std::string_view relative, std::string& bytes, std::optional<core::ContentHash>& hash, std::string& error);

// Writes or removes project files through one FileTransaction: refuses unexpected existing files or external edits since read_as.
[[nodiscard]] bool write_guarded_files(Session& s, std::string title, std::vector<GuardedWrite> writes, std::string& error, const GuardedOptions& options = {});
[[nodiscard]] bool write_guarded_file(Session& s, std::string title, std::string path, std::string bytes, std::optional<core::ContentHash> read_as, std::string& error, const GuardedOptions& options = {});
[[nodiscard]] bool write_guarded_file(Session& s, std::string title, std::string path, std::span<const std::uint8_t> bytes, std::optional<core::ContentHash> read_as, std::string& error, const GuardedOptions& options = {});

// Writes a path inside the open project through write_guarded_file, or strictly outside the project through write_project_output.
[[nodiscard]] bool write_guarded_output(Session& s, std::string title, std::string_view value, std::span<const std::uint8_t> bytes, std::string& out_file, std::string& error, bool allow_replace = false);
[[nodiscard]] bool write_guarded_output(Session& s, std::string title, std::string_view value, std::string_view text, std::string& out_file, std::string& error, bool allow_replace = false);

// Temporary directory under the project's cache/ that removes itself on destruction (for staging external writers before FileTransaction).
class CacheStageFolder {
public:
    CacheStageFolder() = default;
    ~CacheStageFolder();
    CacheStageFolder(const CacheStageFolder&) = delete;
    CacheStageFolder& operator=(const CacheStageFolder&) = delete;
    [[nodiscard]] bool open(const Session& s, std::string_view prefix, std::string& error);
    [[nodiscard]] const std::string& path() const noexcept { return path_; }

private:
    std::string path_;
};

// Takes back what an earlier session left half way in the project at `folder`, before the project is opened.
[[nodiscard]] std::vector<FileTransaction::Recovered> recover_files(std::string_view folder);
// The log's lines about it and the window's notice.
// `opens`: told before its project is the session's, and whether it becomes that: the scene's opening asks then about a step that can be given up.
void tell_recovery(Session& s, const std::vector<FileTransaction::Recovered>& recovered, std::optional<bool> opens = {});

}  // namespace jage::editor
