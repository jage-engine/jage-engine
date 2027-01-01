// source: own, manual 10 "A set that is being written"
#include "set_writes.hpp"

#include <algorithm>
#include <iterator>

#include "jage/core/profiler.hpp"

namespace jage::assets {
namespace {
void merge(std::vector<std::string>& to, const std::vector<std::string>& from) {
    to.insert(to.end(), from.begin(), from.end());
    std::ranges::sort(to);
    to.erase(std::unique(to.begin(), to.end()), to.end());
}
}  // namespace

void SetWrites::note_locked(const std::string& path, const platform::FileInfo& f, bool moved, std::int64_t now) {
    const auto [at, added] = files_.try_emplace(path);
    File& file = at->second;
    if (added || !file.same(f)) file = {f.size, f.modified_ns, f.changed_ns, now, file.first, file.moved};
    if (moved && !file.moved) file.first = now;
    file.moved = moved;
}

void SetWrites::took(std::span<const std::string> files) {
    const std::lock_guard lock(mutex_);
    for (const std::string& path : files) if (const auto at = files_.find(path); at != files_.end()) at->second.moved = false;
}

// Whether the program has ended with the sets of `g`; the longest pause between two of their files is kept for the next time.
bool SetWrites::whole_locked(const Group& g, std::int64_t now) {
    std::vector<std::int64_t> times, firsts;
    bool all = true;
    const auto add = [&](const std::string& path, bool map) {
        const auto at = files_.find(path);
        const bool moved = at != files_.end() && at->second.moved;
        if (moved) { times.push_back(at->second.since); firsts.push_back(at->second.first); }
        all = all && (moved || !map);
    };
    for (const std::string& path : g.maps) add(path, true);
    for (const std::string& path : g.sets) add(path, false);
    if (times.empty()) return true;
    std::ranges::sort(times);
    const auto [begun, joined] = std::ranges::minmax(firsts);
    std::int64_t longest = 0, before = 0, last = 0;
    for (std::size_t i = 1; i < times.size(); ++i) longest = std::max(longest, times[i] - times[i - 1]);
    for (const std::string& path : g.sets) if (const auto at = pauses_.find(path); at != pauses_.end()) before = std::max(before, at->second);
    for (const std::string& path : g.sets) if (const auto at = lasts_.find(path); at != lasts_.end()) last = std::max(last, at->second);
    const bool still = now - times.back() >= (all ? kStill : std::max(kPause, 2 * std::max(longest, before)));
    // a program that saves one map again and again never pauses: no longer than twice what its last write of the whole set took
    const bool enough = last != 0 && now - joined >= 2 * last && now > times.back();
    if (!still && !enough) return false;
    for (const std::string& path : g.sets) {
        pauses_[path] = longest;
        if (all && joined > begun) lasts_[path] = joined - begun;
    }
    return true;
}

SetWrites::Look SetWrites::look(std::span<const Set> sets, const std::map<std::string, platform::FileInfo, std::less<>>& seen, std::int64_t now) {
    JAGE_PROFILE_ZONE("texture-sets.look", "assets");
    Look out;
    const std::lock_guard lock(mutex_);
    std::vector<Group> groups;
    std::map<std::string, File, std::less<>> known;
    std::swap(known, files_);
    for (const Set& s : sets) {
        Group mine{{s.path}, s.maps};
        for (const auto* paths : {&mine.sets, &mine.maps}) for (const std::string& path : *paths) {
            if (const auto was = known.find(path); was != known.end()) files_.insert(known.extract(was));
            if (const auto f = seen.find(path); f != seen.end()) note_locked(path, f->second, std::ranges::find(s.moved, path) != s.moved.end(), now);
        }
        // one written file in two sets makes one of them
        for (auto g = groups.begin(); g != groups.end();) {
            const bool shared = std::ranges::any_of(s.moved, [&](const std::string& path) { return std::ranges::binary_search(g->maps, path) || std::ranges::binary_search(g->sets, path); });
            if (!shared) { ++g; continue; }
            merge(mine.sets, g->sets);
            merge(mine.maps, g->maps);
            g = groups.erase(g);
        }
        merge(mine.maps, {});
        groups.push_back(std::move(mine));
    }
    groups_.clear();
    for (Group& g : groups) {
        std::vector<std::string> moved;
        for (const auto* paths : {&g.maps, &g.sets}) for (const std::string& path : *paths) if (const auto at = files_.find(path); at != files_.end() && at->second.moved) moved.push_back(path);
        if (whole_locked(g, now)) {
            merge(moved, g.sets);
            out.whole.push_back(std::move(moved));
        } else {
            out.waits.insert(std::make_move_iterator(moved.begin()), std::make_move_iterator(moved.end()));
            groups_.push_back(std::move(g));
        }
    }
    waiting_.store(!groups_.empty(), std::memory_order_release);
    core::counter("texture-sets-written", "assets", static_cast<std::int64_t>(groups_.size()));
    return out;
}

std::vector<std::string> SetWrites::due(std::int64_t now, Stat stat, void* of) {
    std::vector<std::string> paths;
    {
        const std::lock_guard lock(mutex_);
        for (const Group& g : groups_) { merge(paths, g.maps); merge(paths, g.sets); }
    }
    std::vector<std::pair<std::string, platform::FileInfo>> read;  // without the lock: a slow drive holds up no walk
    for (const std::string& path : paths) if (platform::FileInfo f; stat(path, of, f)) read.emplace_back(path, f);
    const std::lock_guard lock(mutex_);
    for (const auto& [path, f] : read) if (const auto at = files_.find(path); at != files_.end()) note_locked(path, f, at->second.moved || !at->second.same(f), now);
    bool whole = false;
    for (const Group& g : groups_) whole = whole_locked(g, now) || whole;
    return whole ? paths : std::vector<std::string>{};
}

}  // namespace jage::assets
