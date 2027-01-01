#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"

// SteamPipe build scripts and release gate validation (manual 28): one app build with a depot per platform build folder.
namespace jage::build {

struct SteamDepot {
    std::string platform;      // macos, windows, linux
    std::string depot_id;
    std::string content_root;  // the build folder
    std::string profile = {};  // optional expected release profile; empty takes manifest identity.profile
};
struct SteamAppBuild {
    std::string app_id;
    std::string description;  // the build ids, never a time
    std::string branch;       // SetLive; empty: none (Steam never sets the default branch live from a script)
    bool preview = true;      // "Preview" "1": steamcmd checks and reports, nothing is uploaded
    std::string build_output; // steamcmd's log and cache folder
    std::vector<SteamDepot> depots;
};

struct ReleaseSceneEvidence {
    std::string platform;     // macos, windows, linux, ...
    std::string profile;      // optional; empty matches the depot's manifest profile
    std::string report_path;  // path to `jage test-scene --headless --profile <name> --report` JSON
};

struct ReleaseGateInput {
    std::string tag;                    // required git release tag (e.g. release-1.2.0)
    std::string revision;               // required game git commit sha (7..40 hex chars)
    std::string tag_resolved_revision;  // optional commit sha that refs/tags/<tag>^{commit} resolved to
    std::string engine_revision;        // optional engine commit sha (7..40 hex chars) checked separately from game revision
    std::string release_key;            // optional 64-hex Ed25519 release public key verified against every depot
    std::string expected_profile;       // optional release profile every depot must match (e.g. desktop)
    std::vector<SteamDepot> depots;
    std::vector<ReleaseSceneEvidence> scene_reports;
    bool framework_enabled = false;          // true requires a passing framework checklist report
    std::string framework_checklist_report;  // path to `jage framework-release check --out` JSON
};

struct ReleaseDepotEvidence {
    std::string platform;
    std::string depot_id;
    std::string profile;
    std::string build_id;
    std::string engine;
    std::string engine_commit;
    std::string source_revision;
    std::string signing_key;
    std::int64_t probes_ran = 0;
    std::int64_t probes_failed = 0;
    std::int64_t probes_skipped = 0;  // an installed engine has no test data for them
};

struct ReleaseGateReport {
    std::string tag;
    std::string revision;
    std::string engine_revision;
    std::vector<ReleaseDepotEvidence> depots;
    bool framework_enabled = false;
    std::string framework_checklist_status;
    std::size_t framework_checks_passed = 0;
};

// Returns (filename, text): one depot_build_<id>.vdf per depot and app_build_<app>.vdf; paths use forward slashes.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> steam_scripts(const SteamAppBuild& b);

// Validates tag, release-key verify_build signatures and hashes, matching build_profile, revisions, and test-scene reports.
[[nodiscard]] bool validate_release_gate(const ReleaseGateInput& input, ReleaseGateReport& out, std::string& error);

// Deterministic JSON representation of a verified ReleaseGateReport (written to release-gate.json alongside VDFs).
[[nodiscard]] core::json::Value release_gate_json(const ReleaseGateReport& report);

}  // namespace jage::build
