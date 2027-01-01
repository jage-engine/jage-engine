// SteamPipe app and depot build scripts and release gate checks (manual 28); syntax of partner.steamgames.com/doc/sdk/uploading.
#include "jage/build/steam.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <string_view>

#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

std::string quoted(std::string_view s) {
    std::string o = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') o += '\\';
        o += c;
    }
    return o + "\"";
}

bool valid_tag(std::string_view tag) noexcept {
    if (tag.empty() || tag.front() == '-' || tag.front() == '/' || tag.back() == '/' || tag.back() == '.') return false;
    if (tag.find("..") != std::string_view::npos || tag.find("@{") != std::string_view::npos) return false;
    for (const char raw : tag) {
        const auto c = static_cast<unsigned char>(raw);
        if (c <= 0x20u || c == 0x7Fu || c == '~' || c == '^' || c == ':' || c == '?' || c == '*' || c == '[' || c == '\\')
            return false;
    }
    return true;
}

bool parse_hex_commit(std::string_view raw, std::string& lower_out) {
    lower_out.clear();
    if (raw.size() < 7 || raw.size() > 40) return false;
    lower_out.reserve(raw.size());
    for (const char c : raw) {
        if (c >= '0' && c <= '9') lower_out.push_back(c);
        else if (c >= 'a' && c <= 'f') lower_out.push_back(c);
        else if (c >= 'A' && c <= 'F') lower_out.push_back(static_cast<char>(c - 'A' + 'a'));
        else return false;
    }
    return true;
}

bool parse_hex_key(std::string_view raw, std::string& lower_out) {
    lower_out.clear();
    if (raw.size() != 64u) return false;
    lower_out.reserve(64u);
    for (const char c : raw) {
        if (c >= '0' && c <= '9') lower_out.push_back(c);
        else if (c >= 'a' && c <= 'f') lower_out.push_back(c);
        else if (c >= 'A' && c <= 'F') lower_out.push_back(static_cast<char>(c - 'A' + 'a'));
        else return false;
    }
    return true;
}

bool commits_match(std::string_view a, std::string_view b) noexcept {
    if (a.size() < 7 || b.size() < 7) return false;
    const std::size_t n = std::min(a.size(), b.size());
    return a.substr(0, n) == b.substr(0, n);
}

bool extract_engine_commit(std::string_view engine, std::string& out_commit, std::string& error, std::string_view context) {
    const std::size_t plus = engine.find('+');
    if (plus == std::string_view::npos || plus + 1 >= engine.size()) {
        error = std::string(context) + " has no commit in engine identity \"" + std::string(engine) + "\"";
        return false;
    }
    const std::string_view suffix = engine.substr(plus + 1);
    if (suffix == "unknown" || suffix.find("dirty") != std::string_view::npos) {
        error = std::string(context) + " was built from dirty or unknown commit \"" + std::string(suffix) + "\"";
        return false;
    }
    if (!parse_hex_commit(suffix, out_commit)) {
        error = std::string(context) + " has non-hex commit \"" + std::string(suffix) + "\"";
        return false;
    }
    return true;
}

std::string_view string_field(const Value& obj, std::string_view key) noexcept {
    const Value* v = obj.type() == Type::Object ? obj.find(key) : nullptr;
    return v != nullptr && v->type() == Type::String ? std::string_view(v->as_string()) : std::string_view();
}

bool read_json_object(const std::string& path, Value& out, std::string& error, std::string_view label) {
    std::string text;
    if (!platform::read_text(path, text)) {
        error = "cannot read " + std::string(label) + " at " + path;
        return false;
    }
    core::json::ParseError perr;
    if (!core::json::parse(text, out, perr) || out.type() != Type::Object) {
        error = std::string(label) + " at " + path + " is not valid JSON" + (perr.message.empty() ? std::string() : ": " + perr.message);
        return false;
    }
    return true;
}

std::string manifest_path_for(const std::string& build_dir) {
    const std::string layout = layout_directory(build_dir);
    return platform::join(layout.empty() ? build_dir : layout, "manifest.json");
}

