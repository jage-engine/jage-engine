#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/application.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/glyph_list.hpp"
#include "jage/assets/glyph_pages.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/device_textures.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/text_layout.hpp"

namespace ui = jage::ui;

namespace {

// The cascade without an index: every selector of every rule of every sheet, as the document matched before manual 13's index.
std::vector<ui::StyleMatch> plain_matches(ui::Document& doc, const ui::Element& e) {
    std::vector<ui::StyleMatch> out;
    const std::vector<ui::Stylesheet>& sheets = doc.stylesheets();
    for (std::size_t si = 0; si < sheets.size(); ++si) {
        for (const std::vector<ui::Rule>* list : {&sheets[si].scopes(), &sheets[si].rules()}) {
            for (const ui::Rule& r : *list) {
                if (r.media >= 0 && !ui::media_matches(sheets[si].media()[static_cast<std::size_t>(r.media)], doc.media_context())) continue;
                std::uint32_t best = 0;
                bool any = false;
                for (const ui::Selector& sel : r.selectors) if (ui::selector_matches(sel, e)) { any = true; best = std::max(best, sel.specificity()); }
                if (any) out.push_back(ui::StyleMatch{best, r.order, static_cast<std::uint32_t>(si), 0, &r});
            }
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const ui::StyleMatch& a, const ui::StyleMatch& b) { const bool aa = a.sheet != 0, ba = b.sheet != 0; return aa != ba ? ba : a.specificity != b.specificity ? a.specificity < b.specificity : a.sheet != b.sheet ? a.sheet < b.sheet : a.order < b.order; });
    return out;
}

// Elements whose matched rules differ from the plain loop's (order, rule and specificity); the first few are printed.
std::size_t differing_elements(ui::Document& doc) {
    std::size_t differ = 0;
    std::vector<ui::StyleMatch> got;
    doc.root().visit([&](ui::Element& e) {
        doc.match_rules(e, got);
        const std::vector<ui::StyleMatch> want = plain_matches(doc, e);
        bool same = got.size() == want.size();
        for (std::size_t i = 0; same && i < got.size(); ++i) same = got[i].rule == want[i].rule && got[i].sheet == want[i].sheet && got[i].specificity == want[i].specificity && got[i].order == want[i].order;
        if (same) return;
        if (++differ <= 5) std::printf("    %s#%s: %zu rules matched, the plain loop %zu\n", std::string(e.type()).c_str(), e.name().c_str(), got.size(), want.size());
    });
    return differ;
}

std::size_t subtree_size(ui::Element& e) { std::size_t n = 0; e.visit([&](ui::Element&) { ++n; }); return n; }

// Integer only, so every standard library draws the same fixture.
struct Lcg {
    std::uint64_t s;
    std::uint32_t next(std::uint32_t n) { s = s * 6364136223846793005ull + 1442695040888963407ull; return n == 0 ? 0 : static_cast<std::uint32_t>((s >> 33) % n); }
};

std::string hex_colour(Lcg& rng) { static constexpr char digits[] = "0123456789abcdef"; std::string c = "#"; for (int i = 0; i < 6; ++i) c += digits[rng.next(16)]; return c; }

std::string declarations(Lcg& rng) {
    std::string out;
    const std::uint32_t count = 3 + rng.next(4);
    for (std::uint32_t i = 0; i < count; ++i) {
        switch (rng.next(14)) {
            case 0: out += "width: " + std::to_string(20 + rng.next(300)) + "px; "; break;
            case 1: out += "height: " + std::to_string(10 + rng.next(80)) + "px; "; break;
            case 2: out += "margin: " + std::to_string(rng.next(8)) + "px; "; break;
            case 3: { const std::uint32_t py = rng.next(8); const std::uint32_t px = rng.next(12); out += "padding: " + std::to_string(py) + "px " + std::to_string(px) + "px; "; break; }
            case 4: out += "color: " + hex_colour(rng) + "; "; break;
            case 5: out += "background-color: " + hex_colour(rng) + "; "; break;
            case 6: out += "font-size: " + std::to_string(10 + rng.next(20)) + "px; "; break;
            case 7: out += rng.next(2) == 0 ? "flex-direction: row; " : "flex-direction: column; "; break;
            case 8: { const std::uint32_t bw = rng.next(3); const std::string bc = hex_colour(rng); out += "border-width: " + std::to_string(bw) + "px; border-color: " + bc + "; "; break; }
            case 9: out += "opacity: 0." + std::to_string(1 + rng.next(9)) + "; "; break;
            case 10: out += "flex-grow: " + std::to_string(rng.next(3)) + "; "; break;
            case 11: out += rng.next(2) == 0 ? "align-items: center; " : "justify-content: space-between; "; break;
            case 12: out += "border-radius: " + std::to_string(rng.next(10)) + "px; "; break;
            default: out += "color: var(--g" + std::to_string(rng.next(8)) + "); "; break;
        }
    }
    return out;
}

constexpr std::uint32_t kClassPool = 900;
constexpr const char* kPseudo[] = {":hover", ":checked", ":focus", ":selected", ":active", ":disabled"};

// A class from the pool: an eighth of the draws from its first sixty, so some classes carry several rules as a game's sheets do.
std::string pool_class(Lcg& rng) { return "c" + std::to_string(rng.next(8) == 0 ? rng.next(60) : rng.next(kClassPool)); }

std::string simple_part(Lcg& rng, bool rightmost, std::uint32_t& kind) {
    static constexpr const char* types[] = {"Label", "Button", "VisualElement", "Image"};
    std::string part;
    if (rightmost && kind < 2) part = types[rng.next(4)];  // a type rightmost: 2 in 100, with the default sheet's 4 in 100
    else {
        if (rng.next(10) == 0) part = types[rng.next(4)];
        part += "." + pool_class(rng);
        if (rng.next(10) == 0) part += "." + pool_class(rng);
    }
    if (rightmost && kind >= 4 && kind < 10) part += kPseudo[rng.next(6)];  // a pseudo-class rightmost: 6 in 100
    return part;
}

std::string selector_text(Lcg& rng) {
    std::uint32_t kind = rng.next(100);
    std::string text = simple_part(rng, true, kind);
    if (kind < 2 || rng.next(100) < 12) {
        const std::uint32_t ancestors = 1 + rng.next(2);
        for (std::uint32_t a = 0; a < ancestors; ++a) {
            std::uint32_t none = 100;
            const std::string part = simple_part(rng, false, none);
            const char* comb = rng.next(3) == 0 ? " > " : " ";
            text = part + comb + text;
        }
    }
    return text;
}

// Four game-sized sheets of 620 rules in the mix the test prints, with variables, variables-only blocks and @media blocks on and
// off; then a sheet of the cases the index must keep in order (manual 13, "Cascade order and the rule index").
std::vector<std::string> fixture_sheets(Lcg& rng) {
    std::vector<std::string> sheets;
    const std::uint32_t sizes[] = {18, 96, 400, 106};
    for (std::size_t si = 0; si < std::size(sizes); ++si) {
        std::string text;
        if (si == 0) { text += ":root { "; for (int g = 0; g < 8; ++g) text += "--g" + std::to_string(g) + ": " + hex_colour(rng) + "; "; text += "}\n"; }
        for (std::uint32_t r = 0; r < sizes[si]; ++r) {
            if (r % 40 == 7) {
                const std::string cls = pool_class(rng);
                const std::uint32_t gi = rng.next(8);
                const std::string col = hex_colour(rng);
                text += "." + cls + " { --g" + std::to_string(gi) + ": " + col + "; }\n";
            }
            std::string head = selector_text(rng);
            if (rng.next(11) == 0) head += ", " + selector_text(rng);
            const std::string rule = head + " { " + declarations(rng) + "}\n";
            if (si == 2 && r % 50 == 3) text += std::string(r % 100 == 3 ? "@media (size: compact) { " : "@media (size: expanded) { ") + rule + "}\n";
            else text += rule;
        }
        if (si == 2) text += ".c3 > * { margin-top: 1px; }\n:selected { opacity: 0.9; }\n";
        sheets.push_back(std::move(text));
    }
    sheets.emplace_back(R"(
.e-one, Button.e-two.e-three { width: 31px; }
.e-tie { --e-c: #102030; }
.e-tie { --e-c: #405060; color: var(--e-c); }
@media (size: compact) { .e-media { width: 5px; } }
.e-star > * { margin-left: 3px; }
:hover { border-width: 1px; }
.e-a.e-b { height: 13px; }
#e-id { width: 17px; }
#e-id.e-x { height: 19px; }
.rows { position: absolute; left: 0px; top: 0px; width: 600px; height: 300px; }
.row { height: 40px; flex-direction: row; color: #203040; }
.row:hover { color: #a0b0c0; --x: #ff0000; }
.row:hover > .cell { height: 21px; }
.row:hover .label { width: 11px; }
.cell { width: 40px; height: 20px; }
.ink { color: #123456; }
.box { color: #222222; width: 20px; }
.reader { background-color: var(--x, #000000); color: #010203; }
.label { width: 10px; height: 10px; }
.cell { transition: height 200ms linear; }
)");
    return sheets;
}

constexpr std::size_t kElements = 2600;
constexpr std::size_t kRowElements = 45;
constexpr std::size_t kHoverBound = 50;
constexpr std::uint64_t kRandomStyledBound = 250000;  // elements styled over the random sequence's 1,000 steps: twice the 123,408 measured  // elements a hover change styles at most where no inherited value reaches further (2,600 before)  // the rows' container, four rows of eight and the chain of 12
constexpr std::size_t kSheetCopies = 4;  // the fourth sheet again, as a game attaches one sheet per window that names it
constexpr double kHoverStyleM5Pro = 0.5;  // ms: a floor; the calm runs take about 0.02 ms and no loaded run was measured (manual 13, "What a change restyles")
constexpr double kFirstStyleM5Pro = 9.6;  // ms: twice the highest loaded run on the shared machine, 4.80 ms (manual 13, "Cascade order and the rule index")
constexpr double kFirstStyleM1Max = 4.09;  // ms: twice the highest loaded run on the push gate's machine, 2.045 ms (manual 13)
constexpr double kApplyStyleM1Max = 1.92;  // ms: twice the highest loaded run there, 0.962 ms
constexpr double kHoverStyleM1Max = 0.5;   // ms: a floor; its loaded runs took 0.035 ms at most
constexpr double kApplyStyleM5Pro = 1.4;  // ms under shared load with cached matches, see manual 13 for isolated timings

// The tree grown from the sheets' own selectors under twelve screens: 1 to 3 classes an element, the pseudo states of the
// selectors set on half of their elements; then the elements of the edge sheet. 2,400 elements with the root.
void grow_fixture(ui::Document& doc, Lcg& rng) {
    std::vector<const ui::Selector*> selectors;
    const std::vector<ui::Stylesheet>& sheets = doc.stylesheets();
    for (std::size_t si = 1; si <= 3; ++si) for (const ui::Rule& r : sheets[si].rules()) for (const ui::Selector& sel : r.selectors) selectors.push_back(&sel);
    std::vector<ui::Element*> containers;
    std::size_t elements = 1;
    for (int i = 0; i < 12; ++i) { ui::Element& screen = doc.root().add(ui::make_element("VisualElement")); screen.set_name("screen" + std::to_string(i)); containers.push_back(&screen); ++elements; }
    const std::size_t edge_elements = 8 + kRowElements;
    while (elements < kElements - edge_elements) {
        const ui::Selector& sel = *selectors[rng.next(static_cast<std::uint32_t>(selectors.size()))];
        ui::Element* parent = containers[rng.next(static_cast<std::uint32_t>(containers.size()))];
        for (std::size_t k = 0; k < sel.parts.size() && elements < kElements - edge_elements; ++k) {
            const ui::SimpleSelector& p = sel.parts[k];
            const bool leaf = k + 1 == sel.parts.size();
            const std::string type = !p.type.empty() ? p.type : leaf && rng.next(3) == 0 ? std::string("Label") : std::string("VisualElement");
            ui::Element& e = parent->add(ui::make_element(type));
            ++elements;
            if (!p.name.empty()) e.set_name(p.name);
            for (const std::string& c : p.classes) e.add_class(c);
            const std::size_t classes = 1 + rng.next(3);
            while (e.classes().size() < classes) e.add_class(rng.next(3) == 0 ? pool_class(rng) : "x" + std::to_string(rng.next(400)));  // x: no rule names it
            for (int b = 0; b < 8; ++b) if ((p.pseudo & (1u << b)) != 0 && rng.next(2) == 0) e.set_pseudo(static_cast<ui::Pseudo>(1u << b), true);
            if (!leaf || (type == "VisualElement" && containers.size() < 400 && rng.next(4) == 0)) containers.push_back(&e);
            parent = &e;
        }
    }
    ui::Element& edge = doc.root().add(ui::make_element("VisualElement"));
    edge.add_class("e-star");
    ui::Element& two = edge.add(ui::make_element("Button"));
    two.set_attribute("class", "e-three e-two e-one");
    edge.add(ui::make_element("Label")).add_class("e-tie");
    edge.add(ui::make_element("VisualElement")).add_class("e-media");
    edge.add(ui::make_element("Label")).set_attribute("class", "e-b e-a");
    ui::Element& id = edge.add(ui::make_element("VisualElement"));
    id.set_name("e-id");
    id.set_attribute("class", "e-y e-x");
    edge.add(ui::make_element("VisualElement")).set_pseudo(ui::Pseudo::Hover, true);
    edge.add(ui::make_element("Label")).set_pseudo(ui::Pseudo::Selected, true);
    // four rows over everything: .row > .cell > .label, .row > .cell.ink > (.label, .plain), .row > .box > .reader; a chain of 12 under the first
    ui::Element& rows = doc.root().add(ui::make_element("VisualElement"));
    rows.add_class("rows");
    for (int r = 0; r < 4; ++r) {
        ui::Element& row = rows.add(ui::make_element("VisualElement"));
        row.add_class("row");
        ui::Element& cell = row.add(ui::make_element("VisualElement"));
        cell.add_class("cell");
        cell.add(ui::make_element("VisualElement")).add_class("label");
        ui::Element& ink = row.add(ui::make_element("VisualElement"));
        ink.set_attribute("class", "cell ink");
        ink.add(ui::make_element("VisualElement")).add_class("label");
        ink.add(ui::make_element("Label")).add_class("plain");
        ui::Element& box = row.add(ui::make_element("VisualElement"));
        box.add_class("box");
        box.add(ui::make_element("Label")).add_class("reader");
        if (r == 0) { ui::Element* link = &row; for (int d = 0; d < 12; ++d) { link = &link->add(ui::make_element("VisualElement")); link->add_class("link"); } }
    }
}

void build_fixture(ui::Document& doc, std::size_t copies = kSheetCopies) {
    Lcg rng{1412};
    const std::vector<std::string> sheets = fixture_sheets(rng);
    for (const std::string& text : sheets) (void)doc.add_stylesheet(text, "fixture");
    for (std::size_t copy = 0; copy < copies; ++copy) (void)doc.add_stylesheet(sheets[3], "fixture");
    grow_fixture(doc, rng);
    doc.set_size(1920, 1080);
}

}  // namespace

// The order rule (manual 13, "Cascade order and the rule index"), one test per clause; each fails when the index merges its hits in another order.
// Sheet order: at equal specificity the later sheet wins although its Rule::order (counted per sheet) is lower.
JAGE_TEST(cascade, the_later_sheet_wins_at_equal_specificity_whatever_its_rule_order) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".x { color: #000001; } .a { color: #111111; } .y { color: #000002; }", "first"));
    JAGE_CHECK(doc.add_stylesheet(".a { color: #222222; }", "second"));
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="l" class="a"/></UI>)"));
    doc.set_size(100, 100);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(ui::color_text(doc.find("l")->style().color) == "#222222");
    std::vector<ui::StyleMatch> m;
    doc.match_rules(*doc.find("l"), m);
    JAGE_CHECK(m.size() >= 2 && m[m.size() - 2].sheet == 1 && m.back().sheet == 2 && m[m.size() - 2].order == 1 && m.back().order == 0);
}

// Scopes before rules: a variables-only block and a rule tie on Rule::order and specificity; reached through two class buckets
// in the other order, the block still comes first, so the rule's own value wins.
JAGE_TEST(cascade, a_variables_only_block_comes_before_a_rule_of_its_order_from_another_bucket) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".b { --c: #aa0000; }\n.a { --c: #00aa00; color: var(--c); }", "sheet"));
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="l" class="a b"/></UI>)"));
    doc.set_size(100, 100);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.stylesheets()[1].scopes().size() == 1 && doc.stylesheets()[1].scopes()[0].order == doc.stylesheets()[1].rules()[0].order);
    JAGE_CHECK(ui::color_text(doc.find("l")->style().color) == "#00aa00");
}

// One match per rule at the highest specificity of its matching selectors: the rule reached through `.b` (0,1,0) and `.a.c`
// (0,2,0) counts once at (0,2,0), so being later than `.a.b` it wins; at (0,1,0) `.a.b` would win.
JAGE_TEST(cascade, a_rule_matched_by_two_selectors_counts_once_at_the_higher_specificity) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".a.b { color: #0000bb; }\n.b, .a.c { color: #bb0000; }", "sheet"));
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="l" class="c b a"/></UI>)"));
    doc.set_size(100, 100);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(ui::color_text(doc.find("l")->style().color) == "#bb0000");
    std::vector<ui::StyleMatch> m;
    doc.match_rules(*doc.find("l"), m);
    std::size_t project = 0;
    for (const ui::StyleMatch& x : m) project += x.sheet == 1 ? 1 : 0;
    JAGE_CHECK(project == 2 && m.back().specificity == (2u << 8));
}

