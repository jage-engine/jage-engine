// Build-time validation of Apple backup/storage attributes and platform save limits (manual 28, "Storage attributes and save budgets").
#include "jage/build/storage_checks.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

#include "jage/build/ios.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {

using core::json::Type;
using core::json::Value;

constexpr std::string_view kStorageKeys[] = {
    "save_quota_bytes", "max_save_bytes", "max_writes_per_minute", "max_bytes_per_minute",
    "autosave_interval_seconds", "autosave_bytes", "autosave_blobs", "cloud",
    "apple.exclude_cache_from_backup", "apple.backup_saves", "apple.exclude_from_backup",
    "apple.icloud", "apple.icloud_container", "apple.icloud_document_scope_public",
    "apple.icloud_folder_levels", "apple.file_sharing", "apple.documents_in_place"};
JAGE_SETTINGS_SECTION("storage", kStorageKeys);

constexpr std::string_view kCloudValues[] = {"none", "local", "steam", "icloud", "play_games"};
constexpr std::string_view kFolderLevels[] = {"None", "One", "Any"};
constexpr std::string_view kPolicyKeys[] = {
    "max_writes_per_minute", "max_bytes_per_minute", "window_seconds", "writes_per_commit",
    "writes_per_blob", "automatic_share", "max_save_quota_bytes", "max_save_bytes", "require_save_quota"};

std::string xml_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else out.push_back(c);
    }
    return out;
}

bool valid_relative_storage_path(std::string_view path, std::string_view label, std::string& error) {
    if (path.empty()) { error = std::string(label) + " contains an empty path"; return false; }
    if (path.front() == '/' || path.back() == '/') { error = std::string(label) + " path \"" + std::string(path) + "\" must be relative without leading or trailing slash"; return false; }
    if (path.front() == ' ' || path.back() == ' ') { error = std::string(label) + " path \"" + std::string(path) + "\" has leading or trailing whitespace"; return false; }
    for (const char raw : path) {
        const auto c = static_cast<unsigned char>(raw);
        if (c < 0x20u || c == 0x7fu || c == '\\') { error = std::string(label) + " path \"" + std::string(path) + "\" contains an invalid character"; return false; }
    }
    std::size_t pos = 0;
    while (pos <= path.size()) {
        const std::size_t slash = path.find('/', pos);
        const std::string_view seg = slash == std::string_view::npos ? path.substr(pos) : path.substr(pos, slash - pos);
        if (seg.empty() || seg == "." || seg == "..") {
            error = std::string(label) + " path \"" + std::string(path) + "\" cannot contain empty, '.' or '..' segments";
            return false;
        }
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }
    return true;
}

char ascii_lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
    return true;
}

bool ascii_istarts_with(std::string_view s, std::string_view prefix) noexcept {
    return s.size() >= prefix.size() && ascii_iequals(s.substr(0, prefix.size()), prefix);
}

bool excludes_save_root(std::string_view path) noexcept {
    return ascii_iequals(path, "jage-storage") || ascii_iequals(path, "jage-storage/local") ||
           ascii_istarts_with(path, "jage-storage/local/") || ascii_iequals(path, "jage-storage/cloud") ||
           ascii_istarts_with(path, "jage-storage/cloud/");
}

bool valid_icloud_container(std::string_view id, std::string_view label, std::string& error) {
    constexpr std::string_view kPrefix = "iCloud.";
    if (!id.starts_with(kPrefix) || id.size() <= kPrefix.size()) {
        error = std::string(label) + " \"" + std::string(id) + "\" must start with \"iCloud.\" followed by a reverse-DNS bundle identifier";
        return false;
    }
    const std::string_view suffix = id.substr(kPrefix.size());
    if (is_reserved_jage_bundle_id(suffix)) {
        error = std::string(label) + " \"" + std::string(id) + "\" uses a reserved engine identifier";
        return false;
    }
    if (!ios::valid_bundle_id(suffix)) {
        error = std::string(label) + " \"" + std::string(id) + "\" is not a valid iCloud container identifier (iCloud.<reverse-DNS bundle id>)";
        return false;
    }
    return true;
}

bool valid_folder_levels(std::string_view levels) noexcept {
    return std::find(std::begin(kFolderLevels), std::end(kFolderLevels), levels) != std::end(kFolderLevels);
}

bool read_positive_i64(const Value& obj, std::string_view key, std::string_view prefix, std::int64_t& out, bool& seen, std::string& error) {
    const Value* v = obj.find(key);
    if (v == nullptr || v->is_null()) return true;
    if (v->type() != Type::Int || v->as_int() <= 0) {
        error = std::string(prefix) + "." + std::string(key) + " must be a positive integer";
        return false;
    }
    out = v->as_int();
    seen = true;
    return true;
}

