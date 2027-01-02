#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "jage/editor/kept_store.hpp"

namespace jage::editor {

// What a crash or a kill left of one earlier session: when it was last written, how many edits, one line for the recovery question.
struct Recoverable {
    std::int64_t saved_wall_ns = 0;
    std::uint64_t edits = 0;
    std::string what;
};

// Work that is not an open document and still counts as unsaved (manual 14, "Unsaved work"): the unsaved mark asks count(), the closing
// question lists describe(), Save and Don't Save reach save() and discard(). Registered with Session::add_unsaved_work.
class UnsavedWork {
public:
    virtual ~UnsavedWork() = default;
    [[nodiscard]] virtual std::string_view kind() const noexcept = 0;  // "terrain"; one registration per kind
    // A `scope` is the scene or streamed world a save or a close concerns, with everything below its name; empty for the whole project.
    [[nodiscard]] virtual std::size_t count(std::string_view scope) const = 0;       // unsaved items, 0: nothing unsaved
    [[nodiscard]] virtual std::string describe(std::string_view scope) const = 0;    // "terrain of 4 chunks in island"
    // a save of the scope, after its documents are written, also with nothing unsaved; never the autosave
    [[nodiscard]] virtual bool save(std::string_view scope, std::string& error) = 0;
    // The files back byte for byte. Without `overwrite_outside` a file of changed_outside() makes it change nothing and fail with the names.
    [[nodiscard]] virtual bool discard(std::string_view scope, bool overwrite_outside, std::string& error) = 0;
    // Whether discard can do its whole work; every kind is asked before the first one discards.
    [[nodiscard]] virtual bool check_discard([[maybe_unused]] std::string_view scope, [[maybe_unused]] bool overwrite_outside, [[maybe_unused]] std::string& error) const { return true; }
    [[nodiscard]] virtual std::vector<std::string> changed_outside([[maybe_unused]] std::string_view scope) const { return {}; }  // files another program changed since this kind's last write
    [[nodiscard]] virtual std::vector<Recoverable> recoverable() const { return {}; }           // of sessions whose process is gone
    [[nodiscard]] virtual std::vector<std::string> left_changed_outside() const { return {}; }  // files of these, changed since
    // keep: the found work stays, still unsaved; else the last saved state comes back. `overwrite_outside` as in discard.
    [[nodiscard]] virtual bool recover([[maybe_unused]] bool keep, [[maybe_unused]] bool overwrite_outside, [[maybe_unused]] std::string& error) { return true; }
    // Waits for writes still on their way to disk for `scope` (empty: all worlds). A build asks before its save and after it; false holds it.
    [[nodiscard]] virtual bool settle([[maybe_unused]] std::string_view scope, [[maybe_unused]] std::string& error, [[maybe_unused]] bool retry_failed = true) { return true; }
    // Pending writes in `scope` blocked by another program editing the same files on disk.
    [[nodiscard]] virtual std::vector<std::string> pending_outside([[maybe_unused]] std::string_view scope) const { return {}; }
    // Saves `scope`, keeping foreign on-disk versions before writing pending strokes over them.
    [[nodiscard]] virtual bool save_over_outside([[maybe_unused]] std::string_view scope, [[maybe_unused]] std::string& error) { return save(scope, error); }
    virtual void files_turned() {}  // a kept version brought files of the project back: what stands open over them is read again
};

// One find of Session::recoverable: "documents" or a registered kind.
struct FoundWork {
    std::string kind;
    Recoverable item;
};
struct UnsavedLook { std::vector<FoundWork> found; std::vector<KeptEntry> kept; };  // and the kept versions

enum class UnsavedScope : std::uint8_t { Project, World, Scene };  // what closes: everything, the streamed world, one scene
enum class UnsavedAnswer : std::uint8_t { Save, Discard, Cancel };
enum class RecoverAnswer : std::uint8_t { Keep, Restore, Later };
enum class ReloadAnswer : std::uint8_t { Reload, KeepMine, Later };
// How a command closes: without a question when `discard` is set; `overwrite` also replaces files another program changed.
struct Closing {
    bool discard = false, overwrite = false;
    UnsavedAnswer answer = UnsavedAnswer::Save;  // what was decided when there was something unsaved
    std::map<std::string, std::uint64_t> given_up = {};  // documents whose open version is kept already, by the edits they had then
};
// A file's hash with the size and time it had: an unchanged file is not read again.
struct SeenFile {
    std::uint64_t size = 0, hash = 0;
    std::int64_t modified_ns = 0;
};

inline constexpr std::string_view kUnsavedCancelled = "cancelled: the unsaved changes stay open";  // settle_unsaved's error after Cancel

struct SessionRecovery;  // this session's folder of autosave copies and its lock (unsaved_work.cpp)
struct SessionRecoveryDelete { void operator()(SessionRecovery* r) const noexcept; };

}  // namespace jage::editor