// The tie of Rule::order: a variables-only block takes the order of the rule after it, and of the two the block comes first,
// so a later rule's variable wins over the block (one bucket) and a later block wins over an earlier rule (higher order).
JAGE_TEST(cascade, a_variables_only_block_ties_with_the_next_rules_order_and_comes_first) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".t { --c: #aa0000; }\n.t { --c: #00aa00; color: var(--c); }\n.u { color: var(--d); --d: #0000aa; }\n.u { --d: #aaaa00; }", "sheet"));
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="t" class="t"/><Label name="u" class="u"/></UI>)"));
    doc.set_size(100, 100);
    JAGE_CHECK(doc.update());
    const ui::Stylesheet& sheet = doc.stylesheets()[1];
    JAGE_CHECK(sheet.scopes().size() == 2 && sheet.scopes()[0].order == 0 && sheet.rules()[0].order == 0 && sheet.scopes()[1].order == 2);
    JAGE_CHECK(ui::color_text(doc.find("t")->style().color) == "#00aa00");
    JAGE_CHECK(ui::color_text(doc.find("u")->style().color) == "#aaaa00");
}

// A sheet attached again after another sheet takes the later position: its last copy wins the tie, as in the plain loop.
JAGE_TEST(cascade, the_last_attachment_of_a_sheet_wins_a_tie_with_a_sheet_between) {
    const std::string repeated = ".a { color: #111111; }", between = ".a { color: #222222; }";
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(repeated, "window-1") && doc.add_stylesheet(between, "theme") && doc.add_stylesheet(repeated, "window-2"));
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="l" class="a"/></UI>)"));
    doc.set_size(100, 100);
    JAGE_CHECK(doc.update() && differing_elements(doc) == 0);
    JAGE_CHECK(ui::color_text(doc.find("l")->style().color) == "#111111");
    std::vector<ui::StyleMatch> m;
    doc.match_rules(*doc.find("l"), m);
    JAGE_CHECK(m.size() >= 3 && m.back().sheet == 3 && m[m.size() - 2].sheet == 2 && m[m.size() - 3].sheet == 1);
}

// A class named twice on one element (class="a a") is looked up once, so its selectors are tried and counted once.
JAGE_TEST(cascade, a_class_named_twice_is_tried_once) {
    ui::Document once, twice;
    for (ui::Document* d : {&once, &twice}) JAGE_CHECK(d->add_stylesheet(".a { width: 5px; } .a.b { height: 6px; }", "sheet"));
    JAGE_CHECK(once.load_markup(R"(<UI><Label name="l" class="a"/></UI>)") && twice.load_markup(R"(<UI><Label name="l" class="a a"/></UI>)"));
    JAGE_CHECK(twice.find("l")->classes().size() == 2);
    for (ui::Document* d : {&once, &twice}) { d->set_size(100, 100); JAGE_CHECK(d->update()); }
    JAGE_CHECK(twice.last_style().selectors == once.last_style().selectors && twice.last_style().rules == once.last_style().rules && differing_elements(twice) == 0);
    JAGE_CHECK(twice.find("l")->style().width == ui::Length::px(5));
}

// Each of the fifteen inherited text properties reaches a child that sets none of them; a box property does not.
JAGE_TEST(cascade, every_inherited_property_reaches_a_child) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".p { color: #123456; font-size: 21px; font-family: Inherited; font-style: italic; font-weight: bold; line-height: 30px; letter-spacing: 2px; "
                                  "text-align: center; white-space: nowrap; overflow-wrap: anywhere; line-break: loose; lang: de; direction: rtl; visibility: hidden; cursor: pointer; width: 50px; }", "sheet"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="p" class="p"><Label name="c"/></VisualElement></UI>)"));
    doc.set_size(100, 100);
    JAGE_CHECK(doc.update());
    const ui::ComputedStyle& p = doc.find("p")->style();
    const ui::ComputedStyle& c = doc.find("c")->style();
    JAGE_CHECK(ui::color_text(c.color) == "#123456" && c.font_size == 21 && c.font_family == "Inherited" && c.font_style == ui::FontStyle::Italic && c.font_weight == 700);
    JAGE_CHECK(c.line_height == p.line_height && c.letter_spacing == 2 && c.text_align == ui::TextAlign::Center && c.white_space == ui::WhiteSpace::NoWrap && c.overflow_wrap == ui::OverflowWrap::Anywhere);
    JAGE_CHECK(c.line_break == ui::LineBreakMode::Loose && c.language == "de" && c.direction == ui::TextDirection::Rtl && c.visibility == ui::Visibility::Hidden && c.cursor == "pointer");
    JAGE_CHECK(p.width == ui::Length::px(50) && c.width != p.width);
}

// The index against the plain loop on a small tree through each change a document sees: classes added and removed, the name
// changed, a pseudo state, a sheet added, an @media block turned on.
JAGE_TEST(cascade, the_rule_index_matches_the_plain_loop_through_every_change) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(
.p .k { width: 10px; } .p > .k:hover { width: 11px; } Label.k { height: 4px; } #n { width: 12px; } #n.k { height: 5px; }
* { margin-top: 0px; } :checked { opacity: 0.5; } .k.m { width: 13px; }
@media (size: compact) { .k { border-width: 2px; } }
)", "sheet"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="p" class="p"><Label name="a" class="m"/><Toggle name="t" class="k"/><VisualElement name="c"><Label name="d" class="k m"/></VisualElement></VisualElement></UI>)"));
    doc.set_size(800, 600);
    JAGE_CHECK(doc.update() && differing_elements(doc) == 0);
    doc.find("a")->add_class("k");
    doc.find("d")->remove_class("m");
    JAGE_CHECK(doc.update() && differing_elements(doc) == 0 && doc.find("a")->style().width == ui::Length::px(13));
    doc.find("c")->set_name("n");
    doc.find("t")->set_pseudo(ui::Pseudo::Hover, true);
    doc.find("t")->set_checked(true);
    doc.restyle_all();
    JAGE_CHECK(doc.update() && differing_elements(doc) == 0 && doc.find("n")->style().width == ui::Length::px(12) && doc.find("t")->style().width == ui::Length::px(11));
    JAGE_CHECK(doc.add_stylesheet(".m { padding: 6px; }", "later"));
    JAGE_CHECK(doc.update() && differing_elements(doc) == 0 && doc.find("a")->style().padding[0] == 6);
    doc.set_size(300, 600);
    JAGE_CHECK(doc.update() && differing_elements(doc) == 0 && doc.find("d")->style().border_width[0] == 2);
}

// A sheet attached five times (same name and content) is held once and tries its selectors once.
JAGE_TEST(cascade, a_sheet_attached_five_times_is_held_once_and_tries_its_selectors_once) {
    const std::string sheet = ".a { width: 5px; } .a:hover { width: 6px; } .p .a { height: 7px; } Label { padding: 1px; }";
    const std::string markup = R"(<UI><VisualElement class="p"><Label name="l" class="a b"/></VisualElement></UI>)";
    ui::Document none, once, five;
    JAGE_CHECK(none.load_markup(markup) && once.add_stylesheet(sheet, "once") && once.load_markup(markup));
    for (int i = 0; i < 5; ++i) JAGE_CHECK(five.add_stylesheet(sheet, "again"));
    JAGE_CHECK(five.load_markup(markup));
    for (ui::Document* d : {&none, &once, &five}) { d->set_size(100, 100); JAGE_CHECK(d->update()); }
    JAGE_CHECK(five.stylesheets().size() == 2 && differing_elements(five) == 0);
    const ui::ComputedStyle& a = once.find("l")->style();
    const ui::ComputedStyle& b = five.find("l")->style();
    JAGE_CHECK(a.width == b.width && a.height == b.height && a.padding[0] == b.padding[0] && b.height == ui::Length::px(7));
    const std::uint64_t base = none.last_style().selectors, one = once.last_style().selectors, all = five.last_style().selectors;
    std::printf("    selectors tried: the default sheet alone %llu, one copy %llu, five attachments %llu\n", static_cast<unsigned long long>(base), static_cast<unsigned long long>(one), static_cast<unsigned long long>(all));
    JAGE_CHECK(one > base && all == one);
}

// Re-attaching the same sheet (same name and content) moves it to the last position, keeps one copy and rebuilds the rule index although the sheet count stays unchanged.
JAGE_TEST(cascade, reattaching_a_sheet_moves_it_to_the_last_position_and_rebuilds_the_index) {
    const std::string shared = ":root { --c: #111111; } @media (size: compact) { :root { --m: #aa0000; } } .a { color: #111111; } .v { color: var(--c); } .mv { color: var(--m); }";
    const std::string theme = ":root { --c: #222222; } @media (size: compact) { :root { --m: #00aa00; } } .a { color: #222222; }";
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(shared, "shared") && doc.add_stylesheet(theme, "theme"));
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="a" class="a"/><Label name="v" class="v"/><Label name="mv" class="mv"/></UI>)"));
    doc.set_size(400, 300);
    JAGE_CHECK(doc.update() && doc.stylesheets().size() == 3);
    JAGE_CHECK(ui::color_text(doc.find("a")->style().color) == "#222222" && ui::color_text(doc.find("v")->style().color) == "#222222" && ui::color_text(doc.find("mv")->style().color) == "#00aa00");
    JAGE_CHECK(doc.add_stylesheet(shared, "shared"));
    JAGE_CHECK(doc.stylesheets().size() == 3 && doc.stylesheets()[1].name() == "theme" && doc.stylesheets()[2].name() == "shared");
    JAGE_CHECK(doc.update() && differing_elements(doc) == 0);
    JAGE_CHECK(ui::color_text(doc.find("a")->style().color) == "#111111" && ui::color_text(doc.find("v")->style().color) == "#111111" && ui::color_text(doc.find("mv")->style().color) == "#aa0000");
    std::vector<ui::StyleMatch> m;
    doc.match_rules(*doc.find("a"), m);
    std::size_t project = 0;
    for (const ui::StyleMatch& x : m) project += x.sheet != 0 ? 1 : 0;
    JAGE_CHECK(project == 2 && m.back().sheet == 2 && m[m.size() - 2].sheet == 1);
    // Same name with different content stays a separate sheet; moving via the parsed Stylesheet overload also keeps one copy at the end.
    JAGE_CHECK(doc.add_stylesheet(".a { height: 9px; }", "shared"));
    JAGE_CHECK(doc.stylesheets().size() == 4);
    ui::Stylesheet parsed;
    std::vector<ui::StyleIssue> issues;
    JAGE_CHECK(parsed.parse(theme, issues, "theme"));
    doc.add_stylesheet(std::move(parsed));
    JAGE_CHECK(doc.stylesheets().size() == 4 && doc.stylesheets().back().name() == "theme");
    JAGE_CHECK(doc.update() && differing_elements(doc) == 0 && ui::color_text(doc.find("a")->style().color) == "#222222" && doc.find("a")->style().height == ui::Length::px(9));
}

// The cascade's counters go to the profiler with the update that styled; `jage ui profile` prints them.
JAGE_TEST(profile, the_cascade_counters_reach_the_profiler) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".a { width: 5px; } .a:hover { width: 6px; }", "sheet"));
    JAGE_CHECK(doc.load_markup(R"(<UI><Label class="a"/><Button class="a" style="height: 3px"/></UI>)"));
    doc.set_size(100, 100);
    jage::core::reset();
    JAGE_CHECK(doc.update());
    const ui::StyleStats stats = doc.last_style();
    JAGE_CHECK(stats.elements == 3 && stats.rules >= 2 && stats.declarations >= 3 && stats.selectors >= stats.rules);
    std::int64_t elements = -1, selectors = -1, rules = -1, declarations = -1, name_lookups = -1, var_resolutions = -1, style_copies = -1;
    for (const auto profile_snapshot = jage::core::capture(); const jage::core::CounterSample& c : profile_snapshot.counters) {
        if (c.name == "ui.style_elements") elements = c.value;
        if (c.name == "ui.style_selectors") selectors = c.value;
        if (c.name == "ui.style_rules") rules = c.value;
        if (c.name == "ui.style_declarations") declarations = c.value;
        if (c.name == "ui.style_name_lookups") name_lookups = c.value;
        if (c.name == "ui.style_var_resolutions") var_resolutions = c.value;
        if (c.name == "ui.style_copies") style_copies = c.value;
    }
    JAGE_CHECK(elements == 3 && selectors == static_cast<std::int64_t>(stats.selectors) && rules == static_cast<std::int64_t>(stats.rules) && declarations == static_cast<std::int64_t>(stats.declarations));
    JAGE_CHECK(name_lookups == 0 && var_resolutions == static_cast<std::int64_t>(stats.var_resolutions) && style_copies == 0);
    const jage::core::Command* ui_command = jage::core::find_command("ui");
    JAGE_CHECK(ui_command != nullptr);
    const std::string fixture = std::string(JAGE_UI_FIXTURES) + "/layout.uxml";
    const std::string_view args[] = {"profile", fixture, "--frames", "2"};
    JAGE_CHECK(ui_command != nullptr && ui_command->fn(args) == 0);
}

