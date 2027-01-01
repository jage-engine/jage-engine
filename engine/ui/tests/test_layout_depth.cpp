#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "jage/test/test.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/layout.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/style.hpp"
#include "jage/ui/stylesheet.hpp"

namespace {
namespace ui = jage::ui;

bool near(float a, float b, float eps = 0.5f) { return std::fabs(a - b) <= eps; }
}  // namespace

JAGE_TEST(layout_depth, stylesheet_parses_and_validates_all_new_properties) {
    ui::Stylesheet good;
    std::vector<ui::StyleIssue> issues;
    const bool ok = good.parse(R"(
        :root {
            --c1: #ff0000;
            --c2: #0000ff;
            --gap-x: 12px;
            --sh: rgba(0, 0, 0, 0.4);
        }
        .box {
            display: grid;
            grid-template-columns: 80px repeat(2, 1fr) minmax(40px, 20%);
            grid-template-rows: auto 100px;
            grid-auto-columns: 50px;
            grid-auto-rows: minmax(24px, auto);
            grid-auto-flow: row dense;
            grid-column: 1 / span 2;
            grid-row: 1 / -1;
            justify-items: center;
            justify-self: end;
            aspect-ratio: 16 / 9;
            gap: 8px var(--gap-x);
            row-gap: 10px;
            column-gap: 14px;
            z-index: -3;
            box-shadow: 0 4px 12px 2px var(--sh), inset 0 1px 0 #ffffff;
            background-image: linear-gradient(135deg, var(--c1) 10%, #00ff00, var(--c2) 90%);
        }
        .rad {
            background-image: radial-gradient(circle closest-side at 25% 75%, #ffffff, #000000);
            aspect-ratio: 1.5;
            z-index: auto;
            box-shadow: none;
        }
        .rep {
            grid-template-columns: repeat(auto-fill, minmax(100px, 1fr));
            grid-template-rows: repeat(auto-fit, 40px);
            background-image: repeating-linear-gradient(to bottom right, #ff0000 0px, #0000ff 20px);
        }
    )", issues, "good.uss");
    JAGE_CHECK(ok && issues.empty());

    // Invalid values must be rejected and reported as StyleIssues.
    ui::Stylesheet bad;
    std::vector<ui::StyleIssue> bad_issues;
    (void)bad.parse(R"(
        .bad {
            aspect-ratio: 0 / 9;
            gap: -4px;
            z-index: 1.5;
            box-shadow: 10px;
            box-shadow: 0 4px -2px #000000;
            grid-template-columns: minmax(1fr, 100px);
            grid-template-rows: repeat(0, 50px);
            grid-column: 0;
            background-image: linear-gradient(90deg, #ff0000);
            background-image: radial-gradient(bogus-shape, #ff0000, #0000ff);
        }
    )", bad_issues, "bad.uss");
    JAGE_CHECK(bad_issues.size() == 10);
}

JAGE_TEST(layout_depth, flex_gap_row_and_column_including_wrap_and_grow) {
    // Row with column-gap and flex-grow
    {
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(
            ".row { flex-direction: row; width: 320px; height: 60px; column-gap: 10px; }"
            ".a { flex-grow: 1; height: 40px; }", "row.uss"));
        JAGE_CHECK(doc.load_markup("<UI><VisualElement class=\"row\"><VisualElement name=\"a\" class=\"a\"/><VisualElement name=\"b\" class=\"a\"/><VisualElement name=\"c\" class=\"a\"/></VisualElement></UI>"));
        doc.set_size(400, 200);
        JAGE_CHECK(doc.update());
        // 320 - 2*10 = 300 -> three 100px items at x = 0, 110, 220
        JAGE_CHECK(near(doc.find("a")->box().world.x, 0) && near(doc.find("a")->box().world.width, 100));
        JAGE_CHECK(near(doc.find("b")->box().world.x, 110) && near(doc.find("b")->box().world.width, 100));
        JAGE_CHECK(near(doc.find("c")->box().world.x, 220) && near(doc.find("c")->box().world.width, 100));
    }
    // Wrapping flex with row-gap and column-gap (gap shorthand)
    {
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(
            ".wrap { flex-direction: row; flex-wrap: wrap; width: 150px; gap: 12px 10px; align-content: flex-start; }"
            ".it { width: 70px; height: 30px; }", "wrap.uss"));
        JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"w\" class=\"wrap\"><VisualElement name=\"i0\" class=\"it\"/><VisualElement name=\"i1\" class=\"it\"/><VisualElement name=\"i2\" class=\"it\"/></VisualElement></UI>"));
        doc.set_size(300, 200);
        JAGE_CHECK(doc.update());
        // 70 + 10 + 70 = 150 fits two on row 0; i2 wraps to row 1 at y = 30 + 12 = 42
        JAGE_CHECK(near(doc.find("i0")->box().world.x, 0) && near(doc.find("i0")->box().world.y, 0));
        JAGE_CHECK(near(doc.find("i1")->box().world.x, 80) && near(doc.find("i1")->box().world.y, 0));
        JAGE_CHECK(near(doc.find("i2")->box().world.x, 0) && near(doc.find("i2")->box().world.y, 42));
        JAGE_CHECK(near(doc.find("w")->box().world.height, 72));
    }
    // Column with percentage row-gap
    {
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(
            ".col { flex-direction: column; width: 100px; height: 200px; row-gap: 10%; }"
            ".it { height: 40px; }", "col.uss"));
        JAGE_CHECK(doc.load_markup("<UI><VisualElement class=\"col\"><VisualElement name=\"a\" class=\"it\"/><VisualElement name=\"b\" class=\"it\"/></VisualElement></UI>"));
        doc.set_size(200, 200);
        JAGE_CHECK(doc.update());
        // 10% of 200 = 20px -> b starts at y = 60
        JAGE_CHECK(near(doc.find("a")->box().world.y, 0) && near(doc.find("b")->box().world.y, 60));
    }
}

