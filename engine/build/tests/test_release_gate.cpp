// Release gate checks (manual 28, manual 28 section 6): tag/revision binding, cryptographic release verification,
// separate game vs engine revisions, and per-profile test-scene reports.
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/build/pack.hpp"
#include "jage/build/steam.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace b = jage::build;
namespace j = jage::core::json;
namespace p = jage::platform;

namespace {

constexpr const char* kRevFull = "abcdef0123456789abcdef0123456789abcdef01";
constexpr const char* kRevShort = "abcdef012345";
constexpr const char* kOtherFull = "1111111222222233333334444444555555566666";
constexpr const char* kEngineFull = "9988776655443322110099887766554433221100";
constexpr const char* kEngineShort = "998877665544";

b::SigningKey make_release_key(const char* seed_hex = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef") {
    b::SigningKey k;
    JAGE_CHECK(b::SigningKey::from_hex(seed_hex, k));
    return k;
}

std::string write_depot(const std::string& depot_dir, const std::string& platform, const std::string& profile,
                        const std::string& engine, const std::string& build_id, const b::SigningKey* sign_key,
                        const std::string& signing_field = "release", bool development = false, bool macos_bundle = false,
                        const std::string& source_revision = "") {
    const std::string layout = macos_bundle ? p::join(depot_dir, "TestGame.app/Contents/Resources") : depot_dir;
    JAGE_CHECK(p::create_directories(layout));
    const std::string payload = "release-data-" + platform + "-" + profile + "-" + build_id + "\n";
    JAGE_CHECK(p::write_text(p::join(layout, "data.txt"), payload));
    const std::string payload_hash = jage::core::sha256(std::string_view(payload)).hex();

    const std::string empty_hash = jage::core::sha256(std::string_view("")).hex();
    j::Object ident{
        {"build", j::Value(build_id)},
        {"platform", j::Value(platform)},
        {"profile", j::Value(profile)},
        {"engine", j::Value(engine)},
        {"runtime", j::Value(empty_hash)},
        {"code", j::Value(empty_hash)},
        {"content", j::Value(empty_hash)},
    };
    if (!source_revision.empty()) ident.emplace_back("source_revision", j::Value(source_revision));

    j::Object manifest{
        {"format", j::Value("jage-build")},
        {"version", j::Value(b::kManifestVersion)},
        {"signing", j::Value(signing_field)},
        {"identity", j::Value(std::move(ident))},
        {"files", j::Value(j::Array{
            j::Value(j::Object{
                {"path", j::Value("data.txt")},
                {"class", j::Value("data")},
                {"size", j::Value(static_cast<std::uint64_t>(payload.size()))},
                {"hash", j::Value(payload_hash)},
            }),
        })},
        {"packs", j::Value(j::Array{})},
        {"content", j::Value(j::Array{})},
    };
    if (development) manifest.emplace_back("development", j::Value(true));

    const std::string text = j::write(j::Value(std::move(manifest))) + "\n";
    JAGE_CHECK(p::write_text(p::join(layout, "manifest.json"), text));
    if (sign_key != nullptr) {
        const std::string sig = sign_key->sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + "\n";
        JAGE_CHECK(p::write_text(p::join(layout, "manifest.sig"), sig));
    }
    return depot_dir;
}

std::string write_scene_report(const std::string& path, const std::string& platform, const std::string& commit,
                               const std::string& engine = "", const std::string& build_profile = "desktop",
                               bool ok = true, bool timed_out = false, std::int64_t ran = 2, std::int64_t failed = -1,
                               const std::string& tag = "", const std::string& source_revision = "",
                               bool mismatch_probe_len = false, const std::string& backend = "metal", const std::string& not_drawn = "", const std::string& skipped = "") {
    const std::int64_t fail_count = failed >= 0 ? failed : (ok && !timed_out ? 0 : 1);
    j::Array probes;
    if (ran > 0) {
        probes.emplace_back(j::Object{
            {"subsystem", j::Value("core")},
            {"name", j::Value("smoke")},
            {"ok", j::Value(true)},
            {"ns", j::Value(std::int64_t{1000})},
        });
    }
    if (ran > 1 && !mismatch_probe_len) {
        j::Object second{
            {"subsystem", j::Value("renderer")},
            {"name", j::Value("frame")},
            {"ok", j::Value(ok && !timed_out && not_drawn.empty() && skipped.empty())},
            {"ns", j::Value(std::int64_t{2000})},
        };
        if (timed_out) second.emplace_back("timed_out", j::Value(true));
        if (!not_drawn.empty()) second.emplace_back("not_drawn", j::Value(not_drawn));
        if (!skipped.empty()) second.emplace_back("skipped", j::Value(skipped));
        probes.emplace_back(std::move(second));
    }
    j::Object doc{
        {"profile", j::Value("editor")},
        {"probes", j::Value(std::move(probes))},
        {"ran", j::Value(ran)},
        {"failed", j::Value(fail_count)},
    };
    if (!build_profile.empty()) doc.emplace_back("build_profile", j::Value(build_profile));
    if (!platform.empty()) doc.emplace_back("platform", j::Value(platform));
    if (!backend.empty()) doc.emplace_back("backend", j::Value(backend));
    if (!commit.empty()) doc.emplace_back("commit", j::Value(commit));
    if (!engine.empty()) doc.emplace_back("engine", j::Value(engine));
    if (!tag.empty()) doc.emplace_back("tag", j::Value(tag));
    if (!source_revision.empty()) doc.emplace_back("source_revision", j::Value(source_revision));
    const std::string parent(p::parent_path(path));
    if (!parent.empty()) JAGE_CHECK(p::create_directories(parent));
    JAGE_CHECK(p::write_text(path, j::write(j::Value(std::move(doc))) + "\n"));
    return path;
}

b::ReleaseGateInput make_valid_set(const std::string& root, const b::SigningKey& rel_key) {
    b::ReleaseGateInput in;
    in.tag = "release-1.2.0";
    in.revision = kRevFull;
    in.tag_resolved_revision = kRevFull;
    in.release_key = rel_key.public_hex();
    in.expected_profile = "desktop";
    const std::string eng = std::string("1.2.0+") + kRevShort;
    in.depots = {
        {"macos", "481", write_depot(p::join(root, "depots/macos"), "macos", "desktop", eng, "aaaaaaaaaaaaaaaa", &rel_key, "release", false, true)},
        {"windows", "482", write_depot(p::join(root, "depots/windows"), "windows", "desktop", eng, "bbbbbbbbbbbbbbbb", &rel_key)},
        {"linux", "483", write_depot(p::join(root, "depots/linux"), "linux", "desktop", eng, "cccccccccccccccc", &rel_key)},
    };
    in.scene_reports = {
        {"macos", "desktop", write_scene_report(p::join(root, "reports/macos.json"), "macos", kRevShort, eng, "desktop", true, false, 2, -1, "", "", false, "metal")},
        {"windows", "desktop", write_scene_report(p::join(root, "reports/windows.json"), "windows", kRevShort, eng, "desktop", true, false, 2, -1, "", "", false, "d3d12")},
        {"linux", "desktop", write_scene_report(p::join(root, "reports/linux.json"), "linux", kRevShort, eng, "desktop", true, false, 2, -1, "", "", false, "vulkan")},
    };
    return in;
}

}  // namespace

