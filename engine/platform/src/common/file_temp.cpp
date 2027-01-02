// Scoped temporary directories with dead-owner sweep and JAGE_KEEP_TEST_TEMP support (manual 01, 02).
#include <atomic>
#include <cstdlib>
#include <cstdint>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__linux__) || defined(__APPLE__)
#include <pthread.h>
#endif

#include "jage/core/diagnostics.hpp"
#include "jage/core/file_access.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "file_internal.hpp"

namespace jage::platform {
namespace {

std::atomic<std::uint64_t> g_temp_seq{0};
std::mutex g_sweep_mutex;
std::vector<std::pair<std::string, std::string>> g_swept;

// the engine names its folders there, looks for a free name and sweeps ended owners, also inside an MCP call
EngineRootAccess temp_access() { return EngineRootAccess(EngineRoot::Platform, temp_directory()); }

bool keep_temp_enabled() noexcept {
    std::string v;
    return get_env("JAGE_KEEP_TEST_TEMP", v) && v == "1";
}

std::string sanitize_tag(std::string_view tag) {
    std::string out;
    out.reserve(tag.empty() ? 4 : tag.size());
    for (const char c : tag) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        out.push_back(ok ? c : '-');
    }
    return out.empty() ? std::string("temp") : out;
}

bool parse_owner_pid(std::string_view name, std::string_view prefix, std::uint32_t& pid_out) noexcept {
    if (!name.starts_with(prefix) || name.starts_with("jage-t-cmake-")) return false;
    const std::string_view rest = name.substr(prefix.size());
    const std::size_t dash = rest.find('-');
    if (dash == 0 || dash == std::string_view::npos) return false;
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < dash; ++i) {
        const char c = rest[i];
        if (c < '0' || c > '9') return false;
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
        if (value > std::numeric_limits<std::uint32_t>::max()) return false;
    }
    if (value == 0) return false;
    pid_out = static_cast<std::uint32_t>(value);
    return true;
}

bool remove_entry_best_effort(std::string_view path, bool retry) noexcept {
    if (!exists(path)) return true;
    if (is_directory(path) ? remove_directory(path) : remove_file(path)) return true;
    if (!exists(path) || !retry) return !exists(path);
#if defined(_WIN32)
    constexpr std::int64_t kBudgetNs = 5'000'000'000LL;
    const std::int64_t deadline = monotonic_ns() + kBudgetNs;
    std::int64_t wait_ms = 10;
    while (monotonic_ns() < deadline) {
        sleep_ns(wait_ms * 1'000'000LL);
        if (!exists(path)) return true;
        if (is_directory(path) ? remove_directory(path) : remove_file(path)) return true;
        if (!exists(path)) return true;
        wait_ms = wait_ms < 250 ? wait_ms * 2 : 250;
    }
#endif
    return !exists(path);
}

void sweep_once_for(std::string_view root, std::string_view prefix) noexcept {
    bool should_sweep = false;
    {
        std::lock_guard lock(g_sweep_mutex);
        const std::pair<std::string, std::string> key{std::string(root), std::string(prefix)};
        bool seen = false;
        for (const auto& entry : g_swept) {
            if (entry == key) { seen = true; break; }
        }
        if (!seen) {
            g_swept.push_back(key);
            should_sweep = true;
        }
    }
    if (should_sweep) sweep_dead_temp_dirs(prefix);
}

// never destroyed: a job may still ask for the path while the process exits
struct ProcessTemp {
    std::mutex mutex;
    std::string path;
    std::uint32_t owner = 0;
    bool made = false;
    bool registered = false;  // a child made by fork keeps the parent's registration
};

ProcessTemp* make_process_temp() noexcept;

ProcessTemp& process_temp() noexcept {
    static ProcessTemp* const temp = make_process_temp();
    return *temp;
}

#if defined(__linux__) || defined(__APPLE__)
// the old path's buffer after a reset, held through a volatile store so a leak check still finds it referenced
const char* volatile g_forked_path = nullptr;

