// The <Credits> element: the credits file, the sentences licences want on screen, the page and how it rolls, the logo's two versions (manual 13, "Credits").
#include <cmath>
#include <initializer_list>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/test/test.hpp"
#include "jage/ui/credits.hpp"
#include "jage/ui/painter.hpp"

namespace ui = jage::ui;

namespace {
constexpr std::string_view kNames = R"({"format": "jage-credits", "version": 1, "title": "Quiet Valley", "sections": [
    {"title": "HARBOUR", "roles": [{"role": "Programming", "names": ["Ada", "Bea"]}, {"loc": "credits.voices", "names": ["Cleo"]}]},
    {"names": ["Our families", "and you."]}]})";

struct Page {
    ui::Document doc;
    std::map<std::string, std::string, std::less<>> files;
    bool load(std::string_view markup) {
        doc.set_size(800, 300);
        const bool ok = doc.load_markup(markup, "credits.xml", [this](std::string_view path, std::string& out) {
            const auto it = files.find(path);
            if (it != files.end()) out = it->second;
            return it != files.end();
        });
        (void)doc.update();
        return ok;
    }
    void run(float seconds) { for (float t = 0; t < seconds; t += 0.05f) (void)doc.update(0.05f); }
    float scroll() { return doc.find("credits-page")->box().scroll_y; }
};
}  // namespace

JAGE_TEST(credits, the_file_is_read_and_names_what_it_refuses) {
    ui::CreditsFile file;
    std::string error;
    JAGE_CHECK(ui::read_credits(kNames, file, error) && file.title == "Quiet Valley" && file.sections.size() == 2);
    if (file.sections.size() != 2) return;
    const ui::CreditsSection& team = file.sections[0];
    JAGE_CHECK(team.title.text == "HARBOUR" && team.roles.size() == 2 && team.roles[0].role.text == "Programming" && team.roles[0].names.size() == 2 && team.roles[1].role.term == "credits.voices");
    JAGE_CHECK(file.sections[1].title.text.empty() && file.sections[1].names.size() == 2);
    const std::pair<std::string_view, std::string_view> bad[] = {
        {R"({"format": "jage-menus", "version": 1, "sections": []})", "expected format jage-credits"},
        {R"({"format": "jage-credits", "version": 1, "title": 3, "sections": []})", "expected the title as text"},
        {R"({"format": "jage-credits", "version": 1, "sections": [{"title": "A", "loc": "a", "names": ["Ada"]}]})", "section 1: expected a title or a loc term"},
        {R"({"format": "jage-credits", "version": 1, "sections": [{"names": ["Ada"]}, {"title": "B"}]})", "section 2: expected roles or names"},
        {R"({"format": "jage-credits", "version": 1, "sections": [{"names": [3]}]})", "section 1: expected a list of names"},
        {R"({"format": "jage-credits", "version": 1, "sections": [{"roles": [{"role": "Art", "names": ["Ada"]}, {"names": ["Bea"]}]}]})", "section 1, role 2: expected a role"},
        {R"({"format": "jage-credits", "version": 1, "sections": [{"roles": [{"role": "Art", "names": []}]}]})", "section 1, role 1: expected a role"},
        {"{", "line 1"},
    };
    for (const auto& [json, reason] : bad) {
        error.clear();
        JAGE_CHECK(!ui::read_credits(json, file, error) && error.find(reason) != std::string::npos && file.sections.size() == 2);
    }
}

JAGE_TEST(credits, only_a_line_in_a_component_s_header_goes_on_screen) {
    const std::string rule(80, '=');
    const std::string text = rule + "\nJAGE Engine 1.0\nLicence: X\nSource: https://jage.io\nUsed in: every game\n" + rule + "\n\nOn screen: a licence text\n\n" +
                             rule + "\nAR 1\nLicence: Y\nSource: https://example.org\nUsed in: AR games\nOn screen: This application runs on AR.\n" + rule + "\n\nterms\n";
    const std::vector<std::string> lines = ui::on_screen_lines(text);
    JAGE_CHECK(lines.size() == 1 && lines[0] == "This application runs on AR.");
}