JAGE_TEST(layout_depth, aspect_ratio_across_flex_absolute_and_clamps) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(
        .root { width: 320px; height: 500px; flex-direction: column; }
        .fill-col { aspect-ratio: 16 / 9; }
        .fixed-w { width: 160px; aspect-ratio: 16 / 9; }
        .clamped { width: 160px; aspect-ratio: 16 / 9; min-height: 120px; }
        .row { flex-direction: row; height: 200px; }
        .fixed-h { height: 80px; aspect-ratio: 2; }
        .abs { position: absolute; left: 10px; top: 10px; width: 100px; aspect-ratio: 4 / 3; }
    )", "ar.uss"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="root">
        <VisualElement name="fill" class="fill-col"/>
        <VisualElement name="fw" class="fixed-w"/>
        <VisualElement name="cl" class="clamped"/>
        <VisualElement class="row">
            <VisualElement name="rfw" class="fixed-w"/>
            <VisualElement name="rfh" class="fixed-h"/>
        </VisualElement>
        <VisualElement name="abs" class="abs"/>
    </VisualElement></UI>)"));
    doc.set_size(400, 600);
    JAGE_CHECK(doc.update());
    // Stretched to 320px width -> 320 / (16/9) = 180px height
    JAGE_CHECK(near(doc.find("fill")->box().world.width, 320) && near(doc.find("fill")->box().world.height, 180));
    JAGE_CHECK(near(doc.find("fw")->box().world.width, 160) && near(doc.find("fw")->box().world.height, 90));
    JAGE_CHECK(near(doc.find("cl")->box().world.width, 160) && near(doc.find("cl")->box().world.height, 120));
    // Inside a 200px-tall row with default align-items: stretch, explicit width + aspect-ratio keeps 90px height
    JAGE_CHECK(near(doc.find("rfw")->box().world.width, 160) && near(doc.find("rfw")->box().world.height, 90));
    JAGE_CHECK(near(doc.find("rfh")->box().world.width, 160) && near(doc.find("rfh")->box().world.height, 80));
    JAGE_CHECK(near(doc.find("abs")->box().world.width, 100) && near(doc.find("abs")->box().world.height, 75));
}

