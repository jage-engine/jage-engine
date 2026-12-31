#include "role_folder_internal.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/apple_system.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

#if JAGE_OS_MACOS || defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
constexpr bool kRoleFolders = true;
#else
constexpr bool kRoleFolders = false;
#endif
constexpr int kInstances = 64;
constexpr std::string_view kClaimLock = "jage-role.lock";  // in every role folder: what makes a folder a role folder
constexpr std::string_view kMigrationLock = ".jage-role-migration.lock";
constexpr std::string_view kLayoutMark = "jage-layout";
constexpr std::string_view kMovedNote = "jage-moved.txt";
constexpr std::string_view kAside = ".jage-moving";
constexpr std::int64_t kMigrationWaitNs = 10'000'000'000;

struct Claim {
    std::mutex mutex;
    ProcessRole role = ProcessRole::Client;
    ProcessRole heir = ProcessRole::Client;
    int instance = 1;
    bool claimed = false;
    FileLock lock;
};

Claim& claim() {
    static Claim c;
    return c;
}

std::string folder_name(ProcessRole role, int instance) {
    std::string name(process_role_name(role));
    if (instance > 1) name += "-" + std::to_string(instance);
    return name;
}

bool role_folder_name(std::string_view name) {
    for (const ProcessRole role : {ProcessRole::Client, ProcessRole::Host, ProcessRole::Server}) {
        const std::string_view head = process_role_name(role);
        if (!name.starts_with(head)) continue;
        std::string_view rest = name.substr(head.size());
        if (rest.empty()) return true;
        if (rest.size() < 2 || rest.front() != '-') continue;
        rest.remove_prefix(1);
        bool digits = true;
        for (const char c : rest) digits = digits && c >= '0' && c <= '9';
        if (digits) return true;
    }
    return false;
}

bool marked(const std::string& folder) { return exists(join(folder, kClaimLock)); }

// Creates `folder` as a role folder: its claim lock file is the mark, whoever holds it.
bool make_role_folder(const std::string& folder) {
    if (!create_directories(folder)) return false;
    if (marked(folder)) return true;
    if (reopen_own_folder(folder)) core::emit(core::Severity::Info, "platform", reopened_text(folder));
    FileLock touch;
    (void)touch.acquire(join(folder, kClaimLock));
    return marked(folder);
}

bool layout_pending(const std::string& folder) { return !exists(join(folder, kLayoutMark)); }

// A scanner or an indexer that opens a new lock file on Windows holds it a moment: a busy lock is asked again briefly there.
bool acquire_claim(FileLock& lock, const std::string& path, bool& busy) {
    busy = false;
    bool ok = lock.acquire(path, &busy);
#if defined(_WIN32)
    for (int attempt = 0; !ok && busy && attempt < 10; ++attempt) {
        sleep_ns(25'000'000);
        ok = lock.acquire(path, &busy);
    }
#endif
    return ok;
}

using Notes = std::vector<std::pair<core::Severity, std::string>>;

// The move takes the folder's migration lock, waiting for another process's move up to kMigrationWaitNs.
bool wait_for_migration(FileLock& lock, const std::string& folder, Notes& notes) {
    const std::string path = join(folder, kMigrationLock);
    const std::int64_t end = monotonic_ns() + kMigrationWaitNs;
    for (;;) {
        bool busy = false;
        if (lock.acquire(path, &busy)) return true;
        if (!busy) {
            notes.emplace_back(core::Severity::Warning, "the lock " + path + " did not open: the files from before role folders stay where they are this start");
            return false;
        }
        if (monotonic_ns() >= end) {
            notes.emplace_back(core::Severity::Warning, "another process has held " + path + " for more than 10 s: this start leaves the files from before role folders to it");
            return false;
        }
        sleep_ns(20'000'000);
    }
}

// A game's own folder named like a role folder is no role folder: it moves aside until the heir moves it into its folder.
void set_aside(const std::string& folder, Notes& notes) {
    std::vector<FileInfo> entries;
    if (!list_directory(folder, entries)) return;
    for (const FileInfo& e : entries) {
        if (!e.directory || e.link || !role_folder_name(e.name) || marked(join(folder, e.name))) continue;
        std::string error;
        if (!rename_new(join(folder, e.name), join(folder, e.name + std::string(kAside)), nullptr, &error))
            notes.emplace_back(core::Severity::Warning, join(folder, e.name) + " holds no role folder and did not move aside: " + error);
    }
}

struct Moved {
    std::size_t moved = 0, failed = 0;  // failed: an error other than an entry both places hold
};