JAGE_TEST(credits, the_page_holds_the_title_the_people_and_the_engine_and_no_licences) {
    Page p;
    p.files["asset:ui/credits.json"] = kNames;
    JAGE_CHECK(p.load("<UI><Credits/></UI>") && p.doc.issues().empty());
    std::string shown;
    p.doc.root().visit([&](ui::Element& e) { if (e.type() == "Label") shown += e.text() + "|"; });
    JAGE_CHECK(shown == "Quiet Valley|HARBOUR|Programming|Ada|Bea|credits.voices|Cleo|Our families|and you.|Made with JAGE Engine|");
    // the page alone takes the focus, and a role stands left of its people, on a narrow page above them
    int focusable = 0;
    p.doc.root().visit([&](ui::Element& e) { focusable += e.focusable(); });
    JAGE_CHECK(focusable == 1 && p.doc.find("credits-page")->focusable());
    std::vector<ui::Element*> jobs, names;
    p.doc.root().query(".jage-credits__job", jobs);
    p.doc.root().query(".jage-credits__name", names);
    JAGE_CHECK(jobs.size() == 2 && names.size() == 3);
    if (jobs.size() != 2 || names.size() != 3) return;
    JAGE_CHECK(jobs[0]->box().world.x + jobs[0]->box().world.width <= names[0]->box().world.x && std::fabs(jobs[0]->box().world.y - names[0]->box().world.y) < 6);
    p.doc.set_size(390, 844);
    (void)p.doc.update();
    JAGE_CHECK(jobs[0]->box().world.y + jobs[0]->box().world.height <= names[0]->box().world.y);
    // written back as authored
    JAGE_CHECK(ui::serialize_markup(p.doc.root()).find("<Credits/>") != std::string::npos);
}

JAGE_TEST(credits, a_credit_wider_than_the_page_wraps_even_without_spaces) {
    const ui::PictureScope picture;
    auto fonts = std::make_shared<ui::FontSet>();
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(*fonts, error));
    ui::Painter painter(fonts);
    Page p;
    p.doc.set_measure(painter.measure());
    p.files["asset:ui/credits.json"] = R"({"format":"jage-credits","version":1,"sections":[
        {"names":["Ton","Donaudampfschifffahrtsgesellschaftskapitän"]}]})";
    JAGE_CHECK(p.load("<UI><Credits/></UI>"));
    p.doc.set_size(320, 480);
    (void)p.doc.update();
    const auto lines = p.doc.query(".jage-credits__line");
    JAGE_CHECK(lines.size() == 2);
    if (lines.size() != 2) return;
    JAGE_CHECK(lines[1]->box().world.height > lines[0]->box().world.height);
}

