#include <algorithm>
#include <atomic>
#include <charconv>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cache_use.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/http.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/core/version.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/open_folder.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/tls.hpp"

namespace jage::assets {
namespace {

constexpr std::string_view kCacheKeys[] = {"derivation_max_bytes"};
JAGE_SETTINGS_SECTION("cache", kCacheKeys);

std::string_view trim(std::string_view s JAGE_LIFETIMEBOUND) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

bool is_hex64(std::string_view s) noexcept {
    if (s.size() != 64) return false;
    for (const char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

http::Options options_for(const CacheServerClient& server) {
    const CacheServerClient defaults;
    http::Options o;
    o.bearer = server.token;
    o.tls_pin = server.tls_pin;
    o.timeout_ms = server.request_timeout_ms > 0 ? server.request_timeout_ms : defaults.request_timeout_ms;
    o.connect_timeout_ms = server.connect_timeout_ms > 0 ? server.connect_timeout_ms : defaults.connect_timeout_ms;
    return o;
}
http::Options options_for(const CacheServerClient& server, const RemoteLimits& limits, std::size_t upload) {
    http::Options o = options_for(server);
    o.deadline_ns = limits.total_ms > 0 ? platform::monotonic_ns() + static_cast<std::int64_t>(limits.total_ms) * 1000000 : http::small_answer_deadline(o.timeout_ms, upload);
    o.max_response_bytes = limits.max_bytes;
    o.stop = limits.stop;
    return o;
}
bool stopped(const RemoteLimits& limits) noexcept { return limits.stop != nullptr && limits.stop->load(std::memory_order_acquire); }

// "<keyword> <value>" with a space or a tab between
bool keyword_value(std::string_view line, std::string_view keyword, std::string_view& value) {
    if (line.size() <= keyword.size() || line.substr(0, keyword.size()) != keyword || (line[keyword.size()] != ' ' && line[keyword.size()] != '\t')) return false;
    value = trim(line.substr(keyword.size() + 1));
    return true;
}

// a whole number of at least 1, nothing else on the line
bool parse_milliseconds(std::string_view text, int& out) {
    int n = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
    if (ec != std::errc() || end != text.data() + text.size() || n < 1) return false;
    out = n;
    return true;
}

constexpr std::int64_t kServerRetryNs = 30LL * 1000000000LL;  // a server that failed is left alone this long

// Process-wide active holds keyed by normalised cache directory so separate DerivationCache instances in one process respect each other's pins.
struct ProcessHoldTable {
    struct Entry {
        std::uint32_t hold_all = 0;
        std::unordered_map<std::string, std::uint32_t> keys;
        std::set<std::string> lock_files;
        std::map<std::string, platform::FileLock*> locks;  // the open lock of each hold file, so a hard exit can close it before deleting
    };
    std::mutex mutex;
    std::unordered_map<std::string, Entry> by_dir;
    std::atomic<std::uint32_t> active_holds{0};
};

ProcessHoldTable& process_holds() {
    static auto* const table = new ProcessHoldTable;  // a session or hold of a static ends after the statics of functions
    return *table;
}

// Whether this process holds the whole cache: nobody evicts, and what it finds needs no new file time.
bool process_holds_whole(const std::string& dir_key) {
    ProcessHoldTable& table = process_holds();
    if (table.active_holds.load(std::memory_order_acquire) == 0) return false;
    const std::lock_guard<std::mutex> lock(table.mutex);
    const auto it = table.by_dir.find(dir_key);
    return it != table.by_dir.end() && it->second.hold_all > 0;
}

std::atomic<std::uint64_t> g_lock_seq{0};

std::string hold_dir_key(const std::string& dir) {
    const std::string norm = platform::normalize(dir);
    if (const std::string resolved = platform::resolved_path(norm); !resolved.empty()) return platform::normalize(resolved);
    // Resolve the nearest existing ancestor so holds created before cache/derived exists match after creation.
    std::string cur = norm;
    std::vector<std::string> tail;
    while (!cur.empty()) {
        const std::string_view parent = platform::parent_path(cur);
        if (parent.empty() || parent == cur) break;
        tail.emplace_back(platform::file_name(cur));
        cur = std::string(parent);
        if (const std::string resolved = platform::resolved_path(cur); !resolved.empty()) {
            std::string out = platform::normalize(resolved);
            for (auto it = tail.rbegin(); it != tail.rend(); ++it) out = platform::join(out, *it);
            return platform::normalize(out);
        }
    }
    return norm;
}

// What each cache folder did not take in this process, by hold_dir_key.
struct LostEntries {
    struct Folder { std::uint64_t entries = 0; bool said = false, said_closed = false; };
    std::mutex mutex;
    std::unordered_map<std::string, Folder> by_dir;
};

LostEntries& lost_by_folder() {
    static auto* const table = new LostEntries;
    return *table;
}

// What a folder on a disk under the floor holds, by hold_dir_key: every cache of the process on it takes its room from here.
struct FolderRooms {
    struct Room {
        std::uint64_t bytes = 0;
        std::int64_t listed_ns = 0;                    // 0: not yet
        std::map<std::string, std::uint64_t> coming;  // allowed and not recorded yet
    };
    std::mutex mutex;
    std::unordered_map<std::string, Room> by_dir;
};

FolderRooms& folder_rooms() {
    static auto* const table = new FolderRooms;
    return *table;
}

// Under the table's mutex. `list` reads the folder anew into `bytes`, this cache's total, when another cache wrote since or another process may have.
template <typename F>
void bring_up_to_date(FolderRooms::Room& room, const std::uint64_t& bytes, F&& list) {
    if (room.listed_ns != 0 && room.bytes == bytes && platform::monotonic_ns() - room.listed_ns <= detail::kWriteEveryNs) return;
    list();
    room.bytes = bytes;
    room.listed_ns = platform::monotonic_ns();
}

// `change`: bytes that came, or went (modulo 2^64). `hex` is recorded now, or does not come after all.
void tell_room(const std::string& dir_key, std::uint64_t change, const std::string& hex = {}) {
    FolderRooms& rooms = folder_rooms();
    const std::lock_guard<std::mutex> lock(rooms.mutex);
    const auto it = rooms.by_dir.find(dir_key);
    if (it == rooms.by_dir.end()) return;
    it->second.bytes += change;
    it->second.coming.erase(hex);
}

// A second try is for a clearing, which may move the folder away in between; a full disk, told in `full`, has none.
bool store_entry(const std::string& path, std::span<const std::uint8_t> bytes, std::string& full) {
    const std::string folder(platform::parent_path(path));
    const auto store = [&] { return platform::create_directories(folder) && platform::write_file(path, bytes, full); };
    if (store()) return true;
    (void)platform::reopen_own_folder(folder);
    return full.empty() && store();
}

// A folder of the cache that was born closed to its owner takes nothing until it is open again.
void reopen_cache_folder(const std::string& folder) {
    if (platform::reopen_own_folder(folder)) core::emit(core::Severity::Info, "assets", "the cache folder " + folder + " was closed to this user, its owner, and is open again");
}

void parse_hold_note(std::string_view text, bool& hold_all, std::set<std::string>& pinned) {
    while (!text.empty()) {
        const std::size_t eol = text.find('\n');
        const std::string_view line = trim(text.substr(0, eol));
        text = eol == std::string_view::npos ? std::string_view() : text.substr(eol + 1);
        if (line == "*") { hold_all = true; return; }
        if (is_hex64(line)) pinned.emplace(line);
    }
}

constexpr int kGateTries = 200, kWholeGateTries = 30'000;  // a millisecond each; a hold of the whole cache waits for a clearing's moves

// Serialises .hold-*.lock creation/removal against stale-lock sweeping and clearing across processes.
bool acquire_hold_dir_lock(const std::string& dir, platform::FileLock& out, int tries = kGateTries) {
    const std::string gate = platform::join(dir, ".holds.lock");
    for (int attempt = 0; attempt < tries; ++attempt) {
        bool busy = false;
        if (out.acquire(gate, &busy)) return true;
        if (!busy) return false;
        platform::sleep_ns(1'000'000);
    }
    return false;
}

// Removes the .hold-*.lock files whose lock can be taken (their process has ended) and reads the notes of the live ones.
std::size_t sweep_holds(const std::string& dir, const std::set<std::string>& skip, bool& hold_all, std::set<std::string>& pinned) {
    std::vector<platform::FileInfo> top;
    if (!platform::list_if_there(dir, top)) hold_all = true;  // a hold nobody saw may be on any entry
    std::size_t reclaimed = 0;
    for (const platform::FileInfo& e : top) {
        if (e.directory || !e.name.starts_with(".hold-") || !e.name.ends_with(".lock") || skip.contains(e.name)) continue;
        const std::string lpath = platform::join(dir, e.name);
        platform::FileLock probe;
        if (probe.acquire(lpath)) {
            probe.release();
            if (platform::remove_file(lpath)) ++reclaimed;
            continue;
        }
        std::string note;
        if (platform::FileLock::read_note(lpath, note)) parse_hold_note(note, hold_all, pinned);
    }
    return reclaimed;
}

// The sweep under the gate; with `need_gate` nothing is removed when .holds.lock cannot be taken.
std::size_t reclaim_dead_holds(const std::string& dir, const std::set<std::string>& skip, bool& hold_all, std::set<std::string>& pinned, bool need_gate) {
    platform::FileLock dir_gate;
    if (!acquire_hold_dir_lock(dir, dir_gate) && need_gate) return 0;
    return sweep_holds(dir, skip, hold_all, pinned);
}

constexpr std::string_view kClearedPrefix = ".cleared-";  // a folder of moved-aside entries on its way out

void count_files(const std::string& folder, std::uint64_t& files, std::uint64_t& bytes) {
    std::vector<std::string> open{folder};
    while (!open.empty()) {
        const std::string at = std::move(open.back());
        open.pop_back();
        std::vector<platform::FileInfo> entries;
        if (!platform::list_directory(at, entries)) continue;
        for (const platform::FileInfo& e : entries) {
            if (e.link) continue;
            if (e.directory) { open.push_back(platform::join(at, e.name)); continue; }
            ++files;
            bytes += e.size;
        }
    }
}

void remove_counted(const std::string& folder, DerivationCache::Cleared& out) {
    std::uint64_t files = 0, bytes = 0, files_left = 0, bytes_left = 0;
    count_files(folder, files, bytes);
    if (!platform::remove_directory(folder)) count_files(folder, files_left, bytes_left);
    out.entries += files - std::min(files, files_left);
    out.bytes += bytes - std::min(bytes, bytes_left);
    out.left += files_left;
}

void warn_invalid_bound_once(std::string_view root) {
    struct Warnings {
        std::mutex mutex;
        std::set<std::string> roots;
    };
    static auto* warned = new Warnings();
    const std::string key = hold_dir_key(std::string(root));
    {
        std::lock_guard lock(warned->mutex);
        if (!warned->roots.insert(key).second) return;
    }
    core::emit(core::Severity::Warning, "assets", "project.json settings.cache.derivation_max_bytes is invalid; the default bound holds");
}

}  // namespace

namespace {
constexpr std::uint64_t kSharedCacheMaxBytes = std::uint64_t{4} << 30;  // of a cache that is no project's, as the machine's own

std::atomic<std::uint64_t> g_derivation_work{0};
}  // namespace
void note_derivation_work() noexcept { g_derivation_work.fetch_add(1, std::memory_order_relaxed); }
std::uint64_t derivation_work() noexcept { return g_derivation_work.load(std::memory_order_relaxed); }

bool parse_byte_size(std::string_view text, std::uint64_t& out) noexcept {
    text = trim(text);
    if (text.empty()) return false;
    std::uint64_t unit = 1;
    const char last = text.back();
    if (last == 'K' || last == 'k') unit = std::uint64_t{1} << 10;
    else if (last == 'M' || last == 'm') unit = std::uint64_t{1} << 20;
    else if (last == 'G' || last == 'g') unit = std::uint64_t{1} << 30;
    else if (last == 'T' || last == 't') unit = std::uint64_t{1} << 40;
    if (unit != 1) text.remove_suffix(1);
    if (text.empty() || text.size() > 20) return false;
    std::uint64_t n = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
        if (n > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) return false;
        n = n * 10 + digit;
    }
    if (n > std::numeric_limits<std::uint64_t>::max() / unit) return false;
    out = n * unit;
    return true;
}

std::uint64_t derivation_cache_max_bytes_for_project(std::string_view root) {
    std::string text;
    if (!platform::read_text(platform::join(root, "project.json"), text)) return kDefaultDerivationCacheMaxBytes;
    core::json::Value v;
    core::json::ParseError err;
    if (!core::json::parse(text, v, err)) return kDefaultDerivationCacheMaxBytes;
    const core::json::Value* settings = v.find("settings");
    if (settings == nullptr || settings->type() != core::json::Type::Object) return kDefaultDerivationCacheMaxBytes;
    const core::json::Value* cache = settings->find("cache");
    if (cache == nullptr || cache->type() != core::json::Type::Object) return kDefaultDerivationCacheMaxBytes;
    const core::json::Value* bound = cache->find("derivation_max_bytes");
    if (bound == nullptr || bound->is_null()) return kDefaultDerivationCacheMaxBytes;
    if (bound->type() == core::json::Type::Int) {
        const std::int64_t val = bound->as_int();
        if (val >= 0) return static_cast<std::uint64_t>(val);
    } else if (bound->type() == core::json::Type::String) {
        std::uint64_t parsed = 0;
        if (parse_byte_size(bound->as_string(), parsed)) return parsed;
    }
    warn_invalid_bound_once(root);
    return kDefaultDerivationCacheMaxBytes;
}

std::string normalize_fingerprint(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (c == ':' || c == ' ' || c == '\t') continue;
        out += static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    }
    return out;
}

CacheServerClient parse_cache_server_file(std::string_view text) {
    CacheServerClient c;
    while (!text.empty()) {
        const std::size_t eol = text.find('\n');
        const std::string_view line = trim(text.substr(0, eol));
        text = eol == std::string_view::npos ? std::string_view() : text.substr(eol + 1);
        if (line.empty() || line.front() == '#') continue;
        std::string_view value;
        if (keyword_value(line, "pin", value)) c.tls_pin = normalize_fingerprint(value);
        else if (keyword_value(line, "connect-timeout", value)) (void)parse_milliseconds(value, c.connect_timeout_ms);
        else if (keyword_value(line, "request-timeout", value)) (void)parse_milliseconds(value, c.request_timeout_ms);
        else if (keyword_value(line, "shader-timeout", value)) (void)parse_milliseconds(value, c.shader_timeout_ms);
        else if (c.url.empty()) c.url = std::string(line);
    }
    return c;
}

CacheServerClient cache_server_for_project(std::string_view root, std::string_view user_data_dir) {
    std::string text;
    if (!root.empty() && platform::exists(platform::join(root, "cache-server.txt"))) {  // no project: the machine's server
        (void)platform::read_text(platform::join(root, "cache-server.txt"), text);
        return parse_cache_server_file(text);
    }
    if (platform::get_env("JAGE_CACHE_SERVER", text) && !trim(text).empty()) return trim(text) == "off" ? CacheServerClient{} : parse_cache_server_file(text);
    const platform::EngineRootAccess config(platform::EngineRoot::CacheServerConfig, platform::join(user_data_dir.empty() ? platform::engine_data_directory() : std::string(user_data_dir), "cache-server.txt"), false);
    const std::string user = user_data_dir.empty() ? platform::engine_data_directory() : std::string(user_data_dir);
    if (platform::read_text(platform::join(user, "cache-server.txt"), text)) return parse_cache_server_file(text);
    return {};
}

std::string cache_token_from_environment() {
    std::string token;
    if (platform::get_env("JAGE_CACHE_TOKEN", token) && !trim(token).empty()) return std::string(trim(token));
    std::string text;
    const platform::EngineRootAccess file(platform::EngineRoot::CacheToken, platform::join(platform::engine_data_directory(), "cache-token"), false);
    if (platform::read_text(platform::join(platform::engine_data_directory(), "cache-token"), text)) return std::string(trim(text.substr(0, text.find('\n'))));
    return {};
}

struct DerivationCache::PinScope::Impl {
    DerivationCache* cache = nullptr;
    std::string dir_key;
    bool hold_all = false;
    bool active = false;
    std::vector<std::string> keys;
    std::string lock_name;
    std::string lock_path;
    platform::FileLock file_lock;