JAGE_TEST(layout_depth, grid_tracks_repeat_minmax_spans_dense_and_alignment) {
    // Explicit tracks, fr, minmax, span, negative line -1, gaps, justify-self/align-self
    {
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(R"(
            .g {
                display: grid;
                width: 420px;
                height: 220px;
                grid-template-columns: 100px 1fr 2fr;
                grid-template-rows: 60px 1fr;
                row-gap: 20px;
                column-gap: 10px;
            }
            .hdr { grid-column: 1 / -1; grid-row: 1; }
            .nav { grid-column: 1; grid-row: 2; }
            .mid { grid-column: 2; grid-row: 2; width: 40px; height: 40px; justify-self: center; align-self: end; }
            .main { grid-column: 3; grid-row: 2; }
        )", "g1.uss"));
        JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="g">
            <VisualElement name="hdr" class="hdr"/>
            <VisualElement name="nav" class="nav"/>
            <VisualElement name="mid" class="mid"/>
            <VisualElement name="main" class="main"/>
        </VisualElement></UI>)"));
        doc.set_size(500, 300);
        JAGE_CHECK(doc.update());
        // Columns: 420 - 2*10 - 100 = 300 -> 1fr = 100, 2fr = 200 -> col x = 0, 110, 220
        // Rows: 220 - 20 - 60 = 140 -> row y = 0 (60px), 80 (140px)
        JAGE_CHECK(near(doc.find("hdr")->box().world.x, 0) && near(doc.find("hdr")->box().world.width, 420) && near(doc.find("hdr")->box().world.height, 60));
        JAGE_CHECK(near(doc.find("nav")->box().world.x, 0) && near(doc.find("nav")->box().world.y, 80) && near(doc.find("nav")->box().world.width, 100) && near(doc.find("nav")->box().world.height, 140));
        // mid is 40x40 centered horizontally in [110..210] -> x=140, end vertically in [80..220] -> y=180
        JAGE_CHECK(near(doc.find("mid")->box().world.x, 140) && near(doc.find("mid")->box().world.y, 180));
        JAGE_CHECK(near(doc.find("main")->box().world.x, 220) && near(doc.find("main")->box().world.width, 200) && near(doc.find("main")->box().world.height, 140));
    }
    // auto-fill vs auto-fit collapse
    {
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(R"(
            .fill { display: grid; width: 320px; grid-template-columns: repeat(auto-fill, minmax(100px, 1fr)); column-gap: 10px; grid-auto-rows: 40px; }
            .fit { display: grid; width: 320px; grid-template-columns: repeat(auto-fit, minmax(100px, 1fr)); column-gap: 10px; grid-auto-rows: 40px; }
        )", "g2.uss"));
        JAGE_CHECK(doc.load_markup(R"(<UI>
            <VisualElement class="fill"><VisualElement name="f0"/><VisualElement name="f1"/></VisualElement>
            <VisualElement class="fit"><VisualElement name="t0"/><VisualElement name="t1"/></VisualElement>
        </UI>)"));
        doc.set_size(400, 200);
        JAGE_CHECK(doc.update());
        // 320px fits 3 tracks of min 100px with 10px gap: auto-fill keeps 3 tracks of 100px; auto-fit collapses 3rd empty track -> 2 tracks of (320-10)/2 = 155px
        JAGE_CHECK(near(doc.find("f0")->box().world.width, 100) && near(doc.find("f1")->box().world.x, 110));
        JAGE_CHECK(near(doc.find("t0")->box().world.width, 155) && near(doc.find("t1")->box().world.x, 165));
    }
    // Dense auto-placement backfills holes
    {
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(R"(
            .g { display: grid; width: 300px; grid-template-columns: repeat(3, 100px); grid-auto-rows: 50px; grid-auto-flow: row dense; }
            .wide { grid-column: span 2; }
        )", "g3.uss"));
        JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="g">
            <VisualElement name="a" class="wide"/>
            <VisualElement name="b" class="wide"/>
            <VisualElement name="c"/>
        </VisualElement></UI>)"));
        doc.set_size(400, 200);
        JAGE_CHECK(doc.update());
        // a occupies (0,0..1), b wraps to (1,0..1), c backfills hole at (0,2)!
        JAGE_CHECK(near(doc.find("a")->box().world.x, 0) && near(doc.find("a")->box().world.y, 0));
        JAGE_CHECK(near(doc.find("b")->box().world.x, 0) && near(doc.find("b")->box().world.y, 50));
        JAGE_CHECK(near(doc.find("c")->box().world.x, 200) && near(doc.find("c")->box().world.y, 0));
    }
}