JAGE_TEST(credits, the_page_rolls_until_the_player_scrolls_and_anew_when_it_shows_again) {
    Page p;
    p.files["asset:ui/credits.json"] = kNames;
    JAGE_CHECK(p.load("<UI><VisualElement name=\"screen\" style=\"flex-grow: 1\"><Credits/></VisualElement></UI>"));
    p.run(1);
    JAGE_CHECK(p.scroll() == 0);
    p.run(2);
    const float rolled = p.scroll();
    JAGE_CHECK(rolled > 40 && rolled < 80);
    ui::PointerEvent wheel;
    wheel.x = 400;
    wheel.y = 150;
    wheel.wheel_y = -20;
    p.doc.pointer_wheel(wheel);
    const float taken = p.scroll();
    p.run(2);
    JAGE_CHECK(taken > rolled && p.scroll() == taken);
    // Down and Up ease the page on, to its end and its start and no further
    ui::Element& page = *p.doc.find("credits-page");
    p.doc.focus(&page);
    (void)p.doc.navigate(page, ui::NavigationDirection::Down);
    p.run(0.1f);
    JAGE_CHECK(p.scroll() > taken && p.scroll() < taken + 96);
    p.run(1);
    JAGE_CHECK(p.scroll() == taken + 96);
    for (int i = 0; i < 40; ++i) (void)p.doc.navigate(page, ui::NavigationDirection::Down);
    p.run(2);
    const std::vector<ui::Element*> logo = p.doc.query(".jage-credits__logo");
    JAGE_CHECK(logo.size() == 1 && p.doc.focused() == &page && logo[0]->box().world.y > 0 && logo[0]->box().world.y < 200);
    // hidden and shown again
    p.doc.find("screen")->set_inline_property("display", "none");
    p.run(0.1f);
    p.doc.find("screen")->set_inline_property("display", "flex");
    p.run(0.5f);
    JAGE_CHECK(p.scroll() == 0);
    p.run(2);
    JAGE_CHECK(p.scroll() > 20);
}

JAGE_TEST(credits, a_sheet_s_speed_of_zero_keeps_the_page_still) {
    Page p;
    p.files["asset:ui/credits.json"] = kNames;
    p.files["still.uss"] = ".jage-credits__page { --jage-credits-speed: 0; }";
    JAGE_CHECK(p.load("<UI><Style src=\"still.uss\"/><Credits/></UI>"));
    p.run(4);
    JAGE_CHECK(p.scroll() == 0);
    (void)p.doc.navigate(*p.doc.find("credits-page"), ui::NavigationDirection::Down);
    (void)p.doc.update(0.02f);
    JAGE_CHECK(p.scroll() == 96);
}

JAGE_TEST(credits, the_lines_dissolve_at_the_bottom_edge_and_at_the_top_edge_once_the_page_has_moved) {
    ui::Document doc;
    doc.set_size(100, 100);
    std::string rows;
    for (int i = 0; i < 20; ++i) rows += "<VisualElement class=\"row\"/>";
    JAGE_CHECK(doc.add_stylesheet("#page { height: 100px; --jage-scroll-fade: 40; } .row { height: 10px; margin-bottom: 10px; flex-shrink: 0; background-color: #ffffff; }", "rows.uss"));
    JAGE_CHECK(doc.load_markup("<UI><ScrollView name=\"page\" vertical-scrollbar=\"hidden\">" + rows + "</ScrollView></UI>"));
    (void)doc.update();
    ui::Painter painter(std::make_shared<ui::FontSet>());
    ui::DrawList list;
    const auto alpha_at = [&](float y) {
        list.clear();
        painter.paint(doc, list);
        for (const ui::CanvasVertex& v : list.vertices()) if (v.y == y && v.color != 0) return static_cast<int>(v.color >> 24);
        return -1;
    };
    JAGE_CHECK(alpha_at(0) == 255 && alpha_at(80) == 96);
    doc.scroll_by(*doc.find("page"), 40);
    (void)doc.update();
    JAGE_CHECK(alpha_at(0) == 32 && alpha_at(40) == 255);
}