JAGE_TEST(release_gate, cryptographic_signing_profile_and_game_repo_revisions) {
    p::ScopedTempDir tmp("release-gate-crypto");
    const std::string& root = tmp.path();
    const b::SigningKey rel_key = make_release_key();
    const b::SigningKey other_key = make_release_key("fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210");
    const b::SigningKey dev_key = b::SigningKey::development();
    b::ReleaseGateReport rep;
    std::string err;

    {
        const b::ReleaseGateInput in = make_valid_set(p::join(root, "valid"), rel_key);
        JAGE_CHECK(b::validate_release_gate(in, rep, err));
        JAGE_CHECK(rep.depots.size() == 3 && rep.tag == "release-1.2.0" && rep.revision == kRevFull);
    }

    // Unsigned depot (missing manifest.sig) is refused by verify_build.
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "unsigned"), rel_key);
        JAGE_CHECK(p::remove_file(p::join(in.depots[2].content_root, "manifest.sig")));
        JAGE_CHECK(!b::validate_release_gate(in, rep, err));
    }

    // Tampered file inside a release-signed depot is refused by verify_build.
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "tampered"), rel_key);
        JAGE_CHECK(p::write_text(p::join(in.depots[1].content_root, "data.txt"), "tampered-payload\n"));
        JAGE_CHECK(!b::validate_release_gate(in, rep, err));
        JAGE_CHECK(err.find("data.txt") != std::string::npos || err.find("mismatch") != std::string::npos);
    }

    // Development-signed depot or missing/development release_key is refused.
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "dev-signed"), rel_key);
        in.release_key = dev_key.public_hex();
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("development") != std::string::npos);
        in.release_key.clear();
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("release-key") != std::string::npos);
    }

    // Depot signed with a different release key is refused.
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "wrong-key"), rel_key);
        const std::string eng = std::string("1.2.0+") + kRevShort;
        in.depots[2].content_root = write_depot(p::join(root, "wrong-key/bad-linux"), "linux", "desktop", eng, "cccccccccccccccc", &other_key, "release");
        JAGE_CHECK(!b::validate_release_gate(in, rep, err));
    }

    // Absent build_profile label is allowed (it is a caller label, not profile proof), while an explicit mismatch is refused.
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "missing-prof"), rel_key);
        const std::string eng = std::string("1.2.0+") + kRevShort;
        in.scene_reports[2].report_path = write_scene_report(p::join(root, "missing-prof/r.json"), "linux", kRevShort, eng, "");
        JAGE_CHECK(b::validate_release_gate(in, rep, err));
    }
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "wrong-prof"), rel_key);
        const std::string eng = std::string("1.2.0+") + kRevShort;
        in.expected_profile.clear();
        in.depots[2].profile = "steamdeck";
        in.depots[2].content_root = write_depot(p::join(root, "wrong-prof/deck"), "linux", "steamdeck", eng, "dddddddddddddddd", &rel_key);
        in.scene_reports[2].profile = "steamdeck";
        in.scene_reports[2].report_path = write_scene_report(p::join(root, "wrong-prof/r.json"), "linux", kRevShort, eng, "desktop");
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("steamdeck") != std::string::npos);
    }

    // Game in its own repository: game tagged revision (identity.source_revision) differs from installed engine commit.
    {
        const std::string gr = p::join(root, "game-repo");
        const std::string eng = std::string("0.1.0+") + kEngineShort;
        b::ReleaseGateInput in;
        in.tag = "release-sample-game-0.4.0";
        in.revision = kRevFull;
        in.tag_resolved_revision = kRevFull;
        in.engine_revision = kEngineFull;
        in.release_key = rel_key.public_hex();
        in.expected_profile = "desktop";
        in.depots = {
            {"macos", "481", write_depot(p::join(gr, "macos"), "macos", "desktop", eng, "1111111111111111", &rel_key, "release", false, true, kRevFull)},
            {"linux", "483", write_depot(p::join(gr, "linux"), "linux", "desktop", eng, "2222222222222222", &rel_key, "release", false, false, kRevFull)},
        };
        in.scene_reports = {
            {"macos", "desktop", write_scene_report(p::join(gr, "r-mac.json"), "macos", kEngineShort, eng, "desktop", true, false, 2, -1, "", kRevFull)},
            {"linux", "desktop", write_scene_report(p::join(gr, "r-lin.json"), "linux", kEngineShort, eng, "desktop", true, false, 2, -1, "", kRevFull)},
        };
        JAGE_CHECK(b::validate_release_gate(in, rep, err));
        JAGE_CHECK(rep.revision == kRevFull && rep.engine_revision == kEngineFull && rep.depots.size() == 2);
        JAGE_CHECK(rep.depots[0].source_revision == kRevFull && rep.depots[0].engine_commit == kEngineShort);

        in.depots[1].content_root = write_depot(p::join(gr, "linux-old"), "linux", "desktop", eng, "3333333333333333", &rel_key, "release", false, false, kOtherFull);
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("source_revision") != std::string::npos);

        in.depots[1].content_root = write_depot(p::join(gr, "linux-eng"), "linux", "desktop", "0.1.0+deadbeef1234", "4444444444444444", &rel_key, "release", false, false, kRevFull);
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("engine commit") != std::string::npos);
    }

    // Mismatched tag resolution and timed-out scene report are refused.
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "tag-mismatch"), rel_key);
        in.tag_resolved_revision = kOtherFull;
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find(kOtherFull) != std::string::npos);
    }
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "timed-out"), rel_key);
        const std::string eng = std::string("1.2.0+") + kRevShort;
        in.scene_reports[1].report_path = write_scene_report(p::join(root, "timed-out/win.json"), "windows", kRevShort, eng, "desktop", true, true);
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("timed out") != std::string::npos);
    }
    // A probe that got no graphics device counts in no `failed`; it is refused as one that drew nothing.
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "not-drawn"), rel_key);
        const std::string eng = std::string("1.2.0+") + kRevShort;
        in.scene_reports[1].report_path = write_scene_report(p::join(root, "not-drawn/win.json"), "windows", kRevShort, eng, "desktop", true, false, 2, 0, "", "", false, "d3d12", "no debug layer");
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("renderer/frame (drew nothing)") != std::string::npos);
    }
    // A probe an installed engine skipped for want of its test data blocks no release and is counted; one that drew nothing or ran out of its time does, whatever else it says.
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "skipped"), rel_key);
        const std::string eng = std::string("1.2.0+") + kRevShort;
        const std::string why = "an installed engine does not hold the stored reference";
        in.scene_reports[1].report_path = write_scene_report(p::join(root, "skipped/win.json"), "windows", kRevShort, eng, "desktop", true, false, 2, 0, "", "", false, "d3d12", "", why);
        JAGE_CHECK(b::validate_release_gate(in, rep, err) && rep.depots.size() == 3 && rep.depots[0].probes_skipped == 0 && rep.depots[2].platform == "windows" && rep.depots[2].probes_skipped == 1);
        in.scene_reports[1].report_path = write_scene_report(p::join(root, "skipped/undrawn.json"), "windows", kRevShort, eng, "desktop", true, false, 2, 0, "", "", false, "d3d12", "no device", why);
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("renderer/frame (drew nothing)") != std::string::npos);
        in.scene_reports[1].report_path = write_scene_report(p::join(root, "skipped/late.json"), "windows", kRevShort, eng, "desktop", true, true, 2, 0, "", "", false, "d3d12", "", why);
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("renderer/frame (timed out)") != std::string::npos);
    }
    // Missing backend (e.g. a --subsystem core report) and the null backend are refused.
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "missing-backend"), rel_key);
        const std::string eng = std::string("1.2.0+") + kRevShort;
        in.scene_reports[2].report_path = write_scene_report(p::join(root, "missing-backend/linux.json"), "linux", kRevShort, eng, "desktop", true, false, 2, -1, "", "", false, "");
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("backend") != std::string::npos);
    }
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "null-backend"), rel_key);
        const std::string eng = std::string("1.2.0+") + kRevShort;
        in.scene_reports[1].report_path = write_scene_report(p::join(root, "null-backend/win.json"), "windows", kRevShort, eng, "desktop", true, false, 2, -1, "", "", false, "null");
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("null") != std::string::npos);
    }
}