bool validate_scene_report_file(const ReleaseSceneEvidence& ev, std::string_view expected_tag, std::string_view expected_game_rev,
                                std::string_view expected_engine_rev, std::string_view expected_profile,
                                ReleaseDepotEvidence& evidence, std::string& error) {
    const std::string label_ctx = "test-scene report for " + ev.platform + " (" + std::string(expected_profile) + ")";
    Value doc;
    if (!read_json_object(ev.report_path, doc, error, label_ctx)) return false;

    const Value* ran = doc.find("ran");
    const Value* failed = doc.find("failed");
    const Value* probes = doc.find("probes");
    if (ran == nullptr || ran->type() != Type::Int || failed == nullptr || failed->type() != Type::Int || probes == nullptr || probes->type() != Type::Array) {
        error = label_ctx + " is missing ran, failed or probes";
        return false;
    }
    if (ran->as_int() <= 0 || probes->as_array().empty()) {
        error = label_ctx + " ran 0 probes";
        return false;
    }
    if (static_cast<std::int64_t>(probes->as_array().size()) != ran->as_int()) {
        error = label_ctx + " has probe count mismatch";
        return false;
    }
    std::vector<std::string> bad_probes;
    for (const Value& pr : probes->as_array()) {
        if (pr.type() != Type::Object) {
            error = label_ctx + " holds a malformed probe entry";
            return false;
        }
        const Value* ok = pr.find("ok");
        const Value* timed_out = pr.find("timed_out");
        const bool is_ok = ok != nullptr && ok->type() == Type::Bool && ok->as_bool();
        const bool is_timeout = timed_out != nullptr && timed_out->type() == Type::Bool && timed_out->as_bool();
        const bool is_skipped = !string_field(pr, "skipped").empty() && string_field(pr, "not_drawn").empty();
        if (is_skipped) ++evidence.probes_skipped;
        if ((!is_ok && !is_skipped) || is_timeout) {
            const std::string_view sub = string_field(pr, "subsystem");
            const std::string_view name = string_field(pr, "name");
            std::string label = sub.empty() ? std::string(name) : (std::string(sub) + "/" + std::string(name));
            if (label.empty()) label = "(unnamed probe)";
            if (is_timeout) label += " (timed out)";
            else if (!string_field(pr, "not_drawn").empty()) label += " (drew nothing)";
            bad_probes.push_back(std::move(label));
        }
    }
    if (failed->as_int() != 0 || !bad_probes.empty()) {
        std::string names;
        for (const std::string& b : bad_probes) names += (names.empty() ? "" : ", ") + b;
        error = label_ctx + " failed (" + std::to_string(failed->as_int()) + " failed" + (names.empty() ? "" : ": " + names) + ")";
        return false;
    }

    // build_profile is a caller label written by jage test-scene --profile; reject an explicit mismatch without treating it as proof of game profile settings.
    const std::string_view rprof = string_field(doc, "build_profile");
    if (!rprof.empty() && rprof != expected_profile) {
        error = label_ctx + " carries build_profile label \"" + std::string(rprof) + "\", expected \"" + std::string(expected_profile) + "\"";
        return false;
    }

    // Bind the test-scene report to the engine commit (and optional game source_revision / tag / platform).
    const std::string_view report_commit = string_field(doc, "commit");
    const std::string_view report_revision = string_field(doc, "revision");
    const std::string_view report_source_rev = string_field(doc, "source_revision");
    if (report_commit.empty() && report_revision.empty() && report_source_rev.empty()) {
        error = label_ctx + " carries no commit or revision";
        return false;
    }
    if (!report_commit.empty()) {
        std::string norm;
        if (report_commit == "unknown" || report_commit.find("dirty") != std::string_view::npos || !parse_hex_commit(report_commit, norm)) {
            error = label_ctx + " has invalid commit \"" + std::string(report_commit) + "\"";
            return false;
        }
        if (!commits_match(norm, expected_engine_rev)) {
            error = label_ctx + " ran on engine commit " + norm + ", expected " + std::string(expected_engine_rev);
            return false;
        }
    }
    if (!report_revision.empty()) {
        std::string norm;
        if (!parse_hex_commit(report_revision, norm) || !commits_match(norm, expected_game_rev)) {
            error = label_ctx + " ran on revision " + std::string(report_revision) + ", expected " + std::string(expected_game_rev);
            return false;
        }
    }
    if (!report_source_rev.empty()) {
        std::string norm;
        if (!parse_hex_commit(report_source_rev, norm) || !commits_match(norm, expected_game_rev)) {
            error = label_ctx + " ran on source_revision " + std::string(report_source_rev) + ", expected " + std::string(expected_game_rev);
            return false;
        }
    }
    if (const std::string_view rengine = string_field(doc, "engine"); !rengine.empty()) {
        std::string eng_commit;
        if (!extract_engine_commit(rengine, eng_commit, error, label_ctx)) return false;
        if (!commits_match(eng_commit, expected_engine_rev)) {
            error = label_ctx + " engine identity commit is " + eng_commit + ", expected " + std::string(expected_engine_rev);
            return false;
        }
    }
    const std::string_view rplat = string_field(doc, "platform");
    if (rplat.empty() || rplat != ev.platform) {
        error = label_ctx + " names platform \"" + std::string(rplat) + "\"";
        return false;
    }
    const std::string_view rbackend = string_field(doc, "backend");
    if (rbackend.empty()) {
        error = label_ctx + " carries no graphics backend";
        return false;
    }
    if (rbackend == "null") {
        error = label_ctx + " ran on the null backend (nothing was drawn)";
        return false;
    }
    if (const std::string_view rtag = string_field(doc, "tag"); !rtag.empty() && rtag != expected_tag) {
        error = label_ctx + " is tagged \"" + std::string(rtag) + "\", expected \"" + std::string(expected_tag) + "\"";
        return false;
    }
    evidence.probes_ran = ran->as_int();
    evidence.probes_failed = failed->as_int();
    return true;
}

}  // namespace

