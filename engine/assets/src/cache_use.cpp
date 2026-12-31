#include "cache_use.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <mutex>
#include <span>
#include <thread>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/doctor.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/open_folder.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::assets {
namespace detail {

struct SessionState : std::enable_shared_from_this<SessionState> {
    std::string dir, folder_key, kind;
    std::uint64_t limit = 0;
    bool tells = true, writes = true;
    std::atomic<bool> waiting{false};    // something used is not in the list yet
    std::atomic<std::int64_t> new_ns{0};  // when something not used before was used last
    std::atomic<int> scheduling{0};      // threads between taking this session for a job and the job's submission
    jobs::Counter written;
    // under the use table's mutex
    UsedKeys used;
    std::uint64_t used_bytes = 0;
    std::vector<UsedEntry> unwritten;
    struct Span { std::int64_t from = 0, until = 0; };
    std::unordered_map<core::Sha256, std::int64_t, KeyHash> missed;
    std::unordered_map<core::Sha256, Span, KeyHash> made;
    bool starting = true, writing = false;
    std::int64_t written_ns = 0;
    // under `file`
    std::mutex file;
    std::string path;
    std::uint64_t lines = 0, judged_bytes = 0;
    bool whole = false, judged = false, said = false;
    DerivationCache::UseSession::Use use;
};

namespace {

using Use = DerivationCache::UseSession::Use;

constexpr std::string_view kUseHeader = "jage-use 1 ";
constexpr std::string_view kThrownFile = "thrown";
constexpr std::uint64_t kThrownMost = std::uint64_t{4} << 20;
constexpr std::int64_t kDayNs = 24ll * 3600 * 1'000'000'000;

struct UseTable {
    std::mutex mutex;
    std::unordered_map<std::string, std::vector<SessionState*>> by_folder;
    std::unordered_map<std::string, std::uint64_t> settled;
    std::atomic<std::uint32_t> active{0};
};
UseTable& use_table() {
    static auto* table = new UseTable;  // outlives every static session
    return *table;
}
std::atomic<std::uint64_t> g_list_seq{0};

std::string hex16(std::uint64_t v) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
    return text;
}

bool parse_hex16(std::string_view text, std::uint64_t& out) noexcept {
    const auto r = std::from_chars(text.data(), text.data() + text.size(), out, 16);
    return text.size() == 16 && r.ec == std::errc{} && r.ptr == text.data() + text.size();
}

struct ListFile {
    std::string name, kind;
    std::int64_t started = 0;
    bool done = false, runs = false;  // runs: its process is another one and lives
};

// "<kind>-<started>-<pid>-<n>.run", ".done" once its start was through
bool parse_list_name(const std::string& name, ListFile& out) {
    out.done = name.ends_with(".done");
    std::uint64_t kind = 0, started = 0;
    if ((!out.done && !name.ends_with(".run")) || name.size() < 40 || name[16] != '-' || name[33] != '-') return false;
    if (!parse_hex16(std::string_view(name).substr(0, 16), kind) || !parse_hex16(std::string_view(name).substr(17, 16), started)) return false;
    out.name = name;
    out.kind = name.substr(0, 16);
    out.started = static_cast<std::int64_t>(started);
    std::uint32_t pid = 0;
    const auto end = std::from_chars(name.data() + 34, name.data() + name.size(), pid);
    out.runs = end.ec == std::errc{} && pid != platform::current_process_id() && platform::process_alive(pid);
    return true;
}

// By kind, the newest of each first; false when the folder is there and does not read.
bool find_lists(const std::string& folder, std::int64_t now, std::vector<ListFile>& lists, std::int64_t& newest) {
    std::vector<platform::FileInfo> files;
    if (!platform::list_if_there(folder, files)) return false;
    for (const platform::FileInfo& f : files) {
        ListFile l;
        if (f.directory || !parse_list_name(f.name, l)) continue;
        l.started = std::min(l.started, now);  // a clock that was ahead makes no other session old
        newest = std::max(newest, l.started);
        lists.push_back(std::move(l));
    }
    std::ranges::sort(lists, [](const ListFile& a, const ListFile& b) { return a.kind != b.kind ? a.kind < b.kind : a.started != b.started ? a.started > b.started : a.name > b.name; });
    return true;
}

// Commands that end before a start is through leave a list each: the names alone say which are too many.
void drop_unfinished(const std::string& dir) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir, platform::EngineFolderOnly{});
    const std::string folder = platform::join(dir, kUseFolder);
    std::int64_t newest = 0;
    std::vector<ListFile> lists;
    if (!find_lists(folder, platform::wall_ns(), lists, newest)) return;
    std::size_t unfinished = 0;
    for (std::size_t i = 0; i < lists.size(); ++i) {
        if (i == 0 || lists[i - 1].kind != lists[i].kind) unfinished = 0;
        if (!lists[i].done && ++unfinished > kKeptSessions && !lists[i].runs) (void)platform::remove_file(platform::join(folder, lists[i].name));
    }
}

