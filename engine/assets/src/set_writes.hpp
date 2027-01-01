#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/file.hpp"

// Texture sets that another program is writing: which of their files changed, since when each stands still, and whether the last one is there
// (manual 10, "A set that is being written").
namespace jage::assets {

class SetWrites {
public:
    struct Set {
        std::string path;                // the set file
        std::vector<std::string> maps;   // the files it names
        std::vector<std::string> moved;  // of all of these, those the index knows otherwise
    };
    struct Look {
        std::set<std::string, std::less<>> waits;     // moved files of sets that are still being written
        std::vector<std::vector<std::string>> whole;  // the moved files and the set files of those that are not: taken over together
    };
    // Every picture of the set is new and the last one stands still for this long, then nothing else is waited for.
    static constexpr std::int64_t kStill = 250'000'000;
    // A program that writes only some of them has ended after this pause, or after twice its longest one where that is more.
    static constexpr std::int64_t kPause = 1'000'000'000;

    // Any thread. `sets`: those of the index with a moved file. `seen`: what the walk saw of their files.
    [[nodiscard]] Look look(std::span<const Set> sets, const std::map<std::string, platform::FileInfo, std::less<>>& seen, std::int64_t now);
    // Any thread, beside the frame: the files of the sets that wait, read by `stat`; all of them come back once one set no longer does.
    using Stat = bool (*)(const std::string& path, void* of, platform::FileInfo& out);
    [[nodiscard]] std::vector<std::string> due(std::int64_t now, Stat stat, void* of);
    // Any thread: the walk took these files over, so what changes from here on is another write.
    void took(std::span<const std::string> files);
    [[nodiscard]] bool any() const noexcept { return waiting_.load(std::memory_order_acquire); }

private:
    struct File {
        std::uint64_t size = 0;
        std::int64_t modified_ns = 0, changed_ns = 0, since = 0;
        std::int64_t first = 0;  // its first change in this write
        bool moved = false;
        [[nodiscard]] bool same(const platform::FileInfo& f) const noexcept { return size == f.size && modified_ns == f.modified_ns && changed_ns == f.changed_ns; }
    };
    struct Group { std::vector<std::string> sets, maps; };  // sets that share a moved file are written together
    void note_locked(const std::string& path, const platform::FileInfo& f, bool moved, std::int64_t now);
    [[nodiscard]] bool whole_locked(const Group& g, std::int64_t now);

    mutable std::mutex mutex_;
    std::map<std::string, File, std::less<>> files_;
    std::vector<Group> groups_;
    std::map<std::string, std::int64_t, std::less<>> pauses_;  // by set file: the longest pause of its last write
    std::map<std::string, std::int64_t, std::less<>> lasts_;   // by set file: from the first to the last map of its last write that changed them all
    std::atomic<bool> waiting_{false};
};

}  // namespace jage::assets