    void write_lock_note() {
        if (!file_lock.held()) return;
        std::string note;
        if (hold_all) {
            note = "*\n";
        } else {
            for (const std::string& k : keys) note += k + "\n";
        }
        (void)file_lock.write_note(note);
    }
};

DerivationCache::PinScope::PinScope(DerivationCache& cache, bool hold_all, bool make_folder) : impl_(std::make_unique<Impl>()) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, cache.dir_, platform::EngineFolderOnly{});
    impl_->cache = &cache;
    impl_->dir_key = cache.hold_dir_key_;
    impl_->hold_all = hold_all;
    impl_->active = true;
    {
        ProcessHoldTable& table = process_holds();
        std::lock_guard<std::mutex> lock(table.mutex);
        ProcessHoldTable::Entry& entry = table.by_dir[impl_->dir_key];
        if (hold_all) ++entry.hold_all;
        table.active_holds.fetch_add(1, std::memory_order_release);
    }
    bool can_lock = false;
    if (make_folder || platform::is_directory(cache.dir_)) {
        std::lock_guard<std::mutex> lock(cache.mutex_);
        can_lock = cache.check_writable_locked();
    }
    if (can_lock) {
        impl_->lock_name = ".hold-" + std::to_string(platform::current_process_id()) + "-" + std::to_string(g_lock_seq.fetch_add(1, std::memory_order_relaxed)) + ".lock";
        impl_->lock_path = platform::join(cache.dir_, impl_->lock_name);
        platform::FileLock dir_gate;
        (void)acquire_hold_dir_lock(cache.dir_, dir_gate, hold_all ? kWholeGateTries : kGateTries);
        if (impl_->file_lock.acquire(impl_->lock_path)) {
            impl_->write_lock_note();
            {
                std::lock_guard<std::mutex> lock(cache.mutex_);
                cache.own_locks_.insert(impl_->lock_name);
            }
            std::lock_guard<std::mutex> plock(process_holds().mutex);
            process_holds().by_dir[impl_->dir_key].lock_files.insert(impl_->lock_name);
            process_holds().by_dir[impl_->dir_key].locks[impl_->lock_name] = &impl_->file_lock;
        }
    }
}

