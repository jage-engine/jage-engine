// Build-time validation of Apple backup/storage attributes and platform save limits (manual 28, "Storage attributes and save budgets").
#include <algorithm>
#include <string>
#include <vector>

#include "listed_build.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/ios.hpp"
#include "jage/build/storage_checks.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace {

namespace b = jage::build;
namespace i = jage::build::ios;
namespace j = jage::core::json;
namespace p = jage::platform;
using b::testing::listed_build;

bool has(std::string_view text, std::string_view needle) { return text.find(needle) != std::string_view::npos; }

j::Value parse(std::string_view text) {
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(text, v, e));
    return v;
}

struct AdapterGuard {
    p::Adapter prev = p::registered_adapter();
    ~AdapterGuard() { p::register_adapter(prev); }
};

std::string make_project(const std::string& root) {
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Harbour", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/data")) && p::write_text(p::join(root, "assets/data/table.txt"), "row\n"));
    return root;
}

std::string make_runtime(const std::string& root, std::string_view platform_name, std::string_view extra_json = {}) {
    JAGE_CHECK(p::create_directories(root));
    std::string json = "{\"platform\": \"" + std::string(platform_name) + "\", \"commit\": \"" + b::engine_commit_name() +
                       "\", \"version\": \"" + b::engine_version_name() + "\"";
    if (!extra_json.empty()) json += ", " + std::string(extra_json);
    json += "}\n";
    JAGE_CHECK(p::write_text(p::join(root, "runtime.json"), json));
    JAGE_CHECK(p::write_text(p::join(root, "runtime-notices.json"), "{\"version\": 1, \"platform\": \"" + std::string(platform_name) +
                                                                       R"(", "entries": [{"name": "Fixture", "feature": "", "text": "fixture licence\n"}]})"));
    JAGE_CHECK(p::write_text(p::join(root, "jage-player"), "stand-in player"));
    JAGE_CHECK(p::write_text(p::join(root, "jage-player.exe"), "stand-in player"));
    return root;
}

void set_storage(const std::string& project, std::string_view storage_json, std::string_view player_json = {}) {
    jage::scene::Project prj;
    std::string error;
    JAGE_CHECK(prj.open(project, error));
    if (storage_json.empty()) prj.settings().set("storage", j::Value());
    else prj.settings().set("storage", parse(storage_json));
    if (!player_json.empty()) prj.settings().set("player", parse(player_json));
    JAGE_CHECK(prj.save(error));
}

class VaultExporter final : public b::Exporter {
public:
    b::StoragePolicy policy;
    bool fail_package_check = false;

    std::string_view name() const override { return "vault"; }
    std::string_view display_name() const override { return "Vault"; }
    std::string_view family() const override { return "desktop"; }
    bool host_notices() const override { return false; }
    b::StoragePolicy storage_policy() const override { return policy; }

protected:
    std::unique_ptr<b::ExportJob> make_job() const override { return std::make_unique<Job>(*this); }

private:
    class Job final : public b::ExportJob {
    public:
        explicit Job(const VaultExporter& owner) : owner_(owner) {}
        bool validate_package(const j::Value&, const b::AppSettings&, const b::BuildResult&, std::string& error) const override {
            if (!owner_.fail_package_check) return true;
            error = "vault provider rejected generated package storage manifest";
            return false;
        }
    private:
        const VaultExporter& owner_;
    };
};

}  // namespace