bool apply_storage_object(const Value& storage, std::string_view prefix, StorageSettings& out, std::string& error) {
    if (storage.is_null()) return true;
    if (storage.type() != Type::Object) { error = std::string(prefix) + " is not an object"; return false; }
    out.configured = true;
    bool unused = false;
    if (!read_positive_i64(storage, "save_quota_bytes", prefix, out.save_quota_bytes, unused, error)) return false;
    if (!read_positive_i64(storage, "max_save_bytes", prefix, out.max_save_bytes, unused, error)) return false;
    if (!read_positive_i64(storage, "max_bytes_per_minute", prefix, out.max_bytes_per_minute, unused, error)) return false;
    if (const Value* w = storage.find("max_writes_per_minute"); w != nullptr && !w->is_null()) {
        if (w->type() != Type::Int || w->as_int() <= 0 || w->as_int() > std::numeric_limits<std::int32_t>::max()) {
            error = std::string(prefix) + ".max_writes_per_minute must be a positive 32-bit integer";
            return false;
        }
        out.max_writes_per_minute = static_cast<std::int32_t>(w->as_int());
    }
    if (const Value* iv = storage.find("autosave_interval_seconds"); iv != nullptr && !iv->is_null()) {
        if (!iv->is_number() || !std::isfinite(iv->as_double()) || iv->as_double() <= 0.0) {
            error = std::string(prefix) + ".autosave_interval_seconds must be a positive number";
            return false;
        }
        out.autosave_interval_seconds = iv->as_double();
    }
    if (const Value* ab = storage.find("autosave_bytes"); ab != nullptr && !ab->is_null()) {
        if (ab->type() != Type::Int || ab->as_int() < 0) {
            error = std::string(prefix) + ".autosave_bytes must be a non-negative integer";
            return false;
        }
        out.autosave_bytes = ab->as_int();
    }
    if (const Value* bl = storage.find("autosave_blobs"); bl != nullptr && !bl->is_null()) {
        if (bl->type() != Type::Int || bl->as_int() < 0 || bl->as_int() > 65536) {
            error = std::string(prefix) + ".autosave_blobs must be an integer between 0 and 65536";
            return false;
        }
        out.autosave_blobs = static_cast<std::uint32_t>(bl->as_int());
        out.autosave_blobs_set = true;
    }
    if (const Value* c = storage.find("cloud"); c != nullptr && !c->is_null()) {
        if (c->type() != Type::String || std::find(std::begin(kCloudValues), std::end(kCloudValues), c->as_string()) == std::end(kCloudValues)) {
            error = std::string(prefix) + ".cloud must be one of none, local, steam, icloud or play_games";
            return false;
        }
        out.cloud = c->as_string();
    }
    if (const Value* apple = storage.find("apple"); apple != nullptr && !apple->is_null()) {
        if (apple->type() != Type::Object) { error = std::string(prefix) + ".apple is not an object"; return false; }
        out.apple.configured = true;
        const auto read_bool = [&](std::string_view key, bool& dst, bool* explicit_flag = nullptr) {
            const Value* v = apple->find(key);
            if (v == nullptr || v->is_null()) return true;
            if (v->type() != Type::Bool) { error = std::string(prefix) + ".apple." + std::string(key) + " must be true or false"; return false; }
            dst = v->as_bool();
            if (explicit_flag != nullptr) *explicit_flag = true;
            return true;
        };
        if (!read_bool("exclude_cache_from_backup", out.apple.exclude_cache_from_backup)) return false;
        if (!read_bool("backup_saves", out.apple.backup_saves)) return false;
        if (!read_bool("icloud", out.apple.icloud, &out.apple.icloud_explicit)) return false;
        if (!read_bool("icloud_document_scope_public", out.apple.icloud_document_scope_public)) return false;
        if (!read_bool("file_sharing", out.apple.file_sharing, &out.apple.file_sharing_explicit)) return false;
        if (!read_bool("documents_in_place", out.apple.documents_in_place, &out.apple.documents_in_place_explicit)) return false;
        if (const Value* ic = apple->find("icloud_container"); ic != nullptr && !ic->is_null()) {
            if (ic->type() != Type::String) { error = std::string(prefix) + ".apple.icloud_container must be a string"; return false; }
            out.apple.icloud_container = ic->as_string();
        }
        if (const Value* fl = apple->find("icloud_folder_levels"); fl != nullptr && !fl->is_null()) {
            if (fl->type() != Type::String || !valid_folder_levels(fl->as_string())) {
                error = std::string(prefix) + ".apple.icloud_folder_levels must be None, One or Any";
                return false;
            }
            out.apple.icloud_folder_levels = fl->as_string();
        }
        if (const Value* ex = apple->find("exclude_from_backup"); ex != nullptr && !ex->is_null()) {
            if (ex->type() != Type::Array) { error = std::string(prefix) + ".apple.exclude_from_backup must be an array of relative paths"; return false; }
            out.apple.exclude_from_backup.clear();
            std::set<std::string> seen;
            const std::string label = std::string(prefix) + ".apple.exclude_from_backup";
            for (const Value& item : ex->as_array()) {
                if (item.type() != Type::String) { error = label + " must contain only path strings"; return false; }
                if (!valid_relative_storage_path(item.as_string(), label, error)) return false;
                if (!seen.insert(item.as_string()).second) { error = label + " lists \"" + item.as_string() + "\" twice"; return false; }
                out.apple.exclude_from_backup.push_back(item.as_string());
            }
        }
    }
    return true;
}