DerivationCache::PinScope::~PinScope() { release(); }

void DerivationCache::PinScope::pin(const core::Sha256& key) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, impl_ != nullptr && impl_->cache != nullptr ? std::string_view(impl_->cache->dir_) : std::string_view(), platform::EngineFolderOnly{});
    if (!impl_ || !impl_->active || impl_->cache == nullptr) return;
    const std::string hex = key.hex();
    impl_->cache->pin(key);
    impl_->keys.push_back(hex);
    {
        std::lock_guard<std::mutex> plock(process_holds().mutex);
        ++process_holds().by_dir[impl_->dir_key].keys[hex];
    }
    impl_->write_lock_note();
}

void DerivationCache::PinScope::release() {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, impl_ != nullptr && impl_->cache != nullptr ? std::string_view(impl_->cache->dir_) : std::string_view(), platform::EngineFolderOnly{});
    if (!impl_ || !impl_->active || impl_->cache == nullptr) return;
    impl_->active = false;
    DerivationCache& cache = *impl_->cache;
    {
        std::lock_guard<std::mutex> lock(cache.mutex_);
        for (const std::string& hex : impl_->keys) {
            const auto it = cache.pins_.find(hex);
            if (it != cache.pins_.end() && --it->second == 0) cache.pins_.erase(it);
        }
        if (!impl_->lock_name.empty()) cache.own_locks_.erase(impl_->lock_name);
    }
    {
        std::lock_guard<std::mutex> plock(process_holds().mutex);
        const auto dit = process_holds().by_dir.find(impl_->dir_key);
        if (dit != process_holds().by_dir.end()) {
            if (impl_->hold_all && dit->second.hold_all > 0) --dit->second.hold_all;
            for (const std::string& hex : impl_->keys) {
                const auto kit = dit->second.keys.find(hex);
                if (kit != dit->second.keys.end() && --kit->second == 0) dit->second.keys.erase(kit);
            }
            if (!impl_->lock_name.empty()) {
                dit->second.lock_files.erase(impl_->lock_name);
                dit->second.locks.erase(impl_->lock_name);
            }
            if (dit->second.hold_all == 0 && dit->second.keys.empty() && dit->second.lock_files.empty()) process_holds().by_dir.erase(dit);
        }
        process_holds().active_holds.fetch_sub(1, std::memory_order_release);
    }
    if (impl_->hold_all) detail::write_pending(impl_->dir_key);  // what was found under the hold kept its old file time
    if (impl_->file_lock.held()) {
        platform::FileLock dir_gate;
        (void)acquire_hold_dir_lock(cache.dir_, dir_gate);
        impl_->file_lock.release();
        (void)platform::remove_file(impl_->lock_path);
    }
    impl_->keys.clear();
    (void)cache.evict();
}

