#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/evidence.hpp"
#include "jage/ui/text_layout.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

namespace {
using namespace jage::ui;

std::shared_ptr<FontSet> roboto_font_set() {
    auto set = std::make_shared<FontSet>();
    std::vector<std::uint8_t> bytes;
    const std::string path = jage::platform::join(JAGE_UI_CHROME_FONTS, kChromeLatinFont);
    if (jage::platform::read_file(path, bytes)) {
        constexpr std::string_view scripts[] = {"latin", "latin-ext"};
        std::string err;
        (void)load_font_face(*set, "Roboto", bytes, scripts, 32, err);
    }
    return set;
}

JAGE_TEST(evidence, focus_contrast_text_and_determinism) {
    auto fonts = roboto_font_set();
    JAGE_CHECK(fonts->count() == 1);
    if (fonts->count() != 1) return;

    Document doc;
    const bool loaded = doc.load_markup(
        "<UI>"
        "  <VisualElement name=\"panel\" style=\"background-color: #20232b; padding: 20px;\">"
        "    <Label name=\"heading\" class=\"title\" text=\"Main Menu\" style=\"color: #faf9f5; font-size: 30px;\"/>"
        "    <Button name=\"play\" text=\"Play\"/>"
        "    <Button name=\"options\" text=\"Options\"/>"
        "    <Button name=\"quit\" text=\"Quit\" data-destructive=\"true\" data-confirm=\"dialog:quit-confirm\"/>"
        "    <TextField name=\"secret\" password=\"true\" text=\"never-leak-this\" aria-label=\"Passcode\"/>"
        "    <Toggle name=\"subs_toggle\" text=\"Subtitles\"/>"
        "    <Slider name=\"vol_slider\" aria-label=\"Volume\" low=\"-10\" high=\"30\" value=\"5\"/>"
        "    <InputPrompt name=\"jage-confirm\" glyph-keyboard=\"key/enter\" glyph-gamepad=\"pad/south\" text=\"Confirm\" style=\"color: #edf5ff; font-size: 18px;\"/>"
        "  </VisualElement>"
        "</UI>");
    JAGE_CHECK(loaded);
    if (!loaded) return;
    JAGE_CHECK(doc.add_stylesheet(
        "Button { background-color: #343945; color: #faf9f5; font-size: 18px; min-height: 48px; border-width: 2px; border-color: #343945; }\n"
        "#play { background-color: #24587b; border-color: #24587b; }\n"
        "Button:focus, #play:focus { border-color: #ffd273; }\n"
        "TextField { background-color: #15181c; color: #faf9f5; font-size: 18px; min-height: 44px; border-width: 2px; border-color: #15181c; }\n"
        "TextField:focus { border-color: #ffd273; }\n",
        "focus.uss"));
    Painter painter(fonts);
    doc.set_measure(painter.measure());
    doc.set_size(1920.0f, 1080.0f);
    (void)doc.update(0.0f);

    ScreenExtractOptions opt;
    opt.screen_id = "main";
    opt.screen_kind = "menu";
    opt.initial_focus = "play";
    opt.cancel.action = "none";
    opt.cancel.reason = "start screen";
    opt.feedback.declared = true;
    opt.feedback.navigate = "jage.ui.move";
    opt.feedback.confirm = "jage.ui.confirm";
    opt.feedback.back = "jage.ui.back";
    opt.feedback.error = "jage.ui.error";
    opt.capture_resolution = EvidenceResolution{1920, 1080};
    opt.include_screen_reader = true;

    jage::core::reset();
    EvidenceScreen s1, s2;
    std::vector<EvidenceText> t1, t2;
    std::vector<EvidenceContrast> c1, c2;
    extract_screen_evidence(doc, *fonts, opt, s1, t1, c1);
    const jage::core::Capture prof = jage::core::capture();
    bool saw_zone = false;
    for (const jage::core::Zone& z : prof.zones) {
        if (std::string_view(z.name) == "ui.evidence") saw_zone = true;
    }
    JAGE_CHECK(saw_zone);

    extract_screen_evidence(doc, *fonts, opt, s2, t2, c2);

    JAGE_CHECK(s1.nodes.size() == 6);
    JAGE_CHECK(s1.initial_focus == "play");
    JAGE_CHECK(s1.primary_action.has_value() && *s1.primary_action == "play");
    auto has_edge = [&](std::string_view from, std::string_view dir, std::string_view to) {
        return std::any_of(s1.edges.begin(), s1.edges.end(), [&](const EvidenceEdge& e) {
            return e.from == from && e.dir == dir && e.to == to;
        });
    };
    JAGE_CHECK(has_edge("play", "down", "options"));
    JAGE_CHECK(has_edge("options", "up", "play"));
    JAGE_CHECK(has_edge("options", "down", "quit"));
    JAGE_CHECK(has_edge("quit", "down", "secret"));

    const auto quit_it = std::find_if(s1.nodes.begin(), s1.nodes.end(), [](const EvidenceNode& n) { return n.id == "quit"; });
    JAGE_CHECK(quit_it != s1.nodes.end());
    if (quit_it != s1.nodes.end()) {
        JAGE_CHECK(quit_it->destructive);
        JAGE_CHECK(quit_it->confirm == "dialog:quit-confirm");
    }
    const auto volume = std::find_if(s1.nodes.begin(), s1.nodes.end(), [](const EvidenceNode& n) { return n.id == "vol_slider"; });
    JAGE_CHECK(volume != s1.nodes.end() && volume->range.valid && volume->range.min == -10 && volume->range.max == 30 && volume->range.step == 2);
    JAGE_CHECK(!s1.hints.empty() && s1.hints[0].glyph_source == "input-layer");

    const auto play_text = std::find_if(t1.begin(), t1.end(), [](const EvidenceText& t) { return t.id == "play"; });
    JAGE_CHECK(play_text != t1.end());
    if (play_text != t1.end()) {
        JAGE_CHECK(play_text->body_height_px > 21.0 && play_text->body_height_px < 25.0);
        JAGE_CHECK(play_text->smallest_glyph_px > 8.5 && play_text->smallest_glyph_px < 11.0);
    }

    const auto play_c = std::find_if(c1.begin(), c1.end(), [](const EvidenceContrast& c) { return c.id == "play"; });
    JAGE_CHECK(play_c != c1.end());
    if (play_c != c1.end()) {
        JAGE_CHECK(play_c->fg == "#faf9f5");
        JAGE_CHECK(play_c->backdrop == "opaque");
        JAGE_CHECK(play_c->layers.size() >= 2);
    }
    const auto focus_c = std::find_if(c1.begin(), c1.end(), [](const EvidenceContrast& c) { return c.id == "play-focus"; });
    JAGE_CHECK(focus_c != c1.end());
    if (focus_c != c1.end()) {
        JAGE_CHECK(focus_c->role == "focus-indicator");
        JAGE_CHECK(focus_c->fg == "#ffd273");
        JAGE_CHECK(focus_c->backdrop == "opaque");
    }
    const auto toggle_fc = std::find_if(c1.begin(), c1.end(), [](const EvidenceContrast& c) { return c.id == "subs_toggle-focus"; });
    const auto slider_fc = std::find_if(c1.begin(), c1.end(), [](const EvidenceContrast& c) { return c.id == "vol_slider-focus"; });
    JAGE_CHECK(toggle_fc != c1.end() && toggle_fc->role == "focus-indicator");
    JAGE_CHECK(slider_fc != c1.end() && slider_fc->role == "focus-indicator");

    JAGE_CHECK(s1.screen_reader.present);
    for (const EvidenceNode& fn : s1.nodes) {
        const auto sr_it = std::find_if(s1.screen_reader.nodes.begin(), s1.screen_reader.nodes.end(),
                                        [&](const EvidenceScreenReaderNode& rn) { return rn.focusable && rn.id == fn.id; });
        JAGE_CHECK(sr_it != s1.screen_reader.nodes.end());
    }

    EvidenceManifest m1, m2;
    m1.product = m2.product = "UnitTest";
    m1.targets = m2.targets = {"pc"};
    m1.options = m2.options = {"remapping", "text-size", "colorblind", "subtitles", "volume-per-bus", "screen-reader"};
    m1.screens.push_back(s1);
    m2.screens.push_back(s2);
    m1.text = t1;
    m2.text = t2;
    m1.contrast = c1;
    m2.contrast = c2;

    const std::string j1 = serialize_evidence_json(m1);
    const std::string j2 = serialize_evidence_json(m2);
    JAGE_CHECK(j1 == j2);
    JAGE_CHECK(j1.find("never-leak-this") == std::string::npos);

    Document broken;
    const bool broken_ok = broken.load_markup(
        "<UI><VisualElement style=\"background-color: #2b2b2b; width: 400px; height: 200px;\">"
        "<Button name=\"a\" text=\"A\" style=\"position: absolute; left: 0px; top: 0px; width: 90px; height: 36px; background-color: #2b2b2b; color: #333333; font-size: 6px;\"/>"
        "<Button name=\"stranded\" text=\"B\" style=\"position: absolute; left: 0px; top: 0px; width: 90px; height: 36px; background-color: #2b2b2b; color: #333333; font-size: 6px;\"/>"
        "</VisualElement></UI>");
    JAGE_CHECK(broken_ok);
    if (!broken_ok) return;
    broken.set_measure(painter.measure());
    broken.set_size(1280.0f, 720.0f);
    (void)broken.update(0.0f);
    EvidenceScreen bs;
    std::vector<EvidenceText> bt;
    std::vector<EvidenceContrast> bc;
    ScreenExtractOptions bopt;
    bopt.screen_id = "broken";
    bopt.initial_focus = "a";
    extract_screen_evidence(broken, *fonts, bopt, bs, bt, bc);
    JAGE_CHECK(bs.nodes.size() == 2);
    JAGE_CHECK(bs.edges.empty());
    JAGE_CHECK(!bt.empty() && bt[0].body_height_px < 8.0);
    JAGE_CHECK(!bc.empty() && bc[0].fg == "#333333" && bc[0].backdrop == "opaque");

    Document hud;
    const bool hud_ok = hud.load_markup("<UI><Label name=\"plate\" text=\"HUD\" style=\"background-color: #101226a0; color: #f3f0ff; font-size: 20px;\"/></UI>");
    JAGE_CHECK(hud_ok);
    if (!hud_ok) return;
    hud.set_size(1280.0f, 720.0f);
    (void)hud.update(0.0f);
    EvidenceScreen hs;
    std::vector<EvidenceText> ht;
    std::vector<EvidenceContrast> hc;
    ScreenExtractOptions hopt;
    hopt.screen_id = "hud";
    hopt.screen_kind = "hud";
    hopt.scene_samples = {"#f2efe6", "#6b7f5a", "#20242a"};
    extract_screen_evidence(hud, *fonts, hopt, hs, ht, hc);
    JAGE_CHECK(hc.size() == 1 && hc[0].backdrop == "scene" && hc[0].scene_samples.size() == 3);

    std::vector<std::uint8_t> rgba1, rgba2;
    JAGE_CHECK(render_document_software(doc, painter, 320, 180, rgba1));
    JAGE_CHECK(render_document_software(doc, painter, 320, 180, rgba2));
    JAGE_CHECK(rgba1.size() == 320u * 180u * 4u);
    JAGE_CHECK(rgba1 == rgba2);
    jage::assets::Image img;
    img.width = 320;
    img.height = 180;
    img.pixels = rgba1;
    const std::vector<std::uint8_t> png = jage::assets::encode_png(img);
    JAGE_CHECK(png.size() > 24 && png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G');
}

// Bug: the picture without a GPU filled a box shadow's quad with its colour and a gradient's with white.
JAGE_TEST(evidence, the_picture_without_a_gpu_leaves_shadows_out_and_draws_gradients) {
    Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI>
  <VisualElement style="position: absolute; left: 40px; top: 40px; width: 40px; height: 40px; background-color: #20c040; box-shadow: 0 0 20px 10px #ff0000;"/>
  <VisualElement style="position: absolute; left: 100px; top: 100px; width: 80px; height: 20px; background-image: linear-gradient(90deg, #ff0000, #0000ff);"/>
  <VisualElement style="position: absolute; left: 100px; top: 20px; width: 60px; height: 60px; background-image: radial-gradient(circle closest-side, #ffff00, #0000ff);"/>
</UI>)"));
    doc.set_size(200, 140);
    JAGE_CHECK(doc.update());
    jage::ui::Painter painter(std::make_shared<jage::ui::FontSet>());
    std::vector<std::uint8_t> rgba;
    JAGE_CHECK(render_document_software(doc, painter, 200, 140, rgba, jage::ui::Color::rgba(0, 0, 0, 1)));
    if (rgba.size() != 200u * 140u * 4u) { JAGE_CHECK(false); return; }
    const auto is = [&](std::size_t x, std::size_t y, int r, int g, int b) {
        const std::uint8_t* at = rgba.data() + (y * 200u + x) * 4u;
        const bool same = std::abs(at[0] - r) <= 8 && std::abs(at[1] - g) <= 8 && std::abs(at[2] - b) <= 8;
        if (!same) std::printf("    (%zu, %zu) is %d %d %d, not %d %d %d\n", x, y, at[0], at[1], at[2], r, g, b);
        return same;
    };
    JAGE_CHECK(is(32, 60, 0, 0, 0) && is(60, 32, 0, 0, 0) && is(60, 60, 32, 192, 64));
    JAGE_CHECK(is(101, 110, 250, 0, 5) && is(140, 110, 127, 0, 128) && is(178, 110, 5, 0, 250));
    JAGE_CHECK(is(130, 50, 251, 251, 4) && is(102, 22, 0, 0, 255));
}

// Bug: a control whose focus fades in was read at the first moment of the fade and reported as one without a focus cue.
JAGE_TEST(evidence, a_focus_that_fades_in_is_read_in_the_colours_it_ends_in) {
    auto fonts = roboto_font_set();
    JAGE_CHECK(fonts->count() == 1);
    if (fonts->count() != 1) return;

    Document doc;
    const bool loaded = doc.load_markup(R"(<UI>
  <VisualElement name="panel" style="background-color: #20232b; padding: 20px;">
    <Button name="play" text="Play"/>
    <Button name="quit" text="Quit"/>
  </VisualElement>
</UI>)") && doc.add_stylesheet(
        "Button { background-color: #343945; border-color: #343945; color: #faf9f5; font-size: 18px; min-height: 44px; border-width: 2px; "
        "transition: background-color 30s 5s, border-color 30s 5s, color 30s 5s; }\n"  // longer than any time the export could let pass
        "Button:focus { background-color: #ffd273; border-color: #ffd273; color: #15181c; }\n",
        "fade.uss");
    JAGE_CHECK(loaded);
    if (!loaded) return;
    Painter painter(fonts);
    doc.set_measure(painter.measure());
    doc.set_size(1280.0f, 720.0f);
    (void)doc.update(0.0f);
    doc.focus(doc.root().find("play"));