// `from` moves to `to` without replacing anything; a folder both hold merges entry by entry, and a file both hold stays with a Warning.
void move_entry(const std::string& from, const std::string& to, bool folder, Moved& count, Notes& notes) {
    bool taken = false;
    std::string error;
    if (rename_new(from, to, &taken, &error)) {
        ++count.moved;
        return;
    }
    if (taken && folder && is_directory(to)) {
        std::vector<FileInfo> entries;
        if (!list_directory(from, entries)) {
            ++count.failed;
            notes.emplace_back(core::Severity::Warning, from + " could not be listed to merge into " + to);
            return;
        }
        for (const FileInfo& e : entries) move_entry(join(from, e.name), join(to, e.name), e.directory && !e.link, count, notes);
        std::vector<FileInfo> left;
        if (list_directory(from, left) && left.empty()) (void)remove_directory(from);
        return;
    }
    if (!taken) ++count.failed;
    notes.emplace_back(core::Severity::Warning, taken ? from + " from before role folders stays where it is: " + to + " is there already" : from + " did not move to " + to + ": " + error);
}

// Whether `folder` holds anything beyond the role folders, the move's own files and what `ignore` names.
bool holds_files(const std::string& folder, std::string_view ignore) {
    std::vector<FileInfo> entries;
    if (!list_directory(folder, entries)) return false;
    for (const FileInfo& e : entries) {
        const std::string_view name = e.name;
        if (name == ignore || name == kMigrationLock || name == kLayoutMark || name == kMovedNote || name == "annotations") continue;
        if (e.directory && !e.link && role_folder_name(name) && marked(join(folder, e.name))) continue;
        return true;
    }
    return false;
}

// The entries `folder` held before role folders: all of them into `own` for the heir (crash records into `server`), crash records only for any other.
void adopt_previous_layout(const std::string& folder, const std::string& own, const std::string& server, bool heir, bool note, Notes& notes) {
    if (folder.empty() || !is_directory(folder) || !layout_pending(folder)) return;
    set_aside(folder, notes);
    std::vector<FileInfo> entries;
    if (!list_directory(folder, entries)) return;
    Moved moved, moved_crash;
    for (const FileInfo& e : entries) {
        const std::string_view name = e.name;
        if (name == kMigrationLock || name == kLayoutMark || name == kMovedNote || name == "annotations") continue;
        if (e.directory && !e.link && role_folder_name(name) && marked(join(folder, e.name))) continue;
        const bool crash = name.starts_with("jage-server-crash");
        if (!heir && !crash) continue;
        const std::string& into = crash ? server : own;
        if (!make_role_folder(into)) {
            ++(crash && !heir ? moved_crash : moved).failed;
            notes.emplace_back(core::Severity::Warning, "the role folder " + into + " could not be made: " + join(folder, e.name) + " stays where it is");
            continue;
        }
        const std::string_view target = name.ends_with(kAside) && role_folder_name(name.substr(0, name.size() - kAside.size())) ? name.substr(0, name.size() - kAside.size()) : name;
        move_entry(join(folder, e.name), join(into, target), e.directory && !e.link, crash && !heir ? moved_crash : moved, notes);
    }
    const auto entries_of = [](std::size_t n) { return std::to_string(n) + (n == 1 ? " entry" : " entries"); };
    const auto line = [&](const Moved& m, const std::string& into) {
        if (m.moved > 0) notes.emplace_back(core::Severity::Info, "moved " + entries_of(m.moved) + " of " + folder + " from before role folders into " + into);
        if (m.failed > 0) notes.emplace_back(core::Severity::Warning, entries_of(m.failed) + " of " + folder + " did not move: the next start tries again");
    };
    line(moved_crash, server);
    if (!heir) return;
    line(moved, own);
    if (note && moved.moved > 0)
        (void)write_text(join(folder, kMovedNote), "The files of this folder moved into " + own + " when the game first ran with role folders (JAGE manual 04, \"Role folders\").\n"
                                                   "An older build of the game reads this folder: to use them with it, move the contents of " + own + " back here and delete " +
                                                   join(folder, kLayoutMark) + ", so that the next start of a newer build moves them again.\n");
    if (moved.failed == 0 && !write_text(join(folder, kLayoutMark), "2\n"))
        notes.emplace_back(core::Severity::Warning, "the mark " + join(folder, kLayoutMark) + " could not be written: the next start moves again");
}

// the engine's own folders (installs, editor state) keep their place and their layout
bool engine_product(std::string_view name) { return name == kEngineFolder || name == "jage"; }

}  // namespace