JAGE_TEST(layout_depth, z_index_paint_order_and_hit_testing_match) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(
        .root { width: 200px; height: 200px; z-index: 0; }
        .box { position: absolute; left: 20px; top: 20px; width: 100px; height: 100px; }
        .first-high { z-index: 10; background-color: #ff0000; }
        .second-mid { z-index: 2; background-color: #00ff00; }
        .third-neg { z-index: -1; background-color: #0000ff; }
        .wrap { position: relative; }
        .hoisted { position: absolute; left: 20px; top: 20px; width: 100px; height: 100px; z-index: 15; background-color: #ffff00; }
        .iso-parent { position: absolute; left: 20px; top: 20px; width: 100px; height: 100px; z-index: 1; background-color: #800080; }
        .iso-child { position: absolute; left: 0; top: 0; width: 100px; height: 100px; z-index: 999; background-color: #ffa500; }
    )", "z.uss"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="root">
        <VisualElement name="high" class="box first-high"/>
        <VisualElement name="mid" class="box second-mid"/>
        <VisualElement name="neg" class="box third-neg"/>
        <VisualElement name="iso" class="iso-parent"><VisualElement name="iso_child" class="iso-child"/></VisualElement>
        <VisualElement name="wrap" class="wrap"><VisualElement name="hoisted" class="hoisted"/></VisualElement>
    </VisualElement></UI>)"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update());

    // Hit testing at (50, 50) picks hoisted (z=15) over high (z=10) over mid (z=2) over iso_child (inside z=1) over neg (z=-1).
    JAGE_CHECK(ui::pick(doc.root(), 50, 50) == doc.find("hoisted"));
    doc.find("hoisted")->set_picking(false);
    JAGE_CHECK(ui::pick(doc.root(), 50, 50) == doc.find("high"));
    doc.find("high")->set_picking(false);
    JAGE_CHECK(ui::pick(doc.root(), 50, 50) == doc.find("mid"));
    doc.find("mid")->set_picking(false);
    JAGE_CHECK(ui::pick(doc.root(), 50, 50) == doc.find("iso_child"));
    doc.find("iso_child")->set_picking(false);
    doc.find("iso")->set_picking(false);
    JAGE_CHECK(ui::pick(doc.root(), 50, 50) == doc.find("neg"));

    // Paint order in DrawList matches exact back-to-front order: neg, iso, iso_child, mid, high, hoisted.
    auto fonts = std::make_shared<ui::FontSet>();
    ui::Painter painter(fonts);
    ui::DrawList dl;
    painter.paint(doc, dl);
    std::vector<std::uint32_t> quad_colors;
    for (std::size_t i = 0; i < dl.vertices().size(); i += 4) quad_colors.push_back(dl.vertices()[i].color);
    JAGE_CHECK(quad_colors.size() == 6);
    if (quad_colors.size() == 6) {
        JAGE_CHECK(quad_colors[0] == ui::Color::rgba(0, 0, 1, 1).packed());
        JAGE_CHECK(quad_colors[1] == ui::Color::rgba(128.0f / 255.0f, 0, 128.0f / 255.0f, 1).packed());
        JAGE_CHECK(quad_colors[2] == ui::Color::rgba(1, 165.0f / 255.0f, 0, 1).packed());
        JAGE_CHECK(quad_colors[3] == ui::Color::rgba(0, 1, 0, 1).packed());
        JAGE_CHECK(quad_colors[4] == ui::Color::rgba(1, 0, 0, 1).packed());
        JAGE_CHECK(quad_colors[5] == ui::Color::rgba(1, 1, 0, 1).packed());
    }
}

// An absolute box between top and bottom measures its width at that height, not at its parent's.
JAGE_TEST(layout_depth, absolute_box_between_top_and_bottom_takes_the_width_of_its_columns) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(
        .root { width: 400px; height: 200px; }
        .abs { position: absolute; top: 40px; bottom: 40px; flex-direction: column; flex-wrap: wrap; align-content: flex-start; }
        .tile { width: 50px; height: 60px; flex-shrink: 0; }
    )", "abs.uss"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="root"><VisualElement name="abs" class="abs">
        <VisualElement class="tile"/><VisualElement class="tile"/><VisualElement name="third" class="tile"/>
    </VisualElement></VisualElement></UI>)"));
    doc.set_size(400, 200);
    JAGE_CHECK(doc.update());
    // three tiles of 60 px: two fit into 120 px, so there are two columns; the parent's 200 px would give one of 50 px
    JAGE_CHECK(near(doc.find("abs")->box().world.height, 120) && near(doc.find("abs")->box().world.width, 100));
    JAGE_CHECK(near(doc.find("third")->box().world.x, 50) && near(doc.find("third")->box().world.y, 40));
}

JAGE_TEST(layout_depth, a_transition_keeps_the_pixel_stops_of_a_gradient) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(
        .card { width: 100px; height: 20px; background-image: linear-gradient(90deg, #ff0000 10px, #0000ff 30px); transition: background-image 1s linear; }
        .card.hot { background-image: linear-gradient(90deg, #ff0000 30px, #0000ff 90px); }
        .card.part { background-image: linear-gradient(90deg, #ff0000 20%, #0000ff 80%); }
    )", "px.uss"));
    JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"c\" class=\"card\"/><VisualElement name=\"d\" class=\"card\"/></UI>"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update(0.0));
    doc.find("c")->add_class("hot");
    doc.find("d")->add_class("part");
    JAGE_CHECK(doc.update(0.25));
    const auto is = [&](const char* name, float first, float second, bool px) {
        const auto& s = doc.find(name)->style().background_gradient.stops;
        return s.size() == 2 && s[0].is_px == px && s[1].is_px == px && near(s[0].position, first, 0.01f) && near(s[1].position, second, 0.01f);
    };
    JAGE_CHECK(is("c", 15, 45, true) && is("d", 10, 30, true));
    JAGE_CHECK(doc.update(0.5));
    JAGE_CHECK(is("c", 25, 75, true) && is("d", 0.2f, 0.8f, false));  // pixels never blend with fractions: they change at the half
}

JAGE_TEST(layout_depth, transitions_blend_gradients_box_shadow_gap_and_aspect_ratio) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(
        :root { --a: #ff0000; --b: #0000ff; }
        .card {
            width: 100px;
            aspect-ratio: 1;
            gap: 4px;
            box-shadow: 0 2px 4px #000000;
            background-image: linear-gradient(0deg, var(--a), var(--b));
            transition: background-image 1s linear, box-shadow 1s linear, gap 1s linear, aspect-ratio 1s linear;
        }
        .card.hot {
            aspect-ratio: 3;
            gap: 24px;
            box-shadow: 0 12px 24px #ffffff;
            background-image: linear-gradient(180deg, #00ff00, #ffff00, #ffffff);
        }
    )", "tr.uss"));
    JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"c\" class=\"card\"/></UI>"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update(0.0));
    ui::Element* c = doc.find("c");
    JAGE_CHECK(c != nullptr);
    c->add_class("hot");
    JAGE_CHECK(doc.update(0.5));
    const ui::ComputedStyle& mid = c->style();
    JAGE_CHECK(near(mid.aspect_ratio, 2.0f, 0.05f));
    JAGE_CHECK(near(mid.row_gap.value, 14.0f, 0.5f) && near(mid.column_gap.value, 14.0f, 0.5f));
    JAGE_CHECK(mid.box_shadows.size() == 1 && near(mid.box_shadows[0].offset_y, 7.0f, 0.5f) && near(mid.box_shadows[0].blur, 14.0f, 0.5f) && near(mid.box_shadows[0].color.r, 0.5f, 0.05f));
    JAGE_CHECK(mid.background_gradient.valid() && near(mid.background_gradient.angle_deg, 90.0f, 1.0f));
    JAGE_CHECK(mid.background_gradient.stops.size() == 3);
    JAGE_CHECK(near(mid.background_gradient.stops[0].color.r, 0.5f, 0.05f) && near(mid.background_gradient.stops[0].color.g, 0.5f, 0.05f));
}

JAGE_TEST(layout_depth, draw_list_batches_shadows_and_deduplicates_gradient_ramps) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(R"(
        .row { flex-direction: row; gap: 8px; }
        .tile {
            width: 40px; height: 40px; border-radius: 6px;
            background-color: #202020;
            box-shadow: 0 4px 8px rgba(0, 0, 0, 0.5);
        }
        .grad {
            width: 40px; height: 40px; border-radius: 6px;
            background-image: linear-gradient(90deg, #ff0000, #0000ff);
        }
    )", "batch.uss"));
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement class="row">
        <VisualElement class="tile"/><VisualElement class="tile"/><VisualElement class="tile"/>
        <VisualElement class="grad"/><VisualElement class="grad"/><VisualElement class="grad"/>
    </VisualElement></UI>)"));
    doc.set_size(400, 100);
    JAGE_CHECK(doc.update());
    auto fonts = std::make_shared<ui::FontSet>();
    ui::Painter painter(fonts);
    ui::DrawList dl;
    painter.paint(doc, dl);
    // The three shadows and three tiles sample nothing and join the three gradients on their one ramp.
    JAGE_CHECK(dl.gradient_ramps().size() == 1);
    JAGE_CHECK(dl.draw_count() == 1);
    if (dl.draw_count() == 1 && dl.gradient_ramps().size() == 1) {
        const ui::DrawBatch& batch = dl.batches().front();
        JAGE_CHECK(batch.untextured && batch.index_count == 9 * 6);
        JAGE_CHECK(batch.texture != 0 && batch.texture == dl.gradient_ramps().front().key);
    }
}

JAGE_TEST(layout_depth, grid_lines_and_spans_clamp_to_the_largest_template) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(
        ".g { display: grid; width: 300px; grid-auto-columns: 1px; grid-auto-rows: 1px; }"
        ".far { grid-column: 5000; grid-row: 1; }"
        ".wide { grid-column: 1 / span 5000; grid-row: 1; }"
        ".back { grid-column: -5000; grid-row: 1; }", "far.uss"));
    JAGE_CHECK(doc.load_markup("<UI><VisualElement class=\"g\"><VisualElement name=\"far\" class=\"far\"/><VisualElement name=\"wide\" class=\"wide\"/><VisualElement name=\"back\" class=\"back\"/></VisualElement></UI>"));
    doc.set_size(400, 200);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.find("far")->style().grid_column_start.value == 257 && near(doc.find("far")->box().world.x, 256));
    JAGE_CHECK(doc.find("wide")->style().grid_column_end.value == 256 && near(doc.find("wide")->box().world.width, 256));
    JAGE_CHECK(doc.find("back")->style().grid_column_start.value == -257 && near(doc.find("back")->box().world.x, 0));
}

JAGE_TEST(layout_depth, a_flexible_track_is_at_least_as_large_as_its_content) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(
        ".g { display: grid; width: 200px; height: 100px; grid-template-columns: 1fr 1fr; grid-template-rows: 1fr 1fr; }"
        ".big { width: 150px; height: 70px; flex-shrink: 0; }"
        ".clip { overflow: hidden; }"
        ".full { width: 100%; }", "fr.uss"));
    JAGE_CHECK(doc.load_markup("<UI>"
        "<VisualElement class=\"g\"><VisualElement name=\"a\"><VisualElement class=\"big\"/></VisualElement><VisualElement name=\"b\"/></VisualElement>"
        "<VisualElement class=\"g\"><VisualElement name=\"c\" class=\"clip\"><VisualElement class=\"big\"/></VisualElement><VisualElement name=\"d\" class=\"full\"/></VisualElement>"
        "</UI>"));
    doc.set_size(400, 300);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(near(doc.find("a")->box().world.width, 150) && near(doc.find("a")->box().world.height, 70));
    JAGE_CHECK(near(doc.find("b")->box().world.x, 150) && near(doc.find("b")->box().world.width, 50));
    JAGE_CHECK(near(doc.find("c")->box().world.width, 100) && near(doc.find("d")->box().world.width, 100));
}