JAGE_TEST(storage_checks, general_declarations_and_cloud_limits) {
    b::StorageSettings out;
    std::string error;
    const j::Value valid = parse(R"({"storage": {"save_quota_bytes": 16777216, "max_save_bytes": 4194304, "max_writes_per_minute": 12, "max_bytes_per_minute": 8388608, "autosave_interval_seconds": 30, "autosave_bytes": 1048576, "autosave_blobs": 3, "cloud": "steam"}})");
    const j::Value profile = parse(R"({"storage": {"max_save_bytes": 2097152}})");
    JAGE_CHECK(b::read_storage_settings(valid, &profile, out, error));
    JAGE_CHECK(out.configured && out.save_quota_bytes == 16777216 && out.max_save_bytes == 2097152 && out.autosave_blobs == 3 && out.cloud == "steam");

    // Passing boundaries for framework, Steam Cloud and Play Games.
    JAGE_CHECK(b::read_storage_settings(parse(R"({"storage": {"max_save_bytes": 536870912}})"), nullptr, out, error));
    JAGE_CHECK(b::read_storage_settings(parse(R"({"storage": {"cloud": "steam", "max_save_bytes": 209715200}})"), nullptr, out, error));
    JAGE_CHECK(b::read_storage_settings(parse(R"({"storage": {"cloud": "play_games", "max_save_bytes": 3000000}})"), nullptr, out, error));

    // Violations: invalid types, non-positive values, hierarchy inversions and cloud caps.
    JAGE_CHECK(!b::read_storage_settings(parse(R"({"storage": {"save_quota_bytes": 0}})"), nullptr, out, error) && has(error, "save_quota_bytes"));
    JAGE_CHECK(!b::read_storage_settings(parse(R"({"storage": {"max_writes_per_minute": -1}})"), nullptr, out, error) && has(error, "max_writes_per_minute"));
    JAGE_CHECK(!b::read_storage_settings(parse(R"({"storage": {"autosave_interval_seconds": 0}})"), nullptr, out, error) && has(error, "autosave_interval_seconds"));
    JAGE_CHECK(!b::read_storage_settings(parse(R"({"storage": {"autosave_blobs": -1}})"), nullptr, out, error) && has(error, "autosave_blobs"));
    JAGE_CHECK(!b::read_storage_settings(parse(R"({"storage": {"cloud": "unknown"}})"), nullptr, out, error) && has(error, "cloud"));
    JAGE_CHECK(!b::read_storage_settings(parse(R"({"storage": {"save_quota_bytes": 1000, "max_save_bytes": 2000}})"), nullptr, out, error) && has(error, "exceeds storage.save_quota_bytes"));
    JAGE_CHECK(!b::read_storage_settings(parse(R"({"storage": {"max_save_bytes": 1000, "autosave_bytes": 1001}})"), nullptr, out, error) && has(error, "exceeds storage.max_save_bytes"));
    JAGE_CHECK(!b::read_storage_settings(parse(R"({"storage": {"max_save_bytes": 536870913}})"), nullptr, out, error) && has(error, "framework container limit"));
    JAGE_CHECK(!b::read_storage_settings(parse(R"({"storage": {"cloud": "steam", "max_save_bytes": 209715201}})"), nullptr, out, error) && has(error, "Steam Cloud"));
    JAGE_CHECK(!b::read_storage_settings(parse(R"({"storage": {"cloud": "play_games", "max_save_bytes": 3000001}})"), nullptr, out, error) && has(error, "Play Games"));
}