void tighten_write_budget(platform::WriteBudget& dst, const platform::WriteBudget& src) noexcept {
    if (!src.limited()) return;
    const bool had = dst.limited();
    if (src.max_writes_per_minute >= 0 && (dst.max_writes_per_minute < 0 || src.max_writes_per_minute < dst.max_writes_per_minute))
        dst.max_writes_per_minute = src.max_writes_per_minute;
    if (src.max_bytes_per_minute >= 0 && (dst.max_bytes_per_minute < 0 || src.max_bytes_per_minute < dst.max_bytes_per_minute))
        dst.max_bytes_per_minute = src.max_bytes_per_minute;
    if (!had) {
        dst.window_seconds = src.window_seconds > 0 ? src.window_seconds : 60u;
        dst.writes_per_commit = src.writes_per_commit;
        dst.writes_per_blob = src.writes_per_blob;
        dst.automatic_share = src.automatic_share;
    } else {
        if (src.window_seconds > 0 && src.window_seconds < dst.window_seconds) dst.window_seconds = src.window_seconds;
        dst.writes_per_commit = std::max(dst.writes_per_commit, src.writes_per_commit);
        dst.writes_per_blob = std::max(dst.writes_per_blob, src.writes_per_blob);
        dst.automatic_share = std::min(dst.automatic_share, src.automatic_share);
    }
}

void tighten_limit(std::int64_t& dst, std::int64_t src) noexcept {
    if (src >= 0 && (dst < 0 || src < dst)) dst = src;
}

std::string policy_label(std::string_view platform_name, const StoragePolicy& policy) {
    return policy.provider.empty() ? std::string(platform_name) : policy.provider;
}

bool check_bundle_hygiene(const std::string& dir, const std::string& rel, int depth, std::string& error) {
    if (depth > 16) return true;
    std::vector<platform::FileInfo> entries;
    if (!platform::list_if_there(dir, entries)) { error = "cannot read the folder " + dir + " to its end"; return false; }
    for (const platform::FileInfo& e : entries) {
        if (e.link) continue;
        const std::string child_rel = rel.empty() ? e.name : rel + "/" + e.name;
        if (e.name == ".DS_Store" || e.name.starts_with("._")) {
            error = "Apple bundle contains stray metadata file " + child_rel + ": remove .DS_Store and AppleDouble files before packaging";
            return false;
        }
        if (e.directory && !check_bundle_hygiene(platform::join(dir, e.name), child_rel, depth + 1, error)) return false;
    }
    return true;
}

}  // namespace

bool read_storage_settings(const Value& settings, const Value* profile_settings, StorageSettings& out, std::string& error) {
    out = StorageSettings{};
    if (settings.type() == Type::Object)
        if (const Value* s = settings.find("storage"); s != nullptr && !apply_storage_object(*s, "settings.storage", out, error)) return false;
    if (profile_settings != nullptr && profile_settings->type() == Type::Object)
        if (const Value* s = profile_settings->find("storage"); s != nullptr && !apply_storage_object(*s, "profile.settings.storage", out, error)) return false;
    if (!out.configured) return true;
    if (out.max_save_bytes > 0 && out.save_quota_bytes > 0 && out.max_save_bytes > out.save_quota_bytes) {
        error = "storage.max_save_bytes (" + std::to_string(out.max_save_bytes) + ") exceeds storage.save_quota_bytes (" + std::to_string(out.save_quota_bytes) + ")";
        return false;
    }
    if (out.autosave_bytes > 0 && out.max_save_bytes > 0 && out.autosave_bytes > out.max_save_bytes) {
        error = "storage.autosave_bytes (" + std::to_string(out.autosave_bytes) + ") exceeds storage.max_save_bytes (" + std::to_string(out.max_save_bytes) + ")";
        return false;
    }
    if (out.max_save_bytes > kMaxFrameworkArchiveBytes) {
        error = "storage.max_save_bytes (" + std::to_string(out.max_save_bytes) + ") exceeds the framework container limit (" + std::to_string(kMaxFrameworkArchiveBytes) + " bytes)";
        return false;
    }
    if (out.autosave_bytes > kMaxFrameworkArchiveBytes) {
        error = "storage.autosave_bytes (" + std::to_string(out.autosave_bytes) + ") exceeds the framework container limit (" + std::to_string(kMaxFrameworkArchiveBytes) + " bytes)";
        return false;
    }
    if (out.cloud == "steam") {
        if (out.max_save_bytes > kMaxSteamCloudArchiveBytes) {
            error = "storage.max_save_bytes (" + std::to_string(out.max_save_bytes) + ") exceeds the Steam Cloud container limit (" + std::to_string(kMaxSteamCloudArchiveBytes) + " bytes)";
            return false;
        }
        if (out.autosave_bytes > kMaxSteamCloudArchiveBytes) {
            error = "storage.autosave_bytes (" + std::to_string(out.autosave_bytes) + ") exceeds the Steam Cloud container limit (" + std::to_string(kMaxSteamCloudArchiveBytes) + " bytes)";
            return false;
        }
    } else if (out.cloud == "play_games") {
        if (out.max_save_bytes > kMaxPlayGamesArchiveBytes) {
            error = "storage.max_save_bytes (" + std::to_string(out.max_save_bytes) + ") exceeds the Play Games snapshot limit (" + std::to_string(kMaxPlayGamesArchiveBytes) + " bytes)";
            return false;
        }
        if (out.autosave_bytes > kMaxPlayGamesArchiveBytes) {
            error = "storage.autosave_bytes (" + std::to_string(out.autosave_bytes) + ") exceeds the Play Games snapshot limit (" + std::to_string(kMaxPlayGamesArchiveBytes) + " bytes)";
            return false;
        }
    }
    return true;
}