JAGE_TEST(layout_depth, a_stacked_element_keeps_its_round_hit_shape_and_its_decoration) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(
        ".round { position: absolute; left: 0; top: 0; width: 80px; height: 80px; border-radius: 40px; }"
        ".above { position: absolute; left: 30px; top: 30px; width: 10px; height: 10px; z-index: 3; }", "round.uss"));
    JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"round\" class=\"round\"><VisualElement name=\"above\" class=\"above\"/></VisualElement></UI>"));
    doc.set_size(100, 100);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(ui::pick(doc.root(), 3, 3) != doc.find("round") && ui::pick(doc.root(), 12, 40) == doc.find("round") && ui::pick(doc.root(), 35, 35) == doc.find("above"));
    int round = 0, above = 0;
    doc.paint_decoration = [&](const ui::Element& e, ui::DrawList&, const ui::Rect&) { round += &e == doc.find("round"); above += &e == doc.find("above"); };
    ui::Painter painter(std::make_shared<ui::FontSet>());
    ui::DrawList dl;
    painter.paint(doc, dl);
    JAGE_CHECK(round == 1 && above == 1);
}

// Bug: beside a z-index the marks of the plain elements came after everything, over a popup that covers them.
JAGE_TEST(layout_depth, a_mark_lies_over_what_stands_in_its_element_and_under_a_popup) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(
        ".all { position: absolute; left: 0; top: 0; width: 80px; height: 80px; }"
        ".fill { background-color: #00ff00; } .still { background-color: #00ffff; z-index: 0; } .popup { background-color: #0000ff; z-index: 5; }", "mark.uss"));
    JAGE_CHECK(doc.load_markup(R"(<UI>
        <VisualElement name="outer" class="all"><VisualElement name="button" class="all"><VisualElement class="all fill"/><VisualElement class="all still"/></VisualElement></VisualElement>
        <VisualElement name="beside" class="all"/>
        <VisualElement class="all popup"/>
    </UI>)"));
    doc.set_size(100, 100);
    JAGE_CHECK(doc.update());
    doc.paint_decoration = [&](const ui::Element& e, ui::DrawList& out, const ui::Rect& at) {
        if (&e == doc.find("button")) out.rect(at, ui::Color::rgba(1, 0, 0, 1));
        else if (&e == doc.find("outer")) out.rect(at, ui::Color::rgba(1, 1, 0, 1));
        else if (&e == doc.find("beside")) out.rect(at, ui::Color::rgba(1, 0, 1, 1));
    };
    ui::Painter painter(std::make_shared<ui::FontSet>());
    ui::DrawList dl;
    painter.paint(doc, dl);
    std::vector<std::uint32_t> drawn;
    for (std::size_t i = 0; i < dl.vertices().size(); i += 4) drawn.push_back(dl.vertices()[i].color);
    const std::vector<std::uint32_t> wanted = {ui::Color::rgba(0, 1, 0, 1).packed(), ui::Color::rgba(0, 1, 1, 1).packed(), ui::Color::rgba(1, 0, 0, 1).packed(),
                                               ui::Color::rgba(1, 1, 0, 1).packed(), ui::Color::rgba(1, 0, 1, 1).packed(), ui::Color::rgba(0, 0, 1, 1).packed()};
    JAGE_CHECK(drawn == wanted);
}