struct DerivationCache::PlayHold::State {
    std::mutex mutex;
    bool ended = false;
    std::unique_ptr<PinScope> scope;
};

DerivationCache::PlayHold::PlayHold(DerivationCache& cache) : cache_(cache), state_(std::make_shared<State>()) {
    jobs::run({.name = "cache.hold", .subsystem = "assets", .fn = [&cache, state = state_] {
        auto scope = std::make_unique<PinScope>(cache, true, true);
        const std::lock_guard lock(state->mutex);
        if (!state->ended) state->scope = std::move(scope);
    }, .signal = cache.holds_.get(), .background = true});
}

DerivationCache::PlayHold::~PlayHold() {
    jobs::run({.name = "cache.hold-end", .subsystem = "assets", .fn = [state = state_] {
        std::unique_ptr<PinScope> scope;
        const std::lock_guard lock(state->mutex);
        state->ended = true;
        scope = std::move(state->scope);
    }, .signal = cache_.holds_.get(), .background = true});
}

namespace {
struct PackConfigs {
    std::mutex mutex;
    std::map<std::string, std::string, std::less<>> by_root;
};
PackConfigs& pack_configs() {
    static auto* p = new PackConfigs();
    return *p;
}
}  // namespace

void set_pack_fp_config(std::string_view mount_root, std::string_view config) {
    PackConfigs& p = pack_configs();
    const std::lock_guard lock(p.mutex);
    p.by_root[platform::normalize(mount_root)] = std::string(config);
}

void forget_pack_fp_config(std::string_view mount_root) {
    PackConfigs& p = pack_configs();
    const std::lock_guard lock(p.mutex);
    if (const auto it = p.by_root.find(platform::normalize(mount_root)); it != p.by_root.end()) p.by_root.erase(it);
}

DerivationCache::DerivationCache(std::string_view directory, std::string_view server_url, std::uint64_t max_bytes) : dir_(directory), hold_dir_key_(hold_dir_key(dir_)), holds_(std::make_unique<jobs::Counter>()), max_bytes_(max_bytes) {
    server_.url = std::string(server_url);
    if (!server_.url.empty()) server_.token = cache_token_from_environment();
    read_only_root_ = platform::read_only_root(dir_);
    read_only_ = !read_only_root_.empty();
    refused_ = token_over_plain_http();
    reclaim_holds_of_ended_processes();
}

DerivationCache::DerivationCache(std::string_view directory, CacheServerClient server, std::uint64_t max_bytes, bool only_reads) : dir_(directory), hold_dir_key_(hold_dir_key(dir_)), server_(std::move(server)), holds_(std::make_unique<jobs::Counter>()), max_bytes_(max_bytes) {
    read_only_root_ = platform::read_only_root(dir_);
    read_only_ = only_reads || !read_only_root_.empty();
    refused_ = token_over_plain_http();
    reclaim_holds_of_ended_processes();
}

std::size_t DerivationCache::reclaim_holds_of_ended_processes() {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    if (read_only_) return 0;
    const std::string above(platform::parent_path(dir_));
    if (platform::file_name(above) == "cache") reopen_cache_folder(above);
    reopen_cache_folder(dir_);
    if (!platform::is_directory(dir_)) return 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!check_writable_locked()) return 0;
    }
    std::set<std::string> skip;
    if (process_holds().active_holds.load(std::memory_order_acquire) != 0) {
        std::lock_guard<std::mutex> plock(process_holds().mutex);
        const auto dit = process_holds().by_dir.find(hold_dir_key_);
        if (dit != process_holds().by_dir.end()) skip = dit->second.lock_files;
    }
    bool hold_all = false;
    std::set<std::string> pinned;
    return reclaim_dead_holds(dir_, skip, hold_all, pinned, true);
}

void DerivationCache::remove_process_hold_files() noexcept {
    const platform::CallMarksScope own{platform::CallMarks{}};  // the process's own hold files, at its end
    ProcessHoldTable& table = process_holds();
    std::unique_lock<std::mutex> plock(table.mutex, std::try_to_lock);
    if (!plock.owns_lock()) return;  // a thread is inside a hold: the next process that opens the cache reclaims these files
    // the lock is closed first: on Windows the open lock refuses its file's deletion
    for (auto& [dir, entry] : table.by_dir) {
        const platform::EngineRootAccess holds(platform::EngineRoot::Derived, dir);
        for (auto& [name, lock] : entry.locks) {
            if (lock != nullptr) lock->release();
            (void)platform::remove_file(platform::join(dir, name));
        }
        entry.locks.clear();
    }
}

DerivationCache::~DerivationCache() { finish_holds(); }

void DerivationCache::finish_holds() { jobs::wait(*holds_); }

bool DerivationCache::token_over_plain_http() const {
    http::Url url;
    return !server_.token.empty() && http::parse_url(server_.url, url) && !url.secure && !http::is_loopback_host(url.host);
}

bool DerivationCache::remote_allowed() const {
    if (server_.url.empty()) return false;
    if (refused_) { warn_server("the token would travel over plain http to another machine, use https or a loopback forwarder", "access"); return false; }
    return down_until_ns_.load() <= platform::monotonic_ns();
}

bool DerivationCache::manifest_config(std::string& out) const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    if (manifest_set_) { out = manifest_fp_config_; return true; }
    if (!read_only_) return false;
    PackConfigs& p = pack_configs();
    const std::lock_guard lock(p.mutex);
    const auto it = p.by_root.find(platform::normalize(read_only_root_));
    if (it == p.by_root.end()) return false;
    out = it->second;
    return true;
}

void DerivationCache::set_manifest_fp_config(std::string config) {
    manifest_fp_config_ = std::move(config);
    manifest_set_ = true;
}

bool DerivationCache::manifest_fp_config() const {
    std::string ignored;
    return manifest_config(ignored);
}

std::string DerivationCache::fp_config() const {
    std::string config;
    if (manifest_config(config)) return config;
    return std::string(core::fp_config_id());
}