// Acceptance of manual 13, "Cascade order and the rule index": a generated document of a game's size (2,600 elements, 763 selectors across 6 sheets after deduplicating the fourth sheet's 5 attachments). Counts in the
// push gate; the cascade's time by processor name, on the machines measured.
JAGE_TEST(first_update, a_game_sized_document_tries_few_selectors_and_matches_the_plain_loop) {
    ui::Document doc;
    build_fixture(doc);
    {
        // Pin the sequenced Lcg{1412} fixture digest so any ABI evaluation-order drift fails immediately.
        constexpr std::uint64_t kExpectedFixtureDigest = 0x1fd18764ea29925dull;
        Lcg h_rng{1412};
        std::uint64_t digest = 0;
        for (const std::string& sheet : fixture_sheets(h_rng)) digest = jage::core::hash_combine(digest, jage::core::fnv1a64(sheet));
        digest = jage::core::hash_combine(digest, h_rng.s);
        std::printf("    fixture sheets digest: 0x%016llx\n", static_cast<unsigned long long>(digest));
        JAGE_CHECK(digest == kExpectedFixtureDigest);
    }
    std::size_t rules = 0, selectors = 0, by_class = 0, by_type = 0, by_name = 0, rest = 0, combinator = 0, pseudo = 0, class_sum = 0;
    for (const ui::Stylesheet& sheet : doc.stylesheets()) {
        for (const ui::Rule& r : sheet.rules()) {
            ++rules;
            for (const ui::Selector& sel : r.selectors) {
                const ui::SimpleSelector& last = sel.parts.back();
                ++selectors;
                if (!last.name.empty()) ++by_name; else if (!last.classes.empty()) ++by_class; else if (!last.type.empty()) ++by_type; else ++rest;
                combinator += sel.parts.size() > 1 ? 1 : 0;
                pseudo += last.pseudo != 0 ? 1 : 0;
            }
        }
    }
    std::size_t elements = 0;
    doc.root().visit([&](ui::Element& e) { ++elements; class_sum += e.classes().size(); });
    std::printf("    fixture: %zu rules, %zu selectors in %zu sheets (rightmost a class %zu, a type %zu, a name %zu, other %zu; with a combinator %zu, a pseudo-class rightmost %zu), %zu elements, %.2f classes an element\n",
                rules, selectors, doc.stylesheets().size(), by_class, by_type, by_name, rest, combinator, pseudo, elements, static_cast<double>(class_sum) / static_cast<double>(elements));
    JAGE_CHECK(elements == kElements && doc.stylesheets().size() == 6 && selectors >= 810 && selectors <= 870 && doc.issues().empty());
    JAGE_CHECK(doc.update() && doc.issues().empty());
    const ui::StyleStats first = doc.last_style();
    std::printf("    first update: %llu elements styled, %llu selectors tried (%.1f an element), %llu rules matched, %llu declarations applied\n", static_cast<unsigned long long>(first.elements),
                static_cast<unsigned long long>(first.selectors), static_cast<double>(first.selectors) / static_cast<double>(first.elements), static_cast<unsigned long long>(first.rules), static_cast<unsigned long long>(first.declarations));
    JAGE_CHECK(first.elements == kElements);
    std::printf("    declaration stats: %llu name lookups, %llu var() resolutions, %llu style copies\n",
                static_cast<unsigned long long>(first.name_lookups), static_cast<unsigned long long>(first.var_resolutions), static_cast<unsigned long long>(first.style_copies));
    JAGE_CHECK(first.name_lookups == 0 && first.var_resolutions > 0 && first.var_resolutions < first.declarations && first.style_copies == 0);
    std::size_t kept = 0;
    doc.root().visit([&](ui::Element& e) { kept += sizeof(e.style_matches()) + e.style_matches().capacity() * sizeof(ui::StyleMatch); });
    std::printf("    the matches each element keeps for its next style: %zu bytes\n", kept);
    JAGE_CHECK(differing_elements(doc) == 0);
    // 12.2 an element measured, 763 without the index (15.8 before stylesheet deduplication)
    JAGE_CHECK(first.selectors <= 16 * first.elements);
    // the fourth sheet attached five times tries the same number of selectors as attached once
    ui::Document single;
    build_fixture(single, 0);
    (void)single.update();
    std::printf("    without the four extra attachments of the fourth sheet: %llu selectors tried\n", static_cast<unsigned long long>(single.last_style().selectors));
    JAGE_CHECK(single.last_style().selectors == first.selectors);
    // nothing changed: nothing restyled
    (void)doc.update(0.016f);
    JAGE_CHECK(doc.last_style().elements == 0 && doc.last_style().selectors == 0);
    // one class on a parent of 18 elements restyles those 18
    ui::Element* parent = nullptr;
    doc.root().visit([&](ui::Element& e) { if (parent == nullptr && subtree_size(e) == 18) parent = &e; });
    JAGE_CHECK(parent != nullptr);
    if (parent == nullptr) return;
    parent->add_class("c-toggled");
    (void)doc.update(0.016f);
    const ui::StyleStats toggled = doc.last_style();
    std::printf("    a class no rule names on a parent of 18 elements: %llu elements styled, %llu selectors tried\n", static_cast<unsigned long long>(toggled.elements), static_cast<unsigned long long>(toggled.selectors));
    JAGE_CHECK(toggled.elements == 0 && toggled.selectors == 0);  // 18 and 296 before manual 13's restyle set, 22,644 tries without the index
    // a sheet added: the index is rebuilt and its rule matches at the next update
    ui::Element* target = nullptr;
    doc.root().visit([&](ui::Element& e) { if (target == nullptr && e.type() == "VisualElement" && !e.classes().empty()) target = &e; });
    JAGE_CHECK(target != nullptr);
    if (target == nullptr) return;
    JAGE_CHECK(doc.add_stylesheet("VisualElement." + target->classes().front() + " { width: 7px; }", "added"));
    JAGE_CHECK(doc.update(0.016f) && target != nullptr && target->style().width == ui::Length::px(7) && differing_elements(doc) == 0);
    // the @media blocks for a compact panel turn on
    doc.set_size(500, 1080);
    const ui::Element* media = doc.root().children()[doc.root().child_count() - 2]->child(2);
    JAGE_CHECK(doc.update(0.016f) && media != nullptr && media->style().width == ui::Length::px(5) && differing_elements(doc) == 0);
    // a pointer entering an element hovers its ancestors up to the root: the elements whose rules or inherited values change are styled
    doc.set_size(1920, 1080);
    (void)doc.update(0.016f);
    const ui::Element* leaf = nullptr;
    doc.root().visit([&](ui::Element& e) { if (leaf == nullptr && e.children().empty() && e.type() == "VisualElement" && e.box().world.width > 2 && e.box().world.height > 2) leaf = &e; });
    JAGE_CHECK(leaf != nullptr);
    if (leaf == nullptr) return;
    jage::core::reset();
    doc.pointer_move(ui::PointerEvent{leaf->box().world.x + 1, leaf->box().world.y + 1});
    JAGE_CHECK(doc.hovered() != nullptr && doc.update(0.016f));
    double hover_ms = 0;
    for (const auto profile_snapshot = jage::core::capture(); const jage::core::Zone& z : profile_snapshot.zones) if (z.name == "ui.style") hover_ms += static_cast<double>(z.end - z.start) / 1e6;
    const ui::StyleStats hover = doc.last_style();
    std::printf("    a pointer entering an element: %llu elements styled, %llu selectors tried, cascade %.3f ms\n", static_cast<unsigned long long>(hover.elements), static_cast<unsigned long long>(hover.selectors), hover_ms);
    JAGE_CHECK(hover.elements <= kHoverBound && hover.selectors <= 24 * hover.elements && differing_elements(doc) == 0);
    // the index's build: its first use on a fresh document, less a second use; the bytes it allocates, vector growth included
    for (int round = 0; round < 3; ++round) {
        ui::Document fresh;
        build_fixture(fresh);
        std::vector<ui::StyleMatch> out;
        out.reserve(64);
        jage::test_alloc::start();
        const auto b0 = std::chrono::steady_clock::now();
        fresh.match_rules(fresh.root(), out);
        const auto b1 = std::chrono::steady_clock::now();
        const jage::test_alloc::Allocations built = jage::test_alloc::stop();
        fresh.match_rules(fresh.root(), out);
        const auto b2 = std::chrono::steady_clock::now();
        std::printf("    the rule index of %zu selectors: built in %.3f ms (a later lookup %.3f ms), %llu bytes in %llu allocations%s\n", selectors, std::chrono::duration<double, std::milli>(b1 - b0).count(),
                    std::chrono::duration<double, std::milli>(b2 - b1).count(), static_cast<unsigned long long>(built.thread_bytes), static_cast<unsigned long long>(built.thread_count), jage::test_alloc::counts() ? "" : " (allocations not counted here)");
    }
    // the cascade of the first update, the least of three rounds on a fresh document each
    const std::string cpu = jage::platform::processor_name();
    const double machine = cpu == "Apple M5 Pro" ? kFirstStyleM5Pro : cpu == "Apple M1 Max" ? kFirstStyleM1Max : 0.0;
    std::vector<double> rounds;
    const auto measure = [&] {
        rounds.clear();
        for (int round = 0; round < 3; ++round) {
            ui::Document fresh;
            build_fixture(fresh);
            jage::core::reset();
            (void)fresh.update();
            double style_ms = 0, layout_ms = 0;
            for (const auto profile_snapshot = jage::core::capture(); const jage::core::Zone& z : profile_snapshot.zones) {
                if (z.name == "ui.style") style_ms += static_cast<double>(z.end - z.start) / 1e6;
                if (z.name == "ui.layout") layout_ms += static_cast<double>(z.end - z.start) / 1e6;
            }
            std::printf("    round %d: cascade %.3f ms, layout %.3f ms\n", round + 1, style_ms, layout_ms);
            rounds.push_back(style_ms);
        }
        return *std::min_element(rounds.begin(), rounds.end());
    };
    if (machine > 0) jage::test::timing_bound("ui.first_update cascade", jage::test::Bound::AtMost, machine, "ms (the least of three rounds)", measure);
    else (void)measure();
    if (machine > 0) std::printf("    %s: the least of three rounds of the first cascade %.3f ms (its bound %.2f ms)\n", cpu.c_str(), *std::min_element(rounds.begin(), rounds.end()), machine);
    else std::printf("    the least of three rounds of the first cascade %.3f ms: no budget on %s\n", *std::min_element(rounds.begin(), rounds.end()), cpu.c_str());
    // a pointer entering the same element, the least of three rounds on a fresh document each
    const double hover_machine = cpu == "Apple M5 Pro" ? kHoverStyleM5Pro : cpu == "Apple M1 Max" ? kHoverStyleM1Max : 0.0;
    std::vector<double> hovers;
    const auto measure_hover = [&] {
        hovers.clear();
        for (int round = 0; round < 3; ++round) {
            ui::Document fresh;
            build_fixture(fresh);
            (void)fresh.update(0.016f);
            const ui::Element* target = nullptr;
            fresh.root().visit([&](ui::Element& e) { if (target == nullptr && e.children().empty() && e.type() == "VisualElement" && e.box().world.width > 2 && e.box().world.height > 2) target = &e; });
            if (target == nullptr) return 0.0;
            fresh.pointer_move(ui::PointerEvent{target->box().world.x + 1, target->box().world.y + 1});
            jage::core::reset();
            (void)fresh.update(0.016f);
            double style_ms = 0;
            for (const auto profile_snapshot = jage::core::capture(); const jage::core::Zone& z : profile_snapshot.zones) if (z.name == "ui.style") style_ms += static_cast<double>(z.end - z.start) / 1e6;
            std::printf("    round %d: a pointer entering an element, cascade %.4f ms for %llu elements\n", round + 1, style_ms, static_cast<unsigned long long>(fresh.last_style().elements));
            hovers.push_back(style_ms);
        }
        return *std::min_element(hovers.begin(), hovers.end());
    };
    if (hover_machine > 0) jage::test::timing_bound("ui.first_update hover", jage::test::Bound::AtMost, hover_machine, "ms (the least of three rounds)", measure_hover);
    else std::printf("    the least of three rounds of a pointer entering %.3f ms: no budget on %s\n", measure_hover(), cpu.c_str());
    // applying all matched declarations and style copies with cached matches (0 selector tries): least of three rounds
    const double apply_machine = cpu == "Apple M5 Pro" ? kApplyStyleM5Pro : cpu == "Apple M1 Max" ? kApplyStyleM1Max : 0.0;
    std::vector<double> applies;
    const auto measure_apply = [&] {
        applies.clear();
        for (int round = 0; round < 3; ++round) {
            ui::Document fresh;
            build_fixture(fresh);
            (void)fresh.update(0.016f);
            fresh.root().set_inline_property("letter-spacing", "1px");
            jage::core::reset();
            (void)fresh.update(0.016f);
            double style_ms = 0;
            for (const auto profile_snapshot = jage::core::capture(); const jage::core::Zone& z : profile_snapshot.zones) if (z.name == "ui.style") style_ms += static_cast<double>(z.end - z.start) / 1e6;
            const ui::StyleStats st = fresh.last_style();
            JAGE_CHECK(st.elements == kElements && st.selectors == 0 && st.name_lookups == 0 && st.style_copies == 0);
            std::printf("    round %d: apply+copies %.3f ms (%llu decls, %llu var() resolutions, %llu name lookups, %llu copies)\n",
                        round + 1, style_ms, static_cast<unsigned long long>(st.declarations), static_cast<unsigned long long>(st.var_resolutions),
                        static_cast<unsigned long long>(st.name_lookups), static_cast<unsigned long long>(st.style_copies));
            applies.push_back(style_ms);
        }
        return *std::min_element(applies.begin(), applies.end());
    };
    if (apply_machine > 0) jage::test::timing_bound("ui.first_update apply+copies", jage::test::Bound::AtMost, apply_machine, "ms (the least of three rounds)", measure_apply);
    else std::printf("    the least of three rounds of apply+copies %.3f ms: no budget on %s\n", measure_apply(), cpu.c_str());
}

namespace {

// Manual 13, "What a change restyles": a document and its twin built alike and changed alike; the twin restyles everything
// before every update, so after each update every element of the first must equal its twin.
struct Twin {
    ui::Document a, b;
    Twin() { build_fixture(a); build_fixture(b); (void)a.update(0.016f); (void)b.update(0.016f); }
    template <typename F> void change(F&& f) { f(a); f(b); }
    ui::StyleStats update() { (void)a.update(0.016f); const ui::StyleStats s = a.last_style(); b.restyle_all(); (void)b.update(0.016f); return s; }
};

std::vector<ui::Element*> elements_of(ui::Document& doc) { std::vector<ui::Element*> out; doc.root().visit([&](ui::Element& e) { out.push_back(&e); }); return out; }

// A rule by its place in its document's sheets: the two documents' rules are different objects.
std::size_t rule_place(ui::Document& doc, const ui::StyleMatch& m) {
    const ui::Stylesheet& sheet = doc.stylesheets()[m.sheet];
    const ui::Rule* r = m.rule;
    if (!sheet.scopes().empty() && r >= sheet.scopes().data() && r < sheet.scopes().data() + sheet.scopes().size()) return static_cast<std::size_t>(r - sheet.scopes().data());
    return 100000 + static_cast<std::size_t>(r - sheet.rules().data());
}

#define JAGE_STYLE_FIELD(f) if (!(a.f == b.f)) return #f;
#define JAGE_STYLE_ARRAY(f) if (!std::equal(std::begin(a.f), std::end(a.f), std::begin(b.f))) return #f;
const char* first_difference(const ui::ComputedStyle& a, const ui::ComputedStyle& b) {
    JAGE_STYLE_FIELD(display) JAGE_STYLE_FIELD(position) JAGE_STYLE_FIELD(width) JAGE_STYLE_FIELD(height) JAGE_STYLE_FIELD(left) JAGE_STYLE_FIELD(top)
    JAGE_STYLE_ARRAY(margin) JAGE_STYLE_ARRAY(padding) JAGE_STYLE_ARRAY(border_width) JAGE_STYLE_ARRAY(border_radius) JAGE_STYLE_ARRAY(border_color)
    JAGE_STYLE_FIELD(flex_direction) JAGE_STYLE_FIELD(flex_grow) JAGE_STYLE_FIELD(justify_content) JAGE_STYLE_FIELD(align_items) JAGE_STYLE_FIELD(background_color)
    JAGE_STYLE_FIELD(opacity) JAGE_STYLE_FIELD(visibility) JAGE_STYLE_FIELD(color) JAGE_STYLE_FIELD(font_size) JAGE_STYLE_FIELD(font_family) JAGE_STYLE_FIELD(language)
    JAGE_STYLE_FIELD(direction) JAGE_STYLE_FIELD(cursor) JAGE_STYLE_FIELD(transitions)
    const bool av = a.variables != nullptr && !a.variables->empty(), bv = b.variables != nullptr && !b.variables->empty();
    if (av != bv || (av && *a.variables != *b.variables)) return "variables";
    ui::ComputedStyle x = a, y = b;
    x.variables = y.variables = nullptr;
    return x == y ? nullptr : "another field";
}
#undef JAGE_STYLE_FIELD
#undef JAGE_STYLE_ARRAY

// Every element's target style and matched rules against the twin's; the first difference is printed with the step and the change.
bool equals_full_restyle(Twin& t, std::string_view change = {}, int step = -1) {
    const std::vector<ui::Element*> ea = elements_of(t.a), eb = elements_of(t.b);
    if (ea.size() != eb.size()) { std::printf("    step %d (%.*s): %zu elements, the twin %zu\n", step, static_cast<int>(change.size()), change.data(), ea.size(), eb.size()); return false; }
    std::vector<ui::StyleMatch> ma, mb;
    for (std::size_t i = 0; i < ea.size(); ++i) {
        const char* target = first_difference(ea[i]->target_style, eb[i]->target_style);
        const char* shown = first_difference(ea[i]->style(), eb[i]->style());
        const char* field = target != nullptr ? target : shown;
        const std::vector<ui::StyleMatch>& ca = ea[i]->style_matches();
        t.b.match_rules(*eb[i], mb);
        bool rules = ca.size() == mb.size();
        for (std::size_t k = 0; rules && k < ca.size(); ++k) rules = rule_place(t.a, ca[k]) == rule_place(t.b, mb[k]) && ca[k].sheet == mb[k].sheet && ca[k].specificity == mb[k].specificity;
        if (field == nullptr && rules) continue;
        std::string classes;
        for (const std::string& c : ea[i]->classes()) classes += "." + c;
        std::printf("    step %d (%.*s): element %zu %s#%s%s differs from the full restyle in %s%s\n", step, static_cast<int>(change.size()), change.data(), i, std::string(ea[i]->type()).c_str(), ea[i]->name().c_str(), classes.c_str(), field != nullptr ? field : "its matched rules", target == nullptr && shown != nullptr ? " on screen" : "");
        return false;
    }
    return true;
}

ui::Element& row_of(ui::Document& doc, std::size_t r) { return *doc.root().children().back()->child(r); }
void point_at(ui::Document& doc, const ui::Element& e) { doc.pointer_move(ui::PointerEvent{e.box().world.x + 1, e.box().world.y + 1}); }

}  // namespace

// Acceptance of manual 13, "What a change restyles": counts on the generated document, every element against its full restyle.
JAGE_TEST(first_update, a_pointer_moving_between_rows_restyles_only_the_net_hover_change) {
    Twin t;
    t.change([](ui::Document& d) { point_at(d, *row_of(d, 1).child(0)->child(0)); });
    (void)t.update();
    JAGE_CHECK(equals_full_restyle(t));
    // row 1 to row 2: per row the row, its .cell and .label (hovered), the .ink cell and its .label (by .row:hover > .cell and
    // .row:hover .label), the .box (inherits the row's colour) and its .reader (reads --x); not .plain (only the variables pass by)
    t.change([](ui::Document& d) { point_at(d, *row_of(d, 2).child(0)->child(0)); });
    const ui::StyleStats moved = t.update();
    std::printf("    the pointer from row 1 to row 2: %llu elements styled, %llu selectors tried (2,600 elements before)\n", static_cast<unsigned long long>(moved.elements), static_cast<unsigned long long>(moved.selectors));
    JAGE_CHECK(moved.elements == 14 && moved.elements <= kHoverBound);
    JAGE_CHECK(t.a.root().has_pseudo(ui::Pseudo::Hover) && t.a.root().children().back()->has_pseudo(ui::Pseudo::Hover) && !row_of(t.a, 1).has_pseudo(ui::Pseudo::Hover));
    JAGE_CHECK(equals_full_restyle(t));
}

JAGE_TEST(first_update, a_hover_rule_on_an_ancestor_part_reaches_the_labels) {
    Twin t;
    t.change([](ui::Document& d) { point_at(d, *row_of(d, 1).child(0)->child(0)); });
    (void)t.update();
    t.change([](ui::Document& d) { point_at(d, *row_of(d, 2).child(0)->child(0)); });
    const ui::StyleStats moved = t.update();
    ui::Element& ink2 = *row_of(t.a, 2).child(1);
    ui::Element& ink1 = *row_of(t.a, 1).child(1);
    std::printf("    .row:hover > .cell and .row:hover .label: %llu elements styled\n", static_cast<unsigned long long>(moved.elements));
    JAGE_CHECK(ink2.target_style.height == ui::Length::px(21) && ink2.child(0)->target_style.width == ui::Length::px(11));
    JAGE_CHECK(ink1.target_style.height == ui::Length::px(20) && ink1.child(0)->target_style.width == ui::Length::px(10));
    JAGE_CHECK(moved.elements == 14 && equals_full_restyle(t));
}

JAGE_TEST(first_update, an_inherited_colour_under_hover_restyles_its_inheritors_and_stops_at_an_override) {
    Twin t;
    t.change([](ui::Document& d) { point_at(d, *row_of(d, 1).child(0)->child(0)); });
    (void)t.update();
    // row 1 to row 0: seven each, and row 0's chain of 12 that inherits its colour; the .ink cell keeps its own colour, so its .plain is not styled
    t.change([](ui::Document& d) { point_at(d, *row_of(d, 0).child(0)->child(0)); });
    const ui::StyleStats moved = t.update();
    std::printf("    the pointer from row 1 to row 0 with its chain of 12: %llu elements styled (2,600 before)\n", static_cast<unsigned long long>(moved.elements));
    ui::Element& row0 = row_of(t.a, 0);
    const ui::Element* last = &row0;
    while (last->child_count() > 0 && last->children().back()->has_class("link")) last = last->children().back().get();
    ui::Color hover_ink;
    JAGE_CHECK(ui::parse_color("#a0b0c0", hover_ink) && last != &row0 && last->target_style.color == hover_ink);
    JAGE_CHECK(!(row0.child(1)->child(1)->target_style.color == hover_ink));
    JAGE_CHECK(moved.elements == 7 + 7 + 12 && equals_full_restyle(t));
}

JAGE_TEST(first_update, a_variable_under_hover_restyles_its_readers_only) {
    Twin t;
    t.change([](ui::Document& d) { point_at(d, *row_of(d, 1).child(0)->child(0)); });
    (void)t.update();
    t.change([](ui::Document& d) { point_at(d, *row_of(d, 2).child(0)->child(0)); });
    const ui::StyleStats moved = t.update();
    ui::Element& row2 = row_of(t.a, 2);
    ui::Color red;
    JAGE_CHECK(ui::parse_color("#ff0000", red) && row2.child(2)->child(0)->target_style.background_color == red);
    // .plain is not styled, yet it carries the row's --x to what it holds
    const auto& vars = row2.child(1)->child(1)->target_style.variables;
    JAGE_CHECK(vars != nullptr && vars->count("--x") == 1);
    JAGE_CHECK(moved.elements == 14 && equals_full_restyle(t));
}