void add_line(std::string& text, const UsedEntry& e) {
    text += e.first.hex();
    text += ' ';
    text += std::to_string(e.second);
    text += '\n';
}

std::span<const std::uint8_t> bytes_of(const std::string& text) { return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}; }

// Everything the session used into a file of a new name; under `file`.
void write_whole(SessionState& s) {
    std::vector<UsedEntry> all;
    {
        const std::lock_guard lock(use_table().mutex);
        all.assign(s.used.begin(), s.used.end());
        s.unwritten.clear();
        s.waiting.store(false, std::memory_order_release);
    }
    s.path.clear();
    if (all.empty()) return;
    std::string text = std::string(kUseHeader) + s.kind + "\n";
    text.reserve(text.size() + all.size() * 80);
    for (const UsedEntry& e : all) add_line(text, e);
    text += "= " + std::to_string(all.size()) + "\n";
    const std::string folder = platform::join(s.dir, kUseFolder);
    const std::string kind = core::sha256(platform::absolute_path(s.dir) + "\n" + s.kind).hex().substr(0, 16);
    const std::string path = platform::join(folder, kind + "-" + hex16(static_cast<std::uint64_t>(platform::wall_ns())) + "-" + std::to_string(platform::current_process_id()) + "-" +
                                                        std::to_string(g_list_seq.fetch_add(1, std::memory_order_relaxed)) + (s.whole ? ".done" : ".run"));
    if (platform::create_directories(folder) && platform::create_exclusive(path, bytes_of(text), nullptr, false)) {
        s.path = path;
        s.lines = all.size();
        return;
    }
    const std::lock_guard lock(use_table().mutex);
    s.written_ns = platform::monotonic_ns() + 60 * kWriteEveryNs;  // a folder that takes no list now is left alone for a while
}

// Under `file`: what was used since the last time goes to the end of the session's list.
void write_uses(SessionState& s) {
    JAGE_PROFILE_ZONE("write-uses", "assets");
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, s.dir, platform::EngineFolderOnly{});
    const bool open = s.writes && !platform::closed_to_this_job(s.dir);
    std::vector<UsedEntry> batch;
    {
        const std::lock_guard lock(use_table().mutex);
        s.writing = false;
        s.written_ns = platform::monotonic_ns();
        if (!open || s.unwritten.empty()) return;
        batch = std::exchange(s.unwritten, {});
        s.waiting.store(false, std::memory_order_release);
    }
    if (!s.path.empty()) {
        std::string text;
        text.reserve(batch.size() * 80);
        for (const UsedEntry& e : batch) add_line(text, e);
        text += "= " + std::to_string(s.lines + batch.size()) + "\n";
        platform::AppendFile list;
        std::string head;
        if (list.open_existing(s.path, head, 0)) {
            if (list.write(text)) { s.lines += batch.size(); return; }
            list.close();
            (void)platform::remove_file(s.path);  // a part of the text may be in it
        }
    }
    write_whole(s);
}