core::Sha256 DerivationCache::relaxed_key(const core::Sha256& key) const {
    std::string config;
    const bool manifest = manifest_config(config);
    if (!manifest) config = std::string(core::fp_config_id());
    // a pack built before the configuration id keyed its relaxed entries without it
    if (manifest && config.empty()) return key;
    core::Sha256Stream s;
    s.update("jage-relaxed-key 1\n");
    s.update(config);
    s.update("\n");
    s.update(std::span<const std::uint8_t>(key.bytes.data(), key.bytes.size()));
    const core::Sha256 salted = s.finish();
    if (manifest) {
        const std::lock_guard lock(mutex_);
        relaxed_hex_.insert(salted.hex());
    }
    return salted;
}

std::string DerivationCache::path_of(const core::Sha256& key) const {
    const std::string hex = key.hex();
    return platform::join(platform::join(dir_, hex.substr(0, 2)), hex);
}

bool DerivationCache::first_missing_report(const core::Sha256& key) {
    const std::lock_guard lock(mutex_);
    return reported_missing_.insert(key.hex()).second;
}

bool DerivationCache::has(const core::Sha256& key) const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    platform::FileInfo fi;
    const std::string p = path_of(key);
    if (!platform::stat(p, fi)) { detail::note_missed(hold_dir_key_, key); return false; }
    if (fi.directory) return true;
    // who finds it there makes no other; until the list names it, its file time tells another process's eviction
    if (detail::note_used(hold_dir_key_, key, fi.size) && !core::on_frame_thread() &&
        platform::wall_ns() - fi.modified_ns > detail::kWriteEveryNs && !process_holds_whole(hold_dir_key_)) {
        bool can_touch = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            can_touch = check_writable_locked();
        }
        if (can_touch) (void)platform::touch_modified_time(p);
    }
    return true;
}

bool DerivationCache::touch(const core::Sha256& key) const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    const std::string hex = key.hex();
    const std::string p = platform::join(platform::join(dir_, hex.substr(0, 2)), hex);
    const bool in_index = acquire_reader(hex);
    platform::FileInfo fi;
    const bool local_ok = platform::stat(p, fi) && !fi.directory;
    if (local_ok) {
        bool can_touch = false;
        if (!core::on_frame_thread() && !read_only_ && !closed_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(mutex_);
            can_touch = check_writable_locked();
        }
        if (can_touch) (void)platform::touch_modified_time(p);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (indexed_) {
                if (!in_index) {
                    record_local_locked(hex, fi.size);
                } else if (can_touch) {
                    platform::FileInfo updated;
                    if (platform::stat(p, updated)) {
                        if (const auto it = index_.find(hex); it != index_.end()) it->second.modified_ns = updated.modified_ns;
                    }
                }
            }
        }
    }
    release_reader(hex);
    if (local_ok) detail::note_used(hold_dir_key_, key, fi.size);
    else detail::note_missed(hold_dir_key_, key);
    return local_ok;
}

std::uint64_t DerivationCache::max_bytes() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return bound_locked();
}

std::uint64_t DerivationCache::bound_locked() const {
    if (max_bytes_ != kProjectDerivationBound) return max_bytes_;
    const std::string folder = platform::normalize(dir_);
    constexpr std::string_view kOfProject = "/cache/derived";
    max_bytes_ = folder.ends_with(kOfProject) ? derivation_cache_max_bytes_for_project(std::string_view(folder).substr(0, folder.size() - kOfProject.size())) : kSharedCacheMaxBytes;
    return max_bytes_;
}

void DerivationCache::set_max_bytes(std::uint64_t max_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    max_bytes_ = max_bytes;
    detail::settle(hold_dir_key_, 0);
    if (!read_only_ && !closed_.load(std::memory_order_acquire) && platform::is_directory(dir_) && check_writable_locked()) {
        sync_disk_locked();
        (void)evict_locked({});
    }
}

std::uint64_t DerivationCache::bytes() const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    std::lock_guard<std::mutex> lock(mutex_);
    ensure_indexed_locked();
    return bytes_;
}

std::uint64_t DerivationCache::entry_count() const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    std::lock_guard<std::mutex> lock(mutex_);
    ensure_indexed_locked();
    return index_.size();
}

std::uint64_t DerivationCache::evict() {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    std::lock_guard<std::mutex> lock(mutex_);
    if (read_only_ || closed_.load(std::memory_order_acquire) || !platform::is_directory(dir_) || !check_writable_locked()) return 0;
    sync_disk_locked();
    return evict_locked({});
}

// Under the gate what nothing holds is moved aside in one go: a build that takes its hold after that finds none of it, and deleting comes later.
DerivationCache::Cleared DerivationCache::clear(std::span<const std::string> beside) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    Cleared out;
    const std::string aside = std::string(kClearedPrefix) + std::to_string(platform::current_process_id()) + "-" + std::to_string(g_lock_seq.fetch_add(1, std::memory_order_relaxed));
    const std::string aside_path = platform::join(dir_, aside);
    std::vector<std::string> older;  // a clearing that ended with its process left them
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool others = std::any_of(beside.begin(), beside.end(), [](const std::string& f) { return platform::is_directory(f); });
        if (read_only_ || (!others && !platform::is_directory(dir_)) || !check_writable_locked()) return out;
        platform::FileLock gate;
        std::set<std::string> kept;
        out.held = !acquire_hold_dir_lock(dir_, gate) || whole_held_locked(kept, true);
        if (out.held) return out;
        for (const auto& [hex, count] : pins_) kept.insert(hex);
        for (const auto& [hex, entry] : index_) if (entry.readers > 0) kept.insert(hex);
        const bool made = platform::create_directories(aside_path);
        std::vector<platform::FileInfo> top;
        (void)platform::list_directory(dir_, top);
        for (const platform::FileInfo& shard : top) {
            if (!shard.directory || shard.name == aside) continue;
            const std::string from = platform::join(dir_, shard.name);
            if (shard.name.starts_with(kClearedPrefix)) { older.push_back(from); continue; }
            if (shard.name.size() != 2) continue;
            const auto first = kept.lower_bound(shard.name);
            const bool keeps = first != kept.end() && first->starts_with(shard.name);
            if (!keeps && made && platform::rename(from, platform::join(aside_path, shard.name))) continue;
            std::vector<platform::FileInfo> files;
            (void)platform::list_directory(from, files);
            for (const platform::FileInfo& f : files) {
                if (f.directory || !is_hex64(f.name)) continue;
                if (kept.contains(f.name) || !platform::remove_file(platform::join(from, f.name))) { ++out.left; continue; }
                ++out.entries;
                out.bytes += f.size;
            }
        }
        for (std::size_t i = 0; i < beside.size(); ++i)
            if (platform::is_directory(beside[i]) && !(made && platform::rename(beside[i], platform::join(aside_path, "beside-" + std::to_string(i))))) remove_counted(beside[i], out);
        detail::forget_uses(dir_, hold_dir_key_, kept);
        retry_orphans_locked();
        sync_disk_locked();
    }
    remove_counted(aside_path, out);
    for (const std::string& folder : older) (void)platform::remove_directory(folder);
    return out;
}