JAGE_TEST(first_update, inherited_fields_keep_equal_variable_scopes_and_report_changed_ones) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(":root { --ink: #123456; } .local { --alias: var(--ink); } Label { color: var(--alias); }"));
    ui::Element& local = doc.root().add(ui::make_element("VisualElement"));
    local.add_class("local");
    ui::Element& label = local.add(ui::make_element("Label"));
    int calls = 0;
    label.on_custom_style_resolved = [&](ui::Element&, const ui::CustomStyle&) { ++calls; };
    JAGE_CHECK(doc.update() && calls == 1 && ui::color_text(label.style().color) == "#123456");
    const auto root_scope = doc.root().target_style.variables;
    const auto local_scope = local.target_style.variables;
    doc.root().set_inline_property("letter-spacing", "1px");
    JAGE_CHECK(doc.update() && doc.last_style().elements == 3 && doc.last_style().selectors == 0);
    JAGE_CHECK(doc.root().target_style.variables == root_scope && local.target_style.variables == local_scope);
    JAGE_CHECK(label.target_style.variables == local_scope && label.style().letter_spacing == 1 && calls == 1);
    doc.root().set_inline_style("--ink: #abcdef; letter-spacing: 2px");
    JAGE_CHECK(doc.update() && calls == 2 && label.style().letter_spacing == 2);
    JAGE_CHECK(label.target_style.variables == local.target_style.variables && label.target_style.variables != local_scope);
    JAGE_CHECK(ui::color_text(label.style().color) == "#abcdef");
}

JAGE_TEST(first_update, cached_matches_apply_the_same_styles_as_independent_substitutions) {
    Twin t;
    // A style hook keeps the twin on the scratch path and resolves every expression separately.
    t.b.adjust_style = [](const ui::Element&, ui::ComputedStyle&) {};
    t.change([](ui::Document& d) { d.root().set_inline_property("letter-spacing", "1px"); });
    const ui::StyleStats applied = t.update();
    JAGE_CHECK(applied.elements == kElements && applied.selectors == 0 && applied.style_copies == 0);
    JAGE_CHECK(applied.declarations == t.b.last_style().declarations && applied.var_resolutions == t.b.last_style().var_resolutions);
    JAGE_CHECK(equals_full_restyle(t, "letter-spacing"));
    t.change([](ui::Document& d) {
        d.root().set_inline_style("--g0: #102030; --jage-ui-text: #405060; letter-spacing: 2px");
        d.root().child(0)->set_inline_style("--g0: #708090; --jage-ui-text: #a0b0c0");
    });
    (void)t.update();
    JAGE_CHECK(equals_full_restyle(t, "root and local variables"));
}

JAGE_TEST(first_update, press_focus_checked_and_disabled_restyle_what_their_rules_reach) {
    Twin t;
    t.change([](ui::Document& d) { row_of(d, 3).add(ui::make_element("Toggle")); });
    (void)t.update();
    struct Case { const char* what; ui::Pseudo pseudo; bool toggle; std::uint64_t want, before; };
    const Case cases[] = {
        {"press on a row", ui::Pseudo::Active, false, 1, 11}, {"focus on a row", ui::Pseudo::Focus, false, 1, 11}, {"checked on a row", ui::Pseudo::Checked, false, 1, 11},
        {"disabled on a row", ui::Pseudo::Disabled, false, 1, 11}, {"checked on a Toggle", ui::Pseudo::Checked, true, 2, 3}, {"focus on a Toggle", ui::Pseudo::Focus, true, 2, 3},
    };
    for (const Case& c : cases) {
        t.change([&](ui::Document& d) { ui::Element& row = row_of(d, 3); ui::Element& e = c.toggle ? *row.children().back() : row; e.set_pseudo(c.pseudo, true); });
        const ui::StyleStats on = t.update();
        const bool same_on = equals_full_restyle(t, c.what);
        t.change([&](ui::Document& d) { ui::Element& row = row_of(d, 3); ui::Element& e = c.toggle ? *row.children().back() : row; e.set_pseudo(c.pseudo, false); });
        const ui::StyleStats off = t.update();
        std::printf("    %s: %llu elements styled, off again %llu (%llu before)\n", c.what, static_cast<unsigned long long>(on.elements), static_cast<unsigned long long>(off.elements), static_cast<unsigned long long>(c.before));
        JAGE_CHECK(on.elements == c.want && off.elements == c.want && same_on && equals_full_restyle(t, c.what));
    }
}

JAGE_TEST(first_update, a_class_change_restyles_what_its_rules_reach) {
    Twin t;
    // no rule names it: nothing; .ink on a row: the row and its children that inherit the new colour (.cell and its .label, the .ink cell, the .box)
    t.change([](ui::Document& d) { row_of(d, 1).add_class("x-none"); });
    const ui::StyleStats none = t.update();
    t.change([](ui::Document& d) { row_of(d, 1).add_class("ink"); });
    const ui::StyleStats ink = t.update();
    const bool same_ink = equals_full_restyle(t, "ink");
    // .c3 > * reaches the row's three children; c3 names no rule of its own here
    t.change([](ui::Document& d) { row_of(d, 2).add_class("c3"); });
    const ui::StyleStats c3 = t.update();
    const bool same_c3 = equals_full_restyle(t, "c3");
    t.change([](ui::Document& d) { row_of(d, 2).remove_class("c3"); row_of(d, 1).set_attribute("class", "row"); });
    const ui::StyleStats back = t.update();
    std::printf("    a class no rule names: %llu; .ink on a row: %llu; .c3 on a row: %llu (%llu selectors); both taken back: %llu (8 each before)\n", static_cast<unsigned long long>(none.elements),
                static_cast<unsigned long long>(ink.elements), static_cast<unsigned long long>(c3.elements), static_cast<unsigned long long>(c3.selectors), static_cast<unsigned long long>(back.elements));
    JAGE_CHECK(none.elements == 0 && ink.elements == 5 && same_ink && c3.elements == 4 && same_c3 && back.elements == 9 && equals_full_restyle(t, "back"));
}

JAGE_TEST(first_update, an_inline_layout_write_styles_one_element) {
    Twin t;
    std::size_t index = 0;
    {
        const std::vector<ui::Element*> all = elements_of(t.a);
        for (std::size_t i = 0; i < all.size() && index == 0; ++i) if (subtree_size(*all[i]) == 9) index = i;
    }
    JAGE_CHECK(index != 0);
    if (index == 0) return;
    const char* writes[][2] = {{"left", "13px"}, {"top", "7px"}, {"width", "33px"}, {"display", "none"}, {"display", "flex"}};
    for (const auto& w : writes) {
        t.change([&](ui::Document& d) { elements_of(d)[index]->set_inline_property(w[0], w[1]); });
        const ui::StyleStats s = t.update();
        std::printf("    inline %s: %s on a parent of 9 elements: %llu elements styled, %llu selectors tried (9 before)\n", w[0], w[1], static_cast<unsigned long long>(s.elements), static_cast<unsigned long long>(s.selectors));
        JAGE_CHECK(s.elements == 1 && s.selectors == 0 && equals_full_restyle(t, w[0]));
    }
    // an inherited property: the element and, below it, each element whose parent's colour changed
    std::vector<ui::Color> before;
    t.a.root().visit([&](ui::Element& e) { before.push_back(e.target_style.color); });
    t.change([&](ui::Document& d) { elements_of(d)[index]->set_inline_property("color", "#0a0b0c"); });
    const ui::StyleStats colour = t.update();
    const std::vector<ui::Element*> all = elements_of(t.a);
    std::vector<std::uint8_t> reached(all.size(), 0);
    reached[index] = 1;
    std::uint64_t want = 1;
    for (std::size_t i = index + 1; i < index + 9; ++i) {
        std::size_t p = index;
        for (std::size_t k = index; k < i; ++k) if (all[k] == all[i]->parent()) p = k;
        if (reached[p] != 0 && !(before[p] == all[p]->target_style.color)) { reached[i] = 1; ++want; }
    }
    std::printf("    inline color on it: %llu elements styled, %llu by the inheritance rule (9 before)\n", static_cast<unsigned long long>(colour.elements), static_cast<unsigned long long>(want));
    JAGE_CHECK(colour.elements == want && equals_full_restyle(t, "color"));
}

JAGE_TEST(first_update, a_hidden_parent_shown_again_styles_as_a_full_restyle) {
    Twin t;
    t.change([](ui::Document& d) { row_of(d, 1).set_inline_property("display", "none"); });
    (void)t.update();
    t.change([](ui::Document& d) { row_of(d, 1).child(0)->add_class("ink"); row_of(d, 1).child(2)->child(0)->set_inline_property("--x", "#00ff00"); });
    (void)t.update();
    const bool hidden = equals_full_restyle(t, "hidden");
    t.change([](ui::Document& d) { row_of(d, 1).remove_inline_property("display"); });
    const ui::StyleStats shown = t.update();
    std::printf("    a row shown again after its children changed while hidden: %llu elements styled (8 before)\n", static_cast<unsigned long long>(shown.elements));
    JAGE_CHECK(hidden && shown.elements == 1 && equals_full_restyle(t, "shown"));
}

// Hiding or disabling a hovered, active, or focused element clears its pseudo state and restyles its reach in the same update.
JAGE_TEST(first_update, hiding_or_disabling_a_hovered_active_or_focused_element_restyles_in_the_same_update) {
    const char* sheet =
        ":hover { border-width: 1px; }\n"
        ".box { width: 120px; height: 60px; color: #102030; }\n"
        ".box:hover { background-color: #112233; }\n"
        ".box:hover .tag { color: #ff0000; }\n"
        ".btn { width: 80px; height: 30px; background-color: #444444; border-color: #555555; }\n"
        ".btn:active { background-color: #223344; }\n"
        ".btn:focus { border-color: #334455; }\n"
        ".tag { width: 40px; height: 20px; }\n";
    auto init_doc = [&](ui::Document& d) {
        JAGE_CHECK(d.add_stylesheet(sheet, "inactive"));
        JAGE_CHECK(d.load_markup(R"(<UI><VisualElement name="box" class="box"><Button name="btn" class="btn"/><Label name="tag" class="tag"/></VisualElement></UI>)"));
        d.set_size(200, 100);
        (void)d.update(0.016f);
    };
    auto check_matches_full_restyle = [&](ui::Document& d, const char* label) {
        // Check cached matched rules against fresh match_rules on the post-update state.
        const std::vector<ui::Element*> els = elements_of(d);
        std::vector<ui::StyleMatch> fresh;
        bool ok = true;
        for (std::size_t i = 0; i < els.size(); ++i) {
            const std::vector<ui::StyleMatch>& cached = els[i]->style_matches();
            d.match_rules(*els[i], fresh);
            bool same = cached.size() == fresh.size();
            for (std::size_t k = 0; same && k < cached.size(); ++k) {
                same = cached[k].rule == fresh[k].rule && cached[k].sheet == fresh[k].sheet && cached[k].specificity == fresh[k].specificity;
            }
            if (!same) {
                std::printf("    %s: element %zu %s#%s has %zu cached matches vs %zu fresh\n",
                            label, i, std::string(els[i]->type()).c_str(), els[i]->name().c_str(), cached.size(), fresh.size());
                ok = false;
            }
        }
        // Also compare every element's computed style against a second full restyle of d's post-update state.
        std::vector<ui::ComputedStyle> before_target, before_shown;
        for (ui::Element* e : els) { before_target.push_back(e->target_style); before_shown.push_back(e->style()); }
        d.restyle_all();
        (void)d.update(0.016f);
        for (std::size_t i = 0; i < els.size(); ++i) {
            if (const char* diff = first_difference(before_target[i], els[i]->target_style)) {
                std::printf("    %s: element %zu %s#%s target_style differs after full restyle in %s\n",
                            label, i, std::string(els[i]->type()).c_str(), els[i]->name().c_str(), diff);
                ok = false;
            }
            if (const char* diff = first_difference(before_shown[i], els[i]->style())) {
                std::printf("    %s: element %zu %s#%s style differs after full restyle in %s\n",
                            label, i, std::string(els[i]->type()).c_str(), els[i]->name().c_str(), diff);
                ok = false;
            }
        }
        return ok;
    };
    enum class Deactivate { DisplayNone, VisibilityHidden, Disabled, DisabledPseudo };
    const std::pair<const char*, Deactivate> modes[] = {
        {"display none", Deactivate::DisplayNone},
        {"visibility hidden", Deactivate::VisibilityHidden},
        {"set_enabled(false)", Deactivate::Disabled},
        {"Pseudo::Disabled", Deactivate::DisabledPseudo},
    };
    auto apply_mode = [](ui::Element& btn, Deactivate m) {
        if (m == Deactivate::DisplayNone) btn.set_inline_property("display", "none");
        else if (m == Deactivate::VisibilityHidden) btn.set_inline_property("visibility", "hidden");
        else if (m == Deactivate::Disabled) btn.set_enabled(false);
        else btn.set_pseudo(ui::Pseudo::Disabled, true);
    };
    ui::Color hover_tag, active_bg, focus_border;
    JAGE_CHECK(ui::parse_color("#ff0000", hover_tag) && ui::parse_color("#223344", active_bg) && ui::parse_color("#334455", focus_border));
    for (const auto& [mname, mode] : modes) {
        // 1. Hover reaching ancestor (.box) and document root (#document) + hiding/disabling in the same update.
        {
            ui::Document d;
            init_doc(d);
            ui::Element* btn = d.find("btn");
            ui::Element* tag = d.find("tag");
            JAGE_CHECK(btn != nullptr && tag != nullptr);
            if (btn == nullptr || tag == nullptr) return;
            point_at(d, *btn);
            apply_mode(*btn, mode);
            (void)d.update(0.016f);
            if (mode == Deactivate::DisplayNone || mode == Deactivate::VisibilityHidden) {
                JAGE_CHECK(!d.root().has_pseudo(ui::Pseudo::Hover));
                JAGE_CHECK(d.root().target_style.border_width[0] == 0.0f);
                JAGE_CHECK(!(tag->target_style.color == hover_tag));
            }
            JAGE_CHECK(check_matches_full_restyle(d, (std::string("hover + ") + mname).c_str()));
        }
        // 2. Active (pressed) + hiding/disabling in the same update.
        {
            ui::Document d;
            init_doc(d);
            ui::Element* btn = d.find("btn");
            JAGE_CHECK(btn != nullptr);
            if (btn == nullptr) return;
            const ui::Rect& r = btn->box().world;
            d.pointer_down(ui::PointerEvent{r.x + 1, r.y + 1});
            apply_mode(*btn, mode);
            (void)d.update(0.016f);
            JAGE_CHECK(!btn->has_pseudo(ui::Pseudo::Active));
            JAGE_CHECK(!(btn->target_style.background_color == active_bg));
            JAGE_CHECK(check_matches_full_restyle(d, (std::string("active + ") + mname).c_str()));
        }
        // 3. Focus + hiding/disabling in the same update.
        {
            ui::Document d;
            init_doc(d);
            ui::Element* btn = d.find("btn");
            JAGE_CHECK(btn != nullptr);
            if (btn == nullptr) return;
            d.focus(btn);
            apply_mode(*btn, mode);
            (void)d.update(0.016f);
            JAGE_CHECK(!btn->has_pseudo(ui::Pseudo::Focus));
            JAGE_CHECK(!(btn->target_style.border_color[0] == focus_border));
            JAGE_CHECK(check_matches_full_restyle(d, (std::string("focus + ") + mname).c_str()));
        }
    }
}

// Acceptance: hiding or disabling a hovered or active element during the final geometry round restyles AND lays out in the same update.
JAGE_TEST(first_update, hiding_a_hovered_element_in_final_geometry_round_lays_out_in_the_same_update) {
    static constexpr const char* kMarkup = R"(<VisualElement name="box" class="box"><Button name="btn"/><VisualElement name="nudge"/></VisualElement>)";
    static constexpr const char* kSheet = R"(
.box { width: 100px; height: 40px; flex-direction: row; }
.box:hover { width: 200px; }
#btn { width: 40px; height: 20px; }
#btn:active { width: 80px; }
#nudge { width: 10px; height: 10px; }
)";
    enum class FinalCase { DisplayNoneHover, VisibilityHiddenHover, DisabledActive };
    for (const FinalCase fc : {FinalCase::DisplayNoneHover, FinalCase::VisibilityHiddenHover, FinalCase::DisabledActive}) {
        ui::Document d;
        d.set_size(400, 200);
        JAGE_CHECK(d.load_markup(kMarkup, "final-round.xml") && d.add_stylesheet(kSheet, "final-round.uss"));
        (void)d.update(0.016f);
        ui::Element* box = d.find("box");
        ui::Element* btn = d.find("btn");
        ui::Element* nudge = d.find("nudge");
        JAGE_CHECK(box != nullptr && btn != nullptr && nudge != nullptr);
        if (box == nullptr || btn == nullptr || nudge == nullptr) return;
        const ui::Rect& br = btn->box().world;
        if (fc == FinalCase::DisabledActive) {
            d.pointer_down(ui::PointerEvent{br.x + 1, br.y + 1});
            (void)d.update(0.016f);
            JAGE_CHECK(btn->has_pseudo(ui::Pseudo::Active) && btn->box().world.width == 80.0f);
        } else {
            d.pointer_move(ui::PointerEvent{br.x + 1, br.y + 1});
            (void)d.update(0.016f);
            JAGE_CHECK(box->has_pseudo(ui::Pseudo::Hover) && box->box().world.width == 200.0f);
        }
        int rounds = 0;
        nudge->on_geometry_changed = [&](ui::Element& el, const ui::Rect&, const ui::Rect&) {
            ++rounds;
            if (rounds < ui::Document::kLayoutRounds) {
                el.set_inline_property("width", std::to_string(11 + rounds) + "px");
            } else if (rounds == ui::Document::kLayoutRounds) {
                if (fc == FinalCase::DisplayNoneHover) btn->set_inline_property("display", "none");
                else if (fc == FinalCase::VisibilityHiddenHover) btn->set_inline_property("visibility", "hidden");
                else btn->set_enabled(false);
            }
        };
        nudge->set_inline_property("width", "11px");
        (void)d.update(0.016f);
        if (fc == FinalCase::DisabledActive) {
            std::printf("    final-round set_enabled(false) active: rounds=%d active=%d target_w=%.1f layout_w=%.1f\n",
                        rounds, btn->has_pseudo(ui::Pseudo::Active) ? 1 : 0,
                        static_cast<double>(btn->target_style.width.value), static_cast<double>(btn->box().world.width));
            JAGE_CHECK(rounds == ui::Document::kLayoutRounds && !btn->has_pseudo(ui::Pseudo::Active));
            JAGE_CHECK(btn->target_style.width.value == 40.0f && btn->box().world.width == 40.0f);
        } else {
            std::printf("    final-round %s hover: rounds=%d hover=%d target_w=%.1f layout_w=%.1f\n",
                        fc == FinalCase::DisplayNoneHover ? "display:none" : "visibility:hidden", rounds,
                        box->has_pseudo(ui::Pseudo::Hover) ? 1 : 0,
                        static_cast<double>(box->target_style.width.value), static_cast<double>(box->box().world.width));
            JAGE_CHECK(rounds == ui::Document::kLayoutRounds && !box->has_pseudo(ui::Pseudo::Hover));
            JAGE_CHECK(box->target_style.width.value == 100.0f && box->box().world.width == 100.0f);
        }
    }
}