// Under `file`: what the last sessions use together, and once a session the line about a set over the bound.
void judge(SessionState& s) {
    JAGE_PROFILE_ZONE("judge-uses", "assets");
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, s.dir, platform::EngineFolderOnly{});
    UseReading all;
    read_uses(s.dir, all, s.writes);
    UsedKeys own;
    {
        const std::lock_guard lock(use_table().mutex);
        own = s.used;
        s.judged_bytes = s.used_bytes;
    }
    s.judged = true;
    for (const auto& [key, size] : own) all.keys.insert_or_assign(key, size);
    const auto sum = [&] {
        std::uint64_t bytes = 0;
        for (const auto& [key, size] : all.keys) bytes += size;
        return bytes;
    };
    std::uint64_t bytes = sum();
    if (s.limit != 0 && bytes > s.limit) {
        // an entry only another session's list names may have gone with a clearing
        std::erase_if(all.keys, [&](const auto& e) {
            const std::string hex = e.first.hex();
            return !own.contains(e.first) && !platform::exists(platform::join(platform::join(s.dir, hex.substr(0, 2)), hex));
        });
        bytes = sum();
    }
    s.use.entries = own.size();
    s.use.bytes = s.judged_bytes;
    s.use.kept_entries = all.keys.size();
    s.use.kept_bytes = bytes;
    s.use.limit = s.limit;
    settle(s.folder_key, 0);  // a list may have gone, and what only it named with the next eviction
    if (s.tells && s.use.over() && !std::exchange(s.said, true)) core::emit(core::Severity::Warning, "assets", DerivationCache::UseSession::over_text(s.use));
}

// Under `file`: again when the session's own set grew by a part of the bound since.
void judge_growth(SessionState& s, bool any) {
    if (!s.judged || (s.limit == 0 && !any)) return;
    std::uint64_t bytes = 0;
    {
        const std::lock_guard lock(use_table().mutex);
        bytes = s.used_bytes;
    }
    if (any ? bytes != s.judged_bytes : bytes > s.judged_bytes + s.limit / 32) judge(s);
}

// What the start made: how many entries, the wall time in which one of them was in the making, and how many an eviction had taken before.
void count_made(SessionState& s) {
    std::vector<std::pair<std::int64_t, std::int64_t>> spans;
    std::vector<core::Sha256> keys;
    {
        const std::lock_guard lock(use_table().mutex);
        for (const auto& [key, span] : s.made) {
            keys.push_back(key);
            spans.emplace_back(span.from, span.until);
        }
        s.made.clear();
        s.missed.clear();
    }
    s.use.made = keys.size();
    if (keys.empty()) return;
    std::ranges::sort(spans);
    std::int64_t total = 0, end = std::numeric_limits<std::int64_t>::min();
    for (const auto& [from, until] : spans) {
        total += std::max<std::int64_t>(0, until - std::max(from, end));
        end = std::max(end, until);
    }
    s.use.made_seconds = static_cast<double>(total) * 1e-9;
    const auto thrown = read_thrown(s.dir);
    s.use.thrown_before = static_cast<std::uint64_t>(std::ranges::count_if(keys, [&](const core::Sha256& k) { return thrown.contains(k); }));
}

void submit_write(const std::shared_ptr<SessionState>& s) {
    jobs::run({.name = "cache.use", .subsystem = "assets", .fn = [s] {
        const std::lock_guard file(s->file);
        write_uses(*s);
        if (!s->said) judge_growth(*s, false);
    }, .signal = &s->written, .background = true});
    s->scheduling.fetch_sub(1, std::memory_order_release);
}

// under the use table's mutex: the session is taken for a job when its list is due
bool take_due(SessionState& s, std::int64_t now) {
    if (s.writing || s.unwritten.empty() || now - s.written_ns < kWriteEveryNs) return false;
    s.writing = true;
    s.scheduling.fetch_add(1, std::memory_order_acquire);
    return true;
}

template <typename F>
void each_session(const std::string& folder_key, F&& fn) {
    UseTable& table = use_table();
    if (table.active.load(std::memory_order_acquire) == 0) return;
    const std::lock_guard lock(table.mutex);
    const auto it = table.by_folder.find(folder_key);
    if (it == table.by_folder.end()) return;
    for (SessionState* s : it->second) fn(*s);
}

