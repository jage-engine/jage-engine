#include "jage/framework/evidence.hpp"

#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace {
using namespace jage::framework;
using namespace jage::ui;

void verify_connected_screen(const EvidenceScreen& scr) {
    JAGE_CHECK(!scr.nodes.empty());
    JAGE_CHECK(!scr.initial_focus.empty());
    if (scr.nodes.empty() || scr.initial_focus.empty()) return;
    std::set<std::string, std::less<>> node_ids;
    for (const EvidenceNode& n : scr.nodes) node_ids.insert(n.id);
    JAGE_CHECK(node_ids.contains(scr.initial_focus));

    std::set<std::string, std::less<>> seen;
    std::vector<std::string> stack{scr.initial_focus};
    while (!stack.empty()) {
        std::string cur = std::move(stack.back());
        stack.pop_back();
        if (!seen.insert(cur).second) continue;
        for (const EvidenceEdge& e : scr.edges) {
            if (e.from == cur && node_ids.contains(e.to)) stack.push_back(e.to);
        }
    }
    JAGE_CHECK(seen.size() == node_ids.size());
    if (node_ids.size() > 1) {
        for (const std::string& id : node_ids) {
            const bool has_out = std::any_of(scr.edges.begin(), scr.edges.end(),
                                             [&](const EvidenceEdge& e) { return e.from == id; });
            JAGE_CHECK(has_out);
        }
    }
    JAGE_CHECK(scr.screen_reader.present);
    for (const EvidenceNode& n : scr.nodes) {
        const bool in_sr = std::any_of(scr.screen_reader.nodes.begin(), scr.screen_reader.nodes.end(),
                                       [&](const EvidenceScreenReaderNode& rn) { return rn.focusable && rn.id == n.id; });
        JAGE_CHECK(in_sr);
    }
    JAGE_CHECK(scr.feedback.declared);
    JAGE_CHECK(scr.feedback.navigate.has_value());
    JAGE_CHECK(scr.feedback.confirm.has_value());
    JAGE_CHECK(scr.feedback.back.has_value());
    JAGE_CHECK(scr.feedback.error.has_value());
}

JAGE_TEST(framework_evidence, starter_and_coop_export_deterministically) {
    const jage::test::TempDir tmp("jage-fw-evidence");
    const std::string font_spec = "Roboto=" + jage::platform::join(JAGE_FRAMEWORK_CHROME_FONTS, kChromeLatinFont) + ":latin,latin-ext";

    for (const char* rel_project : {"engine/framework/starter", "templates/coop"}) {
        const std::string project = jage::platform::join(JAGE_FRAMEWORK_REPO_ROOT, rel_project);
        const std::string safe = std::string(rel_project) == "templates/coop" ? "coop" : "starter";
        EvidenceExportOptions opt;
        opt.out_dir = tmp.child(safe + "-a");
        opt.font_specs = {font_spec};
        opt.resolutions = {{1280, 720}};
        opt.write_captures = true;

        EvidenceManifest m1, m2;
        EvidenceExportSummary s1, s2;
        std::string err;
        const bool ok1 = export_framework_evidence(project, opt, m1, s1, err);
        JAGE_CHECK(ok1);
        JAGE_CHECK(err.empty());
        if (!ok1) continue;

        opt.out_dir = tmp.child(safe + "-b");
        const bool ok2 = export_framework_evidence(project, opt, m2, s2, err);
        JAGE_CHECK(ok2);
        JAGE_CHECK(serialize_evidence_json(m1) == serialize_evidence_json(m2));

        // main and pause, and the co-op game's question for a name; each in both languages
        const std::size_t screens = safe == "coop" ? 3 : 2;
        JAGE_CHECK(m1.screens.size() == screens);
        JAGE_CHECK(m1.default_locale == "en");
        JAGE_CHECK(m1.longest_locale == "de");
        JAGE_CHECK(!m1.options.empty());
        JAGE_CHECK(std::find(m1.options.begin(), m1.options.end(), "subtitles") != m1.options.end());
        JAGE_CHECK(std::find(m1.options.begin(), m1.options.end(), "subtitle-options") != m1.options.end());
        JAGE_CHECK(!m1.text.empty());
        JAGE_CHECK(!m1.contrast.empty());
        JAGE_CHECK(m1.screenshots.size() == screens * 2);

        for (const EvidenceScreen& scr : m1.screens) verify_connected_screen(scr);
        // Never fabricate a quit-confirm dialog when menus.json does not declare one.
        const auto confirm_it = std::find_if(m1.screens.begin(), m1.screens.end(),
                                             [](const EvidenceScreen& s) { return s.id == "quit-confirm"; });
        JAGE_CHECK(confirm_it == m1.screens.end());
        for (const EvidenceScreenshot& shot : m1.screenshots) {
            JAGE_CHECK(jage::platform::exists(jage::platform::join(tmp.child(safe + "-a"), shot.file)));
        }
    }
}