bool read_runtime_storage_policy(const Value* runtime_json, std::string_view platform_name, StoragePolicy& out, std::string& error) {
    out = StoragePolicy{};
    if (runtime_json == nullptr || runtime_json->type() != Type::Object) return true;
    const Value* sp = runtime_json->find("storage_policy");
    if (sp == nullptr || sp->is_null()) return true;
    if (sp->type() != Type::Object) { error = "runtime.json storage_policy is not an object"; return false; }
    for (const auto& [key, val] : sp->as_object()) {
        (void)val;
        if (std::find(std::begin(kPolicyKeys), std::end(kPolicyKeys), key) == std::end(kPolicyKeys)) {
            error = "runtime.json storage_policy names unknown key " + key;
            return false;
        }
    }
    out.provider = std::string(platform_name) + " runtime policy";
    if (const Value* v = sp->find("max_writes_per_minute"); v != nullptr && !v->is_null()) {
        if (v->type() != Type::Int || v->as_int() < -1 || v->as_int() > std::numeric_limits<std::int32_t>::max()) {
            error = "runtime.json storage_policy.max_writes_per_minute must be an integer >= -1";
            return false;
        }
        out.write_budget.max_writes_per_minute = static_cast<std::int32_t>(v->as_int());
    }
    if (const Value* v = sp->find("max_bytes_per_minute"); v != nullptr && !v->is_null()) {
        if (v->type() != Type::Int || v->as_int() < -1) { error = "runtime.json storage_policy.max_bytes_per_minute must be an integer >= -1"; return false; }
        out.write_budget.max_bytes_per_minute = v->as_int();
    }
    if (const Value* v = sp->find("window_seconds"); v != nullptr && !v->is_null()) {
        if (v->type() != Type::Int || v->as_int() <= 0 || v->as_int() > 86400) { error = "runtime.json storage_policy.window_seconds must be between 1 and 86400"; return false; }
        out.write_budget.window_seconds = static_cast<std::uint32_t>(v->as_int());
    }
    if (const Value* v = sp->find("writes_per_commit"); v != nullptr && !v->is_null()) {
        if (v->type() != Type::Int || v->as_int() < 0 || v->as_int() > 10000) { error = "runtime.json storage_policy.writes_per_commit must be between 0 and 10000"; return false; }
        out.write_budget.writes_per_commit = static_cast<std::uint32_t>(v->as_int());
    }
    if (const Value* v = sp->find("writes_per_blob"); v != nullptr && !v->is_null()) {
        if (v->type() != Type::Int || v->as_int() < 0 || v->as_int() > 10000) { error = "runtime.json storage_policy.writes_per_blob must be between 0 and 10000"; return false; }
        out.write_budget.writes_per_blob = static_cast<std::uint32_t>(v->as_int());
    }
    if (const Value* v = sp->find("automatic_share"); v != nullptr && !v->is_null()) {
        if (!v->is_number() || !std::isfinite(v->as_double()) || v->as_double() <= 0.0 || v->as_double() > 1.0) {
            error = "runtime.json storage_policy.automatic_share must be in (0, 1]";
            return false;
        }
        out.write_budget.automatic_share = static_cast<float>(v->as_double());
    }
    if (const Value* v = sp->find("max_save_quota_bytes"); v != nullptr && !v->is_null()) {
        if (v->type() != Type::Int || v->as_int() < -1) { error = "runtime.json storage_policy.max_save_quota_bytes must be an integer >= -1"; return false; }
        out.max_save_quota_bytes = v->as_int();
    }
    if (const Value* v = sp->find("max_save_bytes"); v != nullptr && !v->is_null()) {
        if (v->type() != Type::Int || v->as_int() < -1) { error = "runtime.json storage_policy.max_save_bytes must be an integer >= -1"; return false; }
        out.max_save_bytes = v->as_int();
    }
    if (const Value* v = sp->find("require_save_quota"); v != nullptr && !v->is_null()) {
        if (v->type() != Type::Bool) { error = "runtime.json storage_policy.require_save_quota must be true or false"; return false; }
        out.require_save_quota = v->as_bool();
    }
    return true;
}