std::string size_text(std::uint64_t bytes) {
    char text[48];
    if (bytes >= std::uint64_t{1} << 30) std::snprintf(text, sizeof text, "%.2f GiB", static_cast<double>(bytes) / static_cast<double>(std::uint64_t{1} << 30));
    else if (bytes >= std::uint64_t{1} << 20) std::snprintf(text, sizeof text, "%.1f MiB", static_cast<double>(bytes) / static_cast<double>(std::uint64_t{1} << 20));
    else std::snprintf(text, sizeof text, "%llu bytes", static_cast<unsigned long long>(bytes));
    return text;
}

// The bound a project with this set takes: a quarter more, in whole units of the largest that fits.
std::string bound_for(std::uint64_t used) {
    const std::uint64_t want = used + used / 4;
    for (const auto& [shift, unit] : {std::pair{30, 'G'}, std::pair{20, 'M'}})
        if (want >= std::uint64_t{1} << shift) return std::to_string((want + (std::uint64_t{1} << shift) - 1) >> shift) + unit;
    return std::to_string((want >> 10) + 1) + 'K';
}

std::string settings_line(std::uint64_t used) { return "\"settings\": {\"cache\": {\"derivation_max_bytes\": \"" + bound_for(used) + "\"}}"; }

}  // namespace

bool parse_key(std::string_view hex, core::Sha256& out) noexcept {
    if (hex.size() != 64) return false;
    const auto digit = [](char c) noexcept { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (std::size_t i = 0; i < 32; ++i) {
        const int high = digit(hex[2 * i]), low = digit(hex[2 * i + 1]);
        if (high < 0 || low < 0) return false;
        out.bytes[i] = static_cast<std::uint8_t>(high * 16 + low);
    }
    return true;
}

bool parse_use(std::string_view text, UsedKeys& keys) {
    bool whole = text.starts_with(kUseHeader), counted = false;
    std::uint64_t lines = 0;
    for (bool first = whole; !text.empty(); first = false) {
        const std::size_t eol = text.find('\n');
        const std::string_view line = text.substr(0, eol);
        const bool cut = eol == std::string_view::npos;
        text = cut ? std::string_view() : text.substr(eol + 1);
        if (cut) whole = false;
        if (first) continue;
        counted = false;
        std::uint64_t n = 0;
        if (line.starts_with("= ")) {
            const auto r = std::from_chars(line.data() + 2, line.data() + line.size(), n);
            counted = r.ec == std::errc{} && r.ptr == line.data() + line.size() && n == lines;
            if (!counted) whole = false;
            continue;
        }
        core::Sha256 key;
        if (!parse_key(line.substr(0, 64), key)) { whole = false; continue; }
        const auto r = std::from_chars(line.data() + std::min<std::size_t>(line.size(), 65), line.data() + line.size(), n);
        if (line.size() < 66 || line[64] != ' ' || r.ec != std::errc{} || r.ptr != line.data() + line.size()) whole = false;
        keys.try_emplace(key, n);
        ++lines;
    }
    return whole && counted;
}

void read_uses(const std::string& dir, UseReading& out, bool clean) {
    JAGE_PROFILE_ZONE("read-uses", "assets");
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir, platform::EngineFolderOnly{});
    const std::string folder = platform::join(dir, kUseFolder);
    const std::int64_t now = platform::wall_ns();
    std::int64_t newest = 0;
    std::vector<ListFile> lists;
    if (!find_lists(folder, now, lists, newest)) { out.failed = true; return; }
    std::size_t whole = 0, unfinished = 0;
    for (std::size_t i = 0; i < lists.size(); ++i) {
        const ListFile& l = lists[i];
        if (i == 0 || lists[i - 1].kind != l.kind) whole = unfinished = 0;
        const std::string path = platform::join(folder, l.name);
        if (l.runs) out.spare_since_ns = std::min(out.spare_since_ns, now - 3 * kWriteEveryNs);  // what it used just now is not in its list yet
        if (!l.runs && (whole >= kKeptSessions || (!l.done && unfinished >= kKeptSessions) || l.started < newest - kSessionAgeNs)) {
            if (clean) (void)platform::remove_file(path);
            continue;
        }
        if (!l.done) ++unfinished;
        std::string text;
        if (!platform::read_text(path, text)) {
            if (platform::exists(path)) out.failed = true;
            continue;
        }
        // what a damaged list no longer names has a file time of its session or of the day before
        if (!parse_use(text, out.keys)) out.spare_since_ns = std::min(out.spare_since_ns, l.started - kDayNs - kDayNs / 24);
        else if (l.done) ++whole;
    }
}

