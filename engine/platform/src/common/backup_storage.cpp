// Applies storage backup-exclusion flags under a game's data and cache folders (manual 28, "Storage attributes and save budgets").
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

#include <string>

namespace jage::platform {
namespace {

bool apply_flag(const std::string& path, bool excluded) {
    if (set_excluded_from_backup(path, excluded)) return true;
    core::emit(core::Severity::Warning, "platform",
               std::string("cannot ") + (excluded ? "exclude " : "restore backup on ") + path + ": platform backup attribute update failed");
    return false;
}

}  // namespace

bool apply_storage_backup_attributes(std::string_view data_dir, std::string_view cache_dir,
                                     bool exclude_cache_from_backup, bool backup_saves,
                                     std::span<const std::string> exclude_from_backup) {
    bool ok = true;
    if (!cache_dir.empty() && exclude_cache_from_backup) {
        const std::string cache(cache_dir);
        if (!exists(cache) && !create_directories(cache)) {
            core::emit(core::Severity::Warning, "platform", "cannot create cache folder for backup exclusion: " + cache);
            ok = false;
        } else if (!apply_flag(cache, true)) {
            ok = false;
        }
    }
    if (data_dir.empty()) return ok;
    if (!exists(data_dir) && !create_directories(data_dir)) {
        core::emit(core::Severity::Warning, "platform", "cannot create persistent data folder for backup exclusion: " + std::string(data_dir));
        return false;
    }
    const ResolvedRoot root{std::string(data_dir)};
    std::string save_root, err;
    if (root.inside("jage-storage", save_root, err)) {
        if (!backup_saves) {
            if (!exists(save_root) && !create_directories(save_root)) {
                core::emit(core::Severity::Warning, "platform", "cannot create save folder for backup exclusion: " + save_root);
                ok = false;
            } else if (!apply_flag(save_root, true)) {
                ok = false;
            }
            std::string local_root;
            if (root.inside("jage-storage/local", local_root, err) && exists(local_root) && !apply_flag(local_root, true)) ok = false;
        } else if (exists(save_root)) {
            if (!apply_flag(save_root, false)) ok = false;
            std::string local_root;
            if (root.inside("jage-storage/local", local_root, err) && exists(local_root) && !apply_flag(local_root, false)) ok = false;
        }
    }
    for (const std::string& rel : exclude_from_backup) {
        std::string folded, full;
        if (!fold_relative(rel, folded, err) || folded.empty() || !root.inside(folded, full, err)) {
            core::emit(core::Severity::Warning, "platform", "backup exclusion path \"" + rel + "\" is not inside " + std::string(data_dir));
            ok = false;
            continue;
        }
        // Never create missing entries so file paths (e.g. preferences.json) are not turned into folders; mark once present.
        if (!exists(full)) continue;
        if (!apply_flag(full, true)) ok = false;
    }
    return ok;
}

}  // namespace jage::platform