// Changes of every kind in an integer-only random order, each update checked against the full restyle (two seeds, 1,000 steps).
JAGE_TEST(first_update, a_random_sequence_of_changes_equals_a_full_restyle) {
    static constexpr const char* kClasses[] = {"row", "cell", "label", "ink", "box", "reader", "link", "c3", "e-star", "e-x", "e-a", "e-b", "x-none", "plain"};
    static constexpr const char* kNames[] = {"", "e-id", "screen1", "n1"};
    static constexpr ui::Pseudo kStates[] = {ui::Pseudo::Hover, ui::Pseudo::Active, ui::Pseudo::Focus, ui::Pseudo::Checked, ui::Pseudo::Disabled, ui::Pseudo::Selected};
    std::uint64_t styled = 0, steps = 0, moving = 0;
    for (const std::uint64_t seed : {1414ull, 2414ull}) {
        Twin t;
        Lcg rng{seed};
        for (int step = 0; step < 500; ++step) {
            // one to three changes before an update
            std::string what;
            const std::uint32_t changes = 1 + rng.next(3);
            for (std::uint32_t change = 0; change < changes; ++change) {
                const std::vector<ui::Element*> all = elements_of(t.a);
                const std::size_t i = 1 + rng.next(static_cast<std::uint32_t>(all.size() - 1));
                const std::uint32_t drawn = rng.next(20);
                const std::uint32_t v = rng.next(1000);
                const std::uint32_t kind = step == 250 && change == 0 ? 19 : drawn;
                std::string one;
                const auto at = [&](ui::Document& d) -> ui::Element& { return *elements_of(d)[i]; };
                switch (kind) {
                    case 0: { const ui::Element& e = *all[i]; const float x = e.box().world.x + 1, y = e.box().world.y + 1; one = "pointer move"; t.change([&](ui::Document& d) { d.pointer_move(ui::PointerEvent{x, y}); }); break; }
                    case 1: one = "pointer leave"; t.change([](ui::Document& d) { d.pointer_leave(); }); break;
                    case 2: case 3: { const ui::Pseudo p = kStates[v % std::size(kStates)]; const bool on = v % 2 == 0; one = "state " + std::to_string(static_cast<int>(p)) + (on ? " on" : " off"); t.change([&](ui::Document& d) { at(d).set_pseudo(p, on); }); break; }
                    case 4: { const char* c = kClasses[v % std::size(kClasses)]; one = std::string("add class ") + c; t.change([&](ui::Document& d) { at(d).add_class(c); }); break; }
                    case 5: { one = "remove a class"; t.change([&](ui::Document& d) { ui::Element& e = at(d); if (!e.classes().empty()) e.remove_class(std::string(e.classes()[v % e.classes().size()])); }); break; }
                    case 6: { const std::string c = std::string(kClasses[v % std::size(kClasses)]) + " " + kClasses[(v / 7) % std::size(kClasses)]; one = "class attribute " + c; t.change([&](ui::Document& d) { at(d).set_attribute("class", c); }); break; }
                    case 7: { const char* n = kNames[v % std::size(kNames)]; one = std::string("name ") + n; t.change([&](ui::Document& d) { if (v % 2 == 0) at(d).set_name(n); else at(d).set_attribute("name", n); }); break; }
                    case 8: { const char* l = v % 3 == 0 ? "ja" : v % 3 == 1 ? "en" : ""; one = std::string("lang ") + l; t.change([&](ui::Document& d) { at(d).set_attribute("lang", l); }); break; }
                    case 9: { static constexpr const char* kLayout[] = {"left", "top", "width", "height", "margin-top", "padding-left"}; const char* p = kLayout[v % 6]; const std::string val = std::to_string(v % 40) + "px"; one = std::string("inline ") + p; t.change([&](ui::Document& d) { at(d).set_inline_property(p, val); }); break; }
                    case 10: { const char* val = v % 2 == 0 ? "none" : "flex"; one = std::string("inline display ") + val; t.change([&](ui::Document& d) { at(d).set_inline_property("display", val); }); break; }
                    case 11: { static constexpr const char* kInherited[][2] = {{"color", "#0a0b0c"}, {"font-size", "19px"}, {"visibility", "hidden"}, {"visibility", "visible"}, {"color", "var(--x, #00ff00)"}}; const auto& w = kInherited[v % 5]; one = std::string("inline ") + w[0] + " " + w[1]; t.change([&](ui::Document& d) { at(d).set_inline_property(w[0], w[1]); }); break; }
                    case 12: { const char* var = v % 2 == 0 ? "--x" : "--g3"; const std::string val = v % 3 == 0 ? "#123123" : "#abcabc"; one = std::string("inline ") + var; t.change([&](ui::Document& d) { at(d).set_inline_property(var, val); }); break; }
                    case 13: { static constexpr const char* kAny[] = {"left", "display", "color", "--x", "visibility", "font-size"}; const char* p = kAny[v % 6]; one = std::string("remove inline ") + p; t.change([&](ui::Document& d) { at(d).remove_inline_property(p); }); break; }
                    case 14: { one = "inline style"; t.change([&](ui::Document& d) { at(d).set_inline_style(v % 2 == 0 ? "color: #556677; --x: #010101; width: 9px" : ""); }); break; }
                    case 15: { const char* c = kClasses[v % std::size(kClasses)]; one = std::string("add a child .") + c; t.change([&](ui::Document& d) { ui::Element& e = at(d).add(ui::make_element(v % 3 == 0 ? "Label" : "VisualElement")); e.add_class(c); e.add(ui::make_element("VisualElement")).add_class("label"); }); break; }
                    case 16: { one = "remove"; t.change([&](ui::Document& d) { ui::Element& e = at(d); if (e.parent() != nullptr) (void)e.parent()->remove(&e); }); break; }
                    case 17: case 18: {
                        const std::size_t j = 1 + rng.next(static_cast<std::uint32_t>(all.size() - 1));
                        bool inside = false;
                        for (const ui::Element* p = all[j]; p != nullptr; p = p->parent()) if (p == all[i]) inside = true;
                        one = "move to element " + std::to_string(j);
                        if (!inside) t.change([&](ui::Document& d) { const std::vector<ui::Element*> e = elements_of(d); ui::ElementPtr moved = e[i]->parent()->remove(e[i]); (void)e[j]->insert(v % 3, std::move(moved)); });
                        break;
                    }
                    default: {
                        if (step == 250 && change == 0) { one = "a sheet added"; t.change([](ui::Document& d) { (void)d.add_stylesheet(".label { height: 12px; } .row:hover .reader { width: 7px; } .ink .plain { color: #445566; } .box.ink > * { --x: #0000ff; }", "added"); }); }
                        else { const float w = v % 2 == 0 ? 500.0f : 1920.0f; one = "panel width " + std::to_string(static_cast<int>(w)); t.change([&](ui::Document& d) { d.set_size(w, 1080); }); }
                        break;
                    }
                }
                what += (what.empty() ? "" : ", ") + one;
            }
            styled += t.update().elements;
            ++steps;
            if (t.a.has_active_transitions()) ++moving;
            const bool same = equals_full_restyle(t, what, step);
            JAGE_CHECK(same);
            if (!same) return;
        }
    }
    std::printf("    %llu steps: %llu elements styled in all, %.1f a step; a transition running after %llu of them\n", static_cast<unsigned long long>(steps), static_cast<unsigned long long>(styled), static_cast<double>(styled) / static_cast<double>(steps), static_cast<unsigned long long>(moving));
    JAGE_CHECK(styled <= kRandomStyledBound && moving > 0);
}

// A rule whose rightmost or ancestor part holds several keys reaches its elements through any of them.
JAGE_TEST(cascade, a_change_of_any_key_of_a_compound_part_restyles) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".k1.k2:hover { width: 3px; } .p1.p2:focus .q { height: 4px; }"));
    ui::Element& parent = doc.root().add(ui::make_element("VisualElement"));
    ui::Element& e = parent.add(ui::make_element("VisualElement"));
    ui::Element& q = parent.add(ui::make_element("VisualElement")).add(ui::make_element("VisualElement"));
    q.add_class("q");
    e.add_class("k1");
    e.set_pseudo(ui::Pseudo::Hover, true);
    parent.add_class("p2");
    parent.set_pseudo(ui::Pseudo::Focus, true);
    (void)doc.update();
    JAGE_CHECK(e.style().width != ui::Length::px(3) && q.style().height != ui::Length::px(4));
    e.add_class("k2");
    parent.add_class("p1");
    (void)doc.update();
    JAGE_CHECK(e.style().width == ui::Length::px(3) && q.style().height == ui::Length::px(4));
    e.remove_class("k1");
    parent.set_pseudo(ui::Pseudo::Focus, false);
    (void)doc.update();
    JAGE_CHECK(e.style().width != ui::Length::px(3) && q.style().height != ui::Length::px(4));
}

JAGE_TEST(cascade, a_name_change_restyles_like_a_class_change) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet("#old { width: 5px; } #new { width: 6px; } #new .kid { height: 7px; }"));
    ui::Element& e = doc.root().add(ui::make_element("VisualElement"));
    ui::Element& kid = e.add(ui::make_element("VisualElement"));
    kid.add_class("kid");
    e.set_name("old");
    (void)doc.update();
    JAGE_CHECK(e.style().width == ui::Length::px(5) && kid.style().height != ui::Length::px(7));
    e.set_name("new");
    (void)doc.update();
    JAGE_CHECK(e.style().width == ui::Length::px(6) && kid.style().height == ui::Length::px(7));
    e.set_attribute("name", "old");
    (void)doc.update();
    JAGE_CHECK(e.style().width == ui::Length::px(5) && kid.style().height != ui::Length::px(7));
}

JAGE_TEST(cascade, a_lang_attribute_change_restyles_the_element) {
    ui::Document doc;
    ui::Element& e = doc.root().add(ui::make_element("VisualElement"));
    ui::Element& kid = e.add(ui::make_element("Label"));
    (void)doc.update();
    e.set_attribute("lang", "ja");
    (void)doc.update();
    JAGE_CHECK(e.style().language == "ja" && kid.style().language == "ja");
}

// A transition starts when the cascade's target value changes, from the value on screen; a restyle that leaves the target alone
// leaves a running transition alone.
JAGE_TEST(cascade, a_restyle_with_an_unchanged_target_keeps_a_running_transition) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".fade { background-color: #000000; transition: background-color 1s linear; } .fade.on { background-color: #ffffff; } .zz { width: 5px; }"));
    ui::Element& fade = doc.root().add(ui::make_element("VisualElement"));
    fade.add_class("fade");
    (void)doc.update(0.0f);
    fade.add_class("on");
    (void)doc.update(0.0f);
    (void)doc.update(0.5f);
    const float half = fade.style().background_color.r;
    fade.add_class("zz");
    doc.restyle_all();
    (void)doc.update(0.0f);
    const float kept = fade.style().background_color.r;
    (void)doc.update(0.5f);
    std::printf("    at 0.5 s %.3f, after a restyle %.3f, at 1.0 s %.3f (a restart before: 0.5 s left from %.3f)\n", static_cast<double>(half), static_cast<double>(kept), static_cast<double>(fade.style().background_color.r), static_cast<double>(half));
    JAGE_CHECK(half > 0.4f && half < 0.6f && kept == half && fade.style().background_color.r == 1 && !doc.has_active_transitions());
}

// The hovered element removed: its former ancestors lose :hover at once, and the next pointer move hovers the new chain.
JAGE_TEST(cascade, removing_the_hovered_element_clears_hover_on_its_ancestors) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".box { width: 100px; height: 100px; } .box:hover { width: 120px; } .leaf { width: 50px; height: 50px; }"));
    ui::Element& box = doc.root().add(ui::make_element("VisualElement"));
    box.add_class("box");
    ui::Element& leaf = box.add(ui::make_element("VisualElement"));
    leaf.add_class("leaf");
    doc.set_size(400, 300);
    (void)doc.update();
    doc.pointer_move(ui::PointerEvent{10, 10});
    (void)doc.update();
    JAGE_CHECK(doc.hovered() == &leaf && box.has_pseudo(ui::Pseudo::Hover) && box.style().width == ui::Length::px(120));
    (void)box.remove(&leaf);
    (void)doc.update();
    JAGE_CHECK(doc.hovered() == nullptr && !box.has_pseudo(ui::Pseudo::Hover) && !doc.root().has_pseudo(ui::Pseudo::Hover) && box.style().width == ui::Length::px(100));
    doc.pointer_move(ui::PointerEvent{80, 80});
    (void)doc.update();
    JAGE_CHECK(doc.hovered() == &box && box.has_pseudo(ui::Pseudo::Hover) && doc.root().has_pseudo(ui::Pseudo::Hover));
}

// The matches an element keeps point into the sheets: an added sheet drops them until the next update styles again.
JAGE_TEST(cascade, an_added_sheet_drops_the_kept_matches_until_the_next_update) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".a { width: 5px; }"));
    ui::Element& e = doc.root().add(ui::make_element("VisualElement"));
    e.add_class("a");
    (void)doc.update();
    JAGE_CHECK(!e.style_matches().empty());
    for (int i = 0; i < 40; ++i) JAGE_CHECK(doc.add_stylesheet(".b" + std::to_string(i) + " { height: 1px; }"));
    JAGE_CHECK(e.style_matches().empty());
    ui::Stylesheet sheet;
    std::vector<ui::StyleIssue> issues;
    JAGE_CHECK(sheet.parse(".a { height: 6px; }", issues));
    (void)doc.update();
    doc.add_stylesheet(std::move(sheet));
    JAGE_CHECK(e.style_matches().empty());
    (void)doc.update();
    JAGE_CHECK(e.style_matches().size() == 2 && e.style().width == ui::Length::px(5) && e.style().height == ui::Length::px(6));
}

// A class attribute written whole changes several classes at once: each is left out of a compound ancestor part together.
JAGE_TEST(cascade, a_class_attribute_that_drops_every_class_of_a_compound_ancestor_part_restyles_below_it) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".a.b .x { width: 3px; }"));
    ui::Element& parent = doc.root().add(ui::make_element("VisualElement"));
    parent.set_attribute("class", "a b");
    ui::Element& x = parent.add(ui::make_element("VisualElement")).add(ui::make_element("VisualElement"));
    x.add_class("x");
    (void)doc.update();
    JAGE_CHECK(x.style().width == ui::Length::px(3));
    parent.set_attribute("class", "c");
    (void)doc.update();
    JAGE_CHECK(x.style().width != ui::Length::px(3));
    parent.set_attribute("class", "b a");
    (void)doc.update();
    JAGE_CHECK(x.style().width == ui::Length::px(3));
}

JAGE_TEST(cascade, appending_inline_properties_keeps_the_compiled_prefix) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><Label/></UI>"));
    doc.set_size(200, 100);
    ui::Element& label = *doc.root().child(0);
    constexpr std::string_view cursor = "assets/interface/cursors/pointing-hand.png";
    label.set_inline_property("cursor", cursor);
    label.set_inline_property("--size", "42px");
    label.set_inline_property("width", "var(--size)");
    label.set_inline_property("height", "10px");
    label.remove_inline_property("height");
    jage::test_alloc::start();
    label.set_inline_property("height", "20px");
    const auto added = jage::test_alloc::stop();
    JAGE_CHECK(doc.update());
    JAGE_CHECK(label.style().cursor == cursor);
    JAGE_CHECK(label.style().width == ui::Length::px(42) && label.style().height == ui::Length::px(20));
    JAGE_CHECK(!jage::test_alloc::counts() || added.thread_count == 0);
}

// Declarations are parsed once per sheet into typed setters: 0 name lookups per update, var() counted apart, unknown declaration reported once per sheet.
JAGE_TEST(cascade, typed_setters_apply_with_zero_name_lookups_and_report_unknown_once_per_sheet) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(":root { --ink: #123456; } .a { width: 42px; color: var(--ink); bogus-prop: 9px; }", "once.uss"));
    JAGE_CHECK(doc.load_markup(R"(<UI><Label class="a"/><Label class="a"/><Label class="a"/><Label class="a" style="height: 15px; opacity: 0.75"/></UI>)"));
    doc.set_size(200, 100);
    JAGE_CHECK(doc.update());
    const ui::StyleStats st = doc.last_style();
    std::printf("    4 elements: %llu decls, %llu name lookups, %llu var() resolutions, %llu copies, %zu issues\n",
                static_cast<unsigned long long>(st.declarations), static_cast<unsigned long long>(st.name_lookups),
                static_cast<unsigned long long>(st.var_resolutions), static_cast<unsigned long long>(st.style_copies), doc.issues().size());
    JAGE_CHECK(st.name_lookups == 0 && st.var_resolutions > 0 && st.style_copies == 0);
    JAGE_CHECK(doc.issues().size() == 1 && doc.issues()[0].source == "once.uss" && doc.issues()[0].message.find("bogus-prop") != std::string::npos);
    JAGE_CHECK(doc.root().child(0)->style().width == ui::Length::px(42) && ui::color_text(doc.root().child(0)->style().color) == "#123456");
    JAGE_CHECK(doc.root().child(3)->style().height == ui::Length::px(15) && doc.root().child(3)->style().opacity == 0.75f);
}