void note_thrown(const std::string& dir, std::string_view lines) {
    const std::string folder = platform::join(dir, kUseFolder), path = platform::join(folder, kThrownFile);
    if (!platform::is_directory(folder)) return;  // no session ever ran on this cache
    platform::FileInfo info;
    if (platform::stat(path, info) && info.size > kThrownMost) {
        std::string text;
        if (platform::read_text(path, text)) {
            const std::size_t from = text.find('\n', text.size() / 2);
            if (from == std::string::npos || !platform::write_text(path, std::string_view(text).substr(from + 1))) (void)platform::remove_file(path);
        }
    }
    platform::AppendFile thrown;
    if (thrown.open(path)) (void)thrown.write(lines);
}

std::unordered_set<core::Sha256, KeyHash> read_thrown(const std::string& dir) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, dir, platform::EngineFolderOnly{});
    std::unordered_set<core::Sha256, KeyHash> out;
    std::string text;
    if (!platform::read_text(platform::join(platform::join(dir, kUseFolder), kThrownFile), text)) return out;
    for (std::string_view rest = text; !rest.empty();) {
        const std::size_t eol = rest.find('\n');
        core::Sha256 key;
        if (parse_key(rest.substr(0, eol), key)) out.insert(key);
        rest = eol == std::string_view::npos ? std::string_view() : rest.substr(eol + 1);
    }
    return out;
}

bool note_used(const std::string& folder_key, const core::Sha256& key, std::uint64_t size) {
    std::vector<std::shared_ptr<SessionState>> due;
    bool unlisted = false;
    each_session(folder_key, [&](SessionState& s) {
        if (!s.used.try_emplace(key, size).second) return;
        s.used_bytes += size;
        const std::int64_t now = platform::monotonic_ns();
        s.new_ns.store(now, std::memory_order_relaxed);
        if (!s.writes) return;
        unlisted = true;
        s.unwritten.emplace_back(key, size);
        s.waiting.store(true, std::memory_order_release);
        if (take_due(s, now)) due.push_back(s.shared_from_this());
    });
    for (const std::shared_ptr<SessionState>& s : due) submit_write(s);
    return unlisted;
}

void write_pending(const std::string& folder_key) {
    std::vector<std::shared_ptr<SessionState>> open;
    each_session(folder_key, [&](SessionState& s) {
        if (s.unwritten.empty()) return;
        s.scheduling.fetch_add(1, std::memory_order_acquire);  // its end waits for this write
        open.push_back(s.shared_from_this());
    });
    for (const std::shared_ptr<SessionState>& s : open) {
        {
            const std::lock_guard file(s->file);
            write_uses(*s);
        }
        s->scheduling.fetch_sub(1, std::memory_order_release);
    }
}

void note_missed(const std::string& folder_key, const core::Sha256& key) {
    each_session(folder_key, [&](SessionState& s) {
        if (s.starting) s.missed.try_emplace(key, platform::monotonic_ns());
    });
}

void note_made(const std::string& folder_key, const core::Sha256& key) {
    each_session(folder_key, [&](SessionState& s) {
        if (!s.starting) return;
        const std::int64_t now = platform::monotonic_ns();
        const auto asked = s.missed.find(key);
        s.made.try_emplace(key, SessionState::Span{asked != s.missed.end() ? asked->second : now, now});
    });
}

void add_session_uses(const std::string& folder_key, UsedKeys& out) {
    each_session(folder_key, [&](const SessionState& s) { out.insert(s.used.begin(), s.used.end()); });
}