JAGE_TEST(release_gate, cli_release_verify_steam_and_test_scene_profile) {
    p::ScopedTempDir tmp("release-gate-cli");
    const std::string& root = tmp.path();
    const b::SigningKey rel_key = make_release_key();
    const b::ReleaseGateInput in = make_valid_set(root, rel_key);

    const std::string ts_report = p::join(root, "ts-steamdeck.json");
    p::ProcessResult ts_res;
    const std::vector<std::string_view> ts_args{"test-scene", "--headless", "--subsystem", "core", "--profile", "steamdeck", "--report", ts_report};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, ts_args, ts_res) && ts_res.exit_code == 0);
    std::string ts_text;
    JAGE_CHECK(p::read_text(ts_report, ts_text));
    j::Value ts_doc;
    j::ParseError pe;
    JAGE_CHECK(j::parse(ts_text, ts_doc, pe) && ts_doc.find("build_profile") != nullptr && ts_doc.find("build_profile")->as_string() == "steamdeck");

    const std::string gate_out = p::join(root, "gate.json");
    const std::string dep_m = "macos=481=" + in.depots[0].content_root;
    const std::string dep_w = "windows=482=" + in.depots[1].content_root;
    const std::string dep_l = "linux=483=" + in.depots[2].content_root;
    const std::string rep_m = "macos=desktop=" + in.scene_reports[0].report_path;
    const std::string rep_w = "windows=desktop=" + in.scene_reports[1].report_path;
    const std::string rep_l = "linux=desktop=" + in.scene_reports[2].report_path;
    p::ProcessResult ver_res;
    const std::string pub_hex = rel_key.public_hex();
    const std::vector<std::string_view> ver_args{
        "release", "verify", "--tag", in.tag, "--revision", in.revision, "--tag-revision", in.tag_resolved_revision,
        "--release-key", pub_hex, "--profile", "desktop",
        "--depot", dep_m, "--depot", dep_w, "--depot", dep_l,
        "--scene-report", rep_m, "--scene-report", rep_w, "--scene-report", rep_l,
        "--out", gate_out, "--json",
    };
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, ver_args, ver_res) && ver_res.exit_code == 0);
    std::string gate_text;
    JAGE_CHECK(p::read_text(gate_out, gate_text) && gate_text.find("\"signing_key\"") != std::string::npos);

    const std::string blocked = p::join(root, "blocked-vdf");
    p::ProcessResult blk_res;
    const std::vector<std::string_view> blk_args{"release", "steam", "--app", "480", "--depot", dep_l, "--out", blocked, "--upload"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, blk_args, blk_res) && blk_res.exit_code != 0);
    JAGE_CHECK(!p::exists(p::join(blocked, "app_build_480.vdf")));
}

