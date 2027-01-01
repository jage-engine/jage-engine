#include "jage/framework/release_checklist.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/framework/credits.hpp"
#include "jage/framework/menu_assets.hpp"
#include "jage/framework/standard_settings.hpp"
#include "jage/core/command.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/player/reports.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/document.hpp"

namespace jage::framework {
namespace {

using jage::core::json::Array;
using jage::core::json::Object;
using jage::core::json::Type;
using jage::core::json::Value;

bool read_json_object(std::string_view path, Value& out, std::string& error, std::string_view label) {
    std::string text;
    if (!jage::platform::read_text(path, text)) {
        error = "cannot read " + std::string(label) + " at " + std::string(path);
        return false;
    }
    jage::core::json::ParseError pe;
    if (!jage::core::json::parse(text, out, pe) || out.type() != Type::Object) {
        error = "invalid JSON in " + std::string(label) + ": " + (pe.message.empty() ? std::string("expected object") : pe.message);
        return false;
    }
    return true;
}

std::string_view str_field(const Value& obj, std::string_view key) {
    if (obj.type() != Type::Object) return {};
    const Value* v = obj.find(key);
    return (v != nullptr && v->type() == Type::String) ? std::string_view(v->as_string()) : std::string_view{};
}

bool valid_notice_field(const Value& config, std::string_view key) {
    const std::string_view v = str_field(config, key);
    return v.size() <= 8192 && v.find_first_not_of(" \t\n\r\f\v") != std::string_view::npos;
}

bool valid_api_key(std::string_view token) {
    if (token.size() > 1024) return false;
    for (const char ch : token) {
        const auto u = static_cast<unsigned char>(ch);
        if (u <= 32 || u >= 127) return false;
    }
    return true;
}

bool check_screen_focus_and_terms(jage::ui::Document& doc, const ScreenDesc& desc, std::string_view locale, std::vector<std::string>& issues) {
    std::set<const jage::ui::Element*> reachable;
    doc.focus(desc.default_focus.empty() ? nullptr : doc.find(desc.default_focus));
    if (!doc.focused()) doc.focus_next();
    std::vector<jage::ui::Element*> pending;
    if (doc.focused()) pending.push_back(doc.focused());
    using Direction = jage::ui::NavigationDirection;
    while (!pending.empty()) {
        auto* cur = pending.back();
        pending.pop_back();
        if (!reachable.insert(cur).second) continue;
        for (const auto dir : {Direction::Left, Direction::Up, Direction::Right, Direction::Down}) {
            if (auto* nxt = doc.navigation_neighbour(*cur, dir)) pending.push_back(nxt);
        }
    }
    bool ok = true;
    if (!desc.default_focus.empty() && !reachable.contains(doc.find(desc.default_focus))) {
        issues.push_back(desc.id + " (" + std::string(locale) + "): missing or unreachable default_focus " + desc.default_focus);
        ok = false;
    }
    doc.root().visit([&](jage::ui::Element& el) {
        if (el.enabled() && el.focusable() && !reachable.contains(&el)) {
            issues.push_back(desc.id + " (" + std::string(locale) + "): unreachable focusable " + el.name());
            ok = false;
        }
        jage::text::LookupOptions lookup;
        lookup.not_found_as_empty = true;
        auto check_term = [&](std::string_view term) {
            if (term.empty() || !doc.localization()->localize(term, lookup).empty()) return;
            issues.push_back(desc.id + " (" + std::string(locale) + "): missing localization term " + std::string(term));
            ok = false;
        };
        check_term(el.attribute("loc"));
        const std::string choices_str = el.attribute("loc-choices");
        std::string_view choices(choices_str);
        while (!choices.empty()) {
            const std::size_t comma = choices.find(',');
            check_term(choices.substr(0, comma));
            if (comma == std::string_view::npos) break;
            choices.remove_prefix(comma + 1);
        }
    });
    return ok;
}

ReleaseChecklistItem check_menus_and_localization(std::string_view project_dir, std::string_view wanted_locale) {
    ReleaseChecklistItem item;
    item.id = "framework.menus_and_localization";
    const std::string assets_dir = jage::platform::join(project_dir, "assets");
    item.evidence = jage::platform::join(assets_dir, menu_manifest_path);
    const jage::platform::ResolvedRoot assets_root(assets_dir);
    auto read = [&](std::string_view path, std::string& out) {
        std::string full, err;
        return assets_root.inside(path, full, err) && jage::platform::read_text(full, out);
    };

    std::string manifest_text, err;
    MenuManifest manifest;
    if (!read(menu_manifest_path, manifest_text) || !read_manifest(manifest_text, manifest, err)) {
        item.status = "fail";
        item.detail = err.empty() ? "missing or unreadable assets/ui/menus/menus.json" : err;
        return item;
    }

    auto language = std::make_shared<jage::text::LocalizationManager>();
    std::vector<std::string> locales;
    const std::string loc_folder = jage::platform::join(project_dir, "localization");
    auto add_source = [&](const std::string& path) -> bool {
        if (!jage::platform::exists(jage::platform::join(path, "source.json"))) return true;
        auto src = std::make_shared<jage::text::LocalizationSource>();
        if (!src->load(path, err)) return false;
        for (const jage::text::LanguageDefinition& lang : src->languages) {
            if (std::find(locales.begin(), locales.end(), lang.code) == locales.end()) locales.push_back(lang.code);
        }
        language->add_source(std::move(src));
        return true;
    };
    if (!add_source(loc_folder)) {
        item.status = "fail";
        item.detail = "localization source failed to load: " + err;
        return item;
    }
    std::vector<jage::platform::FileInfo> files;
    if (jage::platform::list_directory(loc_folder, files)) {
        std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
        for (const jage::platform::FileInfo& info : files) {
            if (info.directory && !info.link && !add_source(jage::platform::join(loc_folder, info.name))) {
                item.status = "fail";
                item.detail = "localization source failed to load: " + err;
                return item;
            }
        }
    }
    if (!menu_terms(*language)) {
        item.status = "fail";
        item.detail = "built-in framework localization terms failed to load";
        return item;
    }
    std::vector<std::string> check_locales;
    if (!wanted_locale.empty() && wanted_locale != "all") {
        check_locales.emplace_back(wanted_locale);
    } else {
        check_locales = locales;
        if (std::find(check_locales.begin(), check_locales.end(), "en") == check_locales.end()) check_locales.emplace_back("en");
        std::sort(check_locales.begin(), check_locales.end());
    }

    std::vector<std::string> issues;
    for (const BootStep& step : manifest.boot) {
        if (step.image.empty()) continue;
        std::string full, ierr;
        if (!assets_root.inside(step.image, full, ierr) || !jage::platform::exists(full)) {
            issues.push_back("boot step " + step.id + ": missing image " + step.image);
        }
    }

    std::vector<ScreenDesc> screens = manifest.screens;
    screens.push_back(credits_screen());
    for (const std::string& loc : check_locales) {
        (void)language->set_language(loc);
        for (const ScreenDesc& scr : screens) {
            jage::ui::Document doc;
            doc.set_size(1280.0f, 720.0f);
            doc.set_localization(language);
            doc.set_media_locale(loc);
            std::string lerr;
            if (!load_screen(scr, manifest.theme, read, doc, lerr)) {
                issues.push_back(scr.id + " (" + loc + "): " + lerr);
                continue;
            }
            (void)doc.update(0.0f);
            for (const auto& issue : doc.issues()) issues.push_back(scr.id + " (" + loc + "): " + issue.source + ":" + std::to_string(issue.line) + ": " + issue.message);
            (void)check_screen_focus_and_terms(doc, scr, loc, issues);
        }
    }

    if (!issues.empty()) {
        item.status = "fail";
        item.detail = issues.front();
        if (issues.size() > 1) item.detail += " (+" + std::to_string(issues.size() - 1) + " more)";
        return item;
    }
    item.status = "pass";
    item.detail = std::to_string(manifest.screens.size()) + " screens checked across " + std::to_string(check_locales.size()) + " locale(s)";
    return item;
}

ReleaseChecklistItem check_settings_and_storage(std::string_view project_dir, const Value& project_json, std::string_view profile) {
    ReleaseChecklistItem item;
    item.id = "framework.settings_and_storage";
    const std::string settings_file = jage::platform::join(project_dir, "assets/settings/settings.json");
    item.evidence = jage::platform::exists(settings_file) ? settings_file : jage::platform::join(project_dir, "project.json");

    std::string product = std::string(str_field(project_json, "name"));
    if (const Value* settings = project_json.find("settings"); settings != nullptr && settings->type() == Type::Object) {
        if (const Value* player = settings->find("player"); player != nullptr && player->type() == Type::Object) {
            const std::string_view pname = str_field(*player, "product_name");
            if (!pname.empty()) product = std::string(pname);
        }
    }
    if (product.empty()) product = "Game";

    std::string json_text;
    if (jage::platform::exists(settings_file)) {
        if (!jage::platform::read_text(settings_file, json_text) || json_text.empty()) {
            item.status = "fail";
            item.detail = "cannot read assets/settings/settings.json";
            return item;
        }
        if (json_text.starts_with("\xef\xbb\xbf")) json_text.erase(0, 3);
    }

    Settings reg(profile.empty() ? std::string("desktop") : std::string(profile), product);
    StandardOptions sopts;
    sopts.project = std::string(project_dir);
    sopts.product = product;
    sopts.offline = true;
    StandardSettings standard(std::move(sopts));
    std::string serr;
    if (!reg.install(json_text, serr, &standard)) {
        item.status = "fail";
        item.detail = "settings.json invalid: " + serr;
        return item;
    }

    item.status = "pass";
    item.detail = jage::platform::exists(settings_file) ? "settings.json and game rows valid under Settings::install" : "default StandardSettings valid";
    return item;
}

ReleaseChecklistItem check_privacy_defaults(std::string_view project_dir, const Value& project_json) {
    ReleaseChecklistItem item;
    item.id = "framework.privacy_defaults";
    item.evidence = jage::platform::join(project_dir, "project.json");

    // Runtime consent in privacy.cpp starts unanswered/opt-in unless a consent.json exists; refuse a bundled consent file.
    for (const std::string_view rel : {"consent.json", "jage-privacy/consent.json"}) {
        const std::string bundled = jage::platform::join(project_dir, rel);
        if (jage::platform::exists(bundled)) {
            item.status = "fail";
            item.detail = "bundled " + std::string(rel) + " must not ship inside the project tree";
            return item;
        }
    }

    bool active_telemetry = false;
    const Value* settings = project_json.find("settings");
    if (settings != nullptr && settings->type() == Type::Object) {
        const Value* tel = settings->find("telemetry");
        if (tel != nullptr) {
            if (tel->type() != Type::Object) {
                item.status = "fail";
                item.detail = "settings.telemetry must be a JSON object";
                return item;
            }
            const Value* eu = tel->find("selfHostedEu");
            if (eu != nullptr && eu->type() != Type::Bool) {
                item.status = "fail";
                item.detail = "settings.telemetry.selfHostedEu must be a boolean";
                return item;
            }
            active_telemetry = eu != nullptr && eu->as_bool();
            if (const Value* ce = tel->find("captureErrors"); ce != nullptr && ce->type() != Type::Bool) {
                item.status = "fail";
                item.detail = "settings.telemetry.captureErrors must be a boolean";
                return item;
            }
            const Value* ep = tel->find("endpoint");
            if (ep != nullptr && ep->type() != Type::String) {
                item.status = "fail";
                item.detail = "settings.telemetry.endpoint must be a string";
                return item;
            }
            const std::string_view url = ep != nullptr ? std::string_view(ep->as_string()) : std::string_view{};
            if (active_telemetry) {
                if (!jage::telemetry::valid_endpoint(url)) {
                    item.status = "fail";
                    item.detail = "settings.telemetry.endpoint is invalid for privacy.cpp (requires https:// without credentials)";
                    return item;
                }
                const Value* ak = tel->find("apiKey");
                if (ak != nullptr && (ak->type() != Type::String || !valid_api_key(ak->as_string()))) {
                    item.status = "fail";
                    item.detail = "settings.telemetry.apiKey must be printable ASCII up to 1024 bytes";
                    return item;
                }
                if (!valid_notice_field(*tel, "controller") || !valid_notice_field(*tel, "privacyContact")) {
                    item.status = "fail";
                    item.detail = "settings.telemetry with selfHostedEu=true requires non-empty controller and privacyContact";
                    return item;
                }
                if (const Value* pv = tel->find("privacyVersion"); pv != nullptr) {
                    if (pv->type() != Type::Int || pv->as_int() <= 0 || pv->as_int() > 1000000) {
                        item.status = "fail";
                        item.detail = "settings.telemetry.privacyVersion must be an integer between 1 and 1000000";
                        return item;
                    }
                }
            } else if (!url.empty() && !jage::telemetry::valid_endpoint(url)) {
                item.status = "fail";
                item.detail = "settings.telemetry.endpoint must be a valid https:// endpoint without credentials";
                return item;
            }
        }
    }

    item.status = "pass";
    item.detail = active_telemetry ? "settings.telemetry valid for privacy.cpp (runtime consent stays opt-in)"
                                   : "settings.telemetry inactive (runtime consent stays opt-in)";
    return item;
}

ReleaseChecklistItem check_profile_scene_gate(const ReleaseChecklistOptions& opt) {
    ReleaseChecklistItem item;
    item.id = "framework.profile_scene_gate";
    if (opt.scene_reports.empty()) {
        item.status = "missing";
        item.detail = "missing required profile test-scene report (--scene-report <platform>[=<profile>]=<file>)";
        return item;
    }

    std::size_t total_probes = 0, skipped_probes = 0;
    for (const ReleaseSceneReportRef& ref : opt.scene_reports) {
        if (!item.evidence.empty()) item.evidence += ",";
        item.evidence += ref.report_path;
        Value doc;
        std::string err;
        if (!read_json_object(ref.report_path, doc, err, "test-scene report (" + ref.platform + ")")) {
            item.status = "fail";
            item.detail = err;
            return item;
        }
        const Value* ran = doc.find("ran");
        const Value* failed = doc.find("failed");
        const Value* probes = doc.find("probes");
        if (ran == nullptr || ran->type() != Type::Int || ran->as_int() <= 0) {
            item.status = "fail";
            item.detail = "test-scene report for " + ref.platform + " ran zero probes";
            return item;
        }
        if (failed == nullptr || failed->type() != Type::Int || failed->as_int() != 0) {
            item.status = "fail";
            item.detail = "test-scene report for " + ref.platform + " has failing probes";
            return item;
        }
        if (probes == nullptr || probes->type() != Type::Array || probes->as_array().empty() ||
            static_cast<std::int64_t>(probes->as_array().size()) != ran->as_int()) {
            item.status = "fail";
            item.detail = "test-scene report for " + ref.platform + " has missing or mismatched probes array";
            return item;
        }
        const std::string expected_profile = !ref.profile.empty() ? ref.profile : opt.profile;
        const std::string_view reported_profile = str_field(doc, "build_profile");
        if (!expected_profile.empty() && !reported_profile.empty() && reported_profile != expected_profile) {
            item.status = "fail";
            item.detail = "test-scene report for " + ref.platform + " carries build_profile \"" + std::string(reported_profile) +
                          "\", expected \"" + expected_profile + "\"";
            return item;
        }
        bool saw_controls = false, saw_menu_stack = false;
        for (const Value& entry : probes->as_array()) {
            if (entry.type() != Type::Object) {
                item.status = "fail";
                item.detail = "test-scene report for " + ref.platform + " holds a malformed probe entry";
                return item;
            }
            const std::string_view name = str_field(entry, "name");
            const std::string_view sub = str_field(entry, "subsystem");
            const Value* eok_v = entry.find("ok");
            const Value* eto_v = entry.find("timed_out");
            const bool eok = eok_v != nullptr && eok_v->type() == Type::Bool && eok_v->as_bool();
            const bool eto = eto_v != nullptr && eto_v->type() == Type::Bool && eto_v->as_bool();
            const bool skipped = !str_field(entry, "skipped").empty() && str_field(entry, "not_drawn").empty();  // an installed engine has no test data for it
            if ((!eok && !skipped) || eto) {
                item.status = "fail";
                item.detail = "test-scene probe " + std::string(sub) + "/" + std::string(name) + (eto ? " timed out" : !str_field(entry, "not_drawn").empty() ? " drew nothing" : " failed") + " for " + ref.platform;
                return item;
            }
            if (skipped) ++skipped_probes;
            if (eok && sub == "framework" && name == "controls") saw_controls = true;
            if (eok && sub == "framework" && name == "menu-stack") saw_menu_stack = true;
        }
        if (!saw_controls || !saw_menu_stack) {
            item.status = "fail";
            item.detail = "test-scene report for " + ref.platform + " is missing required framework probes (controls, menu-stack)";
            return item;
        }
        total_probes += static_cast<std::size_t>(ran->as_int());
    }

    item.status = "pass";
    item.detail = std::to_string(opt.scene_reports.size()) + " platform report(s) passed for profile " + opt.profile +
                  " (" + std::to_string(total_probes) + " probes" + (skipped_probes == 0 ? std::string() : ", " + std::to_string(skipped_probes) + " skipped") + ")";
    return item;
}

ReleaseChecklistItem check_ui_evidence_gate(const ReleaseChecklistOptions& opt) {
    ReleaseChecklistItem item;
    item.id = "framework.ui_evidence_gate";
    if (opt.ui_evidence_report.empty()) {
        item.status = "missing";
        item.detail = "missing required UI evidence gate report (--ui-evidence-report <file>)";
        return item;
    }
    item.evidence = opt.ui_evidence_report;
    Value doc;
    std::string err;
    if (!read_json_object(opt.ui_evidence_report, doc, err, "UI evidence report")) {
        item.status = "fail";
        item.detail = err;
        return item;
    }
    const std::string_view rep_prof = str_field(doc, "profile");
    if (!opt.profile.empty() && !rep_prof.empty() && rep_prof != opt.profile) {
        item.status = "fail";
        item.detail = "UI evidence report ran profile \"" + std::string(rep_prof) + "\", expected \"" + opt.profile + "\"";
        return item;
    }
    const std::string_view st = str_field(doc, "status");
    if (st != "pass") {
        item.status = "fail";
        item.detail = st.empty() ? "UI evidence report is missing status=\"pass\""
                                 : "UI evidence gate did not pass (status=\"" + std::string(st) + "\")";
        return item;
    }
    if (const Value* findings = doc.find("findings"); findings != nullptr && findings->type() == Type::Array) {
        for (const Value& f : findings->as_array()) {
            if (f.type() == Type::Object && str_field(f, "severity") == "error") {
                item.status = "fail";
                item.detail = "UI evidence report contains error finding: " + std::string(str_field(f, "rule"));
                return item;
            }
        }
    }
    std::size_t target_count = 0;
    if (const Value* targets = doc.find("targets"); targets != nullptr && targets->type() == Type::Array) {
        target_count = targets->as_array().size();
        if (target_count == 0) {
            item.status = "fail";
            item.detail = "UI evidence report contains zero targets";
            return item;
        }
        for (const Value& t : targets->as_array()) {
            if (t.type() != Type::Object || str_field(t, "status") != "pass") {
                item.status = "fail";
                item.detail = "UI evidence target failed: " + std::string(str_field(t, "name"));
                return item;
            }
        }
    } else if (const Value* builtin = doc.find("builtin"); builtin != nullptr && builtin->type() == Type::Object) {
        if (str_field(*builtin, "status") != "pass") {
            item.status = "fail";
            item.detail = "UI evidence built-in check did not pass";
            return item;
        }
        target_count = 1;
    } else {
        item.status = "fail";
        item.detail = "UI evidence report must contain targets or builtin check status";
        return item;
    }

    const std::string_view ui_tag = str_field(doc, "tag");
    const std::string_view ui_rev = str_field(doc, "revision");
    if (opt.require_release_gate && (ui_tag.empty() || ui_rev.empty())) {
        item.status = "fail";
        item.detail = "UI evidence report is missing required tag or revision for --require-release-gate";
        return item;
    }
    if (!opt.release_gate_report.empty()) {
        Value gate_doc;
        std::string gate_err;
        if (read_json_object(opt.release_gate_report, gate_doc, gate_err, "release gate report")) {
            const std::string_view gate_tag = str_field(gate_doc, "tag");
            if (!ui_tag.empty() && !gate_tag.empty() && ui_tag != gate_tag) {
                item.status = "fail";
                item.detail = "UI evidence report tag \"" + std::string(ui_tag) + "\" does not match release gate tag \"" +
                              std::string(gate_tag) + "\"";
                return item;
            }
            const std::string_view gate_rev = str_field(gate_doc, "revision");
            if (!ui_rev.empty() && !gate_rev.empty() && ui_rev != gate_rev) {
                item.status = "fail";
                item.detail = "UI evidence report revision \"" + std::string(ui_rev) + "\" does not match release gate revision \"" +
                              std::string(gate_rev) + "\"";
                return item;
            }
        }
    }
    item.status = "pass";
    item.detail = "UI evidence gate passed (" + std::to_string(target_count) + " target(s))";
    return item;
}

ReleaseChecklistItem check_release_gate_report(const ReleaseChecklistOptions& opt) {
    ReleaseChecklistItem item;
    item.id = "framework.release_gate";
    if (opt.release_gate_report.empty()) {
        item.status = "missing";
        item.detail = "missing required release gate report (--release-gate-report <file>)";
        return item;
    }
    item.evidence = opt.release_gate_report;
    Value doc;
    std::string err;
    if (!read_json_object(opt.release_gate_report, doc, err, "release gate report")) {
        item.status = "fail";
        item.detail = err;
        return item;
    }
    const Value* ok = doc.find("ok");
    if (ok == nullptr || ok->type() != Type::Bool || !ok->as_bool()) {
        item.status = "fail";
        item.detail = "release gate report ok is not true";
        return item;
    }
    if (str_field(doc, "tag").empty() || str_field(doc, "revision").empty()) {
        item.status = "fail";
        item.detail = "release gate report is missing tag or revision";
        return item;
    }
    const Value* depots = doc.find("depots");
    if (depots == nullptr || depots->type() != Type::Array || depots->as_array().empty()) {
        item.status = "fail";
        item.detail = "release gate report has no verified depots";
        return item;
    }
    for (const Value& d : depots->as_array()) {
        if (d.type() != Type::Object) {
            item.status = "fail";
            item.detail = "release gate depot entry is not an object";
            return item;
        }
        const Value* pf = d.find("probes_failed");
        if (pf == nullptr || !pf->is_number() || pf->as_int() != 0) {
            item.status = "fail";
            item.detail = "release gate depot " + std::string(str_field(d, "platform")) + " has failing probes";
            return item;
        }
        if (!opt.profile.empty() && str_field(d, "profile") != opt.profile) {
            item.status = "fail";
            item.detail = "release gate depot " + std::string(str_field(d, "platform")) + " profile mismatch";
            return item;
        }
    }
    item.status = "pass";
    item.detail = "release gate verified " + std::to_string(depots->as_array().size()) + " depot(s) on tag " +
                  std::string(str_field(doc, "tag"));
    return item;
}

int cmd_framework_release(std::span<const std::string_view> args) {
    constexpr std::string_view usage =
        "usage: jage framework-release check --project <dir> [--profile <name>] [--locale <code|all>] "
        "[--scene-report <platform>[=<profile>]=<file>]... [--ui-evidence-report <file>] "
        "[--release-gate-report <file>] [--require-release-gate] [--out <file>] [--json]\n";
    if (args.empty() || args[0] != "check") {
        std::printf("%.*s", static_cast<int>(usage.size()), usage.data());
        return 2;
    }
    ReleaseChecklistOptions opt;
    std::string out_file;
    bool json = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--project" && v) opt.project_dir = std::string(args[++i]);
        else if (a == "--profile" && v) opt.profile = std::string(args[++i]);
        else if (a == "--locale" && v) opt.locale = std::string(args[++i]);
        else if (a == "--ui-evidence-report" && v) opt.ui_evidence_report = jage::platform::absolute_path(args[++i]);
        else if (a == "--release-gate-report" && v) opt.release_gate_report = jage::platform::absolute_path(args[++i]);
        else if (a == "--require-release-gate") opt.require_release_gate = true;
        else if (a == "--out" && v) out_file = jage::platform::absolute_path(args[++i]);
        else if (a == "--json") json = true;
        else if (a == "--scene-report" && v) {
            const std::string s(args[++i]);
            const std::size_t e1 = s.find('=');
            if (e1 == std::string::npos) {
                std::printf("--scene-report takes <platform>[=<profile>]=<file>\n");
                return 2;
            }
            const std::size_t e2 = s.find('=', e1 + 1);
            ReleaseSceneReportRef ref;
            ref.platform = s.substr(0, e1);
            if (e2 == std::string::npos) {
                ref.report_path = jage::platform::absolute_path(s.substr(e1 + 1));
            } else {
                ref.profile = s.substr(e1 + 1, e2 - e1 - 1);
                ref.report_path = jage::platform::absolute_path(s.substr(e2 + 1));
            }
            opt.scene_reports.push_back(std::move(ref));
        } else {
            std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data());
            return 2;
        }
    }
    if (opt.project_dir.empty()) {
        std::printf("%.*s", static_cast<int>(usage.size()), usage.data());
        return 2;
    }