bool detail::marked_game_folder(const std::string& folder) {
    if constexpr (!kRoleFolders) return true;
    if (exists(join(folder, kLayoutMark))) return true;
    std::vector<FileInfo> entries;
    if (!list_directory(folder, entries)) return false;
    for (const FileInfo& e : entries) if (e.directory && !e.link && role_folder_name(e.name) && marked(join(folder, e.name))) return true;
    return false;
}
bool detail::holds_no_file(const std::string& folder) {
    std::vector<FileInfo> entries, below;
    if (!list_directory(folder, entries)) return false;
    for (const FileInfo& e : entries) if (!e.directory || e.link || !list_directory(join(folder, e.name), below) || !below.empty()) return false;
    return true;
}
namespace {
void mark_folder_of(std::string_view name) {
    if constexpr (!kRoleFolders) return;
    if (name.empty() || engine_product(name) || !detail::reaches_game_folders()) return;
    const std::string folder = join(product_data_directory(name), folder_name(ProcessRole::Client, 1));
    if (!is_directory(folder)) (void)make_role_folder(folder);  // a folder of that name without the lock is the game's own: a claim moves it aside
}
}  // namespace
void mark_game_folder() {
    std::string refusal;
    mark_folder_of(confined_game_name(application_name(), refusal));  // of a play through MCP: the game its server holds
}
void mark_new_game_folder(std::string_view product) {
    if constexpr (!kRoleFolders) return;
    if (product.empty() || engine_product(product) || !detail::reaches_game_folders()) return;
    for (const std::string& folder : {product_data_directory(product), user_local_data_directory(product), product_cache_directory(product)})
        if (is_directory(folder) && !detail::holds_no_file(folder)) return;  // another program's, or a game's from before the marks
    mark_folder_of(product);
}

void release_role_claim() {
    Claim& c = claim();
    std::lock_guard lock(c.mutex);
    c.lock.release();
    c.instance = 1;
    c.claimed = false;
}

void warn_relative_user_data_root(std::string_view value) {
    struct Warning {
        std::mutex mutex;
        std::string last;
    };
    static auto* warning = new Warning();
    {
        std::lock_guard lock(warning->mutex);
        if (warning->last == value) return;
        warning->last = std::string(value);
    }
    core::emit(core::Severity::Warning, "platform", "JAGE_USER_DATA_DIR is " + std::string(value) + ", not an absolute folder: the user data stays in the system's folder");
}

std::string game_data_root_override() {
    std::string value;
    if (!get_env("JAGE_GAME_DATA_DIR", value) || value.empty()) return {};
    if (is_absolute(value)) return normalize(value);
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true))
        core::emit(core::Severity::Warning, "platform", "JAGE_GAME_DATA_DIR is " + value + ", not an absolute folder: the game's data stays in the user's folders");
    return {};
}

namespace {
std::string product_directory(std::string_view product, std::string_view kind, std::string (*user)(std::string_view)) {
    const std::string root = engine_product(product) ? std::string() : game_data_root_override();
    if (root.empty()) return user(product);
    const std::string folder = join(join(root, kind), product);
    make_user_folder(folder, product);
    return folder;
}
std::string made_data_directory(std::string_view product) {
    const std::string folder = user_data_directory(product);
    make_user_folder(folder, product);
    return folder;
}
}  // namespace

std::string product_data_directory(std::string_view product) { return product_directory(product, "data", &made_data_directory); }
std::string product_cache_directory(std::string_view product) { return product_directory(product, "cache", &user_cache_directory); }

std::string_view process_role_name(ProcessRole role) noexcept {
    switch (role) {
        case ProcessRole::Client: return "client";
        case ProcessRole::Host: return "host";
        case ProcessRole::Server: return "server";
    }
    return "client";
}

bool parse_process_role(std::string_view text, ProcessRole& out) noexcept {
    for (const ProcessRole role : {ProcessRole::Client, ProcessRole::Host, ProcessRole::Server}) {
        if (text != process_role_name(role)) continue;
        out = role;
        return true;
    }
    return false;
}

ProcessRole process_role() {
    Claim& c = claim();
    std::lock_guard lock(c.mutex);
    return c.role;
}

void set_process_role(ProcessRole role) {
    Claim& c = claim();
    std::lock_guard lock(c.mutex);
    if (c.role == role) return;
    c.role = role;
    c.instance = 1;
    c.claimed = false;
    c.lock.release();
}

ProcessRole layout_heir() {
    Claim& c = claim();
    std::lock_guard lock(c.mutex);
    return c.heir;
}

void set_layout_heir(ProcessRole role) {
    Claim& c = claim();
    std::lock_guard lock(c.mutex);
    c.heir = role;
}

std::string role_folder() {
    if constexpr (!kRoleFolders) return {};
    Claim& c = claim();
    std::lock_guard lock(c.mutex);
    return folder_name(c.role, c.instance);
}