JAGE_TEST(storage_checks, active_adapter_save_limits_in_build) {
    AdapterGuard guard;
    p::Adapter limited = guard.prev;
    limited.write_budget.max_writes_per_minute = 24;
    limited.write_budget.max_bytes_per_minute = 8LL << 20;
    limited.write_budget.window_seconds = 60;
    limited.write_budget.writes_per_commit = 2;
    limited.write_budget.writes_per_blob = 1;
    limited.write_budget.automatic_share = 0.75f;  // 18 auto writes/min, 6 MiB auto bytes/min
    p::register_adapter(limited);

    const jage::test::TempDir tmp("storage-adapter", false);
    const std::string project = make_project(p::join(tmp.path(), "project"));
    const std::string runtime = make_runtime(p::join(tmp.path(), "runtime"), b::host_platform());
    const std::string out = p::join(tmp.path(), "out");

    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.runtime = runtime;
    o.out = out;
    b::BuildResult r;
    std::string error;

    // Passing case: within active adapter write rate, byte rate, window and automatic share.
    set_storage(project, R"({"save_quota_bytes": 33554432, "max_save_bytes": 4194304, "max_writes_per_minute": 20, "max_bytes_per_minute": 6291456, "autosave_interval_seconds": 20, "autosave_bytes": 1048576, "autosave_blobs": 2})");
    JAGE_CHECK(listed_build(o, r, error));

    // Violation: max_writes_per_minute exceeds active adapter limit (25 > 24).
    set_storage(project, R"({"max_writes_per_minute": 25})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "max_writes_per_minute") && has(error, "active platform adapter"));

    // Violation: max_bytes_per_minute exceeds active adapter limit (9 MiB > 8 MiB).
    set_storage(project, R"({"max_bytes_per_minute": 9437184})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "max_bytes_per_minute"));

    // Violation: autosave cadence exceeds automatic write share (4 writes * 6/min = 24 > 18).
    set_storage(project, R"({"autosave_interval_seconds": 10, "autosave_blobs": 2})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "autosave cadence"));

    // Violation: autosave byte throughput exceeds automatic byte share (4 MiB * 2/min = 8 MiB > 6 MiB).
    set_storage(project, R"({"autosave_interval_seconds": 30, "autosave_bytes": 4194304, "autosave_blobs": 1})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "autosave throughput"));

    // Violation: single autosave commit exceeds automatic share of one window (7 MiB > 6 MiB).
    set_storage(project, R"({"autosave_interval_seconds": 120, "autosave_bytes": 7340032, "autosave_blobs": 1})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "automatic share"));

    // Violation: single manual save exceeds a full 60 s write window (9 MiB > 8 MiB).
    set_storage(project, R"({"max_save_bytes": 9437184})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "write window"));
}

JAGE_TEST(storage_checks, external_provider_policy_and_runtime_policy) {
    VaultExporter exporter;
    exporter.policy.provider = "Vault provider";
    exporter.policy.require_save_quota = true;
    exporter.policy.max_save_quota_bytes = 32LL << 20;
    exporter.policy.max_save_bytes = 4LL << 20;
    exporter.policy.write_budget.max_writes_per_minute = 16;
    exporter.policy.write_budget.max_bytes_per_minute = 8LL << 20;
    JAGE_CHECK(b::register_exporter(exporter));
    struct Unregister {
        ~Unregister() { b::unregister_exporter("vault"); }
    } guard;

    const jage::test::TempDir tmp("storage-provider", false);
    const std::string project = make_project(p::join(tmp.path(), "project"));
    const std::string runtime = make_runtime(p::join(tmp.path(), "runtime"), "vault");
    const std::string out = p::join(tmp.path(), "out");

    b::BuildOptions o;
    o.project = project;
    o.platform = "vault";
    o.runtime = runtime;
    o.out = out;
    b::BuildResult r;
    std::string error;

    // Violation: provider requires save_quota_bytes.
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "save_quota_bytes is required by Vault provider"));

    // Violation: save_quota_bytes exceeds provider ceiling.
    set_storage(project, R"({"save_quota_bytes": 67108864})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "save_quota_bytes") && has(error, "Vault provider"));

    // Violation: max_save_bytes exceeds provider ceiling.
    set_storage(project, R"({"save_quota_bytes": 16777216, "max_save_bytes": 8388608})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "max_save_bytes") && has(error, "Vault provider"));

    // Passing build inside external provider policy even when the host process registers a tighter WriteBudget (host budget applies only to host_platform()).
    {
        AdapterGuard host_guard;
        p::Adapter tight_host = host_guard.prev;
        tight_host.write_budget.max_writes_per_minute = 1;
        tight_host.write_budget.max_bytes_per_minute = 1024;
        p::register_adapter(tight_host);
        set_storage(project, R"({"save_quota_bytes": 16777216, "max_save_bytes": 2097152, "max_writes_per_minute": 12})");
        JAGE_CHECK(listed_build(o, r, error) && p::exists(p::join(out, "manifest.sig")));
    }

    // Violation: external provider validate_package rejects generated package and removes manifest.sig.
    exporter.fail_package_check = true;
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "vault provider rejected"));
    JAGE_CHECK(!p::exists(p::join(out, "manifest.sig")));
    exporter.fail_package_check = false;

    // External export package runtime.json storage_policy: tightens limits and diagnoses bad policy keys.
    const std::string tight_rt = make_runtime(p::join(tmp.path(), "rt-tight"), "vault",
                                              R"("storage_policy": {"max_writes_per_minute": 10, "max_save_bytes": 1048576})");
    o.runtime = tight_rt;
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "max_save_bytes"));
    set_storage(project, R"({"save_quota_bytes": 16777216, "max_save_bytes": 1048576, "max_writes_per_minute": 10})");
    JAGE_CHECK(listed_build(o, r, error));

    const std::string bad_rt = make_runtime(p::join(tmp.path(), "rt-bad"), "vault", R"("storage_policy": {"bogus_key": 1})");
    o.runtime = bad_rt;
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "unknown key bogus_key"));
}

