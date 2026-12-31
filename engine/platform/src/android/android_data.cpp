#include "android_data.hpp"

#include <array>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"

namespace jage::platform::android {
namespace {
std::mutex migration_mutex;

constexpr std::array<std::string_view, 2> kPlayerFiles = {"player.log", "player-prev.log"};
constexpr std::string_view kDefaultName = "jage";  // kEngineFolder of an Android player

struct Cache {
    std::mutex mutex;
    std::string override_files, folder{kPersistentFolder}, files, path, reported;
};
Cache& cache() {
    static Cache c;
    return c;
}

std::string failed(std::string_view files, std::string_view reason, std::string* error) {
    std::string text = "cannot prepare Android persistent data below " + std::string(files) + ": " + std::string(reason);
    if (error != nullptr) *error = std::move(text);
    else core::emit(core::Severity::Error, "platform", text);
    return {};
}

// The newest modification time of the player's log in a folder; 0 for a folder the player never ran in.
std::int64_t player_written(std::string_view folder) {
    std::int64_t newest = 0;
    for (const std::string_view name : kPlayerFiles) {
        FileInfo info;
        const std::string file = join(folder, name);
        if (!is_link(file) && stat(file, info) && !info.directory) newest = info.modified_ns > newest ? info.modified_ns : newest;
    }
    return newest;
}

bool move_shared_folder(std::string_view root, std::string_view stage, std::string_view destination, std::string& error) {
    std::string source;
    if (is_link(join(root, kDefaultName)) || !path_inside(root, kDefaultName, source, error)) { error = "the shared legacy path is invalid"; return false; }
    if (!create_directories(stage) || !sync_directory(root)) { error = "the migration staging folder cannot be created"; return false; }
    std::vector<FileInfo> entries;
    if (!list_directory(source, entries)) { error = "the shared legacy folder cannot be listed"; return false; }
    for (const FileInfo& entry : entries) {
        if (entry.name == "installs") continue;
        const std::string target = join(stage, entry.name);
        if (exists(target) || is_link(target)) { error = "a staged migration entry conflicts with the legacy folder"; return false; }
        if (!rename(join(source, entry.name), target, &error)) return false;
        if (!sync_directory(stage) || !sync_directory(source)) { error = "the staged entry cannot be synced"; return false; }
    }
    return rename(stage, destination, &error);
}

// The folder the player used before: the one it wrote its log into last, the product's on a tie, the shared default folder last.
std::string legacy_folder(std::string_view root, std::string_view product, std::string_view folder, bool& listed) {
    std::vector<FileInfo> entries;
    listed = list_directory(root, entries);
    std::string newest, shared;
    std::int64_t newest_ns = 0;
    for (const FileInfo& entry : entries) {
        if (!entry.directory || entry.link || entry.name == "cache" || entry.name == folder || entry.name.starts_with("." + std::string(folder))) continue;
        const std::int64_t written = player_written(join(root, entry.name));
        if (written == 0) continue;
        if (entry.name == kDefaultName) shared = entry.name;
        else if (newest.empty() || written > newest_ns || (written == newest_ns && entry.name == product)) { newest = entry.name; newest_ns = written; }
    }
    return newest.empty() ? shared : newest;
}
}  // namespace

std::string persistent_directory(std::string_view files, std::string_view product, std::string* error_out, std::string_view folder) {
    const std::lock_guard guard(migration_mutex);
    if (files.empty() || !is_directory(files)) return failed(files, "the package files directory is unavailable", error_out);
    const std::string root = resolved_path(files);
    if (root.empty()) return failed(files, "the package files directory cannot be resolved", error_out);
    const std::string hidden = "." + std::string(folder), lock_name = hidden + ".lock", stage_name = hidden + "-migration";
    if (is_link(join(root, folder)) || is_link(join(root, lock_name)))
        return failed(files, "the persistent directory or migration lock is a link", error_out);
    std::string path, lock_path, stage, error;
    if (!path_inside(root, folder, path, error) || !path_inside(root, lock_name, lock_path, error))
        return failed(files, error, error_out);
    if (exists(path)) return is_directory(path) ? path : failed(files, std::string(folder) + " is not a directory", error_out);
    if (is_link(join(root, stage_name)) || !path_inside(root, stage_name, stage, error))
        return failed(files, "the migration staging path is invalid", error_out);
    FileLock lock;
    if (!lock.acquire(lock_path)) return failed(files, "the migration lock cannot be acquired", error_out);
    if (exists(path)) return is_directory(path) ? path : failed(files, std::string(folder) + " is not a directory", error_out);
    if (exists(stage)) {
        if (!move_shared_folder(root, stage, path, error)) return failed(files, error, error_out);
        if (!sync_directory(root)) return failed(files, "the package files directory cannot be synced", error_out);
        return path;
    }
    bool listed = false;
    const std::string legacy = legacy_folder(root, product, folder, listed);
    if (!listed) return failed(files, "the package files directory cannot be listed", error_out);
    if (!legacy.empty()) {
        std::string source;
        if (!path_inside(root, legacy, source, error)) return failed(files, error, error_out);
        if (legacy == kDefaultName) {
            if (!move_shared_folder(root, stage, path, error)) return failed(files, error, error_out);
        } else if (!rename(source, path, &error)) return failed(files, error, error_out);
    } else if (!create_directories(path)) {
        return failed(files, std::string(folder) + " cannot be created", error_out);
    }
    if (!sync_directory(root)) return failed(files, "the package files directory cannot be synced", error_out);
    return path;
}

void set_files_directory_override(std::string files) {
    Cache& c = cache();
    const std::lock_guard guard(c.mutex);
    c.override_files = std::move(files);
    c.files.clear();
    c.path.clear();
}

void set_persistent_folder(std::string_view name) {
    Cache& c = cache();
    const std::lock_guard guard(c.mutex);
    c.folder = name.empty() ? kPersistentFolder : name;
    c.files.clear();
    c.path.clear();
}

void forget_persistent_directory() {
    Cache& c = cache();
    const std::lock_guard guard(c.mutex);
    c.files.clear();
    c.path.clear();
}

bool package_persistent_directory(std::string_view system_files, std::string_view product, std::string& path) {
    Cache& c = cache();
    std::string error;
    {
        const std::lock_guard guard(c.mutex);
        const std::string files = c.override_files.empty() ? std::string(system_files) : c.override_files;
        if (files.empty()) return false;
        if (!c.path.empty() && c.files == files) {
            path = c.path;
            return true;
        }
        path = persistent_directory(files, product, &error, c.folder);
        if (!path.empty()) {
            c.files = files;
            c.path = path;
            c.reported.clear();
            return true;
        }
        if (c.reported == files) return true;
        c.reported = files;
    }
    core::emit(core::Severity::Error, "platform", error);
    return true;
}

}  // namespace jage::platform::android
