#include "jage/framework/release_checklist.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace {

using namespace jage::framework;
namespace p = jage::platform;
namespace j = jage::core::json;

void write_valid_framework_project(const std::string& dir, const std::string& project_json_text) {
    const std::string menus = p::join(dir, "assets/ui/menus");
    const std::string settings_dir = p::join(dir, "assets/settings");
    const std::string loc_dir = p::join(dir, "localization");
    JAGE_CHECK(p::create_directories(menus));
    JAGE_CHECK(p::create_directories(settings_dir));
    JAGE_CHECK(p::create_directories(loc_dir));
    JAGE_CHECK(p::write_text(p::join(dir, "project.json"), project_json_text));
    JAGE_CHECK(p::write_text(
        p::join(menus, "menus.json"),
        R"({"format":"jage-menus","version":1,"start":"main","pause":"pause","theme":"ui/menus/theme.uss","screens":[{"id":"main","markup":"ui/menus/main.xml","default_focus":"play","back":"ignore","modal":true,"pauses":true},{"id":"pause","markup":"ui/menus/pause.xml","default_focus":"resume","overlay":true,"modal":true,"pauses":true}]})"));
    JAGE_CHECK(p::write_text(
        p::join(menus, "main.xml"),
        R"(<UI><VisualElement class="root"><Button name="play" class="jage-menu__button" loc="menu.play"/><Button name="quit" class="jage-menu__button" loc="menu.quit"/></VisualElement></UI>)"));
    JAGE_CHECK(p::write_text(
        p::join(menus, "pause.xml"),
        R"(<UI><VisualElement class="root"><Button name="resume" class="jage-menu__button" loc="menu.resume"/><Button name="quit" class="jage-menu__button" loc="menu.quit"/></VisualElement></UI>)"));
    JAGE_CHECK(p::write_text(p::join(menus, "theme.uss"), ".root { flex-grow: 1; }\n"));
    JAGE_CHECK(p::write_text(
        p::join(loc_dir, "source.json"),
        R"({"format":"jage-localization","version":1,"name":"menus","case_insensitive":false,"missing_policy":"fallback","base_language":"en","languages":[{"code":"en","name":"English","native_name":"English","enabled":true,"right_to_left":false,"fallbacks":[]}],"terms":{"menu.play":{"type":"text"},"menu.quit":{"type":"text"},"menu.resume":{"type":"text"}}})"));
    JAGE_CHECK(p::write_text(
        p::join(loc_dir, "en.json"),
        R"({"format":"jage-language","version":1,"code":"en","terms":{"menu.play":{"value":"Play"},"menu.quit":{"value":"Quit"},"menu.resume":{"value":"Resume"}}})"));
    JAGE_CHECK(p::write_text(p::join(settings_dir, "settings.json"), R"({"format":"jage-settings","version":1,"settings":[]})"));
}

std::string write_scene_report(const std::string& path, const std::string& profile, bool passed, bool include_fw_probes) {
    const std::string ok_str = passed ? "true" : "false";
    std::string probes = include_fw_probes
        ? ("[{\"subsystem\":\"framework\",\"name\":\"controls\",\"ok\":" + ok_str + ",\"ns\":1000},{\"subsystem\":\"framework\",\"name\":\"menu-stack\",\"ok\":true,\"ns\":1000}]")
        : ("[{\"subsystem\":\"core\",\"name\":\"smoke\",\"ok\":" + ok_str + ",\"ns\":1000}]");
    const std::string ran = include_fw_probes ? "2" : "1";
    const std::string body =
        "{\"profile\":\"editor\",\"build_profile\":\"" + profile + "\",\"platform\":\"linux\",\"engine\":\"0.1.0+abcdef012345\",\"commit\":\"abcdef012345\",\"probes\":" +
        probes + ",\"ran\":" + ran + ",\"failed\":" + std::string(passed ? "0" : "1") + "}\n";
    JAGE_CHECK(p::write_text(path, body));
    return path;
}