void DerivationCache::pin(const core::Sha256& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++pins_[key.hex()];
}

void DerivationCache::unpin(const core::Sha256& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = pins_.find(key.hex());
    if (it != pins_.end() && --it->second == 0) pins_.erase(it);
}

bool DerivationCache::check_writable_locked() const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    if (read_only_ || closed_.load(std::memory_order_acquire) || platform::closed_to_this_job(dir_)) return false;
    if (writable_checked_) return writable_;
    writable_checked_ = true;
    const std::string probe = platform::join(dir_, ".jage-probe-" + std::to_string(platform::current_process_id()) + "-" + std::to_string(g_lock_seq.fetch_add(1, std::memory_order_relaxed)));
    if (platform::create_exclusive(probe, {}, nullptr, false)) {
        (void)platform::remove_file(probe);
        writable_ = true;
        return true;
    }
    if (platform::create_directories(dir_) && platform::create_exclusive(probe, {}, nullptr, false)) {
        (void)platform::remove_file(probe);
        writable_ = true;
        return true;
    }
    writable_ = false;
    return false;
}

void DerivationCache::ensure_indexed_locked() const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    if (indexed_) return;
    sync_disk_locked();
}

void DerivationCache::sync_disk_locked() const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    indexed_ = true;
    struct Found { std::string hex; std::uint64_t size; std::int64_t modified; };
    std::vector<Found> found;
    std::set<std::string> on_disk;
    std::vector<platform::FileInfo> shards;
    if (!platform::list_directory(dir_, shards)) return;
    for (const platform::FileInfo& shard : shards) {
        if (!shard.directory || shard.name.size() != 2) continue;
        std::vector<platform::FileInfo> files;
        if (!platform::list_directory(platform::join(dir_, shard.name), files)) continue;
        for (const platform::FileInfo& f : files) {
            if (f.directory) continue;
            if (is_hex64(f.name) && f.name.compare(0, 2, shard.name) == 0) {
                found.push_back(Found{f.name, f.size, f.modified_ns});
                on_disk.insert(f.name);
            }
        }
    }
    // Drop entries that another process or cache handle already removed from disk.
    for (auto it = index_.begin(); it != index_.end();) {
        if (!on_disk.contains(it->first) && it->second.readers == 0) {
            by_tick_.erase(it->second.tick);
            bytes_ -= it->second.size;
            it = index_.erase(it);
        } else {
            ++it;
        }
    }
    std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) { return a.modified < b.modified || (a.modified == b.modified && a.hex < b.hex); });
    for (const Found& f : found) {
        const auto it = index_.find(f.hex);
        if (it != index_.end()) {
            if (it->second.size != f.size) {
                bytes_ -= it->second.size;
                it->second.size = f.size;
                bytes_ += f.size;
            }
            if (f.modified > it->second.modified_ns) {
                it->second.modified_ns = f.modified;
                by_tick_.erase(it->second.tick);
                it->second.tick = ++tick_;
                by_tick_[tick_] = f.hex;
            }
            continue;
        }
        index_[f.hex] = Entry{f.size, ++tick_, f.modified, 0};
        by_tick_[tick_] = f.hex;
        bytes_ += f.size;
    }
}

bool DerivationCache::acquire_reader(const std::string& hex) const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = index_.find(hex);
    if (it != index_.end()) {
        by_tick_.erase(it->second.tick);
        it->second.tick = ++tick_;
        by_tick_[tick_] = hex;
        ++it->second.readers;
        return true;
    }
    ++pins_[hex];
    return false;
}

void DerivationCache::release_reader(const std::string& hex) const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = index_.find(hex);
    if (it != index_.end() && it->second.readers > 0) {
        --it->second.readers;
        return;
    }
    const auto pit = pins_.find(hex);
    if (pit != pins_.end() && --pit->second == 0) pins_.erase(pit);
}

void DerivationCache::record_local_locked(const std::string& hex, std::uint64_t size) const {
    forget_orphan_locked(hex);
    const auto it = index_.find(hex);
    std::uint32_t readers = 0;
    if (it != index_.end()) {
        by_tick_.erase(it->second.tick);
        bytes_ -= it->second.size;
        readers = it->second.readers;
    }
    platform::FileInfo fi;
    const std::int64_t mtime = platform::stat(platform::join(platform::join(dir_, hex.substr(0, 2)), hex), fi) ? fi.modified_ns : 0;
    index_[hex] = Entry{size, ++tick_, mtime, readers};
    by_tick_[tick_] = hex;
    bytes_ += size;
}

void DerivationCache::retry_orphans_locked() const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    for (auto it = orphans_.begin(); it != orphans_.end();) {
        const std::string p = platform::join(platform::join(dir_, it->hex.substr(0, 2)), it->hex);
        if (platform::remove_file(p) || !platform::exists(p)) {
            bytes_ -= it->size;
            it = orphans_.erase(it);
        } else {
            ++it;
        }
    }
}

void DerivationCache::forget_orphan_locked(const std::string& hex) const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    for (auto it = orphans_.begin(); it != orphans_.end(); ++it) {
        if (it->hex == hex) {
            bytes_ -= it->size;
            orphans_.erase(it);
            return;
        }
    }
}

// Whether a build or player, of this process or another, holds the whole cache; `pinned` gets the keys held singly. `gated`: the caller has the gate.
bool DerivationCache::whole_held_locked(std::set<std::string>& pinned, bool gated) const {
    std::set<std::string> skip = own_locks_;
    if (process_holds().active_holds.load(std::memory_order_acquire) != 0) {
        std::lock_guard<std::mutex> plock(process_holds().mutex);
        const auto dit = process_holds().by_dir.find(hold_dir_key_);
        if (dit != process_holds().by_dir.end()) {
            if (dit->second.hold_all > 0) return true;
            for (const auto& [k, count] : dit->second.keys) if (count > 0) pinned.insert(k);
            skip.insert(dit->second.lock_files.begin(), dit->second.lock_files.end());
        }
    }
    bool all = false;
    if (gated) (void)sweep_holds(dir_, skip, all, pinned);
    else (void)reclaim_dead_holds(dir_, skip, all, pinned, false);
    return all;
}

// Whether the disk has less than the floor left once `coming` bytes are on it.
bool DerivationCache::low_disk_locked(std::uint64_t coming) const {
    std::uint64_t free = 0;
    if (!platform::detail::free_disk_seen(dir_, free) || free >= detail::kDiskFloor + coming) {
        low_bytes_ = kProjectDerivationBound;
        return false;
    }
    {
        FolderRooms& rooms = folder_rooms();
        const std::lock_guard<std::mutex> guard(rooms.mutex);
        bring_up_to_date(rooms.by_dir[hold_dir_key_], bytes_, [this] { sync_disk_locked(); });
    }
    if (low_bytes_ == kProjectDerivationBound) low_bytes_ = bytes_;
    return true;
}