// Every known property compiled into a typed setter produces the bit-identical ComputedStyle as apply_declaration().
JAGE_TEST(cascade, typed_setters_match_apply_declaration_for_every_known_property) {
    static constexpr const char* kPairs[][2] = {
        {"display", "none"}, {"position", "absolute"}, {"width", "120px"}, {"height", "45%"}, {"min-width", "12px"}, {"min-height", "8px"},
        {"max-width", "300px"}, {"max-height", "none"}, {"left", "5px"}, {"top", "6px"}, {"right", "7px"}, {"bottom", "8px"},
        {"margin", "1px 2px 3px 4px"}, {"margin-top", "9px"}, {"margin-right", "10px"}, {"margin-bottom", "11px"}, {"margin-left", "12px"},
        {"padding", "2px 4px"}, {"padding-top", "3px"}, {"padding-right", "5px"}, {"padding-bottom", "7px"}, {"padding-left", "9px"},
        {"border-width", "1px 2px 3px 4px"}, {"border-top-width", "2px"}, {"border-right-width", "3px"}, {"border-bottom-width", "4px"}, {"border-left-width", "5px"},
        {"border-radius", "1px 2px 3px 4px"}, {"border-top-left-radius", "6px"}, {"border-top-right-radius", "7px"}, {"border-bottom-right-radius", "8px"}, {"border-bottom-left-radius", "9px"},
        {"flex-direction", "row-reverse"}, {"flex-wrap", "wrap"}, {"justify-content", "space-between"}, {"align-items", "center"}, {"align-self", "flex-end"}, {"align-content", "space-around"},
        {"flex-grow", "2"}, {"flex-shrink", "0.5"}, {"flex-basis", "30%"}, {"flex", "1 0 auto"},
        {"aspect-ratio", "16 / 9"}, {"gap", "12px 8px"}, {"row-gap", "10px"}, {"column-gap", "6px"},
        {"z-index", "5"}, {"box-shadow", "2px 4px 8px 1px rgba(0, 0, 0, 0.4), inset 0 1px 2px #ffffff"},
        {"grid-template-columns", "repeat(2, 1fr) minmax(40px, 120px)"}, {"grid-template-rows", "40px auto"},
        {"grid-auto-columns", "80px"}, {"grid-auto-rows", "32px"}, {"grid-auto-flow", "row dense"},
        {"grid-column", "1 / span 2"}, {"grid-column-start", "2"}, {"grid-column-end", "span 2"},
        {"grid-row", "1 / 3"}, {"grid-row-start", "1"}, {"grid-row-end", "2"},
        {"justify-items", "center"}, {"justify-self", "end"},
        {"background-color", "#112233"}, {"border-color", "#010203 #040506 #070809 #0a0b0c"},
        {"border-top-color", "#aa0000"}, {"border-right-color", "#00aa00"}, {"border-bottom-color", "#0000aa"}, {"border-left-color", "#aaaa00"},
        {"background-image", "url(\"asset:ui/panel.png\")"}, {"background-slice", "4px 6px 8px 10px"}, {"background-slice-scale", "0.5px"}, {"background-slice-repeat", "repeat round"},
        {"background-size", "64px 32px"}, {"background-repeat", "repeat-x"}, {"background-scale", "scale-to-fit"},
        {"tint", "rgba(128, 64, 32, 0.5)"}, {"opacity", "0.75"}, {"rotate", "45deg"}, {"translate", "10px 25%"}, {"scale", "1.5 50%"},
        {"transform-origin", "20% 80%"}, {"tooltip-delay", "250ms"}, {"overflow", "hidden"}, {"visibility", "hidden"},
        {"color", "#abcdef"}, {"font-size", "19px"}, {"font-family", "\"Roboto\""}, {"font-style", "bold-and-italic"}, {"-unity-font-style", "italic"},
        {"font-weight", "600"}, {"line-height", "font-metrics"}, {"letter-spacing", "1.5px"}, {"text-align", "center"}, {"vertical-align", "middle"},
        {"white-space", "pre"}, {"text-overflow", "ellipsis"}, {"overflow-wrap", "anywhere"}, {"line-break", "loose"},
        {"lang", "de"}, {"direction", "rtl"}, {"text-shadow", "2px 3px #223344"}, {"text-outline", "1.5px #556677"}, {"text-outline-color", "#778899"},
        {"password-mask", "'*'"}, {"transition", "opacity 200ms linear, color 0.5s ease-in"}, {"cursor", "pointer"},
        {"sound-focus", "focus_clip"}, {"sound-press", "press_clip"}, {"sound-confirm", "confirm_clip"}, {"sound-cancel", "cancel_clip"}, {"sound-bus", "ui"},
    };
    // check every property in known_properties() is covered above
    for (const std::string_view prop : ui::known_properties()) {
        bool covered = false;
        for (const auto& kv : kPairs) if (prop == kv[0]) covered = true;
        JAGE_CHECK(covered);
    }
    std::string css = ".all { ";
    for (const auto& kv : kPairs) { css += kv[0]; css += ": "; css += kv[1]; css += "; "; }
    css += "} .inh { color: inherit; font-size: inherit; font-family: inherit; text-align: inherit; line-height: inherit; }";
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(css, "every.uss"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="p" class="all"><VisualElement name="c" class="inh"/></VisualElement></UI>)"));
    doc.set_size(100, 100);
    JAGE_CHECK(doc.update() && doc.issues().empty());
    ui::ComputedStyle ref;
    const ui::ComputedStyle root_parent = doc.root().style();
    ref.color = root_parent.color; ref.font_size = root_parent.font_size; ref.font_family = root_parent.font_family; ref.font_style = root_parent.font_style;
    ref.font_weight = root_parent.font_weight; ref.line_height = root_parent.line_height; ref.letter_spacing = root_parent.letter_spacing; ref.text_align = root_parent.text_align;
    ref.white_space = root_parent.white_space; ref.overflow_wrap = root_parent.overflow_wrap; ref.line_break = root_parent.line_break; ref.language = root_parent.language;
    ref.direction = root_parent.direction; ref.visibility = root_parent.visibility; ref.cursor = root_parent.cursor; ref.text_shadow = root_parent.text_shadow;
    ref.text_shadow_color = root_parent.text_shadow_color; ref.text_shadow_offset[0] = root_parent.text_shadow_offset[0]; ref.text_shadow_offset[1] = root_parent.text_shadow_offset[1];
    ref.text_outline = root_parent.text_outline; ref.text_outline_color = root_parent.text_outline_color;
    ref.sounds = root_parent.sounds;
    for (const auto& kv : kPairs) JAGE_CHECK(ui::apply_declaration(ref, kv[0], kv[1], root_parent));
    const ui::ComputedStyle& got = doc.find("p")->style();
    ui::ComputedStyle a = got, b = ref;
    a.variables = b.variables = nullptr;
    JAGE_CHECK(a == b);
    const ui::ComputedStyle& child = doc.find("c")->style();
    JAGE_CHECK(child.color == got.color && child.font_size == got.font_size && child.font_family == got.font_family && child.text_align == got.text_align && child.line_height == got.line_height);
    JAGE_CHECK(doc.last_style().name_lookups == 0 && doc.last_style().style_copies == 0);
}

