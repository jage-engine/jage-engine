// The native readers of the panel settings format and of a stylesheet's urls (manual 13, "Panel scale"), as C# read them before.
#include <string>

#include "jage/test/test.hpp"
#include "jage/ui/panel_settings.hpp"

namespace ui = jage::ui;

JAGE_TEST(panel_settings, reads_every_field_and_names_what_it_refuses) {
    ui::PanelSettingsFile p;
    std::string error;
    const bool ok = ui::read_panel_settings(R"({"format": "jage-panel-settings", "version": 1, "name": "Hud", "theme": "0000000000001372",
        "scale_mode": "scale-with-screen-size", "scale": 1.25, "reference_resolution": [160, 80], "screen_match_mode": "shrink", "match": 0.75,
        "sort_order": 6.5, "clear_color": true, "color_clear_value": [0.1, 0.2, 0.3, 0.4], "target_texture": "00000000000000aB",
        "fonts": [{"family": "Display", "path": "ui/fonts/display.ttf"}, "ui/fonts/Plain.ttf", {"asset": "0000000000001376"}, {"family": "OnlyName"}, 7]})", p, error);
    JAGE_CHECK(ok && error.empty());
    JAGE_CHECK(p.name == "Hud" && p.theme == "0000000000001372" && p.target_texture == 0xAB && p.clear);
    JAGE_CHECK(p.scaling.mode == ui::PanelScaleMode::ScaleWithScreenSize && p.scaling.match_mode == ui::PanelScreenMatchMode::Shrink);
    JAGE_CHECK(p.scaling.reference_width == 160 && p.scaling.reference_height == 80 && p.scaling.match == 0.75f && p.scaling.scale == 1.25f);
    JAGE_CHECK(p.sort_order == 6);  // MathF.Round: a half goes to the even neighbour
    JAGE_CHECK(p.clear_color == ui::Color::rgba(0.1f, 0.2f, 0.3f, 0.4f));
    JAGE_CHECK(p.fonts.size() == 5);
    if (p.fonts.size() == 5) {
        JAGE_CHECK(p.fonts[0].family == "Display" && p.fonts[0].path == "ui/fonts/display.ttf" && p.fonts[0].label == "ui/fonts/display.ttf");
        JAGE_CHECK(p.fonts[1].family.empty() && p.fonts[1].path == "ui/fonts/Plain.ttf");
        JAGE_CHECK(p.fonts[2].id == "0000000000001376" && p.fonts[2].label == "0000000000001376");
        JAGE_CHECK(p.fonts[3].label == "OnlyName" && p.fonts[4].label == "7");
    }
    // a file of no keys is C#'s defaults
    ui::PanelSettingsFile d;
    JAGE_CHECK(ui::read_panel_settings("{}", d, error));
    JAGE_CHECK(d.scaling.mode == ui::PanelScaleMode::ConstantPixelSize && d.scaling.reference_width == 1920 && d.scaling.reference_height == 1080);
    JAGE_CHECK(d.scaling.match == 0 && d.scaling.scale == 1 && d.sort_order == 0 && !d.clear && d.fonts.empty() && d.name.empty());
    // a key of the wrong kind is refused by its name, and the output keeps what it held
    for (const char* bad : {R"({"match": "x"})", R"({"clear_color": 1})", R"({"scale_mode": 3})", R"({"target_texture": "zz"})", R"({"reference_resolution": [1, "a"]})"}) {
        ui::PanelSettingsFile kept = p;
        error.clear();
        JAGE_CHECK(!ui::read_panel_settings(bad, kept, error) && kept.name == "Hud");
        const std::string key = std::string(bad).substr(2, std::string(bad).find('"', 2) - 2);
        jage::test::check(error.find("\"" + key + "\"") != std::string::npos, std::string(bad) + " named " + error);
    }
    JAGE_CHECK(!ui::read_panel_settings("{\"name\": ", p, error) && error.find("line 1") != std::string::npos);
    JAGE_CHECK(!ui::read_panel_settings("[1]", p, error) && !error.empty());

    // the urls as StyleSheet.ResolveUrls answered them
    const std::string sheet = ".a { background-image: url(\"bg.png\"); }\n.b { background-image: url('../img/b.png'); }\n.c { background-image: url( ./sub/../c.png ); }\n"
                              ".d { background-image: url(/abs/d.png); }\n.e { background-image: url(\"asset:ui/e.png\"); }\n.f { background-image: url(#f); }\n"
                              ".g { background-image: url(\"../../../g.png\"); }\n.h { background-image: url(\"bad'); }\n";
    const std::string expected = ".a { background-image: url(\"asset:ui/hud/bg.png\"); }\n.b { background-image: url(\"asset:ui/img/b.png\"); }\n.c { background-image: url(\"asset:ui/hud/c.png\"); }\n"
                                 ".d { background-image: url(/abs/d.png); }\n.e { background-image: url(\"asset:ui/e.png\"); }\n.f { background-image: url(#f); }\n"
                                 ".g { background-image: url(\"asset:g.png\"); }\n.h { background-image: url(\"bad'); }\n";
    const std::string resolved = ui::resolve_stylesheet_urls(sheet, "ui/hud");
    jage::test::check(resolved == expected, resolved);
    JAGE_CHECK(ui::resolve_stylesheet_urls(sheet, "ui\\hud") == expected);
    JAGE_CHECK(ui::resolve_stylesheet_urls("url(x.png)", "") == "url(\"asset:x.png\")");
}