// Whether an entry may be stored: past the bound only what is used stays, and only while the disk has the floor left.
bool DerivationCache::room_for(const std::string& hex, std::uint64_t size, std::string& why) const {
    std::lock_guard<std::mutex> lock(mutex_);
    ensure_indexed_locked();
    const std::uint64_t bound = bound_locked();
    if (bound == 0 || !low_disk_locked(size)) return true;
    std::uint64_t coming = 0, more = 0;  // coming: what other threads were allowed and this cache has not seen in the folder
    const auto take = [&] {
        FolderRooms& rooms = folder_rooms();
        const std::lock_guard<std::mutex> guard(rooms.mutex);
        FolderRooms::Room& room = rooms.by_dir[hold_dir_key_];
        bring_up_to_date(room, bytes_, [this] { sync_disk_locked(); });
        const auto held = index_.find(hex);
        more = held != index_.end() ? size - std::min(size, held->second.size) : size;
        coming = 0;
        for (const auto& [name, count] : room.coming) if (name != hex && !index_.contains(name)) coming += count;
        if (more != 0 && bytes_ + coming + more > bound) return false;
        room.coming[hex] = more;
        return true;
    };
    if (take()) return true;
    (void)evict_locked(hex, coming + more);
    if (take()) return true;
    std::uint64_t free = 0;
    (void)platform::detail::free_disk_seen(dir_, free);
    why = ": it is over its bound with what the project uses, and its disk has " + std::to_string(free >> 20) + " MiB free, under the " + std::to_string(detail::kDiskFloor >> 20) + " MiB it leaves free";
    return false;
}

std::uint64_t DerivationCache::evict_locked(const std::string& keep_hex, std::uint64_t room) const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    if (read_only_ || closed_.load(std::memory_order_acquire)) return 0;
    const std::uint64_t bound = bound_locked();
    if (bound == 0) return 0;
    retry_orphans_locked();
    const std::uint64_t limit = low_disk_locked(0) ? std::min(bound, low_bytes_) : bound;
    if (bytes_ + room <= limit || bytes_ + room <= detail::settled(hold_dir_key_)) return 0;
    std::set<std::string> external_pinned;
    if (whole_held_locked(external_pinned, false)) return 0;
    detail::UseReading uses;
    detail::read_uses(dir_, uses, false);
    detail::add_session_uses(hold_dir_key_, uses.keys);
    // a full disk alone takes nothing while nobody knows what is used
    if (uses.failed || (uses.keys.empty() && bytes_ + room <= bound)) { detail::settle(hold_dir_key_, bytes_ + room + bound / 32); return 0; }
    bool used = false;
    std::uint64_t dropped = 0;
    const std::uint64_t before = bytes_;
    std::string thrown;
    for (auto next = by_tick_.begin(); bytes_ + room > limit && next != by_tick_.end();) {
        const std::string hex = next->second;
        const auto it = index_.find(hex);
        if (it == index_.end()) { next = by_tick_.erase(next); continue; }
        if (hex == keep_hex || it->second.readers > 0 || pins_.contains(hex) || external_pinned.contains(hex)) {
            ++next;
            continue;
        }
        const std::string p = platform::join(platform::join(dir_, hex.substr(0, 2)), hex);
        core::Sha256 key;
        platform::FileInfo now;
        if ((detail::parse_key(hex, key) && uses.keys.contains(key)) ||
            (uses.spare_since_ns != std::numeric_limits<std::int64_t>::max() && platform::stat(p, now) && now.modified_ns >= uses.spare_since_ns)) {
            used = true;
            ++next;
            continue;
        }
        const std::uint64_t size = it->second.size;
        next = by_tick_.erase(next);
        index_.erase(it);
        if (platform::remove_file(p) || !platform::exists(p)) {
            bytes_ -= size;
            ++dropped;
            evictions_.fetch_add(1, std::memory_order_relaxed);
            (thrown += hex) += '\n';
        } else {
            orphans_.push_back(Orphan{hex, size});
        }
    }
    if (dropped != 0) tell_room(hold_dir_key_, bytes_ - before);
    if (used && bytes_ + room > limit) detail::settle(hold_dir_key_, bytes_ + room + bound / 32);
    if (!thrown.empty()) detail::note_thrown(dir_, thrown);
    return dropped;
}

void DerivationCache::warn_server(const std::string& reason, const char* what) const {
    if (warned_.exchange(true)) return;  // once per cache: a server that refuses every request would flood the log
    core::emit(core::Severity::Warning, "assets", std::string("cache server: ") + what + " failed, " + reason);
}

void DerivationCache::server_failed(int status, const char* what) const {
    const bool no_tls = status == 0 && server_.url.compare(0, 8, "https://") == 0 && !platform::tls_available();
    const std::string reason = status == 401 ? "it refused the token (set JAGE_CACHE_TOKEN)" : status == 403 ? "the token may not write" : status == 409 ? "the server holds other bytes under this key (a derivation that is not deterministic)" : no_tls ? platform::tls_missing().sentence() + "; or point cache-server.txt at a local forwarder (manual chapter 10)" : status == 0 ? "it cannot be reached" + http::https_lack(server_.url, status, server_.tls_pin) : "status " + std::to_string(status);
    warn_server(reason, what);
    if (status == 0) down_until_ns_.store(platform::monotonic_ns() + kServerRetryNs);
}

bool DerivationCache::read_remote(const core::Sha256& key, std::vector<std::uint8_t>& out, const RemoteLimits& limits) const {
    if (stopped(limits) || !remote_allowed()) return false;
    http::Response res;
    const std::int64_t began = platform::monotonic_ns();
    if (!http::request("GET", server_.url + "/d/" + key.hex(), {}, res, options_for(server_, limits, 0))) {
        if (stopped(limits)) return false;
        const std::int64_t took_ms = (platform::monotonic_ns() - began) / 1000000;
        if (res.too_large) warn_server("its answer is larger than " + std::to_string(limits.max_bytes >> 20) + " MiB", "download");
        else if (limits.total_ms > 0 && took_ms >= limits.total_ms) warn_server("it did not answer within " + std::to_string(limits.total_ms) + " ms", "download");
        server_failed(0, "download");
        return false;
    }
    if (res.status != 200) {
        if (res.status != 404) server_failed(res.status, "download");
        // where one request has a limit, a server that fails or takes its time to say no costs every one of them
        const bool slow = platform::monotonic_ns() - began > static_cast<std::int64_t>(limits.total_ms) * 1000000 / 3;
        if (limits.total_ms > 0 && (slow || res.status != 404)) {
            if (res.status == 404) warn_server("it takes over " + std::to_string(limits.total_ms / 3) + " ms to answer", "download");
            down_until_ns_.store(platform::monotonic_ns() + kServerRetryNs);
        }
        return false;
    }
    out = std::move(res.body);
    ++server_hits_;
    return true;
}