    ReleaseChecklistReport report;
    std::string error;
    const bool ran = evaluate_release_checklist(opt, report, error);
    const Value payload = ran ? release_checklist_json(report)
                              : Value(Object{{"schemaVersion", Value(std::int64_t{1})}, {"ok", Value(false)}, {"status", Value("fail")}, {"error", Value(error)}});
    if (!out_file.empty()) {
        const std::string parent(jage::platform::parent_path(out_file));
        if ((!parent.empty() && !jage::platform::create_directories(parent)) ||
            !jage::platform::write_text(out_file, jage::core::json::write(payload) + "\n")) {
            std::printf("cannot write %s\n", out_file.c_str());
            return 1;
        }
    }
    if (json) {
        std::printf("%s\n", jage::core::json::write(payload).c_str());
    } else if (!ran) {
        std::printf("framework release checklist error: %s\n", error.c_str());
    } else if (!report.framework_enabled) {
        std::printf("framework release checklist skipped: settings.framework is not enabled\n");
    } else if (report.ok) {
        std::printf("framework release checklist passed: %zu checks verified for profile %s\n", report.checks.size(), report.profile.c_str());
    } else {
        std::printf("framework release checklist failed (%zu missing, %zu failures)\n", report.missing.size(), report.failures.size());
        for (const ReleaseChecklistItem& item : report.checks) {
            if (item.status != "pass") std::printf("  %s [%s]: %s\n", item.id.c_str(), item.status.c_str(), item.detail.c_str());
        }
    }
    return (ran && report.ok) ? 0 : 1;
}

