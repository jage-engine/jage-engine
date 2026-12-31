#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/app.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/adapter.hpp"

JAGE_FP_STRICT_BEGIN

// Build-time validation of Apple backup/storage attributes and platform save limits (manual 28, "Storage attributes and save budgets").
namespace jage::build {

// Platform save limits supplied by an exporter, an export package runtime.json or the active platform adapter.
struct StoragePolicy {
    platform::WriteBudget write_budget{};      // -1 fields are unlimited
    std::int64_t max_save_quota_bytes = -1;    // total save quota ceiling (-1: unlimited)
    std::int64_t max_save_bytes = -1;          // single container size ceiling (-1: unlimited)
    bool require_save_quota = false;           // true when the platform requires storage.save_quota_bytes
    std::string provider;                      // source named in diagnostics
};

struct AppleStorageSettings {
    bool configured = false;
    bool exclude_cache_from_backup = true;
    bool backup_saves = true;
    std::vector<std::string> exclude_from_backup;
    bool icloud = false;
    bool icloud_explicit = false;
    std::string icloud_container;
    bool icloud_document_scope_public = false;
    std::string icloud_folder_levels = "Any";  // None, One or Any
    bool file_sharing = false;
    bool file_sharing_explicit = false;
    bool documents_in_place = false;
    bool documents_in_place_explicit = false;
};

struct StorageSettings {
    bool configured = false;
    std::int64_t save_quota_bytes = -1;       // -1: unset
    std::int64_t max_save_bytes = -1;         // -1: unset
    std::int32_t max_writes_per_minute = -1;  // -1: unset
    std::int64_t max_bytes_per_minute = -1;   // -1: unset
    double autosave_interval_seconds = 0.0;   // 0: unset
    std::int64_t autosave_bytes = -1;         // -1: unset
    std::uint32_t autosave_blobs = 1;
    bool autosave_blobs_set = false;
    std::string cloud;                        // none, local, steam, icloud or play_games
    AppleStorageSettings apple;
};

inline constexpr std::int64_t kMaxFrameworkArchiveBytes = 512LL << 20;
inline constexpr std::int64_t kMaxSteamCloudArchiveBytes = 200LL << 20;
inline constexpr std::int64_t kMaxPlayGamesArchiveBytes = 3000000LL;

// Reads and validates settings.storage merged with optional profile_settings.storage.
[[nodiscard]] bool read_storage_settings(const core::json::Value& settings, const core::json::Value* profile_settings, StorageSettings& out, std::string& error);
// Reads optional storage_policy from an export package runtime.json; an absent field leaves out unlimited.
[[nodiscard]] bool read_runtime_storage_policy(const core::json::Value* runtime_json, std::string_view platform_name, StoragePolicy& out, std::string& error);
// Composes exporter policy, runtime.json policy and any active platform adapter write budget (tightest limit wins).
[[nodiscard]] StoragePolicy effective_storage_policy(std::string_view platform_name, const StoragePolicy& exporter_policy, const StoragePolicy& runtime_policy,
                                                     const platform::WriteBudget& active_adapter_budget);
// Checks declared save quotas, sizes, write rates and autosave cadence against the effective platform save policy.
[[nodiscard]] bool validate_storage_budget(std::string_view platform_name, const StorageSettings& storage, const StoragePolicy& policy, std::string& error);
// Validates Apple backup, iCloud container and document-sharing declarations; resolves iCloud container id when enabled.
[[nodiscard]] bool validate_apple_storage_settings(std::string_view platform_name, std::string_view bundle_id, const StorageSettings& storage,
                                                   std::string& resolved_icloud_container, std::string& error,
                                                   std::vector<std::string>* warnings = nullptr);
// Validates that an Apple entitlements dict grants iCloud container membership and CloudDocuments service.
[[nodiscard]] bool validate_apple_icloud_entitlements(const core::json::Value& entitlements, std::string_view container_id,
                                                      std::string_view source_label, std::string& error);
// Validates the generated Apple bundle Info.plist storage/backup attributes and packaging hygiene on disk.
[[nodiscard]] bool validate_apple_bundle_storage(std::string_view bundle_dir, bool macos_layout, std::string_view expected_bundle_id,
                                                 const StorageSettings& storage, std::string& error,
                                                 std::vector<std::string>* warnings = nullptr);
// Renders macOS Info.plist storage entries (JageStorage, file sharing) when configured.
[[nodiscard]] std::string macos_storage_plist_entries(const AppSettings& app, const StorageSettings& storage);

}  // namespace jage::build

JAGE_FP_STRICT_END