namespace {
struct Cells { std::size_t col = 0, row = 0, cols = 1, rows = 1; bool at_col = false, at_row = false; };

// CSS dense placement in rows of `width` columns by the letter: each item from the first cell on.
void place_dense(std::vector<Cells>& items, std::size_t width) {
    for (const Cells& it : items) width = std::max(width, it.cols + (it.at_col ? it.col : 0));
    std::vector<std::vector<bool>> full;
    const auto free_at = [&](const Cells& it, std::size_t row, std::size_t col) {
        for (std::size_t r = row; r < row + it.rows; ++r)
            for (std::size_t c = col; c < col + it.cols; ++c)
                if (r < full.size() && c < full[r].size() && full[r][c]) return false;
        return true;
    };
    const auto take = [&](Cells& it, std::size_t row, std::size_t col) {
        it.row = row;
        it.col = col;
        width = std::max(width, col + it.cols);
        if (full.size() < row + it.rows) full.resize(row + it.rows);
        for (std::size_t r = row; r < row + it.rows; ++r) {
            if (full[r].size() < col + it.cols) full[r].resize(col + it.cols);
            for (std::size_t c = col; c < col + it.cols; ++c) full[r][c] = true;
        }
    };
    for (Cells& it : items) if (it.at_col && it.at_row) take(it, it.row, it.col);
    for (Cells& it : items) {
        if (!it.at_row || it.at_col) continue;
        std::size_t c = 0;
        while (!free_at(it, it.row, c)) ++c;
        take(it, it.row, c);
    }
    for (Cells& it : items) {
        if (it.at_row) continue;
        for (std::size_t r = 0, c = it.at_col ? it.col : 0;;) {
            if (c + it.cols <= width && free_at(it, r, c)) { take(it, r, c); break; }
            if (it.at_col || ++c + it.cols > width) { ++r; c = it.at_col ? it.col : 0; }
        }
    }
}
}  // namespace