std::uint64_t settled(const std::string& folder_key) {
    UseTable& table = use_table();
    const std::lock_guard lock(table.mutex);
    const auto it = table.settled.find(folder_key);
    return it != table.settled.end() ? it->second : 0;
}

void settle(const std::string& folder_key, std::uint64_t bytes) {
    UseTable& table = use_table();
    const std::lock_guard lock(table.mutex);
    if (bytes == 0) table.settled.erase(folder_key);
    else table.settled[folder_key] = bytes;
}

void forget_uses(const std::string& dir, const std::string& folder_key, const std::set<std::string>& kept) {
    each_session(folder_key, [&](SessionState& s) {
        std::erase_if(s.used, [&](const auto& e) { return !kept.contains(e.first.hex()); });
        s.used_bytes = 0;
        for (const auto& [key, size] : s.used) s.used_bytes += size;
        s.unwritten.clear();
        s.waiting.store(false, std::memory_order_release);
    });
    settle(folder_key, 0);
    (void)platform::remove_directory(platform::join(dir, kUseFolder));  // a session that goes on writes its list anew
}

}  // namespace detail

DerivationCache::UseSession::UseSession(DerivationCache& cache, std::string_view kind, bool tells) : state_(std::make_shared<detail::SessionState>()) {
    detail::SessionState& s = *state_;
    s.dir = cache.dir_;
    s.folder_key = cache.hold_dir_key_;
    s.kind = core::finding_text(kind, 200);
    s.limit = cache.max_bytes();
    s.tells = tells;
    s.writes = !cache.read_only_;
    const std::int64_t now = platform::monotonic_ns();
    s.written_ns = now - detail::kWriteEveryNs;  // the first use is due at once: its list tells other processes that this one lives
    s.new_ns.store(now, std::memory_order_relaxed);
    detail::UseTable& table = detail::use_table();
    const std::lock_guard lock(table.mutex);
    table.by_folder[s.folder_key].push_back(&s);
    table.active.fetch_add(1, std::memory_order_release);
}

DerivationCache::UseSession::~UseSession() { (void)finish(); }

void DerivationCache::UseSession::started(std::function<void(const Use&)> told) {
    detail::SessionState& s = *state_;
    if (ended_) return;
    {
        const std::lock_guard lock(detail::use_table().mutex);
        if (!std::exchange(s.starting, false)) return;
    }
    jobs::run({.name = "cache.use-start", .subsystem = "assets", .fn = [state = state_, told = std::move(told)] {
        detail::SessionState& of = *state;
        const std::lock_guard file(of.file);
        detail::write_uses(of);
        if (!std::exchange(of.whole, true) && !of.path.empty()) {
            const platform::EngineRootAccess own_folder(platform::EngineRoot::Derived, of.dir, platform::EngineFolderOnly{});
            const std::string done = of.path.substr(0, of.path.size() - std::string_view(".run").size()) + ".done";
            if (platform::rename(of.path, done)) of.path = done;
        }
        detail::judge(of);
        detail::count_made(of);
        if (told) told(of.use);
    }, .signal = &s.written, .background = true});
}

void DerivationCache::UseSession::tick() {
    detail::SessionState& s = *state_;
    if (ended_ || !s.waiting.load(std::memory_order_acquire)) return;
    {
        const std::lock_guard lock(detail::use_table().mutex);
        if (!detail::take_due(s, platform::monotonic_ns())) return;
    }
    detail::submit_write(state_);
}

std::int64_t DerivationCache::UseSession::quiet_ns() const noexcept { return platform::monotonic_ns() - state_->new_ns.load(std::memory_order_relaxed); }