StoragePolicy effective_storage_policy(std::string_view platform_name, const StoragePolicy& exporter_policy, const StoragePolicy& runtime_policy,
                                       const platform::WriteBudget& active_adapter_budget) {
    StoragePolicy out = exporter_policy;
    if (out.provider.empty() && (out.write_budget.limited() || out.max_save_quota_bytes >= 0 || out.max_save_bytes >= 0 || out.require_save_quota))
        out.provider = std::string(platform_name) + " exporter";
    if (runtime_policy.write_budget.limited() || runtime_policy.max_save_quota_bytes >= 0 || runtime_policy.max_save_bytes >= 0 || runtime_policy.require_save_quota) {
        tighten_write_budget(out.write_budget, runtime_policy.write_budget);
        tighten_limit(out.max_save_quota_bytes, runtime_policy.max_save_quota_bytes);
        tighten_limit(out.max_save_bytes, runtime_policy.max_save_bytes);
        out.require_save_quota = out.require_save_quota || runtime_policy.require_save_quota;
        if (out.provider.empty()) out.provider = runtime_policy.provider;
    }
    if (active_adapter_budget.limited()) {
        tighten_write_budget(out.write_budget, active_adapter_budget);
        if (out.provider.empty()) out.provider = "active platform adapter";
    }
    return out;
}

bool validate_storage_budget(std::string_view platform_name, const StorageSettings& storage, const StoragePolicy& policy, std::string& error) {
    const std::string owner = policy_label(platform_name, policy);
    if (policy.require_save_quota && storage.save_quota_bytes <= 0) {
        error = "storage.save_quota_bytes is required by " + owner + ": declare the total save quota in settings.storage";
        return false;
    }
    if (policy.max_save_quota_bytes >= 0 && storage.save_quota_bytes > policy.max_save_quota_bytes) {
        error = "storage.save_quota_bytes (" + std::to_string(storage.save_quota_bytes) + ") exceeds the " + owner + " limit (" +
                std::to_string(policy.max_save_quota_bytes) + " bytes)";
        return false;
    }
    if (policy.max_save_bytes >= 0 && storage.max_save_bytes > policy.max_save_bytes) {
        error = "storage.max_save_bytes (" + std::to_string(storage.max_save_bytes) + ") exceeds the " + owner + " limit (" +
                std::to_string(policy.max_save_bytes) + " bytes)";
        return false;
    }
    if (policy.max_save_bytes >= 0 && storage.autosave_bytes > policy.max_save_bytes) {
        error = "storage.autosave_bytes (" + std::to_string(storage.autosave_bytes) + ") exceeds the " + owner + " limit (" +
                std::to_string(policy.max_save_bytes) + " bytes)";
        return false;
    }
    const platform::WriteBudget& b = policy.write_budget;
    if (!b.limited()) return true;
    if (b.max_writes_per_minute >= 0 && storage.max_writes_per_minute > b.max_writes_per_minute) {
        error = "storage.max_writes_per_minute (" + std::to_string(storage.max_writes_per_minute) + ") exceeds the " + owner + " write limit (" +
                std::to_string(b.max_writes_per_minute) + " writes/min)";
        return false;
    }
    if (b.max_bytes_per_minute >= 0 && storage.max_bytes_per_minute > b.max_bytes_per_minute) {
        error = "storage.max_bytes_per_minute (" + std::to_string(storage.max_bytes_per_minute) + ") exceeds the " + owner + " write limit (" +
                std::to_string(b.max_bytes_per_minute) + " bytes/min)";
        return false;
    }
    if (b.max_bytes_per_minute >= 0 && storage.max_save_bytes > 0) {
        platform::WriteMeter full_window(b);
        if (!full_window.fits(0u, static_cast<std::uint64_t>(storage.max_save_bytes), 0, 1.0f)) {
            error = "storage.max_save_bytes (" + std::to_string(storage.max_save_bytes) + ") exceeds a single " + std::to_string(b.window_seconds) +
                    " s write window of " + owner + " (" + std::to_string(b.max_bytes_per_minute) + " bytes/min)";
            return false;
        }
    }
    if (storage.autosave_interval_seconds > 0.0 || storage.autosave_bytes > 0) {
        const std::uint32_t commit_writes = b.estimate_writes(storage.autosave_blobs);
        const std::uint64_t commit_bytes = storage.autosave_bytes > 0 ? static_cast<std::uint64_t>(storage.autosave_bytes) : 0u;
        const float auto_share = std::clamp(b.automatic_share, 0.0f, 1.0f);
        platform::WriteMeter auto_window(b);
        if (!auto_window.fits(commit_writes, commit_bytes, 0, auto_share)) {
            error = "one autosave commit (" + std::to_string(commit_writes) + " writes, " + std::to_string(commit_bytes) +
                    " bytes) exceeds the automatic share of " + owner + "'s write budget";
            return false;
        }
        if (storage.autosave_interval_seconds <= 0.0) return true;
        const double commits_per_min = 60.0 / storage.autosave_interval_seconds;
        if (b.max_writes_per_minute >= 0) {
            const double rate = static_cast<double>(commit_writes) * commits_per_min;
            const double limit = static_cast<double>(b.max_writes_per_minute) * static_cast<double>(auto_share);
            if (rate > limit + 1e-9) {
                error = "storage autosave cadence (" + std::to_string(commit_writes) + " writes every " + std::to_string(storage.autosave_interval_seconds) +
                        " s) exceeds the " + owner + " automatic write budget (" + std::to_string(b.max_writes_per_minute) + " writes/min, automatic share " +
                        std::to_string(auto_share) + ")";
                return false;
            }
        }
        if (b.max_bytes_per_minute >= 0 && commit_bytes > 0) {
            const double rate = static_cast<double>(commit_bytes) * commits_per_min;
            const double limit = static_cast<double>(b.max_bytes_per_minute) * static_cast<double>(auto_share);
            if (rate > limit + 1e-9) {
                error = "storage autosave throughput (" + std::to_string(commit_bytes) + " bytes every " + std::to_string(storage.autosave_interval_seconds) +
                        " s) exceeds the " + owner + " automatic byte budget (" + std::to_string(b.max_bytes_per_minute) + " bytes/min, automatic share " +
                        std::to_string(auto_share) + ")";
                return false;
            }
        }
    }
    return true;
}