bool probe_release_checklist() {
    // Pure in-memory serialization sanity check for skipped (non-framework) and blocked (missing evidence) reports.
    ReleaseChecklistReport skip;
    skip.ok = true;
    skip.framework_enabled = false;
    skip.status = "skipped";
    skip.profile = "desktop";
    const Value sv = release_checklist_json(skip);

    ReleaseChecklistReport blocked;
    blocked.ok = false;
    blocked.framework_enabled = true;
    blocked.status = "fail";
    blocked.profile = "desktop";
    blocked.missing.emplace_back("framework.ui_evidence_gate");
    blocked.checks.push_back(ReleaseChecklistItem{"framework.ui_evidence_gate", "missing", {}, "missing report"});
    const Value bv = release_checklist_json(blocked);

    return sv.find("status") != nullptr && sv.find("status")->as_string() == "skipped" &&
           bv.find("ok") != nullptr && !bv.find("ok")->as_bool() &&
           bv.find("missing") != nullptr && bv.find("missing")->as_array().size() == 1;
}

}  // namespace

bool is_framework_enabled(std::string_view project_dir, bool& enabled, std::string& error) {
    enabled = false;
    Value root;
    const std::string pj = jage::platform::join(project_dir, "project.json");
    if (!read_json_object(pj, root, error, "project.json")) return false;
    if (const Value* settings = root.find("settings"); settings != nullptr && settings->type() == Type::Object) {
        if (const Value* fw = settings->find("framework"); fw != nullptr && fw->type() == Type::Bool) {
            enabled = fw->as_bool();
        }
    }
    return true;
}