std::vector<std::pair<std::string, std::string>> steam_scripts(const SteamAppBuild& b) {
    std::vector<std::pair<std::string, std::string>> out;
    std::vector<SteamDepot> depots = b.depots;
    std::sort(depots.begin(), depots.end(), [](const SteamDepot& x, const SteamDepot& y) { return x.depot_id < y.depot_id; });
    std::string app = "\"AppBuild\"\n{\n";
    app += "\t\"AppID\" " + quoted(b.app_id) + "\n";
    app += "\t\"Desc\" " + quoted(b.description) + "\n";
    app += "\t\"Preview\" " + quoted(b.preview ? "1" : "0") + "\n";
    if (!b.branch.empty()) app += "\t\"SetLive\" " + quoted(b.branch) + "\n";
    app += "\t\"ContentRoot\" " + quoted("") + "\n";
    app += "\t\"BuildOutput\" " + quoted(b.build_output) + "\n";
    app += "\t\"Depots\"\n\t{\n";
    for (const SteamDepot& d : depots) app += "\t\t" + quoted(d.depot_id) + " " + quoted("depot_build_" + d.depot_id + ".vdf") + "\n";
    app += "\t}\n}\n";
    out.emplace_back("app_build_" + b.app_id + ".vdf", std::move(app));
    for (const SteamDepot& d : depots) {
        // the whole build folder, symbols and the build folder's marker and lock never: symbols are kept per release beside the upload
        std::string depot = "\"DepotBuild\"\n{\n";
        depot += "\t\"DepotID\" " + quoted(d.depot_id) + "\n";
        depot += "\t\"ContentRoot\" " + quoted(d.content_root) + "\n";
        depot += "\t\"FileMapping\"\n\t{\n\t\t\"LocalPath\" \"*\"\n\t\t\"DepotPath\" \".\"\n\t\t\"Recursive\" \"1\"\n\t}\n";
        depot += "\t\"FileExclusion\" \"*.pdb\"\n\t\"FileExclusion\" \"*.dSYM\"\n\t\"FileExclusion\" \"*.debug\"\n\t\"FileExclusion\" \".jage-build*\"\n";
        depot += "}\n";
        out.emplace_back("depot_build_" + d.depot_id + ".vdf", std::move(depot));
    }
    return out;
}