DerivationCache::UseSession::Use DerivationCache::UseSession::finish() {
    detail::SessionState& s = *state_;
    const auto quiet = [&s] {
        while (s.scheduling.load(std::memory_order_acquire) != 0) std::this_thread::yield();
        jobs::wait(s.written);
        const std::lock_guard file(s.file);
        detail::write_uses(s);
        detail::judge_growth(s, true);
    };
    if (!std::exchange(ended_, true)) {
        quiet();
        {
            detail::UseTable& table = detail::use_table();
            const std::lock_guard lock(table.mutex);
            const auto it = table.by_folder.find(s.folder_key);
            std::erase(it->second, &s);  // from here on nobody takes the session for a job
            if (it->second.empty()) table.by_folder.erase(it);
            table.active.fetch_sub(1, std::memory_order_release);
        }
        quiet();
        if (!s.whole && !s.path.empty()) detail::drop_unfinished(s.dir);
    }
    const std::lock_guard file(s.file);
    return s.use;
}

std::string DerivationCache::UseSession::made_text(const Use& use) {
    char text[160];
    std::snprintf(text, sizeof text, "derived in this start: %llu entries in %.1f s, %llu of them thrown away before", static_cast<unsigned long long>(use.made), use.made_seconds,
                  static_cast<unsigned long long>(use.thrown_before));
    return text;
}

std::string DerivationCache::UseSession::over_text(const Use& use) {
    return "this project uses " + detail::size_text(use.kept_bytes) + " of derived data and its cache keeps " + detail::size_text(use.limit) + ": write " + detail::settings_line(use.kept_bytes) +
           " into project.json (nothing it uses is thrown away, but older versions have no room)";
}

DerivationCacheUse derivation_cache_use(std::string_view root) {
    DerivationCacheUse out;
    const std::string dir = platform::join(root, "cache/derived");
    out.limit = derivation_cache_max_bytes_for_project(root);
    std::vector<platform::FileInfo> shards, files;
    if (!platform::list_if_there(dir, shards)) return out;
    detail::UseReading uses;
    detail::read_uses(dir, uses, false);
    if (uses.failed) return out;
    out.read = true;
    for (const platform::FileInfo& shard : shards) {
        if (!shard.directory || shard.name.size() != 2 || !platform::list_directory(platform::join(dir, shard.name), files)) continue;
        for (const platform::FileInfo& f : files) {
            core::Sha256 key;
            if (f.directory || !detail::parse_key(f.name, key)) continue;
            ++out.entries;
            out.bytes += f.size;
            if (!uses.keys.contains(key)) continue;
            ++out.used_entries;
            out.used_bytes += f.size;
        }
    }
    out.low_disk = out.entries != 0 && platform::detail::free_disk_seen(dir, out.free_bytes) && out.free_bytes < detail::kDiskFloor;
    return out;
}

namespace {

// cache: what the project's last sessions use of its derived data against the bound, and the room its disk has
void check_cache(const core::DoctorScope& scope, std::vector<core::Finding>& out) {
    if (scope.project.empty()) return;
    using Severity = core::Finding::Severity;
    const DerivationCacheUse use = derivation_cache_use(scope.project);
    const std::string dir = platform::join(scope.project, "cache/derived");
    const auto add = [&](std::string id, Severity severity, std::string summary, std::string fix) { out.push_back({std::move(id), severity, std::move(summary), dir, std::move(fix), false}); };
    if (!use.read) { add("cache.derived", Severity::Warning, "the project's derived data does not read", "check that the folder can be read"); return; }
    const std::string holds = "derived data " + detail::size_text(use.bytes) + ", used by the last sessions " + detail::size_text(use.used_bytes);
    if (use.limit == 0) add("cache.derived", Severity::Ok, holds + ", no limit", {});
    else if (use.used_bytes > use.limit) add("cache.derived", Severity::Warning, holds + ", over the limit of " + detail::size_text(use.limit), "write " + detail::settings_line(use.used_bytes) + " into project.json");
    else add("cache.derived", Severity::Ok, holds + ", limit " + detail::size_text(use.limit), {});
    if (use.low_disk)
        add("cache.disk", Severity::Warning, detail::size_text(use.free_bytes) + " free for the project's derived data, which grows past its limit only above " + detail::size_text(detail::kDiskFloor),
            "free space on that volume: what the cache cannot keep is made again at every start");
}

}  // namespace

JAGE_DOCTOR_CHECK("cache", "assets", &check_cache, nullptr);

}  // namespace jage::assets