// a fork child's copy of the lock may be held by a thread it does not have; only then a fresh lock and state
void process_temp_fork_child() noexcept {
    ProcessTemp& t = process_temp();
    if (t.mutex.try_lock()) {
        t.mutex.unlock();
        return;
    }
    g_forked_path = t.path.data();
    ::new (static_cast<void*>(&t.mutex)) std::mutex;
    ::new (static_cast<void*>(&t.path)) std::string;
    t.owner = 0;
    t.made = false;
}
#endif

ProcessTemp* make_process_temp() noexcept {
    ProcessTemp* const temp = new ProcessTemp;
#if defined(__linux__) || defined(__APPLE__)
    (void)::pthread_atfork(nullptr, nullptr, &process_temp_fork_child);
#endif
    return temp;
}

// the next name nothing lies at: an ended process of this pid, or another user, may have taken one
void name_process_temp(ProcessTemp& t) {
    const std::string before = join(temp_directory(), std::string(kTempPrefix) + std::to_string(current_process_id()) + "-");
    do t.path = before + std::to_string(g_temp_seq.fetch_add(1, std::memory_order_relaxed)) + "-process";
    while (exists(t.path) || is_link(t.path));
    t.made = false;
}

// the folder's path under the caller's lock, new for a child made by fork
std::string named_process_temp(ProcessTemp& t) {
    if (const std::uint32_t self = current_process_id(); t.owner != self) {
        name_process_temp(t);
        t.owner = self;
    }
    return t.path;
}

// one attempt and no diagnostic: a folder still in use at exit, or a lock held then, goes with the next process's sweep
void remove_process_temp() noexcept {
    ProcessTemp& t = process_temp();
    const std::unique_lock lock(t.mutex, std::try_to_lock);
    if (!lock.owns_lock() || !t.made || t.owner != current_process_id()) return;
    if (keep_temp_enabled()) {
        if (is_directory(t.path)) (void)write_text(join(t.path, ".jage-keep"), "kept by JAGE_KEEP_TEST_TEMP=1\n");
        return;
    }
    (void)remove_entry_best_effort(t.path, false);
}

// core's commands read and write through these
[[maybe_unused]] const bool g_core_file_access = [] {
    core::set_file_access({[](std::string_view path, std::string& out) {
                               std::vector<std::uint8_t> bytes;
                               const std::optional<bool> stream = detail::read_stream(path, bytes);
                               if (stream ? !*stream : !read_file(path, bytes)) return false;
                               out.assign(bytes.begin(), bytes.end());
                               return true;
                           },
                           [](std::string_view path, std::string_view bytes) {
                               OutputFile file;
                               return file.open(path) && file.write(bytes);
                           }});
    return true;
}();

}  // namespace

std::string process_temp_path() {
    const EngineRootAccess own = temp_access();
    ProcessTemp& t = process_temp();
    const std::lock_guard lock(t.mutex);
    return named_process_temp(t);
}

std::string process_temp_directory() {
    const EngineRootAccess own = temp_access();
    ProcessTemp& t = process_temp();
    const std::lock_guard lock(t.mutex);
    if (const std::string path = named_process_temp(t); t.made && is_directory(path)) return path;
    t.made = false;
    if (!is_directory(parent_path(t.path))) name_process_temp(t);  // the temp folder itself went
    const std::string root(parent_path(t.path));
    if (!keep_temp_enabled()) {
        for (const std::string_view prefix : {kTempPrefix, std::string_view("jage-mips-"), std::string_view("clr-debug-pipe-"), std::string_view("dotnet-diagnostic-")}) sweep_once_for(root, prefix);
    }
    (void)create_directories(root);
    for (int tries = 0; tries < 64 && !t.made; ++tries) {
        bool taken = false;
        t.made = detail::create_private_directory(t.path, taken);
        if (!t.made && !taken) break;
        if (taken) name_process_temp(t);
    }
    if (t.made && !t.registered) {
        (void)std::atexit(&remove_process_temp);
        add_exit_cleanup(&remove_process_temp);
        t.registered = true;
    }
    return t.path;
}