bool DerivationCache::write_remote(const core::Sha256& key, std::span<const std::uint8_t> bytes, const RemoteLimits& limits) const {
    if (stopped(limits) || uploads_off_.load() || !remote_allowed()) return false;
    {
        // relaxed bytes of another binary's configuration never reach the server under this binary's name
        const std::lock_guard lock(mutex_);
        if (relaxed_hex_.contains(key.hex())) return false;
    }
    http::Response res;
    // a server that refuses the write may close before the body is sent: the reads of a reader stay on
    const bool sent = http::request("PUT", server_.url + "/d/" + key.hex(), bytes, res, options_for(server_, limits, bytes.size()));
    if (!sent && stopped(limits)) return false;
    if (sent && (res.status == 200 || res.status == 201)) return true;
    if (sent && res.status == 409) { server_failed(409, "upload"); return false; }
    uploads_off_.store(true);
    warn_server(!sent ? "it refused or dropped the upload; this process uploads no more and keeps reading" : res.status == 401 ? "it takes writes with a write token only (set JAGE_CACHE_TOKEN)" : res.status == 403 ? "the token may not write" : "status " + std::to_string(res.status), "upload");
    return false;
}

bool DerivationCache::read_range(const core::Sha256& key, std::uint64_t offset, std::size_t count, std::vector<std::uint8_t>& out) const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    const std::string hex = key.hex();
    (void)acquire_reader(hex);
    const auto read = [&] {
        platform::MappedFile file;
        if (!file.open(path_of(key))) return false;
        const auto bytes = file.bytes();
        if (offset > bytes.size() || count > bytes.size() - offset) return false;
        const auto region = bytes.subspan(static_cast<std::size_t>(offset), count);
        out.assign(region.begin(), region.end());
        return true;
    };
    const bool ok = read();
    release_reader(hex);
    return ok;
}

bool DerivationCache::read(const core::Sha256& key, std::vector<std::uint8_t>& out) const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    const std::string hex = key.hex();
    const std::string p = platform::join(platform::join(dir_, hex.substr(0, 2)), hex);
    const bool in_index = acquire_reader(hex);
    const bool local_ok = platform::read_file(p, out);
    release_reader(hex);
    if (local_ok) {
        // the time tells another process's eviction the last use: once a list names the entry a day is fine enough, a write for each read is not
        constexpr std::int64_t kRenewAfterNs = 24ll * 3600 * 1'000'000'000;
        const bool unlisted = detail::note_used(hold_dir_key_, key, out.size()) && !process_holds_whole(hold_dir_key_);
        platform::FileInfo info;
        bool can_touch = false;
        if (!core::on_frame_thread() && !read_only_ && !closed_.load(std::memory_order_acquire) && platform::stat(p, info) &&
            platform::wall_ns() - info.modified_ns > (unlisted ? detail::kWriteEveryNs : kRenewAfterNs)) {
            std::lock_guard<std::mutex> lock(mutex_);
            can_touch = check_writable_locked();
        }
        if (can_touch) (void)platform::touch_modified_time(p);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (indexed_) {
                if (!in_index) record_local_locked(hex, out.size());
                else if (can_touch) {
                    platform::FileInfo fi;
                    if (platform::stat(p, fi)) {
                        if (const auto it = index_.find(hex); it != index_.end()) it->second.modified_ns = fi.modified_ns;
                    }
                }
            }
        }
        ++hits_;
        return true;
    }
    detail::note_missed(hold_dir_key_, key);
    if (read_remote(key, out)) {
        if (read_only_ || closed_.load(std::memory_order_acquire)) return true;
        bool can_write = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            can_write = check_writable_locked();
        }
        std::string full;
        if (can_write) detail::note_used(hold_dir_key_, key, out.size());  // before the file stands, or another cache's eviction finds it unused
        if (can_write && room_for(hex, out.size(), full) && store_entry(p, out, full)) {
            std::lock_guard<std::mutex> lock(mutex_);
            ensure_indexed_locked();
            const std::uint64_t before = bytes_;
            record_local_locked(hex, out.size());
            tell_room(hold_dir_key_, bytes_ - before, hex);
            (void)evict_locked(hex);
        } else {
            tell_room(hold_dir_key_, 0, hex);
            if (!platform::closed_to_this_job(dir_)) note_write_failed(!can_write, full);
        }
        return true;
    }
    ++misses_;
    return false;
}

void DerivationCache::note_write_failed(bool closes, const std::string& full) const {
    if (closes) closed_.store(true, std::memory_order_release);
    write_failed_.store(true, std::memory_order_release);
    {
        LostEntries& lost = lost_by_folder();
        const std::lock_guard lock(lost.mutex);
        LostEntries::Folder& folder = lost.by_dir[hold_dir_key_];
        ++folder.entries;
        if (std::exchange(closes ? folder.said_closed : folder.said, true)) return;
    }
    if (closes) core::emit(core::Severity::Warning, "assets", "derivation cache is not writable (" + dir_ + "): derivations stay in memory for this run");
    else core::emit(full.empty() ? core::Severity::Warning : core::Severity::Error, "assets", "derivation cache " + dir_ + " did not take an entry" + full + "; what does not get there is made again at the next start");
}

std::uint64_t DerivationCache::lost_entries(std::string_view directory) {
    const std::string key = hold_dir_key(std::string(directory));
    LostEntries& lost = lost_by_folder();
    const std::lock_guard lock(lost.mutex);
    const auto it = lost.by_dir.find(key);
    return it != lost.by_dir.end() ? it->second.entries : 0;
}

bool DerivationCache::write(const core::Sha256& key, std::span<const std::uint8_t> bytes) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir_, platform::EngineFolderOnly{});
    if (read_only_ || platform::closed_to_this_job(dir_)) return false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!check_writable_locked()) {
            note_write_failed(true);
            return false;
        }
    }
    detail::note_made(hold_dir_key_, key);
    detail::note_used(hold_dir_key_, key, bytes.size());  // before the file stands, or another cache's eviction finds it unused
    const std::string hex = key.hex();
    const std::string p = platform::join(platform::join(dir_, hex.substr(0, 2)), hex);
    if (std::string full; !room_for(hex, bytes.size(), full) || !store_entry(p, bytes, full)) {
        tell_room(hold_dir_key_, 0, hex);
        if (platform::closed_to_this_job(dir_)) return false;
        note_write_failed(false, full);  // a smaller entry may fit
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ensure_indexed_locked();
        const std::uint64_t before = bytes_;
        record_local_locked(hex, bytes.size());
        tell_room(hold_dir_key_, bytes_ - before, hex);
        (void)evict_locked(hex);
    }
    (void)write_remote(key, bytes);
    return true;
}

bool DerivationCache::derive(const core::Sha256& key, const std::function<bool(std::vector<std::uint8_t>&)>& produce, std::vector<std::uint8_t>& out) {
    if (read(key, out)) return true;
    const core::LoadWait held("a derivation the cache did not hold");
    out.clear();
    if (!produce(out)) return false;
    (void)write(key, out);  // a read-only cache (a built game's packs) keeps the produced bytes in memory only
    return true;
}

}  // namespace jage::assets