JAGE_TEST(layout_depth, dense_placement_takes_the_first_free_place_for_every_mix_of_spans_and_lines) {
    std::uint32_t seed = 7;
    const auto next = [&](std::uint32_t n) { seed = seed * 1664525u + 1013904223u; return static_cast<std::size_t>((seed >> 16) % n); };
    std::size_t apart = 0;
    for (int grid = 0; grid < 24; ++grid) {
        const bool columns = grid % 2 == 1;
        std::vector<Cells> items(120);
        std::string markup = std::string("<UI><VisualElement class=\"") + (columns ? "c" : "r") + "\">";
        for (std::size_t i = 0; i < items.size(); ++i) {
            Cells& it = items[i];
            it.cols = 1 + next(3);
            it.rows = 1 + next(3);
            it.at_col = next(5) == 0;
            it.at_row = next(6) == 0;
            if (it.at_col) it.col = next(6);
            if (it.at_row) it.row = next(12);
            const auto axis = [](bool at, std::size_t line, std::size_t span) { return (at ? std::to_string(line + 1) + " / " : std::string()) + "span " + std::to_string(span); };
            // a grid that fills columns is the same one with its axes changed
            const std::string across = axis(it.at_col, it.col, it.cols), down = axis(it.at_row, it.row, it.rows);
            markup += "<VisualElement name=\"i" + std::to_string(i) + "\" style=\"grid-column: " + (columns ? down : across) + "; grid-row: " + (columns ? across : down) + ";\"/>";
        }
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(".r, .c { display: grid; grid-auto-rows: 10px; grid-auto-columns: 10px; align-self: flex-start; }"
                                      ".r { grid-template-columns: repeat(8, 10px); grid-auto-flow: row dense; } .c { grid-template-rows: repeat(8, 10px); grid-auto-flow: column dense; }", "dense.uss"));
        JAGE_CHECK(doc.load_markup(markup + "</VisualElement></UI>"));
        doc.set_size(4000, 4000);
        JAGE_CHECK(doc.update());
        place_dense(items, 8);
        for (std::size_t i = 0; i < items.size(); ++i) {
            const ui::Rect at = doc.find("i" + std::to_string(i))->box().world;
            const auto x = static_cast<float>(items[i].col * 10), y = static_cast<float>(items[i].row * 10);
            if (!near(at.x, columns ? y : x) || !near(at.y, columns ? x : y)) ++apart;
        }
    }
    if (apart != 0) std::printf("    %zu items stand elsewhere\n", apart);
    JAGE_CHECK(apart == 0);
}