std::string role_folder_in(std::string_view base) {
    if constexpr (!kRoleFolders) return std::string(base);
    if (base.empty()) return {};
    std::string name;
    bool claimed = false, first_heir = false;
    {
        Claim& c = claim();
        std::lock_guard lock(c.mutex);
        name = folder_name(c.role, c.instance);
        claimed = c.claimed;
        first_heir = c.role == c.heir && c.instance == 1;
    }
    // before its first claim a process reads and writes the layout that claim moves
    const std::string root(base);
    if (!claimed && first_heir && layout_pending(root)) return root;
    const std::string folder = join(root, name);
    (void)make_role_folder(folder);
    return folder;
}

std::string role_data_directory(std::string_view product, ProcessRole role) {
    const std::string base = product_data_directory(product);
    if constexpr (!kRoleFolders) return base;
    if (role == layout_heir() && layout_pending(base)) return base;
    const std::string folder = join(base, process_role_name(role));
    (void)make_role_folder(folder);
    return folder;
}

bool claim_role_folder(std::string_view also) {
    if constexpr (!kRoleFolders) return true;
    const std::string name = application_name();
    const std::string base = product_data_directory(name), cache = product_cache_directory(name);
    const bool engine = engine_product(name);
    Notes notes;
    bool claimed = false;
    {
        Claim& c = claim();
        std::lock_guard lock(c.mutex);
        c.lock.release();
        c.instance = 1;
        const std::string logs(also);
        const bool logs_used = !logs.empty() && logs != base, cache_used = cache != base && cache != logs;
        const auto any_pending = [&] {
            return layout_pending(base) || (logs_used && is_directory(logs) && layout_pending(logs)) || (cache_used && is_directory(cache) && layout_pending(cache));
        };
        FileLock migration;
        const bool pending = !engine && any_pending() && wait_for_migration(migration, base, notes) && any_pending();
        const bool base_pending = pending && layout_pending(base);
        if (base_pending) set_aside(base, notes);
        for (int n = 1; n <= kInstances && !claimed; ++n) {
            const std::string folder = join(base, folder_name(c.role, n));
            if (reopen_own_folder(folder)) notes.emplace_back(core::Severity::Info, reopened_text(folder));
            if (base_pending && is_directory(folder) && !marked(folder)) {
                if (n > 1 || c.role != c.heir) continue;
                notes.emplace_back(core::Severity::Warning, folder + " holds no role folder and could not move aside: the first " + std::string(process_role_name(c.role)) +
                                                                " takes it with what it holds");
            }
            bool busy = false;
            if (create_directories(folder) && acquire_claim(c.lock, join(folder, kClaimLock), busy)) {
                c.instance = n;
                claimed = true;
            } else if (!busy) {
                notes.emplace_back(core::Severity::Warning, "the lock " + join(folder, kClaimLock) + " did not open: this process writes " + folder + " without holding it");
                c.instance = n;
                claimed = true;
            }
        }
        if (!claimed) {
            c.instance = 1;
            notes.emplace_back(core::Severity::Error, std::to_string(kInstances) + " processes of " + name + " hold every " + std::string(process_role_name(c.role)) + " folder below " + base);
        } else if (c.instance > 1) {
            notes.emplace_back(core::Severity::Info, "another " + std::string(process_role_name(c.role)) + " of " + name + " holds " + join(base, folder_name(c.role, 1)) + ": this one writes " +
                                                         join(base, folder_name(c.role, c.instance)));
        }
        c.claimed = claimed;
        const bool first_heir = claimed && c.role == c.heir && c.instance == 1;
        if (first_heir && !engine && !base_pending && !layout_pending(base)) {
            const std::string own = join(base, folder_name(c.role, 1));
            if (holds_files(base, {}) && !holds_files(own, kClaimLock))
                notes.emplace_back(core::Severity::Warning, base + " holds files beside an empty " + own + ": move them into it, or delete " + join(base, kLayoutMark) +
                                                                " and the next start moves them");
        }
        if (claimed && pending) {
            const bool heir = first_heir;
            const std::string own = folder_name(c.role, c.instance), server = folder_name(ProcessRole::Server, 1);
            adopt_previous_layout(base, join(base, own), join(base, server), heir, true, notes);
            if (logs_used) adopt_previous_layout(logs, join(logs, own), join(logs, server), heir, true, notes);
            if (heir && cache_used) adopt_previous_layout(cache, join(cache, own), join(cache, server), heir, false, notes);
        }
    }
    for (const auto& [severity, text] : notes) core::emit(severity, "platform", text);
    return claimed;
}

}  // namespace jage::platform