namespace {

// Roboto with its Latin-1 page set taken as at load, on `clock`.
std::shared_ptr<ui::FontSet> roboto_with_set(ui::GlyphClock clock) {
    auto set = std::make_shared<ui::FontSet>();
    set->set_clock(clock);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(jage::platform::read_file(std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf", bytes));
    auto font = std::make_shared<jage::assets::Font>();
    std::string error;
    JAGE_CHECK(font->load(bytes, error));
    const jage::core::Sha256 hash = jage::core::sha256(bytes);
    const std::size_t face = set->add_font("Roboto", font, 32);
    set->face(face).set_font_hash(hash);
    const std::vector<std::uint16_t> list = jage::assets::glyph_set_list(*font, jage::assets::glyph_font_id(hash), false, {}, {});
    jage::assets::GlyphPageSet pages;
    JAGE_CHECK(jage::assets::build_glyph_pages(*font, hash, 0, list, {}, pages, error) && set->face(face).adopt_pages(pages, error));
    return set;
}

struct JobPool {
    JobPool() { jage::jobs::start(3); }
    ~JobPool() { jage::jobs::stop(); }
    JobPool(const JobPool&) = delete;
    JobPool& operator=(const JobPool&) = delete;
};

}  // namespace

// A game-sized first frame creates no texture with data and rasterises nothing; a miss copies only its rectangles.
JAGE_TEST(first_update, a_game_sized_first_paint_draws_from_the_page_sets_and_a_miss_copies_only_its_rectangles) {
    const JobPool pool;
    const auto fonts = roboto_with_set(ui::GlyphClock::Wall);
    ui::Document doc;
    build_fixture(doc);
    std::size_t texts = 0;
    ui::Element* last = nullptr;
    doc.root().visit([&](ui::Element& e) { if (e.type() == "Label") { e.set_text("Gold " + std::to_string(1000 + texts * 37) + " \xC3\xA9t\xC3\xA9"); ++texts; last = &e; } });
    JAGE_CHECK(texts > 500 && last != nullptr);
    if (last == nullptr) return;
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device(dd, "the device's counts");
    const bool device = dev != nullptr;
    std::unique_ptr<ui::DeviceTextures> textures = device ? std::make_unique<ui::DeviceTextures>(*dev) : nullptr;
    // the load (the player's load_ui_glyph_pages): the set's pages created with their pixels, before any frame
    const std::uint64_t creates_before = device ? dev->upload_stats().creates_with_data : 0;  // the device's own
    if (textures) textures->take_glyphs_at_load(*fonts);
    const std::uint64_t creates_at_load = device ? dev->upload_stats().creates_with_data : 0;
    // the first frame: its syncs before and after its paint, as the bindings do
    ui::Painter painter(fonts);
    doc.set_measure(painter.measure());
    JAGE_CHECK(doc.update());
    ui::DrawList list;
    if (textures) textures->sync_glyphs(*fonts);
    painter.paint(doc, list);
    if (textures) textures->sync_glyphs(*fonts);
    const ui::GlyphStats first = fonts->stats();
    const ui::DeviceTextures::GlyphUploads after = textures ? textures->glyph_uploads() : ui::DeviceTextures::GlyphUploads{};
    const std::uint64_t creates_on_frame = device ? dev->upload_stats().creates_with_data - creates_at_load : 0;
    std::printf("    load: %llu pages created with data; first update and paint: %zu texts painted, %zu waiting, %zu glyph quads drawn; glyphs rasterised %llu inline, %llu on jobs; font files read %llu; pending %zu; "
                "pages taken in bands %llu, band copies %llu, rectangles %llu, textures created with data on the frame %llu\n",
                static_cast<unsigned long long>(device ? creates_at_load - creates_before : 0), painter.texts_painted(), painter.texts_waiting(), painter.glyphs_drawn(),
                static_cast<unsigned long long>(first.rasterised_inline), static_cast<unsigned long long>(first.rasterised_on_jobs), static_cast<unsigned long long>(first.faces_read_inline + first.faces_read_on_jobs),
                fonts->pending(), static_cast<unsigned long long>(after.unseen_pages), static_cast<unsigned long long>(after.bands), static_cast<unsigned long long>(after.rectangles),
                static_cast<unsigned long long>(creates_on_frame));
    JAGE_CHECK(painter.texts_painted() >= texts && painter.texts_waiting() == 0 && painter.glyphs_drawn() > 0 && fonts->pending() == 0);
    JAGE_CHECK(first.rasterised_inline == 0 && first.rasterised_on_jobs == 0 && first.rasterised_in_layout == 0 && first.faces_read_inline + first.faces_read_on_jobs + first.faces_read_in_layout == 0);
    JAGE_CHECK(after.unseen_pages == 0 && after.bands == 0 && after.rectangles == 0 && creates_on_frame == 0);
    if (device) JAGE_CHECK(after.pages_with_data == fonts->face(0).page_count() && creates_at_load - creates_before == fonts->face(0).page_count());
    if (device) {
        // a device the load never saw takes the set's pages in bands on its frame; its texts wait for them whole
        ui::DeviceTextures late(*dev);
        ui::Painter late_painter(fonts);
        late.sync_glyphs(*fonts);
        late_painter.paint(doc, list);
        const std::size_t waiting = late_painter.texts_waiting();
        late.settle();
        late.sync_glyphs(*fonts);
        late_painter.paint(doc, list);
        std::printf("    a device made after load: %llu pages in bands, %llu band copies, %zu texts waiting, %zu after the bands are recorded\n", static_cast<unsigned long long>(late.glyph_uploads().unseen_pages),
                    static_cast<unsigned long long>(late.glyph_uploads().bands), waiting, late_painter.texts_waiting());
        JAGE_CHECK(late.glyph_uploads().unseen_pages == fonts->face(0).page_count() && late.glyph_uploads().pages_with_data == 0 && waiting > 0 && late_painter.texts_waiting() == 0);
        JAGE_CHECK(dev->upload_stats().creates_with_data == creates_at_load);
        dev->wait_idle();
    }
    // a text outside the sets: its frame rasterises nothing and leaves it pending; settled, the pages equal an inline raster's
    const std::string outside = "\xCE\xA9\xCE\xB2\xE2\x82\xAC";  // Omega, beta, euro
    last->set_text(outside);
    JAGE_CHECK(doc.update());
    painter.paint(doc, list);
    const ui::GlyphStats missed = fonts->stats();
    const std::size_t pending = fonts->pending();
    std::printf("    a text outside the sets: rasterised on its frame %llu, pending %zu, texts waiting %zu\n", static_cast<unsigned long long>(missed.rasterised_inline), pending, painter.texts_waiting());
    JAGE_CHECK(missed.rasterised_inline == 0 && missed.rasterised_in_layout == 0 && pending == 3 && painter.texts_waiting() == 1);
    fonts->settle();
    const auto inline_set = roboto_with_set(ui::GlyphClock::Fixed);
    (void)ui::layout_text(outside, painter.text_style_of(*last, 1000), *inline_set);
    inline_set->settle();
    std::vector<std::vector<std::uint8_t>> mine, theirs;
    fonts->face(0).visit_pages([&](std::size_t, const ui::GlyphPage& pg) { mine.push_back(pg.pixels); });
    inline_set->face(0).visit_pages([&](std::size_t, const ui::GlyphPage& pg) { theirs.push_back(pg.pixels); });
    std::uint64_t want = 0;
    for (const char32_t c : {U'\u03A9', U'\u03B2', U'\u20AC'}) if (const ui::GlyphRef g = fonts->face(0).glyph_for_code_point(c); g.glyph != nullptr) want += std::uint64_t{g.glyph->width} * g.glyph->height;
    const ui::GlyphStats settled = fonts->stats();
    std::printf("    settled: on jobs %llu, inline %llu; pages equal to an inline raster: %s; the glyphs' rectangles %llu bytes\n", static_cast<unsigned long long>(settled.rasterised_on_jobs),
                static_cast<unsigned long long>(settled.rasterised_inline), !mine.empty() && mine == theirs ? "yes" : "no", static_cast<unsigned long long>(want));
    JAGE_CHECK(settled.rasterised_on_jobs == 3 && settled.rasterised_inline == 0 && !mine.empty() && mine == theirs && fonts->pending() == 0);
    if (!textures) return;
    const ui::DeviceTextures::GlyphUploads before_copy = textures->glyph_uploads();
    textures->sync_glyphs(*fonts);
    textures->settle();
    const ui::DeviceTextures::GlyphUploads copied = textures->glyph_uploads();
    std::printf("    copied: %llu rectangles, %llu bytes, pages created %llu\n", static_cast<unsigned long long>(copied.rectangles - before_copy.rectangles), static_cast<unsigned long long>(copied.bytes - before_copy.bytes),
                static_cast<unsigned long long>(copied.pages_with_data + copied.pages_cleared - before_copy.pages_with_data - before_copy.pages_cleared));
    JAGE_CHECK(copied.rectangles - before_copy.rectangles == 3 && copied.bytes - before_copy.bytes == want && copied.pages_with_data == before_copy.pages_with_data && copied.pages_cleared == before_copy.pages_cleared);
    JAGE_CHECK(dev->upload_stats().creates_with_data == creates_at_load);
    textures.reset();
    dev->wait_idle();
}

// Measure and paint share one shaped run: a new text shapes once on frame 1 (even across multiple widths) and zero times on frame 2;
// ellipsis uses the already-shaped advances rather than binary-searching from scratch; the game-sized fixture shapes once per shown text.
JAGE_TEST(first_update, a_new_text_is_shaped_once_on_its_first_frame_and_zero_times_on_the_next) {
    const auto fonts = roboto_with_set(ui::GlyphClock::Fixed);

    // 1. Single new label: 1 shaping on frame 1 (measure + paint), 0 on frame 2, 1 after text change, 0 on frame 4.
    {
        ui::Painter painter(fonts);
        ui::Document doc;
        JAGE_CHECK(doc.load_markup(R"(<UI><Label name="lbl" text="Harbour ledger" style="font-family: Roboto; font-size: 16px"/></UI>)"));
        doc.set_size(400, 120);
        doc.set_measure(painter.measure());
        const std::uint64_t s0 = fonts->stats().texts_shaped;
        doc.update();
        fonts->settle();
        ui::DrawList list;
        painter.paint(doc, list);
        const std::uint64_t f1_set = fonts->stats().texts_shaped - s0;
        const std::size_t f1_painter = painter.texts_shaped();
        std::printf("    single label frame 1: painter=%zu fontset=%llu (texts_painted=%zu)\n", f1_painter, static_cast<unsigned long long>(f1_set), painter.texts_painted());
        JAGE_CHECK(f1_painter == 1 && f1_set == 1);

        const std::uint64_t s1 = fonts->stats().texts_shaped;
        doc.update();
        fonts->settle();
        painter.paint(doc, list);
        const std::uint64_t f2_set = fonts->stats().texts_shaped - s1;
        const std::size_t f2_painter = painter.texts_shaped();
        std::printf("    single label frame 2: painter=%zu fontset=%llu\n", f2_painter, static_cast<unsigned long long>(f2_set));
        JAGE_CHECK(f2_painter == 0 && f2_set == 0);

        doc.find("lbl")->set_text("Port ledger");
        const std::uint64_t s2 = fonts->stats().texts_shaped;
        doc.update();
        fonts->settle();
        painter.paint(doc, list);
        const std::uint64_t f3_set = fonts->stats().texts_shaped - s2;
        JAGE_CHECK(painter.texts_shaped() == 1 && f3_set == 1);

        const std::uint64_t s3 = fonts->stats().texts_shaped;
        doc.update();
        fonts->settle();
        painter.paint(doc, list);
        JAGE_CHECK(painter.texts_shaped() == 0 && fonts->stats().texts_shaped - s3 == 0);
    }

    // 2. Wrapping text measured at several widths in one frame and resized on the next: 1 shaping total.
    {
        ui::Painter painter(fonts);
        ui::Document doc;
        JAGE_CHECK(doc.load_markup(R"(<UI style="width: 300px"><Label name="wrap" text="Steady east wind across the outer harbour channel" style="font-family: Roboto; font-size: 16px; white-space: normal; width: 100%"/></UI>)"));
        doc.set_size(300, 200);
        auto mf = painter.measure();
        doc.set_measure(mf);
        const std::uint64_t f1_start = fonts->stats().texts_shaped;
        doc.update();
        fonts->settle();
        ui::DrawList list;
        painter.paint(doc, list);
        const std::uint64_t f1_shapes = fonts->stats().texts_shaped - f1_start;
        const std::size_t f1_painter = painter.texts_shaped();
        const ui::Element* el = doc.find("wrap");
        JAGE_CHECK(el != nullptr);
        if (el != nullptr) {
            const float h_300 = el->box().world.height;
            // Measure the same styled element at three widths in a fresh painter: 1 shaping total.
            ui::Painter multi_painter(fonts);
            auto mm = multi_painter.measure();
            const std::uint64_t s0 = fonts->stats().texts_shaped;
            const ui::MeasureResult m0 = mm(ui::MeasureRequest{el, 0.0f, 0.0f, false, false});
            const ui::MeasureResult m1 = mm(ui::MeasureRequest{el, 300.0f, 0.0f, true, false});
            const ui::MeasureResult m2 = mm(ui::MeasureRequest{el, 150.0f, 0.0f, true, false});
            const std::uint64_t direct_total = fonts->stats().texts_shaped - s0;
            JAGE_CHECK(m0.width > m1.width && m2.height >= m1.height && m1.height >= m0.height);

            // Resize the live document to 150px and repaint: re-wraps from shaped_cache_ with 0 shapings.
            const std::uint64_t f2_start = fonts->stats().texts_shaped;
            doc.root().set_inline_property("width", "150px");
            doc.set_size(150, 200);
            doc.update();
            fonts->settle();
            painter.paint(doc, list);
            const std::uint64_t f2_shapes = fonts->stats().texts_shaped - f2_start;
            const float h_150 = el->box().world.height;
            std::printf("    multi-width (0, 300, 150 + resize paint): direct_3w=%llu f1=%llu/%zu f2_resize=%llu/%zu (h %.1f -> %.1f)\n",
                        static_cast<unsigned long long>(direct_total), static_cast<unsigned long long>(f1_shapes), f1_painter,
                        static_cast<unsigned long long>(f2_shapes), painter.texts_shaped(), static_cast<double>(h_300), static_cast<double>(h_150));
            JAGE_CHECK(direct_total == 1 && f1_shapes == 1 && f1_painter == 1 && f2_shapes == 0 && painter.texts_shaped() == 0 && h_150 > h_300);
        }
    }

    // 3. Ellipsis search: bounded shapes (full text + ellipsis glyph once + prefix) and exact longest fitting prefix.
    {
        ui::Painter painter(fonts);
        ui::Document doc;
        JAGE_CHECK(doc.load_markup(
            R"(<UI style="flex-direction: column">)"
            R"(<Label name="e1" text="The quick brown fox jumps over the lazy sleeping harbour hound" style="font-family: Roboto; font-size: 16px; width: 140px; overflow: hidden; white-space: nowrap; text-overflow: ellipsis"/>)"
            R"(<Label name="e2" text="Another long cargo manifest line of sugar rum timber and spices" style="font-family: Roboto; font-size: 16px; width: 140px; overflow: hidden; white-space: nowrap; text-overflow: ellipsis"/>)"
            R"(</UI>)"));
        doc.set_size(400, 120);
        doc.set_measure(painter.measure());
        const std::uint64_t s0 = fonts->stats().texts_shaped;
        doc.update();
        fonts->settle();
        ui::DrawList list;
        painter.paint(doc, list);
        const std::uint64_t ell_f1 = fonts->stats().texts_shaped - s0;
        std::printf("    two 63-char ellipsis labels frame 1: painter=%zu fontset=%llu\n", painter.texts_shaped(), static_cast<unsigned long long>(ell_f1));
        // 2 full texts + 1 shared ellipsis + at most 2 prefix probes each <= 7 (vs 18 with binary search + double shaping)
        JAGE_CHECK(painter.texts_shaped() == ell_f1 && ell_f1 <= 7);

        // Verify the advance-guided ellipsis picks the exact same longest fitting prefix as binary search on both labels.
        auto exact_ellipsis_width = [&](const ui::Element& el) {
            const std::string& t = el.display_text();
            const float mw = std::max(0.0f, el.box().world.width - el.style().horizontal_padding_border());
            const ui::TextStyle st = painter.text_style_of(el, mw);
            std::vector<std::size_t> cuts;
            for (std::size_t i = 1; i < t.size(); ++i) if ((static_cast<unsigned char>(t[i]) & 0xC0) != 0x80) cuts.push_back(i);
            std::size_t lo = 0, hi = cuts.size();
            ui::TextBlock best = ui::layout_text("\xE2\x80\xA6", st, *fonts);
            while (lo < hi) {
                const std::size_t mid = (lo + hi + 1) / 2;
                ui::TextBlock b = ui::layout_text(t.substr(0, cuts[mid - 1]) + "\xE2\x80\xA6", st, *fonts);
                if (b.width <= mw + 0.5f) { best = std::move(b); lo = mid; }
                else hi = mid - 1;
            }
            return std::make_pair(best.glyphs.size(), best.width);
        };
        const auto [e1_glyphs, e1_w] = exact_ellipsis_width(*doc.find("e1"));
        const auto [e2_glyphs, e2_w] = exact_ellipsis_width(*doc.find("e2"));
        JAGE_CHECK(painter.glyphs_drawn() == e1_glyphs + e2_glyphs && e1_w <= 140.5f && e2_w <= 140.5f);

        const std::uint64_t s1 = fonts->stats().texts_shaped;
        doc.update();
        fonts->settle();
        painter.paint(doc, list);
        std::printf("    two ellipsis labels frame 2: painter=%zu fontset=%llu\n", painter.texts_shaped(), static_cast<unsigned long long>(fonts->stats().texts_shaped - s1));
        JAGE_CHECK(painter.texts_shaped() == 0 && fonts->stats().texts_shaped - s1 == 0);
    }

    // 4. Game-sized 2,600-element fixture: first frame shapes equal texts shown (719), second frame 0.
    {
        ui::Document doc;
        build_fixture(doc);
        std::size_t texts = 0;
        doc.root().visit([&](ui::Element& e) { if (e.type() == "Label") { e.set_text("Gold " + std::to_string(1000 + texts * 37) + " \xC3\xA9t\xC3\xA9"); ++texts; } });
        ui::Painter painter(fonts);
        doc.set_measure(painter.measure());
        const std::uint64_t s0 = fonts->stats().texts_shaped;
        JAGE_CHECK(doc.update());
        fonts->settle();
        ui::DrawList list;
        painter.paint(doc, list);
        const std::uint64_t f1_set = fonts->stats().texts_shaped - s0;
        std::printf("    game-sized fixture (%zu labels) frame 1: painted=%zu painter_shaped=%zu fontset_shaped=%llu\n",
                    texts, painter.texts_painted(), painter.texts_shaped(), static_cast<unsigned long long>(f1_set));
        JAGE_CHECK(painter.texts_painted() == texts && painter.texts_shaped() == painter.texts_painted() && f1_set == painter.texts_painted());

        const std::uint64_t s1 = fonts->stats().texts_shaped;
        (void)doc.update();
        fonts->settle();
        painter.paint(doc, list);
        const std::uint64_t f2_set = fonts->stats().texts_shaped - s1;
        std::printf("    game-sized fixture frame 2: painter_shaped=%zu fontset_shaped=%llu\n", painter.texts_shaped(), static_cast<unsigned long long>(f2_set));
        JAGE_CHECK(painter.texts_shaped() == 0 && f2_set == 0);
    }
}

// A face arrival between the last text block and the tooltip must invalidate cached text blocks so the next frame lays them out again.
JAGE_TEST(first_update, tooltip_paint_does_not_drop_face_invalidation_for_painted_text_blocks) {
    const auto fonts = roboto_with_set(ui::GlyphClock::Fixed);
    const std::string arabic_path = jage::platform::join(ui::engine_font_directory(), ui::kChromeArabicFont);
    JAGE_CHECK(jage::platform::exists(arabic_path));

    struct FaceAddingImageProvider : ui::ImageProvider {
        std::shared_ptr<ui::FontSet> fonts;
        std::string font_path;
        bool armed = false;
        bool added = false;
        bool resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels*) override {
            out = ui::TextureRef{1, 40, 30};
            if (armed && !added && source == "add-face") {
                std::string err;
                const std::size_t idx = fonts->add_font_file("NotoNaskhArabic", font_path, 32, err);
                added = idx != static_cast<std::size_t>(-1);
            }
            return true;
        }
    };
    auto provider = std::make_shared<FaceAddingImageProvider>();
    provider->fonts = fonts;
    provider->font_path = arabic_path;

    ui::Painter painter(fonts);
    painter.set_image_provider(provider);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(
        R"(<UI style="flex-direction: column">)"
        R"(<Label name="ar" text=")" "\xD8\xB3\xD9\x84\xD8\xA7\xD9\x85" R"(" style="font-size: 18px; width: 140px; height: 30px"/>)"
        R"(<Image name="trigger" src="add-face" tooltip="Hint" style="width: 40px; height: 30px; tooltip-delay: 0ms"/>)"
        R"(</UI>)"));
    doc.set_size(200, 120);
    doc.set_measure(painter.measure());
    JAGE_CHECK(doc.update());
    const ui::Element* trig = doc.find("trigger");
    JAGE_CHECK(trig != nullptr);
    if (trig == nullptr) return;
    doc.pointer_move(ui::PointerEvent{trig->box().world.x + 10.0f, trig->box().world.y + 10.0f});
    JAGE_CHECK(doc.update(0.05f));
    JAGE_CHECK(doc.tooltip_element() == trig);

    // Arm face addition for paint frame 1: fires during Image paint (after Label "ar", before tooltip).
    provider->armed = true;
    ui::DrawList list;
    painter.paint(doc, list);
    const std::size_t frame1_glyphs = painter.glyphs_drawn();
    JAGE_CHECK(provider->added && frame1_glyphs == 0);

    // Frame 2: the Arabic face is now in the FontSet, so Label "ar" must be laid out again and draw its glyphs.
    (void)doc.update(0.016f);
    fonts->settle();
    painter.paint(doc, list);
    const std::size_t frame2_glyphs = painter.glyphs_drawn();
    std::printf("    tooltip face invalidation: frame1_glyphs=%zu frame2_glyphs=%zu (faces=%zu)\n", frame1_glyphs, frame2_glyphs, fonts->count());
    JAGE_CHECK(frame2_glyphs == 3);
}

// Ellipsis search matches the exact longest fitting prefix (every glyph quad UV and position; equal to plain binary search where widths grow monotonically) across Latin "ffi", Arabic lam-alef, and Thai mark clusters.
// No Indic font ships in the layout (adding one requires a font dependency row first), so NotoSansThai covers non-Latin combining/mark clusters here.
JAGE_TEST(first_update, ellipsis_search_matches_the_longest_fitting_prefix_inside_ligature_clusters) {
    auto fonts = std::make_shared<ui::FontSet>();
    fonts->set_clock(ui::GlyphClock::Fixed);
    const std::string dir = ui::engine_font_directory();
    const std::string stix = std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/STIXGeneral.otf";
    std::string err;
    JAGE_CHECK(fonts->add_font_file("Roboto", jage::platform::join(dir, ui::kChromeLatinFont), 32, err) != static_cast<std::size_t>(-1));
    JAGE_CHECK(fonts->add_font_file("STIXGeneral", stix, 32, err) != static_cast<std::size_t>(-1));
    JAGE_CHECK(fonts->add_font_file("NotoNaskhArabic", jage::platform::join(dir, ui::kChromeArabicFont), 32, err) != static_cast<std::size_t>(-1));
    JAGE_CHECK(fonts->add_font_file("NotoSansThai", jage::platform::join(dir, "NotoSansThai-Regular.ttf"), 32, err) != static_cast<std::size_t>(-1));

    struct ScriptCase {
        const char* name;
        const char* family;
        const char* text;
        const char* dir_css;
    };
    const ScriptCase cases[] = {
        {"latin-ffi-stix", "STIXGeneral", "office affidavit official", "ltr"},
        {"latin-fi-roboto", "Roboto", "offi official affidavit", "ltr"},
        {"arabic-lam-alef", "NotoNaskhArabic", "\xD8\xB3\xD9\x84\xD8\xA7\xD9\x85 \xD8\xA8\xD9\x84\xD8\xA7 \xD9\x83\xD9\x84\xD8\xA7\xD9\x85", "rtl"},
        {"arabic-lam-alef-multi", "NotoNaskhArabic", "\xD8\xB3\xD9\x8E\xD9\x84\xD8\xA7\xD9\x85\xD9\x8C \xD8\xA8\xD9\x8E\xD9\x84\xD8\xA7 \xD9\x83\xD9\x8E\xD9\x84\xD8\xA7\xD9\x85\xD9\x8C \xD8\xA8\xD9\x90\xD9\x84\xD8\xA7\xD8\xAF\xD9\x8C \xD9\x85\xD9\x8E\xD9\x84\xD8\xA7\xD8\xB0\xD9\x8C", "rtl"},
        {"thai-marks", "NotoSansThai", "\xE0\xB8\x81\xE0\xB8\xA4\xE0\xB9\x85\xE0\xB8\xA9\xE0\xB8\xB5 \xE0\xB8\xA6\xE0\xB9\x85\xE0\xB8\xAA\xE0\xB8\xB2\xE0\xB8\xA2", "ltr"},
    };

    auto text_vertices = [](const ui::DrawList& dl) {
        std::vector<ui::CanvasVertex> out;
        for (const ui::CanvasVertex& v : dl.vertices())
            if (v.mode == static_cast<std::uint32_t>(ui::DrawMode::Text)) out.push_back(v);
        return out;
    };

    for (const ScriptCase& sc : cases) {
        ui::TextStyle base;
        base.font_family = sc.family;
        base.font_size = 20.0f;
        base.white_space = ui::WhiteSpace::NoWrap;
        base.collapse_spaces = true;
        base.direction = std::string_view(sc.dir_css) == "rtl" ? ui::TextDirection::Rtl : ui::TextDirection::Ltr;
        const ui::TextBlock full = ui::layout_text(sc.text, base, *fonts);
        const ui::ShapedText sh = ui::shape_text(sc.text, base, *fonts);
        std::vector<std::size_t> cuts;
        const std::string txt(sc.text);
        for (std::size_t i = 1; i < txt.size(); ++i)
            if ((static_cast<unsigned char>(txt[i]) & 0xC0) != 0x80) cuts.push_back(i);
        // Confirm the font actually forms at least one multi-code-point ligature/cluster (zero-advance trailing unit).
        int multi_unit_clusters = 0;
        for (std::size_t u = 1; u < sh.unit_count(); ++u)
            if (sh.prefix_width(u + 1) == sh.prefix_width(u) && sh.prefix_width(u) > 0.0f) ++multi_unit_clusters;
        JAGE_CHECK(multi_unit_clusters > 0 && full.width > 20.0f);

        int widths_checked = 0, mismatches = 0, mid_cluster_cuts = 0;
        for (int wi = 10; wi < static_cast<int>(full.width) + 12; ++wi) {
            ui::Painter painter(fonts);
            ui::Document doc;
            const std::string markup = std::string("<UI><Label name=\"l\" text=\"") + sc.text +
                "\" style=\"font-family: " + sc.family + "; font-size: 20px; direction: " + sc.dir_css +
                "; padding: 0px; width: " + std::to_string(wi) + "px; overflow: hidden; white-space: nowrap; text-overflow: ellipsis\"/></UI>";
            JAGE_CHECK(doc.load_markup(markup));
            doc.set_size(400, 80);
            doc.set_measure(painter.measure());
            JAGE_CHECK(doc.update());
            fonts->settle();
            ui::DrawList list;
            painter.paint(doc, list);
            const ui::Element* el = doc.find("l");
            JAGE_CHECK(el != nullptr);
            if (el == nullptr) break;
            const ui::ComputedStyle& s = el->style();
            const ui::Rect& r = el->box().world;
            const float mw = std::max(0.0f, r.width - s.horizontal_padding_border());
            if (full.width <= mw + 0.5f) continue;
            const ui::TextStyle st = painter.text_style_of(*el, mw);
            // Exact longest-fitting-prefix oracle over every code-point cut (also handles non-monotonic ligatures where e.g. Arabic lam-alef is narrower than standalone lam).
            std::size_t exact_cut = 0;
            ui::TextBlock oracle = ui::layout_text("\xE2\x80\xA6", st, *fonts);
            for (std::size_t ci = cuts.size(); ci > 0; --ci) {
                ui::TextBlock b = ui::layout_text(txt.substr(0, cuts[ci - 1]) + "\xE2\x80\xA6", st, *fonts);
                if (b.width <= mw + 0.5f) { oracle = std::move(b); exact_cut = ci; break; }
            }
            if (exact_cut > 0 && exact_cut < sh.unit_count() && sh.prefix_width(exact_cut + 1) == sh.prefix_width(exact_cut)) ++mid_cluster_cuts;
            fonts->settle();
            (void)ui::fill_pending(oracle, *fonts);

            const float inner_h = std::max(0.0f, r.height - s.vertical_padding_border());
            float bx = r.x + s.padding[3] + s.border_width[3];
            float by = r.y + s.padding[0] + s.border_width[0];
            if (s.vertical_align == ui::VerticalAlign::Middle) by += (inner_h - oracle.height) / 2;
            else if (s.vertical_align == ui::VerticalAlign::Bottom) by += inner_h - oracle.height;
            const bool right = s.text_align == ui::TextAlign::Right || (s.text_align == ui::TextAlign::Left && oracle.right_to_left && s.direction != ui::TextDirection::Ltr);
            if (s.text_align == ui::TextAlign::Center) bx += (mw - oracle.width) / 2;
            else if (right) bx += mw - oracle.width;
            ui::DrawList oracle_list;
            oracle_list.text(oracle, *fonts, bx, by, s.color, s.font_size, s.text_outline, s.text_outline_color, s.text_shadow, s.text_shadow_color, s.text_shadow_offset[0], s.text_shadow_offset[1], 0.0f);

            const std::vector<ui::CanvasVertex> pv = text_vertices(list);
            const std::vector<ui::CanvasVertex> ov = text_vertices(oracle_list);
            bool same = pv.size() == ov.size();
            std::size_t diff_idx = 0;
            for (std::size_t k = 0; same && k < pv.size(); ++k) {
                if (std::fabs(pv[k].x - ov[k].x) > 1e-4f || std::fabs(pv[k].y - ov[k].y) > 1e-4f || pv[k].u != ov[k].u || pv[k].v != ov[k].v) {
                    same = false;
                    diff_idx = k;
                }
            }
            ++widths_checked;
            if (!same) {
                if (mismatches == 0) {
                    if (pv.size() != ov.size()) {
                        std::printf("    %s mismatch at width=%d (exact_cut=%zu): painted_quads=%zu oracle_quads=%zu\n",
                                    sc.name, wi, exact_cut, pv.size() / 4, ov.size() / 4);
                    } else {
                        std::printf("    %s mismatch at width=%d (exact_cut=%zu): same quad_count=%zu but vertex %zu differs painted=(%.2f,%.2f uv %.4f,%.4f) oracle=(%.2f,%.2f uv %.4f,%.4f)\n",
                                    sc.name, wi, exact_cut, pv.size() / 4, diff_idx,
                                    static_cast<double>(pv[diff_idx].x), static_cast<double>(pv[diff_idx].y), static_cast<double>(pv[diff_idx].u), static_cast<double>(pv[diff_idx].v),
                                    static_cast<double>(ov[diff_idx].x), static_cast<double>(ov[diff_idx].y), static_cast<double>(ov[diff_idx].u), static_cast<double>(ov[diff_idx].v));
                    }
                }
                ++mismatches;
            }
        }
        std::printf("    %s: %d widths checked, %d mid-cluster cuts, %d mismatches (multi_unit_clusters=%d)\n",
                    sc.name, widths_checked, mid_cluster_cuts, mismatches, multi_unit_clusters);
        JAGE_CHECK(mid_cluster_cuts > 0 && mismatches == 0);
    }
}