    EvidenceScreen scr;
    std::vector<EvidenceText> txt;
    std::vector<EvidenceContrast> con;
    ScreenExtractOptions opt;
    opt.screen_id = "main";
    extract_screen_evidence(doc, *fonts, opt, scr, txt, con);

    const auto sample = [&](std::string_view id) {
        const auto it = std::find_if(con.begin(), con.end(), [&](const EvidenceContrast& c) { return c.id == id; });
        return it != con.end() ? *it : EvidenceContrast{};
    };
    for (const std::string_view id : {"play-focus", "quit-focus"}) {
        const EvidenceContrast cue = sample(id);
        JAGE_CHECK(cue.role == "focus-indicator" && cue.fg == "#ffd273" && !cue.layers.empty() && cue.layers.back() == "#20232b");
    }
    const EvidenceContrast focused = sample("play"), other = sample("quit");
    JAGE_CHECK(focused.fg == "#15181c" && !focused.layers.empty() && focused.layers.back() == "#ffd273");
    JAGE_CHECK(other.fg == "#faf9f5" && !other.layers.empty() && other.layers.back() == "#343945");
}

JAGE_TEST(evidence, leaves_missing_focus_cue_label_and_value_gaps_unfabricated) {
    auto fonts = roboto_font_set();
    JAGE_CHECK(fonts->count() == 1);
    if (fonts->count() != 1) return;

    Document doc;
    const bool loaded = doc.load_markup(R"(<UI>
  <VisualElement name="panel" style="background-color: #20232b; padding: 20px;">
    <Button name="static_btn" text="Static" style="background-color: #343945; color: #faf9f5; font-size: 18px; min-height: 44px; border-width: 2px; border-color: #343945;"/>
    <Button name="unlabelled" style="background-color: #343945; color: #faf9f5; font-size: 18px; min-height: 44px;"/>
    <TextField name="empty_input" aria-label="Name" style="background-color: #15181c; color: #faf9f5; font-size: 18px; min-height: 44px;"/>
  </VisualElement>
</UI>)");
    JAGE_CHECK(loaded);
    if (!loaded) return;
    Painter painter(fonts);
    doc.set_measure(painter.measure());
    doc.set_size(1280.0f, 720.0f);
    (void)doc.update(0.0f);

    EvidenceScreen scr;
    std::vector<EvidenceText> txt;
    std::vector<EvidenceContrast> con;
    ScreenExtractOptions opt;
    opt.screen_id = "gaps";
    opt.initial_focus = "static_btn";
    opt.include_screen_reader = true;
    extract_screen_evidence(doc, *fonts, opt, scr, txt, con);

    // static_btn overrides border-color inline so :focus cannot change it -> no focus-indicator entry for static_btn.
    const bool static_focus = std::any_of(con.begin(), con.end(), [](const EvidenceContrast& c) {
        return c.role == "focus-indicator" && c.id == "static_btn-focus";
    });
    JAGE_CHECK(!static_focus);

    // Unlabelled button keeps an empty node.label and is not fabricated into screenReader with its element name.
    const auto unl_node = std::find_if(scr.nodes.begin(), scr.nodes.end(), [](const EvidenceNode& n) { return n.id == "unlabelled"; });
    JAGE_CHECK(unl_node != scr.nodes.end() && unl_node->label.empty());
    const bool has_unlabelled = std::any_of(scr.screen_reader.nodes.begin(), scr.screen_reader.nodes.end(),
                                            [](const EvidenceScreenReaderNode& rn) { return rn.id == "unlabelled"; });
    JAGE_CHECK(!has_unlabelled);

    // Empty TextField keeps empty value instead of fabricated "empty".
    const auto tf_it = std::find_if(scr.screen_reader.nodes.begin(), scr.screen_reader.nodes.end(),
                                    [](const EvidenceScreenReaderNode& rn) { return rn.id == "empty_input"; });
    JAGE_CHECK(tf_it != scr.screen_reader.nodes.end() && tf_it->value.empty());
}

}  // namespace
