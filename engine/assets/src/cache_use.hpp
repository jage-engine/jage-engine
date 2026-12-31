#pragma once
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/core/sha256.hpp"

// What the sessions of a project use of its derivation cache, a list per session beside the entries (manual 10, "What a project uses").
namespace jage::assets::detail {

struct KeyHash {
    [[nodiscard]] std::size_t operator()(const core::Sha256& k) const noexcept {
        std::size_t h = 0;
        std::memcpy(&h, k.bytes.data(), sizeof h);
        return h;
    }
};
using UsedKeys = std::unordered_map<core::Sha256, std::uint64_t, KeyHash>;  // an entry and its bytes
using UsedEntry = std::pair<core::Sha256, std::uint64_t>;

inline constexpr std::string_view kUseFolder = ".used";
inline constexpr std::size_t kKeptSessions = 3;                                     // of one kind
inline constexpr std::int64_t kSessionAgeNs = 30ll * 24 * 3600 * 1'000'000'000;     // before the newest session of the cache
inline constexpr std::int64_t kWriteEveryNs = 2'000'000'000;
inline constexpr std::uint64_t kDiskFloor = std::uint64_t{2} << 30;

[[nodiscard]] bool parse_key(std::string_view hex, core::Sha256& out) noexcept;

// What the lists of a cache folder name.
struct UseReading {
    UsedKeys keys;
    std::int64_t spare_since_ns = std::numeric_limits<std::int64_t>::max();  // entries with a file time from here on may be used without a line
    bool failed = false;  // the folder or a list in it does not read, so nobody knows what is used
};
// The lists that count, the newest of each kind; the others are removed with `clean`.
void read_uses(const std::string& dir, UseReading& out, bool clean);
// One list's text into `keys`; false when a line of it is cut, foreign or missing.
[[nodiscard]] bool parse_use(std::string_view text, UsedKeys& keys);

// Entries an eviction threw away, so that a start can say which of what it made it had before.
void note_thrown(const std::string& dir, std::string_view lines);
[[nodiscard]] std::unordered_set<core::Sha256, KeyHash> read_thrown(const std::string& dir);

// What the sessions of this process on a folder hear of it.
bool note_used(const std::string& folder_key, const core::Sha256& key, std::uint64_t size);  // true: a session had not used it and its list does not name it yet
void note_missed(const std::string& folder_key, const core::Sha256& key);  // asked for and not there
void note_made(const std::string& folder_key, const core::Sha256& key);
void add_session_uses(const std::string& folder_key, UsedKeys& out);      // what they used, in a list or not yet
void write_pending(const std::string& folder_key);                        // their lists name all of it when this returns

// After a pass that left more than the limit because it is used, the size below which the next pass finds nothing either.
[[nodiscard]] std::uint64_t settled(const std::string& folder_key);
void settle(const std::string& folder_key, std::uint64_t bytes);

// A clearing took the lists and every entry but `kept` (hex keys).
void forget_uses(const std::string& dir, const std::string& folder_key, const std::set<std::string>& kept);

}  // namespace jage::assets::detail