namespace {
// The controls reference document with its theme, laid out at its reference size.
bool load_controls(ui::Document& doc, std::string_view extra_sheet = {}) {
    std::string markup;
    const std::string dir = JAGE_UI_FIXTURES;
    if (!jage::platform::read_text(dir + "/controls.uxml", markup)) return false;
    if (!extra_sheet.empty() && !doc.add_stylesheet(extra_sheet, "extra")) return false;
    if (!doc.load_markup(markup, "controls", [&](std::string_view path, std::string& out) { return jage::platform::read_text(jage::platform::join(dir, std::string(path)), out); })) return false;
    doc.set_size(320, 240);
    for (int i = 0; i < 3; ++i) (void)doc.update(1.0f / 60);
    return true;
}
// Two cascade results alike, their custom properties compared by content.
bool same_target(const ui::ComputedStyle& a, const ui::ComputedStyle& b) {
    const bool av = a.variables != nullptr && !a.variables->empty(), bv = b.variables != nullptr && !b.variables->empty();
    if (av != bv || (av && *a.variables != *b.variables)) return false;
    ui::ComputedStyle x = a, y = b;
    x.variables.reset();
    y.variables.reset();
    return x == y;
}
// A virtual list of 100 rows of 20 units in a 200 unit high panel.
bool load_list(ui::Document& doc) {
    if (!doc.load_markup(R"(<UI><ListView name="l" style="height: 200px; width: 200px"/></UI>)")) return false;
    ui::Element* list = doc.find("l");
    if (list == nullptr || !list->configure_list(100, 20)) return false;
    list->on_bind_row = [](ui::Element& row, std::size_t index) { row.set_text(index % 2 == 0 ? "even" : "odd"); };
    list->refresh_items();
    doc.set_size(300, 300);
    for (int i = 0; i < 3; ++i) (void)doc.update(1.0f / 60);
    return true;
}
// a class whose restyle substitutes var() into a colour, a two-word shorthand and rgb() words, read in place each restyle
const char* const kFlagSheet = ":root { --accent: #2060c0; --pad: 1px; --edge: rgb(255, 0, 0); }\n"
                               ".flag { background-color: var(--accent); padding: var(--pad) 3px; border-color: var(--edge) #00ff00; border-width: 1px 2px 3px 4px; }";
}  // namespace

// A state flip or a class change restyles the element and allocates nothing once warm, and the result is a fresh cascade's.
JAGE_TEST(cascade, a_state_flip_restyles_without_allocating) {
    struct Flip { const char* what; const char* element; std::function<void(ui::Document&, bool)> set; };
    const auto pseudo = [](const char* name, ui::Pseudo p) { return [name, p](ui::Document& d, bool on) { d.find(name)->set_pseudo(p, on); }; };
    const Flip controls[] = {
        {":hover", "ok", pseudo("ok", ui::Pseudo::Hover)},
        {":active", "ok", pseudo("ok", ui::Pseudo::Active)},
        {":focus", "ok", pseudo("ok", ui::Pseudo::Focus)},
        {":checked", "t", [](ui::Document& d, bool on) { d.find("t")->set_checked(on); }},
        {":disabled", "ok", pseudo("ok", ui::Pseudo::Disabled)},
        {"a class", "ok", [](ui::Document& d, bool on) { d.find("ok")->toggle_class("flag", on); }},
    };
    int failures = 0;
    for (const Flip& f : controls) {
        ui::Document doc;
        JAGE_CHECK(load_controls(doc, kFlagSheet));
        for (int i = 0; i < 4; ++i) { f.set(doc, true); (void)doc.update(1.0f / 60); f.set(doc, false); (void)doc.update(1.0f / 60); }
        f.set(doc, true);
        (void)doc.update(1.0f / 60);
        const std::uint64_t restyled = doc.last_style().elements;
        std::uint64_t count = 0;
        if (jage::test_alloc::counts()) {
            jage::test_alloc::start();
            for (int i = 0; i < 20; ++i) { f.set(doc, false); (void)doc.update(1.0f / 60); f.set(doc, true); (void)doc.update(1.0f / 60); }
            count = jage::test_alloc::stop().thread_count;
        }
        // printed, not asserted: microseconds an update after a flip takes, the least of five rounds of 40 flips
        double best_us = 1e30;
        for (int round = 0; round < 5; ++round) {
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 20; ++i) { f.set(doc, false); (void)doc.update(1.0f / 60); f.set(doc, true); (void)doc.update(1.0f / 60); }
            best_us = std::min(best_us, std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / 40);
        }
        ui::Document fresh;
        JAGE_CHECK(load_controls(fresh, kFlagSheet));
        f.set(fresh, true);
        (void)fresh.update(1.0f / 60);
        const bool same = same_target(doc.find(f.element)->target_style, fresh.find(f.element)->target_style);
        std::printf("    controls %s: %llu elements restyled a flip, %llu allocations over 40 flips, %.2f us an update, %s a fresh cascade\n", f.what, static_cast<unsigned long long>(restyled), static_cast<unsigned long long>(count), best_us, same ? "equal to" : "DIFFERS from");
        if (restyled == 0 || count != 0 || !same) ++failures;
    }
    // a row of a list: its :selected and its :hover
    const Flip rows[] = {
        {":selected", "row 1", [](ui::Document& d, bool on) { d.find("l")->set_selected_index(on ? 1 : 0); }},
        {":hover", "row 1", [](ui::Document& d, bool on) { const ui::Rect r = d.find("l")->children()[on ? 1 : 0]->box().world; d.pointer_move(ui::PointerEvent{r.x + 5, r.y + 5}); }},
    };
    for (const Flip& f : rows) {
        ui::Document doc;
        JAGE_CHECK(load_list(doc));
        for (int i = 0; i < 4; ++i) { f.set(doc, true); (void)doc.update(1.0f / 60); f.set(doc, false); (void)doc.update(1.0f / 60); }
        f.set(doc, true);
        (void)doc.update(1.0f / 60);
        const std::uint64_t restyled = doc.last_style().elements;
        std::uint64_t count = 0;
        if (jage::test_alloc::counts()) {
            jage::test_alloc::start();
            for (int i = 0; i < 20; ++i) { f.set(doc, false); (void)doc.update(1.0f / 60); f.set(doc, true); (void)doc.update(1.0f / 60); }
            count = jage::test_alloc::stop().thread_count;
        }
        ui::Document fresh;
        JAGE_CHECK(load_list(fresh));
        f.set(fresh, true);
        (void)fresh.update(1.0f / 60);
        const bool same = same_target(doc.find("l")->children()[1]->target_style, fresh.find("l")->children()[1]->target_style);
        std::printf("    list %s: %llu elements restyled a flip, %llu allocations over 40 flips, %s a fresh cascade\n", f.what, static_cast<unsigned long long>(restyled), static_cast<unsigned long long>(count), same ? "equal to" : "DIFFERS from");
        if (restyled == 0 || count != 0 || !same) ++failures;
    }
    // an element that declares a custom property of its own builds its variables anew on each restyle: kept, and counted here
    {
        ui::Document doc;
        JAGE_CHECK(doc.load_markup(R"x(<UI><Button name="b" text="b" style="--mine: #ff0000; color: var(--mine)"/></UI>)x"));
        doc.set_size(100, 100);
        for (int i = 0; i < 4; ++i) { doc.find("b")->set_pseudo(ui::Pseudo::Hover, i % 2 == 0); (void)doc.update(1.0f / 60); }
        std::uint64_t count = 0;
        if (jage::test_alloc::counts()) {
            jage::test_alloc::start();
            for (int i = 0; i < 40; ++i) { doc.find("b")->set_pseudo(ui::Pseudo::Hover, i % 2 == 0); (void)doc.update(1.0f / 60); }
            count = jage::test_alloc::stop().thread_count;
        }
        std::printf("    an element declaring its own custom property: %.1f allocations a restyle\n", static_cast<double>(count) / 40);
    }
    if (!jage::test_alloc::counts()) std::printf("    %s\n", jage::test_alloc::not_counted());
    JAGE_CHECK(failures == 0);
}

// A transition running allocates nothing a frame, and neither does a transition started after the last one ended.
JAGE_TEST(cascade, a_running_transition_allocates_nothing) {
    ui::Document doc;
    // a property name over 22 characters, which no standard library keeps inline: a restyle that rebuilds it allocates on every one
    JAGE_CHECK(load_controls(doc, "Button { transition: background-color 0.5s, border-color 0.25s ease-in, border-bottom-right-radius 0.3s; }"));
    ui::Element* ok = doc.find("ok");
    const auto run = [&](bool on, int frames) { ok->set_pseudo(ui::Pseudo::Hover, on); ok->set_pseudo(ui::Pseudo::Focus, on); for (int i = 0; i < frames; ++i) (void)doc.update(1.0f / 60); };
    // starts and ends of both, four times: the restyled styles a document swaps between its elements have each held the transitions
    for (int warm = 0; warm < 4; ++warm) { run(true, 60); run(false, 60); }
    ok->set_pseudo(ui::Pseudo::Hover, true);
    ok->set_pseudo(ui::Pseudo::Focus, true);
    std::uint64_t started = 0, running = 0;
    bool blending = false;
    if (jage::test_alloc::counts()) {
        jage::test_alloc::start();
        (void)doc.update(1.0f / 60);
        started = jage::test_alloc::stop().thread_count;
        blending = !ok->transitions.empty();
        jage::test_alloc::start();
        for (int i = 0; i < 20; ++i) (void)doc.update(1.0f / 60);
        running = jage::test_alloc::stop().thread_count;
    } else {
        (void)doc.update(1.0f / 60);
        blending = !ok->transitions.empty();
    }
    std::printf("    a start of two transitions: %llu allocations; 20 frames running: %llu\n", static_cast<unsigned long long>(started), static_cast<unsigned long long>(running));
    JAGE_CHECK(blending && started == 0 && running == 0);
}

// Consecutive variables-only blocks share the order of the next rule: at equal specificity they keep their source order, and a
// rule of that order after them wins over both; forty of them, so an unstable sort without the push index would mix them.
JAGE_TEST(cascade, tied_variable_blocks_keep_their_source_order) {
    std::string blocks;
    for (int i = 0; i < 40; ++i) { char b[64]; std::snprintf(b, sizeof b, ".t { --c: #0000%02x; }\n", i + 1); blocks += b; }
    ui::Document without_rule, with_rule;
    JAGE_CHECK(without_rule.add_stylesheet(blocks + "Label { color: var(--c); }", "sheet"));
    JAGE_CHECK(with_rule.add_stylesheet(blocks + ".t { --c: #aa0000; color: var(--c); }", "sheet"));
    for (ui::Document* doc : {&without_rule, &with_rule}) {
        JAGE_CHECK(doc->load_markup(R"(<UI><Label name="l" class="t"/></UI>)"));
        doc->set_size(100, 100);
        JAGE_CHECK(doc->update());
    }
    const ui::Stylesheet& sheet = without_rule.stylesheets()[1];
    JAGE_CHECK(sheet.scopes().size() == 40 && sheet.scopes().front().order == sheet.scopes().back().order);
    std::printf("    without the rule: %s; with it: %s\n", ui::color_text(without_rule.find("l")->style().color).c_str(), ui::color_text(with_rule.find("l")->style().color).c_str());
    JAGE_CHECK(ui::color_text(without_rule.find("l")->style().color) == "#000028");
    JAGE_CHECK(ui::color_text(with_rule.find("l")->style().color) == "#aa0000");
}

// The styles a restyle computes into pass from element to element: a Button with a long transition name, font family, cursor
// and image restyled in the same frame as elements that have none of them allocates nothing once warm.
JAGE_TEST(cascade, unlike_elements_restyled_in_one_frame_allocate_nothing) {
    const char* const sheet = "Button { transition: background-color 0.1s, border-bottom-right-radius 0.1s; font-family: AFamilyNameOfTwentySixChars; "
                              "cursor: a-cursor-name-of-twenty-six-c; background-image: url(\"images/an-image-path-over-22.png\"); }";
    ui::Document doc;
    JAGE_CHECK(load_controls(doc, sheet));
    ui::Element* ok = doc.find("ok");
    ui::Element* t = doc.find("t");
    ui::Element* tf = doc.find("tf");
    ok->set_attribute("lang", "x-a-language-tag-of-33-characters");  // the language travels with the styles as well
    const auto flip = [&](bool on) {
        ok->set_pseudo(ui::Pseudo::Hover, on);
        t->set_checked(on);
        tf->set_pseudo(ui::Pseudo::Focus, !on);
        (void)doc.update(1.0f / 60);
    };
    for (int i = 0; i < 8; ++i) { flip(true); flip(false); }
    flip(true);
    const std::uint64_t restyled = doc.last_style().elements;
    std::uint64_t count = 0;
    if (jage::test_alloc::counts()) {
        jage::test_alloc::start();
        for (int i = 0; i < 20; ++i) { flip(false); flip(true); }
        count = jage::test_alloc::stop().thread_count;
    } else {
        std::printf("    %s\n", jage::test_alloc::not_counted());
    }
    ui::Document fresh;
    JAGE_CHECK(load_controls(fresh, sheet));
    fresh.find("ok")->set_attribute("lang", "x-a-language-tag-of-33-characters");
    fresh.find("ok")->set_pseudo(ui::Pseudo::Hover, true);
    fresh.find("t")->set_checked(true);
    (void)fresh.update(1.0f / 60);
    const bool same = same_target(ok->target_style, fresh.find("ok")->target_style) && same_target(t->target_style, fresh.find("t")->target_style);
    std::printf("    a Button, a Toggle and a field restyled in one frame: %llu elements a frame, %llu allocations over 40 frames, %s a fresh cascade\n",
                static_cast<unsigned long long>(restyled), static_cast<unsigned long long>(count), same ? "equal to" : "DIFFERS from");
    JAGE_CHECK(restyled >= 3 && count == 0 && same && ok->target_style.transitions.size() == 2 && ok->target_style.font_family == "AFamilyNameOfTwentySixChars" && ok->target_style.language == "x-a-language-tag-of-33-characters");
}