JAGE_TEST(framework_evidence, omits_fabricated_screen_reader_values_haptics_and_options) {
    const jage::test::TempDir tmp("jage-fw-evidence-honest");
    const std::string proj = tmp.child("proj");
    const std::string menus = jage::platform::join(proj, "assets/ui/menus");
    JAGE_CHECK(jage::platform::create_directories(menus));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(menus, "menus.json"),
                                          R"({"format":"jage-menus","version":1,"screens":[{"id":"main","markup":"ui/menus/main.xml","default_focus":"play"}]})"));
    JAGE_CHECK(jage::platform::write_text(
        jage::platform::join(menus, "main.xml"),
        R"(<UI><VisualElement class="starter starter--main"><VisualElement class="starter__panel">
<Button name="play" class="jage-menu__button" text="Play"/>
<Button name="quit" class="jage-menu__button" text="Quit"/>
<Button name="unlabelled" class="jage-menu__button"/>
<Button name="hidden_sr" role="presentation" class="jage-menu__button" text="HiddenSR"/>
<TextField name="note" aria-label="Note"/>
</VisualElement></VisualElement></UI>
)"));

    EvidenceExportOptions opt;
    opt.out_dir = tmp.child("out");
    opt.font_specs = {"Roboto=" + jage::platform::join(JAGE_FRAMEWORK_CHROME_FONTS, kChromeLatinFont) + ":latin,latin-ext"};
    opt.resolutions = {{1280, 720}};
    opt.write_captures = false;

    EvidenceManifest m;
    EvidenceExportSummary sum;
    std::string err;
    JAGE_CHECK(export_framework_evidence(proj, opt, m, sum, err));
    JAGE_CHECK(m.screens.size() == 1);
    if (m.screens.size() != 1) return;
    const EvidenceScreen& scr = m.screens[0];
    // Undeclared haptics stays false.
    JAGE_CHECK(!scr.feedback.haptics);
    // Focus node with role="presentation" is not fabricated into screenReader.
    const bool has_hidden = std::any_of(scr.screen_reader.nodes.begin(), scr.screen_reader.nodes.end(),
                                        [](const EvidenceScreenReaderNode& rn) { return rn.id == "hidden_sr"; });
    JAGE_CHECK(!has_hidden);
    // Empty text field keeps empty value (never fabricated "0").
    const auto note_it = std::find_if(scr.screen_reader.nodes.begin(), scr.screen_reader.nodes.end(),
                                      [](const EvidenceScreenReaderNode& rn) { return rn.id == "note"; });
    JAGE_CHECK(note_it != scr.screen_reader.nodes.end() && note_it->value.empty());
    // Unlabelled button is not fabricated into screenReader via reader.cpp element-name fallback, and quit gets no invented confirm dialog.
    const bool has_unlabelled_sr = std::any_of(scr.screen_reader.nodes.begin(), scr.screen_reader.nodes.end(),
                                               [](const EvidenceScreenReaderNode& rn) { return rn.id == "unlabelled"; });
    JAGE_CHECK(!has_unlabelled_sr);
    const auto quit_node = std::find_if(scr.nodes.begin(), scr.nodes.end(), [](const EvidenceNode& n) { return n.id == "quit"; });
    JAGE_CHECK(quit_node != scr.nodes.end() && quit_node->confirm == "none");
    // Real StandardSettings subtitle keys appear; undeclared remapping / keyboard-only / mouse-only / screen-reader do not.
    JAGE_CHECK(std::find(m.options.begin(), m.options.end(), "subtitles") != m.options.end());
    JAGE_CHECK(std::find(m.options.begin(), m.options.end(), "subtitle-options") != m.options.end());
    JAGE_CHECK(std::find(m.options.begin(), m.options.end(), "remapping") == m.options.end());
    JAGE_CHECK(std::find(m.options.begin(), m.options.end(), "keyboard-only") == m.options.end());
    JAGE_CHECK(std::find(m.options.begin(), m.options.end(), "mouse-only") == m.options.end());
    JAGE_CHECK(std::find(m.options.begin(), m.options.end(), "screen-reader") == m.options.end());

    // UTF-8 BOM-prefixed settings.json installs cleanly, while broken JSON is reported as an error.
    const std::string settings_dir = jage::platform::join(proj, "assets/settings");
    JAGE_CHECK(jage::platform::create_directories(settings_dir));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(settings_dir, "settings.json"), "\xef\xbb\xbf{}"));
    {
        EvidenceManifest bom_m;
        EvidenceExportSummary bom_sum;
        std::string bom_err;
        JAGE_CHECK(export_framework_evidence(proj, opt, bom_m, bom_sum, bom_err));
    }
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(settings_dir, "settings.json"), "{not-valid-json"));
    EvidenceManifest bad_m;
    EvidenceExportSummary bad_sum;
    std::string bad_err;
    JAGE_CHECK(!export_framework_evidence(proj, opt, bad_m, bad_sum, bad_err) && !bad_err.empty());
}

}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