std::string write_ui_evidence_report(const std::string& path, const std::string& status, const std::string& profile = "desktop",
                                     const std::string& tag = "release-1.0.0",
                                     const std::string& revision = "0123456789abcdef0123456789abcdef01234567") {
    std::string extra;
    if (!tag.empty()) extra += ",\"tag\":\"" + tag + "\"";
    if (!revision.empty()) extra += ",\"revision\":\"" + revision + "\"";
    const std::string body =
        "{\"schemaVersion\":1,\"profile\":\"" + profile + "\",\"status\":\"" + status + "\"" + extra +
        ",\"targets\":[{\"name\":\"game\",\"status\":\"" + status + "\"}]}\n";
    JAGE_CHECK(p::write_text(path, body));
    return path;
}

std::string write_release_gate_report(const std::string& path, const std::string& profile, bool ok) {
    const std::string body =
        "{\"ok\":" + std::string(ok ? "true" : "false") +
        ",\"tag\":\"release-1.0.0\",\"revision\":\"0123456789abcdef0123456789abcdef01234567\",\"depots\":[{\"platform\":\"linux\",\"profile\":\"" +
        profile + "\",\"probes_failed\":0}]}\n";
    JAGE_CHECK(p::write_text(path, body));
    return path;
}

}  // namespace

JAGE_TEST(release_checklist, non_framework_game_skips_with_zero_dependency) {
    p::ScopedTempDir tmp("fw-release-skip");
    const std::string proj = tmp.child("plain-game");
    JAGE_CHECK(p::create_directories(proj));
    // No settings.framework flag, no assets/ui/menus, no reports.
    JAGE_CHECK(p::write_text(p::join(proj, "project.json"), R"({"name":"PlainGame","settings":{"player":{"product_name":"PlainGame"}}})"));

    bool enabled = true;
    std::string err;
    JAGE_CHECK(is_framework_enabled(proj, enabled, err) && !enabled);

    ReleaseChecklistOptions opt;
    opt.project_dir = proj;
    opt.profile = "desktop";
    opt.require_release_gate = true;
    ReleaseChecklistReport rep;
    JAGE_CHECK(evaluate_release_checklist(opt, rep, err));
    JAGE_CHECK(rep.ok && !rep.framework_enabled && rep.status == "skipped" && rep.checks.empty() && rep.missing.empty() && rep.failures.empty());

    // Explicit settings.framework: false also skips cleanly via CLI command.
    JAGE_CHECK(p::write_text(p::join(proj, "project.json"), R"({"name":"PlainGame","settings":{"framework":false}})"));
    const jage::core::Command* cmd = jage::core::find_command("framework-release");
    JAGE_CHECK(cmd != nullptr);
    if (cmd != nullptr) {
        const std::string out_json = tmp.child("skip-report.json");
        const std::string_view args[] = {"check", "--project", proj, "--out", out_json, "--json"};
        JAGE_CHECK(cmd->fn(args) == 0);
        std::string text;
        j::Value skip_v;
        j::ParseError skip_err;
        JAGE_CHECK(p::read_text(out_json, text) && j::parse(text, skip_v, skip_err) &&
                   skip_v.find("status") != nullptr && skip_v.find("status")->as_string() == "skipped");
    }
}