bool validate_apple_storage_settings(std::string_view platform_name, std::string_view bundle_id, const StorageSettings& storage,
                                     std::string& resolved_icloud_container, std::string& error,
                                     std::vector<std::string>* warnings) {
    resolved_icloud_container.clear();
    const bool macos = platform_name == "macos";
    if (!bundle_id.empty() && !(macos ? valid_bundle_identifier(bundle_id) : ios::valid_bundle_id(bundle_id))) {
        error = std::string(platform_name) + " bundle identifier \"" + std::string(bundle_id) + "\" is invalid or reserved";
        return false;
    }
    if (!storage.apple.exclude_cache_from_backup) {
        error = "storage.apple.exclude_cache_from_backup cannot be false on " + std::string(platform_name) +
                ": Apple data storage rules require caches and derived files to be excluded from backup";
        return false;
    }
    if (storage.apple.backup_saves) {
        for (const std::string& path : storage.apple.exclude_from_backup) {
            if (excludes_save_root(path)) {
                error = "storage.apple.exclude_from_backup excludes \"" + path + "\", which conflicts with storage.apple.backup_saves = true";
                return false;
            }
        }
    }
    if (storage.apple.documents_in_place && !storage.apple.file_sharing && warnings != nullptr) {
        warnings->push_back("storage.apple.documents_in_place is true without file_sharing (UIFileSharingEnabled) on " + std::string(platform_name) +
                            ": documents open in place from document providers or registered document types, but the local Documents folder is not exposed in the Files app");
    }
    if (storage.cloud == "icloud" && storage.apple.icloud_explicit && !storage.apple.icloud) {
        error = "storage.cloud is \"icloud\" but storage.apple.icloud is explicitly false";
        return false;
    }
    const bool use_icloud = storage.apple.icloud || storage.cloud == "icloud";
    if (!use_icloud && !storage.apple.icloud_container.empty()) {
        error = "storage.apple.icloud_container is set while iCloud storage is disabled: set storage.apple.icloud = true or remove icloud_container";
        return false;
    }
    if (use_icloud) {
        if (macos) {
            error = "settings.storage.apple.icloud is not supported on macos: iCloud ubiquity containers require a signed macOS provisioning profile and restricted entitlements, which the macOS exporter does not embed (configure iCloud under an ios profile or set storage.cloud to \"local\" or \"steam\" for macos)";
            return false;
        }
        const std::string candidate = !storage.apple.icloud_container.empty() ? storage.apple.icloud_container : ("iCloud." + std::string(bundle_id));
        if (!valid_icloud_container(candidate, "storage.apple.icloud_container", error)) return false;
        resolved_icloud_container = candidate;
    }
    return true;
}