// Bug: every item of a dense grid looked for its place from the first cell on, 5 * 10^7 cells for 10,000 items in every pass.
JAGE_TEST(layout_depth, a_dense_grid_of_ten_thousand_items_looks_at_each_cell_a_few_times) {
    const auto cells = [](const char* flow, const char* item) {
        std::string markup = std::string("<UI><VisualElement style=\"display: grid; grid-auto-rows: 4px; grid-auto-columns: 4px; ") + flow + "\">";
        for (int i = 0; i < 10'000; ++i) markup += std::string("<VisualElement style=\"") + item + "\"/>";
        ui::Document doc;
        JAGE_CHECK(doc.load_markup(markup + "</VisualElement></UI>"));
        doc.set_size(800, 600);
        JAGE_CHECK(doc.update());
        const std::uint64_t looked = doc.last_layout().grid_cells;
        std::printf("    %s %s: %llu cells\n", flow, item, static_cast<unsigned long long>(looked));
        return looked;
    };
    const std::uint64_t most = 10'000 * 20;  // a few passes, each two looks an item
    JAGE_CHECK(cells("grid-template-columns: repeat(20, 4px); grid-auto-flow: row dense;", "height: 4px;") < most);
    JAGE_CHECK(cells("grid-template-rows: repeat(20, 4px); grid-auto-flow: column dense;", "height: 4px;") < most);
    JAGE_CHECK(cells("grid-template-columns: repeat(20, 4px); grid-auto-flow: row dense;", "grid-column: 3;") < most);
    JAGE_CHECK(cells("grid-template-columns: repeat(20, 4px); grid-auto-flow: row;", "grid-row: 2;") < most);
}

JAGE_TEST(layout_depth, a_radial_stop_in_pixels_is_measured_to_the_right_of_the_centre) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(".r { width: 100px; height: 200px; background-image: radial-gradient(ellipse farthest-side, #ff0000 0px, #0000ff 50px); }", "radial.uss"));
    JAGE_CHECK(doc.load_markup("<UI><VisualElement class=\"r\"/></UI>"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update());
    ui::Painter painter(std::make_shared<ui::FontSet>());
    ui::DrawList dl;
    painter.paint(doc, dl);
    JAGE_CHECK(dl.gradient_ramps().size() == 1);
    if (dl.gradient_ramps().size() == 1) JAGE_CHECK(std::abs(static_cast<int>(dl.gradient_ramps()[0].rgba[128 * 4]) - 127) <= 2);
}

JAGE_TEST(layout_depth, an_inline_gap_and_its_parts_count_in_the_order_they_were_set) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"a\"/></UI>"));
    ui::Element* e = doc.find("a");
    const auto said = [&](std::string_view property) { return std::string(ui::declared_value(e->inline_style(), property)); };
    e->set_inline_property("row-gap", "4px");
    e->set_inline_property("gap", "10px 20px");
    JAGE_CHECK(said("row-gap") == "10px" && said("column-gap") == "20px" && e->inline_style().size() == 1);
    e->set_inline_property("row-gap", "6px");
    doc.set_size(100, 100);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(near(e->style().row_gap.value, 6) && near(e->style().column_gap.value, 20) && said("row-gap") == "6px" && said("column-gap") == "20px");
    e->set_inline_property("gap", "8px");
    JAGE_CHECK(said("row-gap") == "8px" && said("column-gap") == "8px" && e->inline_style().size() == 1);
    e->set_inline_property("grid-column", "2 / span 3");
    e->set_inline_property("grid-row", "4");
    JAGE_CHECK(said("grid-column-start") == "2" && said("grid-column-end") == "span 3" && said("grid-row-start") == "4" && said("grid-row-end") == "auto");
}

JAGE_TEST(layout_depth, an_editor_sheet_uses_tokens_and_stays_inside_its_section) {
    ui::Stylesheet sheet;
    std::vector<ui::StyleIssue> issues;
    JAGE_CHECK(!sheet.parse("/* 3px */\n.x {\n width: -1.5px;\n color: #fed;\n background-color: rgba(1,2,3,1);\n border-color: var(--red) gray;\n}", issues, "editor/Test.uss", nullptr, "card"));
    JAGE_CHECK(sheet.name() == "editor/Test.uss" && issues.size() == 4);
    if (issues.size() == 4) JAGE_CHECK(issues[0].line == 3 && issues[1].line == 4 && issues[2].line == 5 && issues[3].line == 6);
    issues.clear();
    ui::Stylesheet tokens;
    JAGE_CHECK(!tokens.parse(":root { --ink: #123; }", issues, "a", nullptr, "card") && !issues.empty());
    issues.clear();
    ui::Stylesheet good;
    JAGE_CHECK(good.parse(".x, Label { width: 0px; color: var(--red); }", issues, "a", nullptr, "card") && issues.empty());
    JAGE_CHECK(good.rules().size() == 1 && good.rules()[0].selectors.size() == 2);
    if (!good.rules().empty()) for (const auto& selector : good.rules()[0].selectors)
        JAGE_CHECK(selector.parts.size() == 2 && selector.parts[0].classes.size() == 1 && selector.parts[0].classes[0] == "card");
}