bool evaluate_release_checklist(const ReleaseChecklistOptions& opt, ReleaseChecklistReport& out, std::string& error) {
    JAGE_PROFILE_ZONE("framework.release_checklist", "framework");
    out = ReleaseChecklistReport{};
    out.profile = opt.profile.empty() ? std::string("desktop") : opt.profile;

    Value project_json;
    const std::string pj = jage::platform::join(opt.project_dir, "project.json");
    if (!read_json_object(pj, project_json, error, "project.json")) return false;

    bool enabled = false;
    if (const Value* settings = project_json.find("settings"); settings != nullptr && settings->type() == Type::Object) {
        if (const Value* fw = settings->find("framework"); fw != nullptr && fw->type() == Type::Bool) {
            enabled = fw->as_bool();
        }
    }
    out.framework_enabled = enabled;
    if (!enabled) {
        out.ok = true;
        out.status = "skipped";
        return true;
    }

    out.checks.push_back(check_menus_and_localization(opt.project_dir, opt.locale));
    out.checks.push_back(check_settings_and_storage(opt.project_dir, project_json, opt.profile));
    out.checks.push_back(check_privacy_defaults(opt.project_dir, project_json));
    out.checks.push_back(check_profile_scene_gate(opt));
    out.checks.push_back(check_ui_evidence_gate(opt));
    if (opt.require_release_gate || !opt.release_gate_report.empty()) {
        out.checks.push_back(check_release_gate_report(opt));
    }

    for (const ReleaseChecklistItem& item : out.checks) {
        if (item.status == "missing") out.missing.push_back(item.id);
        else if (item.status != "pass") out.failures.push_back(item.id + ": " + item.detail);
    }
    out.ok = out.missing.empty() && out.failures.empty();
    out.status = out.ok ? "pass" : "fail";
    return true;
}