bool validate_apple_icloud_entitlements(const Value& entitlements, std::string_view container_id, std::string_view source_label, std::string& error) {
    if (entitlements.type() != Type::Object) {
        error = std::string(source_label) + " has no Entitlements dictionary for iCloud container " + std::string(container_id);
        return false;
    }
    const Value* containers = entitlements.find("com.apple.developer.icloud-container-identifiers");
    bool has_container = false;
    if (containers != nullptr && containers->type() == Type::Array) {
        for (const Value& c : containers->as_array()) {
            if (c.type() != Type::String) continue;
            if (c.as_string() == container_id || c.as_string() == "*" || c.as_string() == "iCloud.*") has_container = true;
        }
    }
    if (!has_container) {
        error = std::string(source_label) + " does not grant com.apple.developer.icloud-container-identifiers for \"" + std::string(container_id) + "\"";
        return false;
    }
    const Value* services = entitlements.find("com.apple.developer.icloud-services");
    bool has_documents = false;
    if (services != nullptr && services->type() == Type::Array) {
        for (const Value& s : services->as_array()) {
            if (s.type() == Type::String && s.as_string() == "CloudDocuments") has_documents = true;
        }
    }
    if (!has_documents) {
        error = std::string(source_label) + " does not grant \"CloudDocuments\" in com.apple.developer.icloud-services";
        return false;
    }
    return true;
}

bool validate_apple_bundle_storage(std::string_view bundle_dir, bool macos_layout, std::string_view expected_bundle_id,
                                   const StorageSettings& storage, std::string& error,
                                   std::vector<std::string>* warnings) {
    const std::string bundle = platform::normalize(bundle_dir);
    const std::string plist_path = platform::join(bundle, macos_layout ? "Contents/Info.plist" : "Info.plist");
    std::string text;
    if (!platform::read_text(plist_path, text)) { error = "Apple bundle is missing " + plist_path; return false; }
    Value plist;
    std::string parse_err;
    if (!ios::parse_plist(text, plist, parse_err) || plist.type() != Type::Object) {
        error = plist_path + " is not a valid Apple property list dictionary: " + parse_err;
        return false;
    }
    const Value* id_val = plist.find("CFBundleIdentifier");
    if (id_val == nullptr || id_val->type() != Type::String || id_val->as_string().empty()) {
        error = plist_path + " is missing a valid CFBundleIdentifier";
        return false;
    }
    const std::string& cf_bundle_id = id_val->as_string();
    if (!expected_bundle_id.empty()) {
        if (cf_bundle_id != expected_bundle_id) {
            error = plist_path + " CFBundleIdentifier \"" + cf_bundle_id + "\" does not match expected \"" + std::string(expected_bundle_id) + "\"";
            return false;
        }
        if (!(macos_layout ? valid_bundle_identifier(cf_bundle_id) : ios::valid_bundle_id(cf_bundle_id))) {
            error = plist_path + " CFBundleIdentifier \"" + cf_bundle_id + "\" is invalid or reserved";
            return false;
        }
    }
    const Value* in_place = plist.find("LSSupportsOpeningDocumentsInPlace");
    const Value* sharing = plist.find("UIFileSharingEnabled");
    const bool in_place_on = in_place != nullptr && in_place->type() == Type::Bool && in_place->as_bool();
    const bool sharing_on = sharing != nullptr && sharing->type() == Type::Bool && sharing->as_bool();
    if (in_place_on && !sharing_on && warnings != nullptr) {
        warnings->push_back(plist_path + " sets LSSupportsOpeningDocumentsInPlace without UIFileSharingEnabled: documents open in place from document providers or registered document types, but the local Documents folder is not exposed in the Files app");
    }
    const Value* js = plist.find("JageStorage");
    if (storage.apple.configured && js == nullptr) {
        error = plist_path + " is missing JageStorage storage attributes for configured settings.storage.apple";
        return false;
    }
    if (js != nullptr) {
        if (js->type() != Type::Object) { error = plist_path + " JageStorage must be a dictionary"; return false; }
        const Value* ex_cache = js->find("ExcludeCacheFromBackup");
        if (ex_cache == nullptr || ex_cache->type() != Type::Bool || !ex_cache->as_bool()) {
            error = plist_path + " JageStorage.ExcludeCacheFromBackup must be true";
            return false;
        }
        const Value* backup_saves = js->find("BackupSaves");
        if (backup_saves == nullptr || backup_saves->type() != Type::Bool) {
            error = plist_path + " JageStorage.BackupSaves must be a boolean";
            return false;
        }
        if (storage.apple.configured && backup_saves->as_bool() != storage.apple.backup_saves) {
            error = plist_path + " JageStorage.BackupSaves does not match settings.storage.apple.backup_saves";
            return false;
        }
        std::vector<std::string> plist_excluded;
        if (const Value* excluded = js->find("ExcludeFromBackup"); excluded != nullptr) {
            if (excluded->type() != Type::Array) { error = plist_path + " JageStorage.ExcludeFromBackup must be an array"; return false; }
            std::set<std::string> seen;
            for (const Value& item : excluded->as_array()) {
                if (item.type() != Type::String) { error = plist_path + " JageStorage.ExcludeFromBackup must hold only strings"; return false; }
                if (!valid_relative_storage_path(item.as_string(), "JageStorage.ExcludeFromBackup", error)) return false;
                if (!seen.insert(item.as_string()).second) { error = plist_path + " JageStorage.ExcludeFromBackup lists \"" + item.as_string() + "\" twice"; return false; }
                if (backup_saves->as_bool() && excludes_save_root(item.as_string())) {
                    error = plist_path + " JageStorage.ExcludeFromBackup excludes \"" + item.as_string() + "\" while BackupSaves is true";
                    return false;
                }
                plist_excluded.push_back(item.as_string());
            }
        }
        if (storage.apple.configured && plist_excluded != storage.apple.exclude_from_backup) {
            error = plist_path + " JageStorage.ExcludeFromBackup does not match settings.storage.apple.exclude_from_backup";
            return false;
        }
    }
    const bool need_icloud = !macos_layout && (storage.apple.icloud || storage.cloud == "icloud");
    const Value* ubiq = plist.find("NSUbiquitousContainers");
    if (macos_layout && ubiq != nullptr) {
        error = plist_path + " sets NSUbiquitousContainers on macos, where iCloud ubiquity containers require a signed macOS provisioning profile";
        return false;
    }
    if (need_icloud && ubiq == nullptr) {
        error = plist_path + " is missing NSUbiquitousContainers while iCloud storage is enabled";
        return false;
    }
    if (ubiq != nullptr) {
        if (ubiq->type() != Type::Object || ubiq->as_object().empty()) {
            error = plist_path + " NSUbiquitousContainers must be a non-empty dictionary";
            return false;
        }
        const std::string want_container = need_icloud ? (!storage.apple.icloud_container.empty() ? storage.apple.icloud_container : ("iCloud." + cf_bundle_id)) : std::string();
        bool found_wanted = !need_icloud;
        for (const auto& [cid, entry] : ubiq->as_object()) {
            if (!valid_icloud_container(cid, "NSUbiquitousContainers key", error)) return false;
            if (entry.type() != Type::Object) { error = plist_path + " NSUbiquitousContainers." + cid + " must be a dictionary"; return false; }
            const Value* name = entry.find("NSUbiquitousContainerName");
            if (name == nullptr || name->type() != Type::String || name->as_string().empty()) {
                error = plist_path + " NSUbiquitousContainers." + cid + " must declare a non-empty NSUbiquitousContainerName";
                return false;
            }
            const Value* pub = entry.find("NSUbiquitousContainerIsDocumentScopePublic");
            if (pub == nullptr || pub->type() != Type::Bool) {
                error = plist_path + " NSUbiquitousContainers." + cid + " must declare boolean NSUbiquitousContainerIsDocumentScopePublic";
                return false;
            }
            const Value* levels = entry.find("NSUbiquitousContainerSupportedFolderLevels");
            if (levels == nullptr || levels->type() != Type::String || !valid_folder_levels(levels->as_string())) {
                error = plist_path + " NSUbiquitousContainers." + cid + " must declare NSUbiquitousContainerSupportedFolderLevels as None, One or Any";
                return false;
            }
            if (need_icloud && cid == want_container) found_wanted = true;
        }
        if (!found_wanted) {
            error = plist_path + " NSUbiquitousContainers does not declare expected container \"" + want_container + "\"";
            return false;
        }
    }
    return check_bundle_hygiene(bundle, "", 0, error);
}