bool validate_release_gate(const ReleaseGateInput& input, ReleaseGateReport& out, std::string& error) {
    out = ReleaseGateReport{};
    if (!valid_tag(input.tag)) {
        error = "release gate requires a valid git tag (got \"" + input.tag + "\")";
        return false;
    }
    std::string norm_rev;
    if (!parse_hex_commit(input.revision, norm_rev)) {
        error = "release gate requires a valid hex commit revision (got \"" + input.revision + "\")";
        return false;
    }
    if (!input.tag_resolved_revision.empty()) {
        std::string norm_tag_rev;
        if (!parse_hex_commit(input.tag_resolved_revision, norm_tag_rev)) {
            error = "release gate tag-resolved revision is invalid: \"" + input.tag_resolved_revision + "\"";
            return false;
        }
        if (!commits_match(norm_rev, norm_tag_rev)) {
            error = "release tag \"" + input.tag + "\" resolves to " + norm_tag_rev + ", not build revision " + norm_rev;
            return false;
        }
    }
    std::string norm_engine_rev;
    if (!input.engine_revision.empty() && !parse_hex_commit(input.engine_revision, norm_engine_rev)) {
        error = "release gate engine revision is invalid: \"" + input.engine_revision + "\"";
        return false;
    }
    std::string norm_release_key;
    const std::string dev_key_hex = SigningKey::development().public_hex();
    if (input.release_key.empty()) {
        error = "release gate requires a 64-hex Ed25519 release public key (--release-key or JAGE_RELEASE_PUBLIC_KEY)";
        return false;
    }
    if (!parse_hex_key(input.release_key, norm_release_key)) {
        error = "release gate --release-key must be a 64-hex Ed25519 public key";
        return false;
    }
    if (norm_release_key == dev_key_hex) {
        error = "release gate refuses the development signing key as --release-key";
        return false;
    }
    if (input.depots.empty()) {
        error = "release gate requires at least one platform depot";
        return false;
    }

    std::map<std::pair<std::string, std::string>, std::size_t> report_index;
    for (std::size_t i = 0; i < input.scene_reports.size(); ++i) {
        const ReleaseSceneEvidence& ev = input.scene_reports[i];
        if (ev.platform.empty() || ev.report_path.empty()) {
            error = "scene report entry requires platform and report path";
            return false;
        }
        if (!report_index.emplace(std::make_pair(ev.platform, ev.profile), i).second) {
            error = "duplicate test-scene report for " + ev.platform + (ev.profile.empty() ? std::string() : " (" + ev.profile + ")");
            return false;
        }
    }

    std::vector<bool> report_used(input.scene_reports.size(), false);
    std::set<std::pair<std::string, std::string>> seen_targets;
    std::string common_engine_commit;

    for (const SteamDepot& d : input.depots) {
        if (d.platform.empty() || d.content_root.empty()) {
            error = "depot entry requires platform and build folder";
            return false;
        }
        // Cryptographically verify manifest.sig, every listed file hash, and every pack chunk hash against a non-development release key.
        VerifyReport vr;
        std::string verr;
        if (!verify_build(d.content_root, norm_release_key, vr, verr)) {
            error = "depot " + d.platform + " failed release verification: " + verr;
            return false;
        }
        if (!vr.mismatches.empty()) {
            error = "depot " + d.platform + " failed release verification (" + std::to_string(vr.mismatches.size()) + " mismatch" +
                    (vr.mismatches.size() == 1 ? "" : "es") + "): " + vr.mismatches.front();
            return false;
        }
        const std::string& verified_key = norm_release_key;

        const std::string mpath = manifest_path_for(d.content_root);
        Value m;
        if (!read_json_object(mpath, m, error, "depot " + d.platform + " manifest")) return false;

        const std::string_view signing = string_field(m, "signing");
        if (signing != "release") {
            error = "depot " + d.platform + " manifest is not release signed (signing=\"" + std::string(signing) + "\")";
            return false;
        }
        if (const Value* dev = m.find("development"); dev != nullptr && dev->type() == Type::Bool && dev->as_bool()) {
            error = "depot " + d.platform + " is a development build and cannot ship in a release";
            return false;
        }
        const Value* id = m.find("identity");
        if (id == nullptr || id->type() != Type::Object) {
            error = "depot " + d.platform + " manifest is missing identity";
            return false;
        }
        const std::string_view plat = string_field(*id, "platform");
        if (plat != d.platform) {
            error = "depot " + d.platform + " manifest platform is \"" + std::string(plat) + "\"";
            return false;
        }
        const std::string_view prof = string_field(*id, "profile");
        if (prof.empty()) {
            error = "depot " + d.platform + " manifest is missing identity.profile";
            return false;
        }
        if (!d.profile.empty() && prof != d.profile) {
            error = "depot " + d.platform + " profile is \"" + std::string(prof) + "\", expected \"" + d.profile + "\"";
            return false;
        }
        if (!input.expected_profile.empty() && prof != input.expected_profile) {
            error = "depot " + d.platform + " profile is \"" + std::string(prof) + "\", expected release profile \"" + input.expected_profile + "\"";
            return false;
        }
        if (!seen_targets.emplace(d.platform, std::string(prof)).second) {
            error = "duplicate depot for platform " + d.platform + " profile " + std::string(prof);
            return false;
        }
        const std::string_view build_id = string_field(*id, "build");
        const std::string_view engine = string_field(*id, "engine");
        if (build_id.empty() || engine.empty()) {
            error = "depot " + d.platform + " manifest is missing identity.build or identity.engine";
            return false;
        }
        std::string engine_commit;
        if (!extract_engine_commit(engine, engine_commit, error, "depot " + d.platform + " (" + std::string(prof) + ")")) return false;
        if (!norm_engine_rev.empty() && !commits_match(engine_commit, norm_engine_rev)) {
            error = "depot " + d.platform + " (" + std::string(prof) + ") was built with engine commit " + engine_commit +
                    ", expected engine revision " + norm_engine_rev;
            return false;
        }
        if (common_engine_commit.empty()) {
            common_engine_commit = engine_commit;
        } else if (!commits_match(engine_commit, common_engine_commit)) {
            error = "depot " + d.platform + " (" + std::string(prof) + ") engine commit " + engine_commit +
                    " differs from other depots' engine commit " + common_engine_commit;
            return false;
        }

        // Compare game revision against identity.source_revision when recorded (game repository), else identity.engine (in-repo sample).
        const std::string_view raw_src_rev = string_field(*id, "source_revision");
        std::string depot_src_rev;
        if (!raw_src_rev.empty()) {
            if (!parse_hex_commit(raw_src_rev, depot_src_rev)) {
                error = "depot " + d.platform + " (" + std::string(prof) + ") has invalid identity.source_revision \"" + std::string(raw_src_rev) + "\"";
                return false;
            }
            if (!commits_match(depot_src_rev, norm_rev)) {
                error = "depot " + d.platform + " (" + std::string(prof) + ") game source_revision is " + depot_src_rev +
                        ", expected " + norm_rev + " for tag " + input.tag;
                return false;
            }
        } else {
            if (!commits_match(engine_commit, norm_rev)) {
                error = "depot " + d.platform + " (" + std::string(prof) + ") was built from commit " + engine_commit +
                        ", expected " + norm_rev + " for tag " + input.tag + " (pass --revision to jage build for a game in its own repository)";
                return false;
            }
            depot_src_rev = engine_commit;
        }

        auto rit = report_index.find({d.platform, std::string(prof)});
        if (rit == report_index.end()) rit = report_index.find({d.platform, std::string()});
        if (rit == report_index.end()) {
            error = "missing passing test-scene report for depot " + d.platform + " profile " + std::string(prof);
            return false;
        }
        if (report_used[rit->second]) {
            error = "test-scene report for " + d.platform + " was already used by another depot profile; supply one report per (platform, profile)";
            return false;
        }
        report_used[rit->second] = true;
        ReleaseDepotEvidence evidence;
        const std::string& expected_eng = norm_engine_rev.empty() ? engine_commit : norm_engine_rev;
        if (!validate_scene_report_file(input.scene_reports[rit->second], input.tag, norm_rev, expected_eng, prof, evidence, error)) return false;

        out.depots.push_back(ReleaseDepotEvidence{
            d.platform, d.depot_id, std::string(prof), std::string(build_id), std::string(engine), engine_commit,
            depot_src_rev, verified_key, evidence.probes_ran, evidence.probes_failed, evidence.probes_skipped,
        });
    }
    for (std::size_t i = 0; i < report_used.size(); ++i) {
        if (!report_used[i]) {
            const ReleaseSceneEvidence& ev = input.scene_reports[i];
            error = "test-scene report for " + ev.platform + (ev.profile.empty() ? std::string() : " (" + ev.profile + ")") + " matches no depot in the release set";
            return false;
        }
    }
    std::sort(out.depots.begin(), out.depots.end(), [](const ReleaseDepotEvidence& a, const ReleaseDepotEvidence& b) {
        if (a.platform != b.platform) return a.platform < b.platform;
        if (a.profile != b.profile) return a.profile < b.profile;
        return a.depot_id < b.depot_id;
    });
    if (input.framework_enabled || !input.framework_checklist_report.empty()) {
        if (input.framework_checklist_report.empty()) {
            error = "framework-enabled release requires a passing framework checklist report (--framework-checklist)";
            return false;
        }
        Value fw_doc;
        if (!read_json_object(input.framework_checklist_report, fw_doc, error, "framework release checklist report")) return false;
        const Value* fw_ok = fw_doc.find("ok");
        const Value* fw_en = fw_doc.find("framework_enabled");
        if (fw_ok == nullptr || fw_ok->type() != Type::Bool || !fw_ok->as_bool() || string_field(fw_doc, "status") != "pass") {
            error = "framework release checklist did not pass";
            return false;
        }
        if (fw_en == nullptr || fw_en->type() != Type::Bool || !fw_en->as_bool()) {
            error = "framework release checklist report was not evaluated for a framework-enabled project";
            return false;
        }
        if (!input.expected_profile.empty() && string_field(fw_doc, "profile") != input.expected_profile) {
            error = "framework release checklist profile \"" + std::string(string_field(fw_doc, "profile")) +
                    "\" does not match expected profile \"" + input.expected_profile + "\"";
            return false;
        }
        const Value* checks = fw_doc.find("checks");
        if (checks == nullptr || checks->type() != Type::Array) {
            error = "framework release checklist report is missing checks array";
            return false;
        }
        std::set<std::string> passed_ids;
        for (const Value& c : checks->as_array()) {
            if (c.type() != Type::Object) continue;
            const std::string_view cid = string_field(c, "id");
            const std::string_view cst = string_field(c, "status");
            if (cst != "pass") {
                error = "framework release check " + std::string(cid) + " did not pass (" + std::string(cst) + ")";
                return false;
            }
            if (!cid.empty()) passed_ids.emplace(cid);
        }
        for (const std::string_view req_id : {
                 "framework.menus_and_localization",
                 "framework.settings_and_storage",
                 "framework.privacy_defaults",
                 "framework.profile_scene_gate",
                 "framework.ui_evidence_gate",
             }) {
            if (!passed_ids.contains(std::string(req_id))) {
                error = "framework release checklist report is missing required check " + std::string(req_id);
                return false;
            }
        }
        out.framework_enabled = true;
        out.framework_checklist_status = "pass";
        out.framework_checks_passed = passed_ids.size();
    }

    out.tag = input.tag;
    out.revision = norm_rev;
    out.engine_revision = norm_engine_rev.empty() ? common_engine_commit : norm_engine_rev;
    return true;
}

Value release_gate_json(const ReleaseGateReport& report) {
    Array depots;
    for (const ReleaseDepotEvidence& d : report.depots) {
        depots.emplace_back(Object{
            {"platform", Value(d.platform)},
            {"depot_id", Value(d.depot_id)},
            {"profile", Value(d.profile)},
            {"build", Value(d.build_id)},
            {"engine", Value(d.engine)},
            {"commit", Value(d.engine_commit)},
            {"source_revision", Value(d.source_revision)},
            {"signing_key", Value(d.signing_key)},
            {"probes_ran", Value(d.probes_ran)},
            {"probes_failed", Value(d.probes_failed)},
            {"probes_skipped", Value(d.probes_skipped)},
        });
    }
    Object root{
        {"ok", Value(true)},
        {"tag", Value(report.tag)},
        {"revision", Value(report.revision)},
        {"engine_revision", Value(report.engine_revision)},
        {"depots", Value(std::move(depots))},
    };
    if (report.framework_enabled) {
        root.emplace_back("framework_checklist", Value(Object{
            {"status", Value(report.framework_checklist_status)},
            {"checks_passed", Value(static_cast<std::int64_t>(report.framework_checks_passed))},
        }));
    }
    return Value(std::move(root));
}

}  // namespace jage::build