Value release_checklist_json(const ReleaseChecklistReport& report) {
    Array checks;
    for (const ReleaseChecklistItem& item : report.checks) {
        checks.emplace_back(Object{
            {"id", Value(item.id)},
            {"status", Value(item.status)},
            {"evidence", Value(item.evidence)},
            {"detail", Value(item.detail)},
        });
    }
    Array missing;
    for (const std::string& m : report.missing) missing.emplace_back(m);
    Array failures;
    for (const std::string& f : report.failures) failures.emplace_back(f);
    return Value(Object{
        {"schemaVersion", Value(std::int64_t{1})},
        {"ok", Value(report.ok)},
        {"framework_enabled", Value(report.framework_enabled)},
        {"status", Value(report.status)},
        {"profile", Value(report.profile)},
        {"checks", Value(std::move(checks))},
        {"missing", Value(std::move(missing))},
        {"failures", Value(std::move(failures))},
    });
}

}  // namespace jage::framework

JAGE_COMMAND("framework-release", "framework",
             "verify the native framework release checklist for an enabled game (skipped without dependency when settings.framework is false)",
             "check --project <dir> [--profile <name>] [--locale <code|all>] [--scene-report <platform>[=<profile>]=<file>]... [--ui-evidence-report <file>] [--release-gate-report <file>] [--require-release-gate] [--out <file>] [--json]",
             &jage::framework::cmd_framework_release, None,
             {.values = "profile locale", .paths = "project scene-report ui-evidence-report release-gate-report out", .flags = "require-release-gate json"});
JAGE_TEST_SCENE_PROBE("release-checklist", "framework", &jage::framework::probe_release_checklist);