JAGE_TEST(release_gate, framework_checklist_blocks_when_missing_or_failed_and_skips_when_disabled) {
    p::ScopedTempDir tmp("release-gate-fw");
    const std::string& root = tmp.path();
    const b::SigningKey rel_key = make_release_key();
    b::ReleaseGateReport rep;
    std::string err;

    // 1. Non-framework game (framework_enabled == false) passes with zero framework checklist dependency.
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "plain"), rel_key);
        JAGE_CHECK(!in.framework_enabled && in.framework_checklist_report.empty());
        JAGE_CHECK(b::validate_release_gate(in, rep, err));
        JAGE_CHECK(!rep.framework_enabled);
        const j::Value jv = b::release_gate_json(rep);
        JAGE_CHECK(jv.find("framework_checklist") == nullptr);
    }

    // 2. Framework-enabled game without --framework-checklist is refused.
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "fw-missing"), rel_key);
        in.framework_enabled = true;
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("framework checklist") != std::string::npos);
    }

    // 3. Framework-enabled game with incomplete checklist (missing ui_evidence_gate) or profile mismatch is refused.
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "fw-incomplete"), rel_key);
        in.framework_enabled = true;
        const std::string bad_file = p::join(root, "fw-incomplete/checklist.json");
        JAGE_CHECK(p::write_text(
            bad_file,
            R"({"schemaVersion":1,"ok":true,"framework_enabled":true,"status":"pass","profile":"desktop","checks":[{"id":"framework.menus_and_localization","status":"pass"},{"id":"framework.settings_and_storage","status":"pass"},{"id":"framework.privacy_defaults","status":"pass"},{"id":"framework.profile_scene_gate","status":"pass"}]})"));
        in.framework_checklist_report = bad_file;
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("framework.ui_evidence_gate") != std::string::npos);

        const std::string wrong_prof = p::join(root, "fw-incomplete/checklist-mobile.json");
        JAGE_CHECK(p::write_text(
            wrong_prof,
            R"({"schemaVersion":1,"ok":true,"framework_enabled":true,"status":"pass","profile":"mobile","checks":[{"id":"framework.menus_and_localization","status":"pass"},{"id":"framework.settings_and_storage","status":"pass"},{"id":"framework.privacy_defaults","status":"pass"},{"id":"framework.profile_scene_gate","status":"pass"},{"id":"framework.ui_evidence_gate","status":"pass"}]})"));
        in.framework_checklist_report = wrong_prof;
        JAGE_CHECK(!b::validate_release_gate(in, rep, err) && err.find("profile") != std::string::npos);
    }

    // 4. Framework-enabled game with complete passing checklist passes and records summary in release_gate_json.
    {
        b::ReleaseGateInput in = make_valid_set(p::join(root, "fw-pass"), rel_key);
        in.framework_enabled = true;
        const std::string good_file = p::join(root, "fw-pass/checklist.json");
        JAGE_CHECK(p::write_text(
            good_file,
            R"({"schemaVersion":1,"ok":true,"framework_enabled":true,"status":"pass","profile":"desktop","checks":[{"id":"framework.menus_and_localization","status":"pass"},{"id":"framework.settings_and_storage","status":"pass"},{"id":"framework.privacy_defaults","status":"pass"},{"id":"framework.profile_scene_gate","status":"pass"},{"id":"framework.ui_evidence_gate","status":"pass"}]})"));
        in.framework_checklist_report = good_file;
        JAGE_CHECK(b::validate_release_gate(in, rep, err));
        JAGE_CHECK(rep.framework_enabled && rep.framework_checklist_status == "pass" && rep.framework_checks_passed == 5);
        const j::Value jv = b::release_gate_json(rep);
        JAGE_CHECK(jv.find("framework_checklist") != nullptr &&
                   jv.find("framework_checklist")->find("status")->as_string() == "pass");
    }
}