std::string macos_storage_plist_entries(const AppSettings&, const StorageSettings& storage) {
    if (!storage.apple.configured) return {};
    std::string out;
    out += "\t<key>JageStorage</key>\n\t<dict>\n";
    out += "\t\t<key>BackupSaves</key>\n\t\t" + std::string(storage.apple.backup_saves ? "<true/>" : "<false/>") + "\n";
    out += "\t\t<key>ExcludeCacheFromBackup</key>\n\t\t" + std::string(storage.apple.exclude_cache_from_backup ? "<true/>" : "<false/>") + "\n";
    if (!storage.apple.exclude_from_backup.empty()) {
        out += "\t\t<key>ExcludeFromBackup</key>\n\t\t<array>\n";
        for (const std::string& p : storage.apple.exclude_from_backup) out += "\t\t\t<string>" + xml_escape(p) + "</string>\n";
        out += "\t\t</array>\n";
    }
    out += "\t</dict>\n";
    if (storage.apple.documents_in_place_explicit) {
        out += "\t<key>LSSupportsOpeningDocumentsInPlace</key>\n\t" + std::string(storage.apple.documents_in_place ? "<true/>" : "<false/>") + "\n";
    }
    if (storage.apple.file_sharing_explicit) {
        out += "\t<key>UIFileSharingEnabled</key>\n\t" + std::string(storage.apple.file_sharing ? "<true/>" : "<false/>") + "\n";
    }
    return out;
}

}  // namespace jage::build