void sweep_dead_temp_dirs(std::string_view prefix) noexcept {
    const EngineRootAccess own = temp_access();
    if (prefix.empty()) return;
    const std::string root = temp_directory();
    if (root.empty() || !is_directory(root)) return;
    std::vector<FileInfo> entries;
    if (!list_directory(root, entries)) return;
    const std::uint32_t self = current_process_id();
    for (const FileInfo& e : entries) {
        std::uint32_t owner = 0;
        if (!parse_owner_pid(e.name, prefix, owner) || owner == self) continue;
        if (process_alive(owner)) continue;
        const std::string full = join(root, e.name);
        if (e.directory && exists(join(full, ".jage-keep"))) continue;
        (void)remove_entry_best_effort(full, false);
    }
}

bool create_new_private_directory(std::string_view path) {
    const auto parent = parent_path(path);
    bool taken = false;
    return !path.empty() && (parent.empty() || create_directories(parent)) &&
           detail::create_private_directory(path, taken) && create_private_directories(path);
}

ScopedTempDir ScopedTempDir::private_in(std::string_view folder, std::string_view tag) {
    ScopedTempDir dir;
    if (folder.empty()) return dir;
    const auto seq = g_temp_seq.fetch_add(1, std::memory_order_relaxed);
    const auto path = join(folder, sanitize_tag(tag) + "-" + std::to_string(current_process_id()) + "-" + std::to_string(seq));
    if (create_new_private_directory(path)) dir.path_ = path;
    return dir;
}

ScopedTempDir::ScopedTempDir(std::string_view tag, bool create_now, std::string_view prefix, bool emit_kept)
    : emit_kept_(emit_kept) {
    const std::string root = temp_directory();
    if (!keep_temp_enabled()) {
        sweep_once_for(root, prefix);
        // the debugger pipes and diagnostics socket a CoreCLR of a killed process leaves (its own exit removes them)
        sweep_once_for(root, "clr-debug-pipe-");
        sweep_once_for(root, "dotnet-diagnostic-");
    }
    const std::uint64_t seq = g_temp_seq.fetch_add(1, std::memory_order_relaxed);
    path_ = join(root, std::string(prefix) + std::to_string(current_process_id()) + "-" + std::to_string(seq) + "-" + sanitize_tag(tag));
    if (create_now) (void)create_directories(path_);
}

ScopedTempDir::ScopedTempDir(ScopedTempDir&& other) noexcept
    : path_(std::move(other.path_)), emit_kept_(other.emit_kept_), kept_(other.kept_) {
    other.path_.clear();
    other.kept_ = false;
}

ScopedTempDir& ScopedTempDir::operator=(ScopedTempDir&& other) noexcept {
    if (this == &other) return *this;
    cleanup();
    path_ = std::move(other.path_);
    emit_kept_ = other.emit_kept_;
    kept_ = other.kept_;
    other.path_.clear();
    other.kept_ = false;
    return *this;
}

ScopedTempDir::~ScopedTempDir() { cleanup(); }

std::string ScopedTempDir::child(std::string_view relative) const { return join(path_, relative); }

bool ScopedTempDir::create() {
    if (path_.empty()) return false;
    return create_directories(path_);
}

bool ScopedTempDir::remove_now() {
    if (path_.empty()) return true;
    return remove_entry_best_effort(path_, true);
}

void ScopedTempDir::cleanup() noexcept {
    if (path_.empty()) return;
    if (keep_temp_enabled()) {
        kept_ = true;
        if (is_directory(path_)) (void)write_text(join(path_, ".jage-keep"), "kept by JAGE_KEEP_TEST_TEMP=1\n");
        if (emit_kept_ && exists(path_)) core::emit(core::Severity::Info, "platform", "kept temp dir: " + path_);
        return;
    }
    if (!remove_entry_best_effort(path_, true))
        core::emit(core::Severity::Warning, "platform", "could not remove temp dir: " + path_);
}

}  // namespace jage::platform