JAGE_TEST(credits, each_line_fades_even_when_the_middle_of_its_label_is_outside_the_page) {
    const ui::PictureScope picture;
    auto fonts = std::make_shared<ui::FontSet>();
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(*fonts, error));
    ui::Painter painter(fonts);
    ui::Document doc;
    doc.set_measure(painter.measure());
    doc.set_size(100, 100);
    JAGE_CHECK(doc.add_stylesheet("#page { height: 100px; --jage-scroll-fade: 40; } Label { padding: 0; flex-shrink: 0; white-space: pre; line-height: 20px; }", "lines.uss"));
    JAGE_CHECK(doc.load_markup(R"(<UI><ScrollView name="page" vertical-scrollbar="hidden"><Label name="lines"/><VisualElement name="sibling"/></ScrollView></UI>)"));
    auto& page = *doc.find("page");
    auto& label = *doc.find("lines");
    std::string text = "A";
    for (int i = 1; i < 20; ++i) text += "\nA";
    label.set_text(text);
    (void)doc.update();
    fonts->settle();
    ui::DrawList list;
    const auto check_lines = [&](std::initializer_list<int> alphas) {
        painter.paint(doc, list);
        std::vector<int> alpha;
        for (const auto& v : list.vertices()) {
            if (v.mode == static_cast<std::uint32_t>(ui::DrawMode::Text)) alpha.push_back(static_cast<int>(v.color >> 24));
        }
        std::vector<int> expected;
        for (int a : alphas) expected.insert(expected.end(), 4, a);
        JAGE_CHECK(alpha == expected && painter.glyphs_drawn() == alphas.size());
    };
    const auto five = {64, 191, 255, 191, 64};
    const auto& box = label.box().world;
    doc.scroll_by(page, 40);
    (void)doc.update();
    JAGE_CHECK(!ui::needs_stacking_sort(page) && box.height == 400 && box.y + box.height / 2 > 100);
    check_lines(five);
    doc.scroll_by(page, 80);
    (void)doc.update();
    JAGE_CHECK(box.y + box.height / 2 == 80);
    check_lines(five);
    doc.find("sibling")->set_inline_property("z-index", "1");
    doc.scroll_by(page, 180);
    (void)doc.update();
    JAGE_CHECK(ui::needs_stacking_sort(page) && !ui::creates_stacking_context(label) && box.y + box.height / 2 < 0);
    check_lines(five);
    doc.scroll_by(page, -300);
    label.set_text("A");
    label.set_inline_property("margin-top", "60px");
    label.set_inline_property("padding-top", "20px");
    (void)doc.update();
    JAGE_CHECK(box.y == 60 && box.height == 40);
    check_lines({128});  // a single line still takes the middle of the padded box
}

JAGE_TEST(credits, a_missing_or_wrong_file_is_an_issue_only_when_the_markup_names_it) {
    Page none;
    JAGE_CHECK(none.load("<UI><Credits/></UI>") && none.doc.issues().empty() && none.doc.find("credits-engine") != nullptr && none.doc.find("credits-title") == nullptr);
    Page named;
    JAGE_CHECK(named.load("<UI><Credits src=\"names.json\"/></UI>") && named.doc.issues().size() == 1 && named.doc.issues()[0].message == "credits not found: names.json");
    Page wrong;
    wrong.files["asset:ui/credits.json"] = "{}";
    JAGE_CHECK(wrong.load("<UI><Credits/></UI>") && wrong.doc.issues().size() == 1 && wrong.doc.issues()[0].message.starts_with("asset:ui/credits.json: expected format"));
}

JAGE_TEST(credits, the_logo_is_the_version_for_the_surface_under_the_ink) {
    for (const auto& [ink, version] : {std::pair{"#f0f0f0", "jage:logo-dark"}, std::pair{"#101010", "jage:logo-light"}}) {
        Page p;
        JAGE_CHECK(p.load("<UI><VisualElement style=\"color: " + std::string(ink) + "\"><Credits/></VisualElement></UI>"));
        std::vector<ui::Element*> logo;
        p.doc.root().query(".jage-credits__logo", logo);
        JAGE_CHECK(logo.size() == 1);
        if (logo.size() != 1) return;
        const std::string_view source = ui::image_source(*logo[0]);
        std::span<const std::uint8_t> png;
        std::uint32_t w = 0, h = 0;
        JAGE_CHECK(source == version && ui::engine_logo_png(source, png, w, h) && !png.empty() && h == 256 && w > h);
    }
    std::span<const std::uint8_t> png;
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(!ui::engine_logo_png("jage:logo", png, w, h) && !ui::engine_logo_png("logo.png", png, w, h));
}
