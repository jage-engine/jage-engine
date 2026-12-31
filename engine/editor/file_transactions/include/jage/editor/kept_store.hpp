#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// What an edit replaced: cache/recovery/kept of a project, one folder per entry (manual 14, "File transactions").
namespace jage::editor {

struct KeptEntry {
    std::string id, document, what;  // document: what it belongs to, a scene's name or "files"
    std::int64_t kept_wall_ns = 0;
    std::uint64_t bytes = 0;
};

// An entry holds state.json and what its maker puts beside it: files/<path below the project>, a scene's document/.
class KeptStore {
public:
    static constexpr std::string_view kFolder = "recovery/kept";  // below the project's cache
    // The one cleaning rule: the newest entries stay, up to this number and this size together; the newest one stays at any size.
    static constexpr std::size_t kNewest = 200;
    // A tenth of the volume's free space when that is less.
    static constexpr std::uint64_t kNewestBytes = std::uint64_t{10} << 30;

    explicit KeptStore(std::string folder);
    [[nodiscard]] const std::string& folder() const noexcept { return folder_; }
    [[nodiscard]] std::string path(std::string_view id) const;
    // A new entry; cleans the oldest ones when it succeeds.
    [[nodiscard]] bool make(std::string_view document, std::string_view what, std::string& id, std::string& error) const;
    // The newest first; `whole` false: the folder cannot be read to its end, and entries are missing.
    [[nodiscard]] std::vector<KeptEntry> list(bool* whole = nullptr) const;
    // Removes what is past the rule, never an entry a living process holds, one whose run has not ended or one that could not be restored; nothing while the folder is not read whole.
    void clean() const;
    // An entry an undo step points at stays until every hold on it is gone or its process has ended.
    void hold(std::string_view id) const;
    void release(std::string_view id) const;
    [[nodiscard]] std::uint64_t held_bytes() const;  // of the entries a living process holds, whatever the rule says
    // A file named like the entry in open/ or stuck/. A run begins with its mark and ends with the mark's removal, which needs no space.
    enum class Mark : std::uint8_t { Open, Stuck };  // Stuck: a run that could not be taken back whole
    [[nodiscard]] bool mark(std::string_view id, Mark as) const;
    bool unmark(std::string_view id) const;  // false when a mark may still be there: it cannot be removed, or the disk is gone
    [[nodiscard]] std::vector<std::string> marked(Mark as, bool* whole = nullptr) const;  // `whole` false: marks are missing
    [[nodiscard]] bool left_open() const;  // a run has not ended, or the marks cannot be read to their end
    static void forget_process();  // tests: what this process holds and its owner lock go, as when it is killed
    // What the entry says about itself once its maker has filled it.
    void describe(std::string_view id, std::string_view what, std::uint64_t bytes) const;
    // The lock of this process in the store, held until its last user goes.
    [[nodiscard]] std::string owner() const;
    [[nodiscard]] bool alive(std::string_view owner) const;

private:
    struct Owner;
    std::string folder_;
    std::shared_ptr<Owner> owner_;
    void clean_store(std::string_view creating) const;
};

}  // namespace jage::editor