JAGE_TEST(storage_checks, apple_backup_icloud_and_generated_bundle_validation) {
    const jage::test::TempDir tmp("storage-apple", false);
    const std::string project = make_project(p::join(tmp.path(), "project"));
    const std::string runtime = make_runtime(p::join(tmp.path(), "runtime"), "macos");
    const std::string out = p::join(tmp.path(), "out");

    b::BuildOptions o;
    o.project = project;
    o.platform = "macos";
    o.runtime = runtime;
    o.out = out;
    b::BuildResult r;
    std::string error;

    // Passing macOS build with Apple backup exclusions, document sharing and a bundle identifier accepted by player.bundle_identifier.
    set_storage(project,
                R"({"cloud": "local", "apple": {"exclude_cache_from_backup": true, "backup_saves": true, "exclude_from_backup": ["downloads", "telemetry/cache"], "file_sharing": true, "documents_in_place": true}})",
                R"({"product_name": "Harbour", "company_name": "Example", "bundle_identifier": "com.-dash.harbour", "version": "1.0.0"})");
    JAGE_CHECK(listed_build(o, r, error) && !r.app.empty());

    // Generated Contents/Info.plist holds JageStorage and sharing keys, and verify_build passes.
    std::string plist_text;
    JAGE_CHECK(p::read_text(p::join(r.app, "Contents/Info.plist"), plist_text));
    j::Value plist;
    JAGE_CHECK(i::parse_plist(plist_text, plist, error) && plist.find("JageStorage") != nullptr && plist.find("NSUbiquitousContainers") == nullptr);
    b::VerifyReport vr;
    JAGE_CHECK(b::verify_build(out, b::trusted_manifest_key(), vr, error) && vr.mismatches.empty());

    // Tampered generated bundle: ExcludeCacheFromBackup false fails validate_apple_bundle_storage and verify_build.
    const std::string plist_path = p::join(r.app, "Contents/Info.plist");
    std::string bad_cache = plist_text;
    const std::size_t ex_pos = bad_cache.find("<key>ExcludeCacheFromBackup</key>\n\t\t<true/>");
    JAGE_CHECK(ex_pos != std::string::npos);
    bad_cache.replace(ex_pos, std::string_view("<key>ExcludeCacheFromBackup</key>\n\t\t<true/>").size(), "<key>ExcludeCacheFromBackup</key>\n\t\t<false/>");
    JAGE_CHECK(p::write_text(plist_path, bad_cache));
    JAGE_CHECK(!b::validate_apple_bundle_storage(r.app, true, "com.-dash.harbour", b::StorageSettings{}, error) && has(error, "ExcludeCacheFromBackup"));
    JAGE_CHECK(b::verify_build(out, b::trusted_manifest_key(), vr, error) && !vr.mismatches.empty() && has(vr.mismatches.back(), "ExcludeCacheFromBackup"));

    // Restore valid plist, then plant stray .DS_Store inside bundle: rejected by both validator and verify_build.
    JAGE_CHECK(p::write_text(plist_path, plist_text));
    const std::string stray = p::join(r.app, "Contents/.DS_Store");
    JAGE_CHECK(p::write_text(stray, "x"));
    JAGE_CHECK(!b::validate_apple_bundle_storage(r.app, true, "com.-dash.harbour", b::StorageSettings{}, error) && has(error, ".DS_Store"));
    JAGE_CHECK(b::verify_build(out, b::trusted_manifest_key(), vr, error) && !vr.mismatches.empty() && has(vr.mismatches.back(), ".DS_Store"));
    JAGE_CHECK(p::remove_file(stray));
    // Bug: a folder of the bundle that could not be read to its end passed as clean
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with(".app/Contents"); });
    const bool clean = b::validate_apple_bundle_storage(r.app, true, "com.-dash.harbour", b::StorageSettings{}, error);
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(!clean && has(error, "Contents to its end"));

    // Passing case: backup_saves false with folder and not-yet-created file paths; missing files stay uncreated on first start and get flagged once written.
    set_storage(project, R"({"apple": {"exclude_cache_from_backup": true, "backup_saves": false, "exclude_from_backup": ["downloads", "preferences.json", "logs/session.log"]}})",
                R"({"product_name": "Harbour", "company_name": "Example", "bundle_identifier": "com.example.harbour", "version": "1.0.0"})");
    JAGE_CHECK(listed_build(o, r, error));
    {
        const std::string data_dir = p::join(tmp.path(), "runtime-data");
        const std::string cache_dir = p::join(tmp.path(), "runtime-cache");
        const std::string downloads = p::join(data_dir, "downloads");
        const std::string prefs = p::join(data_dir, "preferences.json");
        const std::string session_log = p::join(data_dir, "logs/session.log");
        JAGE_CHECK(p::create_directories(downloads) && p::write_text(p::join(data_dir, "plain.txt"), "keep"));
        // First start: missing file entries are not turned into directories.
        JAGE_CHECK(p::apply_bundle_storage_attributes(data_dir, cache_dir, p::join(r.app, "Contents/Info.plist")));
        JAGE_CHECK(!p::exists(prefs) && !p::exists(session_log));
        // Game writes both excluded files normally, then next start applies NSURLIsExcludedFromBackupKey to them.
        JAGE_CHECK(p::write_text(prefs, "{\"volume\":1}\n") && p::create_directories(p::join(data_dir, "logs")) && p::write_text(session_log, "started\n"));
        JAGE_CHECK(p::apply_bundle_storage_attributes(data_dir, cache_dir, p::join(r.app, "Contents/Info.plist")));
        std::string prefs_back;
        JAGE_CHECK(!p::is_directory(prefs) && p::read_text(prefs, prefs_back) && prefs_back == "{\"volume\":1}\n");
#if defined(__APPLE__)
        JAGE_CHECK(p::is_excluded_from_backup(cache_dir));
        JAGE_CHECK(p::is_excluded_from_backup(p::join(data_dir, "jage-storage")));
        JAGE_CHECK(p::is_excluded_from_backup(downloads));
        JAGE_CHECK(p::is_excluded_from_backup(prefs));
        JAGE_CHECK(p::is_excluded_from_backup(session_log));
        JAGE_CHECK(!p::is_excluded_from_backup(data_dir));
        JAGE_CHECK(!p::is_excluded_from_backup(p::join(data_dir, "plain.txt")));
        // Re-enabling backup_saves clears exclusion on jage-storage.
        const std::vector<std::string> keep_ex{"downloads", "preferences.json"};
        JAGE_CHECK(p::apply_storage_backup_attributes(data_dir, cache_dir, true, true, keep_ex));
        JAGE_CHECK(!p::is_excluded_from_backup(p::join(data_dir, "jage-storage")));
        JAGE_CHECK(p::is_excluded_from_backup(downloads) && p::is_excluded_from_backup(prefs));
#endif
        const std::vector<std::string> escape{"../outside"};
        JAGE_CHECK(!p::apply_storage_backup_attributes(data_dir, cache_dir, true, true, escape));
    }

    // LSSupportsOpeningDocumentsInPlace without UIFileSharingEnabled succeeds with a warning and passes jage verify.
    set_storage(project, R"({"apple": {"file_sharing": false, "documents_in_place": true}})");
    JAGE_CHECK(listed_build(o, r, error));
    JAGE_CHECK(std::ranges::any_of(r.warnings, [](const std::string& w) { return has(w, "UIFileSharingEnabled"); }));
    JAGE_CHECK(b::verify_build(out, b::trusted_manifest_key(), vr, error) && vr.mismatches.empty());

    // Violations: Apple backup, nested save paths, traversal, duplicates and macOS iCloud refusal.
    set_storage(project, R"({"apple": {"exclude_cache_from_backup": false}})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "exclude_cache_from_backup"));

    set_storage(project, R"({"apple": {"backup_saves": true, "exclude_from_backup": ["jage-storage"]}})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "conflicts with storage.apple.backup_saves"));

    set_storage(project, R"({"apple": {"backup_saves": true, "exclude_from_backup": ["jage-storage/local/player1"]}})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "conflicts with storage.apple.backup_saves"));

    set_storage(project, R"({"apple": {"backup_saves": true, "exclude_from_backup": ["jage-storage/cloud/slot0"]}})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "conflicts with storage.apple.backup_saves"));

    set_storage(project, R"({"apple": {"backup_saves": true, "exclude_from_backup": ["Jage-Storage"]}})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "conflicts with storage.apple.backup_saves"));

    set_storage(project, R"({"apple": {"backup_saves": true, "exclude_from_backup": ["Jage-Storage/Local/Player1"]}})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "conflicts with storage.apple.backup_saves"));

    set_storage(project, R"({"apple": {"exclude_from_backup": ["../outside"]}})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "'..'"));

    set_storage(project, R"({"apple": {"exclude_from_backup": ["/absolute"]}})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "relative"));

    set_storage(project, R"({"apple": {"exclude_from_backup": ["downloads", "downloads"]}})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "twice"));

    set_storage(project, R"({"apple": {"icloud": false, "icloud_container": "iCloud.com.example.harbour"}})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "icloud_container is set while iCloud storage is disabled"));

    set_storage(project, R"({"cloud": "icloud", "apple": {"icloud": false}})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "storage.apple.icloud is explicitly false"));

    set_storage(project, R"({"apple": {"icloud": true, "icloud_container": "iCloud.com.example.harbour"}})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "not supported on macos") && has(error, "provisioning profile"));

    set_storage(project, R"({"cloud": "icloud"})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "not supported on macos"));

    set_storage(project, R"({"apple": {"icloud": true, "icloud_folder_levels": "Deep"}})");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "icloud_folder_levels"));

    // iOS settings validation: rejects hyphen-leading bundle id, non-iCloud prefix and reserved container before writing anything.
    {
        b::StorageSettings ios_check;
        ios_check.configured = ios_check.apple.configured = true;
        ios_check.apple.icloud = true;
        std::string resolved;
        JAGE_CHECK(!b::validate_apple_storage_settings("ios", "com.-dash.harbour", ios_check, resolved, error) && has(error, "invalid or reserved"));
        ios_check.apple.icloud_container = "com.example.harbour";
        JAGE_CHECK(!b::validate_apple_storage_settings("ios", "com.example.harbour", ios_check, resolved, error) && has(error, "must start with \"iCloud.\""));
        ios_check.apple.icloud_container = "iCloud.io.jage.engine";
        JAGE_CHECK(!b::validate_apple_storage_settings("ios", "com.example.harbour", ios_check, resolved, error) && has(error, "reserved"));
        ios_check.apple.icloud_container = "iCloud.com.example.harbour";
        JAGE_CHECK(b::validate_apple_storage_settings("ios", "com.example.harbour", ios_check, resolved, error) && resolved == "iCloud.com.example.harbour");
    }

    // iOS Info.plist storage keys, engine_plist_keys coverage, flat bundle validation and provisioning profile iCloud entitlements.
    i::Bundle ios_bundle;
    ios_bundle.app.name = "Harbour";
    ios_bundle.app.version = "1.0.0";
    ios_bundle.executable = "Harbour";
    ios_bundle.bundle_id = "com.example.harbour";
    ios_bundle.build_id = "0123456789abcdef";
    ios_bundle.storage.configured = true;
    ios_bundle.storage.exclude_cache_from_backup = true;
    ios_bundle.storage.backup_saves = true;
    ios_bundle.storage.exclude_from_backup = {"downloads"};
    ios_bundle.storage.icloud_container = "iCloud.com.example.harbour";
    const std::string ios_plist = i::info_plist(ios_bundle);
    j::Value ios_parsed;
    JAGE_CHECK(i::parse_plist(ios_plist, ios_parsed, error));
    for (const auto& [key, val] : ios_parsed.as_object()) {
        (void)val;
        JAGE_CHECK(std::ranges::find(i::engine_plist_keys(), key) != i::engine_plist_keys().end() || i::usage_key(key));
    }
    const std::string ios_app = p::join(tmp.path(), "Harbour.app");
    JAGE_CHECK(p::create_directories(ios_app) && p::write_text(p::join(ios_app, "Info.plist"), ios_plist));
    b::StorageSettings ios_expected;
    ios_expected.configured = ios_expected.apple.configured = true;
    ios_expected.apple.exclude_from_backup = {"downloads"};
    ios_expected.apple.icloud = true;
    ios_expected.apple.icloud_container = "iCloud.com.example.harbour";
    JAGE_CHECK(b::validate_apple_bundle_storage(ios_app, false, "com.example.harbour", ios_expected, error));
    ios_expected.apple.exclude_from_backup = {"other"};
    JAGE_CHECK(!b::validate_apple_bundle_storage(ios_app, false, "com.example.harbour", ios_expected, error) && has(error, "ExcludeFromBackup"));
    ios_expected.apple.exclude_from_backup = {"downloads"};

    // iOS Info.plist with LSSupportsOpeningDocumentsInPlace without UIFileSharingEnabled succeeds with a warning.
    std::string warn_ios_plist;
    const i::PlistEntry extra[] = {{"pkg", "LSSupportsOpeningDocumentsInPlace", j::Value(true)}};
    JAGE_CHECK(i::info_plist(ios_bundle, extra, warn_ios_plist, error));
    JAGE_CHECK(p::write_text(p::join(ios_app, "Info.plist"), warn_ios_plist));
    std::vector<std::string> bundle_warnings;
    JAGE_CHECK(b::validate_apple_bundle_storage(ios_app, false, "com.example.harbour", ios_expected, error, &bundle_warnings));
    JAGE_CHECK(std::ranges::any_of(bundle_warnings, [](const std::string& w) { return has(w, "UIFileSharingEnabled"); }));

    // iOS provisioning profile iCloud entitlements: pass with container + CloudDocuments, fail when either is missing.
    const j::Value ok_ent = parse(R"({"com.apple.developer.icloud-container-identifiers": ["iCloud.com.example.harbour"], "com.apple.developer.icloud-services": ["CloudDocuments"]})");
    const j::Value no_cid = parse(R"({"com.apple.developer.icloud-container-identifiers": ["iCloud.com.other.app"], "com.apple.developer.icloud-services": ["CloudDocuments"]})");
    const j::Value no_svc = parse(R"({"com.apple.developer.icloud-container-identifiers": ["iCloud.com.example.harbour"], "com.apple.developer.icloud-services": ["CloudKit"]})");
    JAGE_CHECK(b::validate_apple_icloud_entitlements(ok_ent, "iCloud.com.example.harbour", "profile", error));
    JAGE_CHECK(!b::validate_apple_icloud_entitlements(no_cid, "iCloud.com.example.harbour", "profile", error) && has(error, "icloud-container-identifiers"));
    JAGE_CHECK(!b::validate_apple_icloud_entitlements(no_svc, "iCloud.com.example.harbour", "profile", error) && has(error, "CloudDocuments"));
}