JAGE_TEST(release_checklist, complete_fixture_passes_and_missing_or_invalid_evidence_blocks) {
    p::ScopedTempDir tmp("fw-release-full");
    const std::string proj = tmp.child("fw-game");
    write_valid_framework_project(
        proj,
        R"({"name":"FwGame","settings":{"framework":true,"telemetry":{"selfHostedEu":true,"endpoint":"https://telemetry.example.eu/v1/batch","apiKey":"public-key","controller":"Example Games","privacyContact":"privacy@example.eu","privacyVersion":1}}})");

    const std::string scene_ok = write_scene_report(tmp.child("scene-linux.json"), "desktop", true, true);
    const std::string ui_ok = write_ui_evidence_report(tmp.child("ui-ok.json"), "pass");
    const std::string gate_ok = write_release_gate_report(tmp.child("gate-ok.json"), "desktop", true);

    // 1. Complete fixture passes all 6 checks.
    {
        ReleaseChecklistOptions opt;
        opt.project_dir = proj;
        opt.profile = "desktop";
        opt.scene_reports.push_back(ReleaseSceneReportRef{"linux", "desktop", scene_ok});
        opt.ui_evidence_report = ui_ok;
        opt.release_gate_report = gate_ok;
        opt.require_release_gate = true;

        ReleaseChecklistReport rep;
        std::string err;
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err));
        JAGE_CHECK(rep.ok && rep.framework_enabled && rep.status == "pass" && rep.checks.size() == 6 && rep.missing.empty() && rep.failures.empty());
        const j::Value jv = release_checklist_json(rep);
        JAGE_CHECK(jv.find("ok") != nullptr && jv.find("ok")->as_bool() && jv.find("checks")->as_array().size() == 6);

        const jage::core::Command* cmd = jage::core::find_command("framework-release");
        JAGE_CHECK(cmd != nullptr);
        if (cmd != nullptr) {
            const std::string out_json = tmp.child("pass-report.json");
            const std::string sr_arg = "linux=desktop=" + scene_ok;
            const std::string_view args[] = {
                "check", "--project", proj, "--profile", "desktop",
                "--scene-report", sr_arg, "--ui-evidence-report", ui_ok,
                "--release-gate-report", gate_ok, "--require-release-gate", "--out", out_json, "--json",
            };
            JAGE_CHECK(cmd->fn(args) == 0);
        }
    }

    // 2. Missing UI evidence report blocks release.
    {
        ReleaseChecklistOptions opt;
        opt.project_dir = proj;
        opt.profile = "desktop";
        opt.scene_reports.push_back(ReleaseSceneReportRef{"linux", "desktop", scene_ok});
        ReleaseChecklistReport rep;
        std::string err;
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err));
        JAGE_CHECK(!rep.ok && rep.status == "fail" && rep.missing.size() == 1 && rep.missing[0] == "framework.ui_evidence_gate");

        const jage::core::Command* cmd = jage::core::find_command("framework-release");
        if (cmd != nullptr) {
            const std::string sr_arg = "linux=desktop=" + scene_ok;
            const std::string_view args[] = {"check", "--project", proj, "--profile", "desktop", "--scene-report", sr_arg, "--json"};
            JAGE_CHECK(cmd->fn(args) == 1);
        }
    }

    // 3. Silent exported-no-checker UI evidence report blocks release.
    {
        const std::string ui_noop = write_ui_evidence_report(tmp.child("ui-noop.json"), "exported-no-checker");
        ReleaseChecklistOptions opt;
        opt.project_dir = proj;
        opt.profile = "desktop";
        opt.scene_reports.push_back(ReleaseSceneReportRef{"linux", "desktop", scene_ok});
        opt.ui_evidence_report = ui_noop;
        ReleaseChecklistReport rep;
        std::string err;
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && !rep.failures.empty());
    }

    // 4. Missing scene report, mismatched profile, or missing framework probes block release.
    {
        ReleaseChecklistOptions opt;
        opt.project_dir = proj;
        opt.profile = "desktop";
        opt.ui_evidence_report = ui_ok;
        ReleaseChecklistReport rep;
        std::string err;
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && rep.missing.size() == 1 && rep.missing[0] == "framework.profile_scene_gate");

        const std::string wrong_prof = write_scene_report(tmp.child("scene-mobile.json"), "mobile", true, true);
        opt.scene_reports.push_back(ReleaseSceneReportRef{"linux", "desktop", wrong_prof});
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok);

        const std::string no_fw = write_scene_report(tmp.child("scene-nofw.json"), "desktop", true, false);
        opt.scene_reports[0].report_path = no_fw;
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok);

        // A probe that got no graphics device blocks the release as one that drew nothing.
        const std::string not_drawn = tmp.child("scene-not-drawn.json");
        JAGE_CHECK(p::write_text(not_drawn, R"({"profile":"editor","build_profile":"desktop","probes":[{"subsystem":"renderer","name":"frame","ok":false,"ns":1,"not_drawn":"no graphics device"}],"ran":1,"failed":0,"not_drawn":1})"));
        opt.scene_reports[0].report_path = not_drawn;
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && !rep.failures.empty() && rep.failures[0].find("renderer/frame drew nothing") != std::string::npos);

        // A probe an installed engine skipped for want of its test data blocks nothing and is counted; a skipped framework probe proves nothing.
        const std::string skipped = tmp.child("scene-skipped.json");
        constexpr std::string_view kSkipped = R"({"subsystem":"rhi","name":"reference-set","ok":false,"ns":1,"skipped":"an installed engine does not hold it"})";
        const auto with_framework = [&](std::string_view controls) {
            return R"({"profile":"editor","build_profile":"desktop","probes":[)" + std::string(kSkipped) + R"(,{"subsystem":"framework","name":"controls","ns":1,)" + std::string(controls) +
                   R"(},{"subsystem":"framework","name":"menu-stack","ok":true,"ns":1}],"ran":3,"failed":0,"not_drawn":0,"skipped":1})";
        };
        JAGE_CHECK(p::write_text(skipped, with_framework(R"("ok":true)")));
        opt.scene_reports = {ReleaseSceneReportRef{"windows", "desktop", skipped}};
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && rep.ok);
        JAGE_CHECK(std::any_of(rep.checks.begin(), rep.checks.end(), [](const ReleaseChecklistItem& i) { return i.detail.find("(3 probes, 1 skipped)") != std::string::npos; }));
        JAGE_CHECK(p::write_text(skipped, with_framework(R"("ok":false,"not_drawn":"no graphics device","skipped":"an installed engine does not hold it")")));
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && !rep.failures.empty() && rep.failures[0].find("framework/controls drew nothing") != std::string::npos);
        JAGE_CHECK(p::write_text(skipped, with_framework(R"("ok":false,"skipped":"an installed engine does not hold it")")));
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && !rep.failures.empty() && rep.failures[0].find("required framework probes") != std::string::npos);

        // Missing probes array must fail rather than silently skipping framework probe checks.
        const std::string no_results = tmp.child("scene-no-results.json");
        JAGE_CHECK(p::write_text(no_results, R"({"profile":"editor","build_profile":"desktop","ran":2,"failed":0})"));
        opt.scene_reports[0].report_path = no_results;
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && !rep.failures.empty() &&
                   rep.failures[0].find("probes array") != std::string::npos);
    }

    // 5. Real privacy.cpp telemetry config checks, bundled consent.json refusal, invalid settings.json, and missing localization block release.
    {
        const std::string bad_priv = tmp.child("bad-privacy");
        write_valid_framework_project(
            bad_priv,
            R"({"name":"BadPriv","settings":{"framework":true,"telemetry":{"selfHostedEu":true,"endpoint":"https://telemetry.example.com/ingest"}}})");
        ReleaseChecklistOptions opt;
        opt.project_dir = bad_priv;
        opt.profile = "desktop";
        opt.scene_reports.push_back(ReleaseSceneReportRef{"linux", "desktop", scene_ok});
        opt.ui_evidence_report = ui_ok;
        ReleaseChecklistReport rep;
        std::string err;
        // Missing controller / privacyContact when selfHostedEu=true blocks release.
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && !rep.failures.empty());
        JAGE_CHECK(rep.failures[0].find("framework.privacy_defaults") != std::string::npos);

        // Plaintext HTTP telemetry endpoint blocks release.
        JAGE_CHECK(p::write_text(
            p::join(bad_priv, "project.json"),
            R"({"name":"BadPriv","settings":{"framework":true,"telemetry":{"selfHostedEu":true,"endpoint":"http://telemetry.example.com/ingest","controller":"Studio","privacyContact":"privacy@example.com"}}})"));
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && rep.failures[0].find("https://") != std::string::npos);

        // Complete valid selfHostedEu telemetry config passes.
        JAGE_CHECK(p::write_text(
            p::join(bad_priv, "project.json"),
            R"({"name":"BadPriv","settings":{"framework":true,"telemetry":{"selfHostedEu":true,"endpoint":"https://telemetry.example.com/ingest","controller":"Studio","privacyContact":"privacy@example.com","privacyVersion":1}}})"));
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && rep.ok);

        // Bundled consent.json inside the project tree blocks release.
        JAGE_CHECK(p::write_text(p::join(bad_priv, "consent.json"), R"({"crashes":true,"usage":true})"));
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && rep.failures[0].find("bundled") != std::string::npos);
        JAGE_CHECK(p::remove_file(p::join(bad_priv, "consent.json")));

        // Invalid settings.json blocks release.
        JAGE_CHECK(p::write_text(p::join(bad_priv, "assets/settings/settings.json"), "{invalid json"));
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && rep.failures[0].find("framework.settings_and_storage") != std::string::npos);
        JAGE_CHECK(p::remove_file(p::join(bad_priv, "assets/settings/settings.json")));

        // Mismatched profile in UI evidence report blocks release.
        const std::string ui_mobile = tmp.child("ui-mobile.json");
        JAGE_CHECK(p::write_text(ui_mobile, R"({"schemaVersion":1,"profile":"mobile","status":"pass","builtin":{"status":"pass"},"findings":[]})"));
        opt.ui_evidence_report = ui_mobile;
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && rep.failures[0].find("framework.ui_evidence_gate") != std::string::npos);
        opt.ui_evidence_report = ui_ok;

        // Under --require-release-gate, UI evidence report must carry matching tag and revision.
        opt.require_release_gate = true;
        opt.release_gate_report = gate_ok;
        opt.ui_evidence_report = write_ui_evidence_report(tmp.child("ui-no-tag.json"), "pass", "desktop", "", "");
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && !rep.failures.empty() &&
                   rep.failures[0].find("missing required tag or revision") != std::string::npos);
        opt.ui_evidence_report = write_ui_evidence_report(tmp.child("ui-bad-tag.json"), "pass", "desktop", "release-9.9.9", "0123456789abcdef0123456789abcdef01234567");
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && !rep.failures.empty() &&
                   rep.failures[0].find("does not match release gate tag") != std::string::npos);
        opt.ui_evidence_report = write_ui_evidence_report(tmp.child("ui-bad-rev.json"), "pass", "desktop", "release-1.0.0", "fedcba9876543210fedcba9876543210fedcba98");
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && !rep.failures.empty() &&
                   rep.failures[0].find("does not match release gate revision") != std::string::npos);
        opt.ui_evidence_report = ui_ok;
        opt.require_release_gate = false;
        opt.release_gate_report.clear();

        JAGE_CHECK(p::write_text(p::join(bad_priv, "project.json"), R"({"name":"BadPriv","settings":{"framework":true}})"));
        JAGE_CHECK(p::write_text(p::join(bad_priv, "assets/ui/menus/main.xml"),
                                 R"(<UI><VisualElement class="root"><Button name="play" class="jage-menu__button" loc="missing.key.xyz"/></VisualElement></UI>)"));
        JAGE_CHECK(evaluate_release_checklist(opt, rep, err) && !rep.ok && rep.failures[0].find("framework.menus_and_localization") != std::string::npos);
    }
}

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
