#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>

#include "jage/assets/vector.hpp"
#include "jage/test/test.hpp"

#include "../src/vector/svg_internal.hpp"

// SVG 2 stroke shape (13.5), CSS Masking 1, CSS Transforms 1; the 4x4 sample grid sits at the odd eighths of a pixel.

namespace a = jage::assets;

namespace {

std::string svg_doc(const std::string& body, const std::string& root_attrs = "") {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" viewBox=\"0 0 100 100\" " + root_attrs + ">" + body + "</svg>";
}
a::VectorDocument parse(const std::string& text) {
    a::VectorDocument doc;
    std::string error;
    if (!a::parse_svg(text, doc, error)) doc = a::VectorDocument{};
    return doc;
}
a::Image render(const std::string& body, const std::string& root_attrs = "") { return a::rasterize_vector(parse(svg_doc(body, root_attrs)), 100, 100); }
const std::uint8_t* px(const a::Image& img, std::uint32_t x, std::uint32_t y) { return img.pixels.data() + (static_cast<std::size_t>(y) * img.width + x) * 4; }
bool is(const a::Image& img, std::uint32_t x, std::uint32_t y, int r, int g, int b, int al, int tol = 1) {
    const std::uint8_t* c = px(img, x, y);
    return std::abs(c[0] - r) <= tol && std::abs(c[1] - g) <= tol && std::abs(c[2] - b) <= tol && std::abs(c[3] - al) <= tol;
}
bool empty(const a::Image& img, std::uint32_t x, std::uint32_t y) { return px(img, x, y)[3] == 0; }
bool red(const a::Image& img, std::uint32_t x, std::uint32_t y) { return is(img, x, y, 255, 0, 0, 255, 0); }

// ---- the arcs line join (SVG 2 editor's draft 13.5.5, 13.5.7, 13.5.8 and 13.5.9)

JAGE_TEST(svg_stroke, miter_limit_bevel_clip_and_arcs) {
    // a right angle has a miter length of 1 / sin(45 degrees) = 1.414 stroke widths. Over the limit, miter becomes a bevel
    const std::string path = "<path d=\"M20 80 V40 H60\" fill=\"none\" stroke=\"#f00\" stroke-width=\"20\"";
    JAGE_CHECK(empty(render(path + " stroke-miterlimit=\"1.4\"/>"), 10, 30));
    JAGE_CHECK(red(render(path + " stroke-miterlimit=\"1.5\"/>"), 10, 30));
    JAGE_CHECK(empty(render(path + " stroke-miterlimit=\"0\"/>"), 10, 30) && empty(render(path + " stroke-miterlimit=\"0.5\"/>"), 10, 30));  // every miter exceeds a limit under 1
    JAGE_CHECK(empty(render(path + " stroke-miterlimit=\"1\"/>"), 13, 35) && red(render(path + " stroke-miterlimit=\"1\"/>"), 15, 36));  // the bevel still ends at the chord
    // miter-clip cuts the miter at limit * half the width from the corner (14.14 away): 14 leaves the tip pixel, 10 cuts it
    JAGE_CHECK(red(render(path + " stroke-linejoin=\"miter-clip\" stroke-miterlimit=\"1.4\"/>"), 10, 30));
    JAGE_CHECK(empty(render(path + " stroke-linejoin=\"miter-clip\" stroke-miterlimit=\"1\"/>"), 10, 30));
    JAGE_CHECK(red(render(path + " stroke-linejoin=\"miter-clip\" stroke-miterlimit=\"1\"/>"), 15, 36) && red(render(path + " stroke-linejoin=\"miter-clip\" stroke-miterlimit=\"1\"/>"), 13, 34));
    // within the limit miter-clip is the miter
    JAGE_CHECK(red(render(path + " stroke-linejoin=\"miter-clip\" stroke-miterlimit=\"4\"/>"), 10, 30));
    // arcs of two straight segments (both curvatures zero) is miter-clip (13.5.7 of the editor's draft)
    JAGE_CHECK(red(render(path + " stroke-linejoin=\"arcs\" stroke-miterlimit=\"1.4\"/>"), 10, 30) && empty(render(path + " stroke-linejoin=\"arcs\" stroke-miterlimit=\"1\"/>"), 10, 30));
    // a negative limit is invalid and ignored: the inherited 4 applies, which is enough for a right angle
    JAGE_CHECK(red(render(path + " stroke-miterlimit=\"-1\"/>"), 10, 30));
    // 20 degrees, 6 wide: miter length 1 / sin(10 degrees) = 5.76 widths, a bevel at the initial limit 4, a miter at 6
    const std::string sharp = "<path d=\"M10 67.05 L50 60 L10 52.95\" fill=\"none\" stroke=\"#f00\" stroke-width=\"6\"";
    JAGE_CHECK(empty(render(sharp + "/>"), 54, 60) && red(render(sharp + "/>"), 49, 60));
    JAGE_CHECK(red(render(sharp + " stroke-miterlimit=\"6\"/>"), 60, 59) && red(render(sharp + " stroke-miterlimit=\"6\"/>"), 60, 60) && empty(render(sharp + " stroke-miterlimit=\"6\"/>"), 70, 60));
}

JAGE_TEST(svg_stroke, arcs_join_extends_the_edges_with_their_curvature) {
    // Two quadratics meet at (50, 50), curvature 1/40 (13.5.8), 20 wide: the outer circles of radius 30 meet at y 68.284
    const std::string path = "<path d=\"M21.716 50 Q35.858 35.858 50 50 Q64.142 35.858 78.284 50\" fill=\"none\" stroke=\"#f00\" stroke-width=\"20\"";
    const a::Image arcs = render(path + " stroke-linejoin=\"arcs\"/>");
    // x in [49, 51) at y 64..65 lies inside the join region; below the meeting point (y >= 69) nothing is drawn
    JAGE_CHECK(red(arcs, 49, 64) && red(arcs, 50, 64) && red(arcs, 49, 62) && red(arcs, 50, 58) && empty(arcs, 50, 69) && empty(arcs, 50, 70) && empty(arcs, 49, 69));
    // the same path with the other joins: the miter ends at 64.14 (the pixel row 64 is almost empty), the round join at 60
    JAGE_CHECK(empty(render(path + " stroke-linejoin=\"round\"/>"), 50, 64) && empty(render(path + " stroke-linejoin=\"bevel\"/>"), 50, 60));
    JAGE_CHECK(!red(render(path + " stroke-linejoin=\"miter\"/>"), 50, 64) && !red(render(path + " stroke-linejoin=\"miter-clip\"/>"), 50, 64));
    // the miter limit: a limit of 1.4 cuts the join with the line y = 50 + 1.4 * 10 = 64 perpendicular to the bisector
    const a::Image clipped = render(path + " stroke-linejoin=\"arcs\" stroke-miterlimit=\"1.4\"/>");
    JAGE_CHECK(red(clipped, 49, 62) && red(clipped, 50, 63) && empty(clipped, 50, 64) && empty(clipped, 49, 64));
    // a curvature above 2 / stroke-width falls back to round: radius 8 < 10, the join is the circle around v
    const std::string tight = "<path d=\"M33.029 55.657 Q44.343 44.343 50 50 Q55.657 44.343 66.971 55.657\" fill=\"none\" stroke=\"#f00\" stroke-width=\"20\"";
    const a::Image fallback = render(tight + " stroke-linejoin=\"arcs\"/>");
    JAGE_CHECK(red(fallback, 50, 58) && empty(fallback, 50, 61) && !empty(render(tight + " stroke-linejoin=\"miter-clip\"/>"), 50, 61));  // the miter-clip tip of these steep curves ends near 62.5
}

JAGE_TEST(svg_stroke, arcs_join_of_a_line_and_a_curve_and_the_adjusted_circles) {
    // a line meets a curve (curvature 1/20): the circle of radius 30 around (30, 50) meets the edge y = 40 at x = 58.28
    const std::string path = "<path d=\"M10 50 H50 Q50 70 10 70\" fill=\"none\" stroke=\"#f00\" stroke-width=\"20\"";
    const a::Image arcs = render(path + " stroke-linejoin=\"arcs\"/>");
    JAGE_CHECK(red(arcs, 58, 42) && red(arcs, 57, 41) && red(arcs, 52, 40) && empty(arcs, 59, 41) && empty(arcs, 59, 40) && empty(arcs, 58, 39));
    // the miter fills the whole corner square
    JAGE_CHECK(red(render(path + " stroke-linejoin=\"miter\"/>"), 59, 41) && red(render(path + " stroke-linejoin=\"miter\"/>"), 59, 40));
    // curvature 1/12 on both sides (13.5.9): radii grow from 2 to 24.14 until the circles touch at y = 74.14
    const std::string close = "<path d=\"M24.544 58.485 Q41.515 41.515 50 50 Q58.485 41.515 75.456 58.485\" fill=\"none\" stroke=\"#f00\" stroke-width=\"20\"";
    const a::Image adjusted = render(close + " stroke-linejoin=\"arcs\"/>");
    JAGE_CHECK(red(adjusted, 49, 66) && red(adjusted, 50, 60) && !empty(adjusted, 49, 70) && empty(adjusted, 50, 76) && empty(adjusted, 49, 76));
}

JAGE_TEST(svg_stroke, arcs_join_u_turns_and_the_parallel_tangent_rectangle) {
    // 13.5.7: both curvatures zero is miter-clip; a U-turn is cut at the limit (20 wide, limit 2: x 60..80, y 40..60)
    for (const char* join : {"arcs", "miter-clip"}) {
        const a::Image u = render(std::string("<path d=\"M20 50 H60 H20\" fill=\"none\" stroke=\"#f00\" stroke-width=\"20\" stroke-miterlimit=\"2\" stroke-linejoin=\"") + join + "\"/>");
        JAGE_CHECK(red(u, 79, 50) && red(u, 79, 40) && red(u, 79, 59) && empty(u, 80, 50) && empty(u, 79, 39) && empty(u, 79, 60) && red(u, 60, 50));
    }
    // miter and bevel draw nothing beyond the end point of a U-turn
    JAGE_CHECK(empty(render("<path d=\"M20 50 H60 H20\" fill=\"none\" stroke=\"#f00\" stroke-width=\"20\" stroke-linejoin=\"miter\"/>"), 61, 50));
    // 13.5.9: curved legs whose circles cannot be made to touch (parallel tangents) also give the rectangle
    a::VecPolylines flat;
    flat.contours.push_back({a::VecPoint{0, 0}, a::VecPoint{10, 0}, a::VecPoint{0, 0}});
    flat.closed.push_back(false);
    flat.corner.push_back({1, 1, 1});
    flat.curvature.push_back({a::VecCurvature{0, 0.05}, a::VecCurvature{0.05, 0.05}, a::VecCurvature{0.05, 0}});
    a::svgx::StrokeParams prm;
    prm.width = 10; prm.join = a::VecJoin::Arcs; prm.miter_limit = 2;
    a::VecPolylines out;
    a::svgx::stroke_polylines(flat, prm, nullptr, out);
    float max_x = -1e30f;
    for (const auto& poly : out.contours) for (const a::VecPoint& q : poly) max_x = std::max(max_x, q.x);
    JAGE_CHECK(std::fabs(max_x - 20.0f) < 1e-4f);  // 10 + limit * half the width = 10 + 2 * 5
}

// ---- 13.5.6: stroke-dasharray and stroke-dashoffset

JAGE_TEST(svg_stroke, dash_array_and_offset) {
    // M10 50 H90, 10 wide: dashes along x. The array 20 10 gives dashes at 10..30, 40..60, 70..90
    const std::string line = "<path d=\"M10 50 H90\" fill=\"none\" stroke=\"#f00\" stroke-width=\"10\"";
    const a::Image d = render(line + " stroke-dasharray=\"20 10\"/>");
    JAGE_CHECK(red(d, 10, 50) && red(d, 29, 50) && empty(d, 30, 50) && empty(d, 39, 50) && red(d, 40, 50) && red(d, 59, 50) && empty(d, 60, 50) && empty(d, 69, 50) && red(d, 70, 50) && red(d, 89, 50) && empty(d, 90, 50) && empty(d, 9, 50));
    JAGE_CHECK(red(d, 20, 45) && red(d, 20, 54) && empty(d, 20, 44) && empty(d, 20, 55));
    // an offset of 5 starts 5 into the pattern: dashes 10..25, 35..55, 65..85
    const a::Image o = render(line + " stroke-dasharray=\"20 10\" stroke-dashoffset=\"5\"/>");
    JAGE_CHECK(red(o, 10, 50) && red(o, 24, 50) && empty(o, 25, 50) && empty(o, 34, 50) && red(o, 35, 50) && red(o, 54, 50) && empty(o, 55, 50) && empty(o, 64, 50) && red(o, 65, 50) && red(o, 84, 50) && empty(o, 85, 50));
    // a negative offset -5 is the offset 25: 5 more units of the gap, then dashes 15..35, 45..65, 75..90
    const a::Image n = render(line + " stroke-dasharray=\"20 10\" stroke-dashoffset=\"-5\"/>");
    JAGE_CHECK(empty(n, 10, 50) && empty(n, 14, 50) && red(n, 15, 50) && red(n, 34, 50) && empty(n, 35, 50) && empty(n, 44, 50) && red(n, 45, 50) && red(n, 64, 50) && empty(n, 65, 50) && red(n, 75, 50) && red(n, 89, 50));
    // an odd list is repeated: 10 is 10 10
    const a::Image odd = render(line + " stroke-dasharray=\"10\"/>");
    JAGE_CHECK(red(odd, 10, 50) && red(odd, 19, 50) && empty(odd, 20, 50) && empty(odd, 29, 50) && red(odd, 30, 50) && red(odd, 70, 50) && empty(odd, 80, 50));
    const a::Image three = render(line + " stroke-dasharray=\"10 5 5\"/>");  // 10 5 5 10 5 5: on 10..20, off 20..25, on 25..30, off 30..40, on 40..45, off 45..50
    JAGE_CHECK(red(three, 19, 50) && empty(three, 22, 50) && red(three, 27, 50) && empty(three, 35, 50) && red(three, 42, 50) && empty(three, 47, 50) && red(three, 55, 50));
    // commas, units and percentages (a percentage is of the normalised diagonal of the viewport, 100 here)
    JAGE_CHECK(red(render(line + " stroke-dasharray=\"20px,10px\"/>"), 29, 50) && empty(render(line + " stroke-dasharray=\"20px,10px\"/>"), 30, 50));
    JAGE_CHECK(red(render(line + " stroke-dasharray=\"20% 10%\"/>"), 29, 50) && empty(render(line + " stroke-dasharray=\"20% 10%\"/>"), 30, 50));
    JAGE_CHECK(red(render(line + " stroke-dasharray=\"15pt 7.5pt\"/>"), 29, 50) && empty(render(line + " stroke-dasharray=\"15pt 7.5pt\"/>"), 30, 50));  // 15pt = 20px
    // a negative value makes the list invalid (solid), as do all zeros, `none` and an unparsable list
    for (const char* bad : {"20 -10", "0 0", "0", "none", "a b", "", "20 10 x"})
        JAGE_CHECK(red(render(line + " stroke-dasharray=\"" + bad + "\"/>"), 35, 50) && red(render(line + " stroke-dasharray=\"" + bad + "\"/>"), 85, 50));
    // dashes restart on every subpath
    const a::Image two = render("<path d=\"M10 30 H90 M10 70 H90\" fill=\"none\" stroke=\"#f00\" stroke-width=\"10\" stroke-dasharray=\"20 30\" stroke-dashoffset=\"5\"/>");
    JAGE_CHECK(red(two, 10, 30) && red(two, 10, 70) && empty(two, 25, 30) && empty(two, 25, 70) && red(two, 60, 30) && red(two, 60, 70));
    // each dash has the caps: round ones reach half the width past both ends
    const a::Image rc = render(line + " stroke-dasharray=\"20 30\" stroke-linecap=\"round\"/>");
    JAGE_CHECK(red(rc, 7, 49) && red(rc, 32, 49) && empty(rc, 4, 50) && empty(rc, 36, 50) && red(rc, 57, 50));
}

JAGE_TEST(svg_stroke, path_length_scales_the_dash_pattern) {
    // the path is 80 long; pathLength 40 doubles every length: 10 5 is 20 10
    const a::Image d = render("<path d=\"M10 50 H90\" pathLength=\"40\" fill=\"none\" stroke=\"#f00\" stroke-width=\"10\" stroke-dasharray=\"10 5\"/>");
    JAGE_CHECK(red(d, 10, 50) && red(d, 29, 50) && empty(d, 30, 50) && empty(d, 39, 50) && red(d, 40, 50) && red(d, 59, 50) && empty(d, 60, 50) && red(d, 70, 50));
    // the offset is scaled the same way: 2.5 is 5
    const a::Image o = render("<path d=\"M10 50 H90\" pathLength=\"40\" fill=\"none\" stroke=\"#f00\" stroke-width=\"10\" stroke-dasharray=\"10 5\" stroke-dashoffset=\"2.5\"/>");
    JAGE_CHECK(red(o, 24, 50) && empty(o, 25, 50) && red(o, 35, 50));
    // the scale is the ratio of the real length, in user units, whatever the transform: a scale(2) group changes nothing
    const a::Image t = render("<g transform=\"scale(2)\"><path d=\"M5 25 H45\" pathLength=\"40\" fill=\"none\" stroke=\"#f00\" stroke-width=\"5\" stroke-dasharray=\"10 5\"/></g>");
    JAGE_CHECK(red(t, 10, 50) && red(t, 29, 50) && empty(t, 30, 50) && red(t, 40, 50));
    // a pathLength of zero or less is ignored
    const a::Image z = render("<path d=\"M10 50 H90\" pathLength=\"0\" fill=\"none\" stroke=\"#f00\" stroke-width=\"10\" stroke-dasharray=\"10 10\"/>");
    JAGE_CHECK(red(z, 15, 50) && empty(z, 25, 50) && red(z, 35, 50));
}

JAGE_TEST(svg_stroke, dots_from_zero_length_dashes) {
    // dasharray 0 20 with round caps: a dot of the stroke width at 10, 30, 50, 70, 90
    const std::string line = "<path d=\"M10 50 H90\" fill=\"none\" stroke=\"#f00\" stroke-width=\"10\" stroke-dasharray=\"0 20\"";
    const a::Image dots = render(line + " stroke-linecap=\"round\"/>");
    // (the dash positions of 13.5.6 stop at the end of the path, so there is no dot at 90)
    JAGE_CHECK(red(dots, 10, 50) && red(dots, 8, 49) && red(dots, 30, 50) && red(dots, 50, 49) && red(dots, 70, 50) && empty(dots, 90, 50) && empty(dots, 20, 50) && empty(dots, 40, 50) && empty(dots, 15, 50) && empty(dots, 10, 56));
    JAGE_CHECK(empty(render(line + "/>"), 10, 50) && empty(render(line + "/>"), 30, 50));  // butt caps: nothing
    const a::Image squares = render(line + " stroke-linecap=\"square\"/>");
    JAGE_CHECK(red(squares, 5, 45) && red(squares, 14, 54) && empty(squares, 15, 50) && empty(squares, 4, 50) && red(squares, 30, 45));
}

JAGE_TEST(svg_stroke, a_dash_through_the_start_of_a_closed_contour_is_one_dash) {
    // the square 20..80 is 240 long: dashes 0..50, 100..150, 200..250. The last one runs through the start corner (20, 20) into the first
    const std::string sq = "<path d=\"M20 20 H80 V80 H20 Z\" fill=\"none\" stroke=\"#f00\" stroke-width=\"10\" stroke-dasharray=\"50 50\"";
    const a::Image img = render(sq + "/>");
    JAGE_CHECK(red(img, 15, 15));                      // one dash around the corner: a miter join, not two butt caps
    JAGE_CHECK(red(img, 50, 15) && red(img, 15, 30) && empty(img, 15, 70));  // the left side is dashed from y 60 up to the corner
    JAGE_CHECK(red(img, 84, 84) && red(img, 82, 65) && red(img, 60, 83));  // the second dash goes around (80, 80)
    JAGE_CHECK(empty(img, 85, 15) && empty(img, 80, 20) && empty(img, 75, 20));  // the gap around (80, 20)
    // with round joins the corner is round
    JAGE_CHECK(empty(render(sq + " stroke-linejoin=\"round\"/>"), 15, 15) && red(render(sq + " stroke-linejoin=\"round\"/>"), 18, 18));
}

JAGE_TEST(svg_stroke, stroke_properties_inherit_and_take_css_wide_keywords) {
    const std::string path = "<path d=\"M20 50 H60\" fill=\"none\" stroke=\"#f00\" stroke-width=\"20\"";
    JAGE_CHECK(red(render("<g stroke-linecap=\"square\">" + path + "/></g>"), 10, 50));  // inherited
    JAGE_CHECK(empty(render("<g stroke-linecap=\"square\">" + path + " style=\"stroke-linecap:initial\"/></g>"), 10, 50));
    JAGE_CHECK(red(render("<g stroke-linecap=\"square\">" + path + " style=\"stroke-linecap:inherit\"/></g>"), 10, 50));
    JAGE_CHECK(red(render("<g stroke-linecap=\"square\">" + path + " style=\"stroke-linecap:unset\"/></g>"), 10, 50));
    JAGE_CHECK(red(render("<g stroke-linecap=\"square\">" + path + " stroke-linecap=\"bogus\"/></g>"), 10, 50));  // an invalid value is dropped: the inherited one applies
    JAGE_CHECK(red(render("<g stroke-linecap=\"square\">" + path + " style=\"stroke-linecap:round;stroke-linecap:bogus\"/></g>"), 11, 49) && empty(render("<g stroke-linecap=\"square\">" + path + " style=\"stroke-linecap:round;stroke-linecap:bogus\"/></g>"), 11, 41));
    const std::string dashed = "<path d=\"M10 50 H90\" fill=\"none\" stroke=\"#f00\" stroke-width=\"10\"";
    JAGE_CHECK(empty(render("<g stroke-dasharray=\"20 10\">" + dashed + "/></g>"), 35, 50));
    JAGE_CHECK(red(render("<g stroke-dasharray=\"20 10\">" + dashed + " style=\"stroke-dasharray:none\"/></g>"), 35, 50));
    JAGE_CHECK(empty(render("<g stroke-dasharray=\"20 10\">" + dashed + " style=\"stroke-dasharray:inherit\"/></g>"), 35, 50));
    JAGE_CHECK(empty(render("<g stroke-dasharray=\"20 10\" stroke-dashoffset=\"5\">" + dashed + "/></g>"), 30, 50) && red(render("<g stroke-dasharray=\"20 10\" stroke-dashoffset=\"5\">" + dashed + "/></g>"), 35, 50));
    JAGE_CHECK(red(render("<g stroke-linejoin=\"round\"><path d=\"M20 80 V40 H60\" fill=\"none\" stroke=\"#f00\" stroke-width=\"20\" style=\"stroke-linejoin:initial\"/></g>"), 10, 30));  // initial is miter
    // stroke-width takes lengths and percentages of the viewport diagonal
    JAGE_CHECK(red(render("<path d=\"M10 50 H90\" fill=\"none\" stroke=\"#f00\" stroke-width=\"10%\"/>"), 50, 45) && empty(render("<path d=\"M10 50 H90\" fill=\"none\" stroke=\"#f00\" stroke-width=\"10%\"/>"), 50, 44));
    JAGE_CHECK(red(render("<path d=\"M10 50 H90\" fill=\"none\" stroke=\"#f00\" stroke-width=\"7.5pt\"/>"), 50, 45) && empty(render("<path d=\"M10 50 H90\" fill=\"none\" stroke=\"#f00\" stroke-width=\"7.5pt\"/>"), 50, 44));  // 7.5pt = 10px
}

// ---- CSS Masking 1 section 5 and 6: clip-path and the clipPath element

JAGE_TEST(svg_clip, a_clip_path_keeps_the_inside_of_its_shapes) {
    const std::string defs = "<defs><clipPath id=\"c\"><rect x=\"20\" y=\"20\" width=\"40\" height=\"40\"/></clipPath></defs>";
    const a::Image img = render(defs + "<rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#c)\"/>");
    JAGE_CHECK(red(img, 20, 20) && red(img, 59, 59) && red(img, 40, 40) && empty(img, 19, 30) && empty(img, 60, 30) && empty(img, 30, 19) && empty(img, 30, 60) && empty(img, 5, 5) && empty(img, 80, 80));
    // the silhouettes of several children are united; fill, stroke and opacity of the children do not matter
    const std::string two = "<defs><clipPath id=\"c\"><rect x=\"10\" y=\"10\" width=\"20\" height=\"20\" fill=\"none\" stroke=\"blue\" opacity=\"0.1\"/><circle cx=\"70\" cy=\"70\" r=\"20\" fill=\"#00f\"/></clipPath></defs>";
    const a::Image u = render(two + "<rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#c)\"/>");
    JAGE_CHECK(red(u, 20, 20) && red(u, 70, 70) && red(u, 55, 70) && empty(u, 50, 50) && empty(u, 5, 5) && empty(u, 70, 45) && empty(u, 52, 52));
    // the element's own paint is clipped, whatever its stroke: the stroke outside the clip is gone too
    const a::Image stroked = render(defs + "<rect x=\"30\" y=\"30\" width=\"20\" height=\"20\" fill=\"none\" stroke=\"#f00\" stroke-width=\"20\" clip-path=\"url(#c)\"/>");
    JAGE_CHECK(red(stroked, 25, 25) && red(stroked, 55, 55) && empty(stroked, 15, 25) && empty(stroked, 65, 55));
    // an empty clipPath clips everything away, a reference to nothing clips nothing
    JAGE_CHECK(empty(render("<defs><clipPath id=\"e\"/></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#e)\"/>"), 50, 50));
    JAGE_CHECK(red(render("<rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#missing)\"/>"), 50, 50));
    JAGE_CHECK(red(render("<g id=\"g\"/><rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#g)\"/>"), 50, 50));  // not a clipPath: no clipping
    JAGE_CHECK(red(render("<rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"none\"/>"), 50, 50));
    // the clip-path property in a style sheet
    const a::Image sheet = render("<style>.k{clip-path:url(#c)}</style>" + defs + "<rect class=\"k\" width=\"100\" height=\"100\" fill=\"#f00\"/>");
    JAGE_CHECK(red(sheet, 30, 30) && empty(sheet, 70, 70));
    // children that are not shapes, and shapes hidden by display or visibility, do not contribute
    const std::string odd = "<defs><clipPath id=\"c\"><g><rect width=\"100\" height=\"100\"/></g><rect width=\"100\" height=\"100\" display=\"none\"/><rect width=\"100\" height=\"100\" visibility=\"hidden\"/><rect x=\"40\" y=\"40\" width=\"20\" height=\"20\"/></clipPath></defs>";
    const a::Image o = render(odd + "<rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#c)\"/>");
    JAGE_CHECK(red(o, 50, 50) && empty(o, 10, 10) && empty(o, 90, 90));
    // visibility is inherited and a child can undo it
    const a::Image vis = render("<g visibility=\"hidden\"><rect width=\"100\" height=\"100\" fill=\"#f00\"/><rect x=\"40\" y=\"40\" width=\"20\" height=\"20\" fill=\"#f00\" visibility=\"visible\"/></g>");
    JAGE_CHECK(red(vis, 50, 50) && empty(vis, 10, 10));
    // use inside a clipPath that points at a shape works
    const a::Image use = render("<defs><rect id=\"r\" x=\"40\" y=\"40\" width=\"20\" height=\"20\"/><clipPath id=\"c\"><use href=\"#r\"/></clipPath></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#c)\"/>");
    JAGE_CHECK(red(use, 50, 50) && empty(use, 30, 30));
}

JAGE_TEST(svg_clip, clip_rule_and_clip_path_units) {
    // two nested squares wind the same way: clip-rule nonzero keeps the middle, evenodd cuts a hole (6.2). The rule that counts is on the shape
    const std::string two = "M10 10 H90 V90 H10 Z M30 30 H70 V70 H30 Z";
    const a::Image nz = render("<defs><clipPath id=\"c\"><path d=\"" + two + "\"/></clipPath></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#c)\"/>");
    JAGE_CHECK(red(nz, 50, 50) && red(nz, 15, 15) && empty(nz, 5, 5));
    const a::Image eo = render("<defs><clipPath id=\"c\"><path clip-rule=\"evenodd\" d=\"" + two + "\"/></clipPath></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#c)\"/>");
    JAGE_CHECK(empty(eo, 50, 50) && red(eo, 15, 15) && red(eo, 80, 80) && empty(eo, 5, 5));
    // fill-rule on the shape does not count, clip-rule on the referencing element does not either (6.2)
    JAGE_CHECK(red(render("<defs><clipPath id=\"c\"><path fill-rule=\"evenodd\" d=\"" + two + "\"/></clipPath></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#c)\"/>"), 50, 50));
    JAGE_CHECK(red(render("<defs><clipPath id=\"c\"><path d=\"" + two + "\"/></clipPath></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" clip-rule=\"evenodd\" clip-path=\"url(#c)\"/>"), 50, 50));
    // clip-rule is inherited into the clipPath from its ancestors (not from the referencing element)
    JAGE_CHECK(empty(render("<g clip-rule=\"evenodd\"><defs><clipPath id=\"c\"><path d=\"" + two + "\"/></clipPath></defs></g><rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#c)\"/>"), 50, 50));
    // clipPathUnits objectBoundingBox: the content is in the unit square of the bounding box of the clipped element
    const std::string half = "<defs><clipPath id=\"c\" clipPathUnits=\"objectBoundingBox\"><rect x=\"0\" y=\"0\" width=\"0.5\" height=\"1\"/></clipPath></defs>";
    const a::Image b = render(half + "<rect x=\"20\" y=\"20\" width=\"40\" height=\"40\" fill=\"#f00\" clip-path=\"url(#c)\"/>");
    JAGE_CHECK(red(b, 20, 20) && red(b, 39, 59) && empty(b, 40, 40) && empty(b, 59, 30) && empty(b, 19, 30));
    // the box of a group is the union of its children's geometry, stroke excluded
    const a::Image g = render(half + "<g clip-path=\"url(#c)\"><rect x=\"10\" y=\"10\" width=\"20\" height=\"20\" fill=\"#f00\"/><rect x=\"70\" y=\"70\" width=\"20\" height=\"20\" fill=\"#00f\" stroke=\"#00f\" stroke-width=\"10\"/></g>");
    JAGE_CHECK(red(g, 10, 10) && red(g, 29, 29) && empty(g, 50, 10) && empty(g, 80, 80) && empty(g, 52, 60));  // the box is 10..90, so the half is x < 50
    // an empty bounding box with objectBoundingBox units: nothing is left
    JAGE_CHECK(empty(render(half + "<path d=\"M10 50 H90\" stroke=\"#f00\" stroke-width=\"10\" clip-path=\"url(#c)\"/>"), 30, 50));
    // a transform on the clipPath element applies to its content
    const a::Image t = render("<defs><clipPath id=\"c\" transform=\"translate(50 0)\"><rect width=\"30\" height=\"100\"/></clipPath></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#c)\"/>");
    JAGE_CHECK(red(t, 50, 50) && red(t, 79, 50) && empty(t, 49, 50) && empty(t, 80, 50));
}

JAGE_TEST(svg_clip, nested_clip_paths_intersect) {
    // a clip-path on the clipPath element intersects with its content (6.1)
    const std::string defs = "<defs><clipPath id=\"left\"><rect width=\"50\" height=\"100\"/></clipPath><clipPath id=\"top\" clip-path=\"url(#left)\"><rect width=\"100\" height=\"50\"/></clipPath></defs>";
    const a::Image c = render(defs + "<rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#top)\"/>");
    JAGE_CHECK(red(c, 25, 25) && empty(c, 75, 25) && empty(c, 25, 75) && empty(c, 75, 75));
    // a clip-path on a child clips that child before the union
    const std::string ch = "<defs><clipPath id=\"left\"><rect width=\"50\" height=\"100\"/></clipPath><clipPath id=\"u\"><rect width=\"100\" height=\"30\" clip-path=\"url(#left)\"/><rect y=\"70\" width=\"100\" height=\"30\"/></clipPath></defs>";
    const a::Image u = render(ch + "<rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#u)\"/>");
    JAGE_CHECK(red(u, 25, 10) && empty(u, 75, 10) && red(u, 75, 80) && red(u, 25, 80) && empty(u, 50, 50));
    // clips on a group and on an element inside it are both applied
    const std::string both = "<defs><clipPath id=\"a\"><rect x=\"0\" y=\"0\" width=\"60\" height=\"100\"/></clipPath><clipPath id=\"b\"><rect x=\"40\" y=\"0\" width=\"60\" height=\"100\"/></clipPath></defs>";
    const a::Image g = render(both + "<g clip-path=\"url(#a)\"><rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#b)\"/></g>");
    JAGE_CHECK(red(g, 40, 50) && red(g, 59, 50) && empty(g, 39, 50) && empty(g, 60, 50));
    // a clipPath that clips itself is an error: the element is not drawn
    JAGE_CHECK(empty(render("<defs><clipPath id=\"s\" clip-path=\"url(#s)\"><rect width=\"100\" height=\"100\"/></clipPath></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#s)\"/>"), 50, 50));
    JAGE_CHECK(empty(render("<defs><clipPath id=\"p\" clip-path=\"url(#q)\"><rect width=\"100\" height=\"100\"/></clipPath><clipPath id=\"q\" clip-path=\"url(#p)\"><rect width=\"100\" height=\"100\"/></clipPath></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#p)\"/>"), 50, 50));
}

JAGE_TEST(svg_clip, basic_shapes) {
    // the reference box of an SVG element is its stroke box: here the 100 x 100 rect
    const std::string r = "<rect width=\"100\" height=\"100\" fill=\"#f00\"";
    const a::Image circle = render(r + " clip-path=\"circle(20px at 50px 50px)\"/>");
    JAGE_CHECK(red(circle, 50, 50) && red(circle, 50, 32) && red(circle, 36, 50) && empty(circle, 50, 28) && empty(circle, 50, 75) && empty(circle, 10, 10));
    const a::Image percent = render(r + " clip-path=\"circle(25% at 50% 50%)\"/>");  // 25% of sqrt((100^2 + 100^2) / 2) = 25
    JAGE_CHECK(red(percent, 50, 28) && empty(percent, 50, 22) && red(percent, 74, 50) && empty(percent, 76, 50));
    const a::Image side = render(r + " clip-path=\"circle(closest-side at 30px 50px)\"/>");  // the nearest side is 30 away
    JAGE_CHECK(red(side, 30, 50) && red(side, 55, 50) && empty(side, 62, 50));
    const a::Image inset = render(r + " clip-path=\"inset(10px 20px 30px 40px)\"/>");
    JAGE_CHECK(red(inset, 40, 10) && red(inset, 79, 69) && empty(inset, 39, 30) && empty(inset, 80, 30) && empty(inset, 50, 9) && empty(inset, 50, 70));
    const a::Image rounded = render(r + " clip-path=\"inset(10px round 20px)\"/>");
    JAGE_CHECK(red(rounded, 50, 50) && red(rounded, 50, 10) && empty(rounded, 10, 10) && red(rounded, 20, 20) && empty(rounded, 12, 12));
    const a::Image ellipse = render(r + " clip-path=\"ellipse(40px 20px at 50px 50px)\"/>");
    JAGE_CHECK(red(ellipse, 50, 50) && red(ellipse, 15, 50) && empty(ellipse, 8, 50) && red(ellipse, 50, 31) && empty(ellipse, 50, 27));
    const a::Image poly = render(r + " clip-path=\"polygon(0px 0px, 100px 0px, 0px 100px)\"/>");
    JAGE_CHECK(red(poly, 10, 10) && red(poly, 45, 45) && empty(poly, 60, 60) && empty(poly, 90, 90));
    const a::Image eo = render(r + " clip-path=\"polygon(evenodd, 0px 0px, 100px 0px, 100px 100px, 0px 100px, 0px 0px, 25px 25px, 75px 25px, 75px 75px, 25px 75px, 25px 25px)\"/>");
    JAGE_CHECK(red(eo, 10, 50) && empty(eo, 50, 50));
    const a::Image path = render(r + " clip-path=\"path('M20 20 H80 V80 H20 Z')\"/>");
    JAGE_CHECK(red(path, 50, 50) && red(path, 20, 20) && empty(path, 19, 50) && empty(path, 80, 50));
    // the box keywords: fill-box is the bounding box without the stroke, stroke-box with it
    const std::string s = "<rect x=\"30\" y=\"30\" width=\"40\" height=\"40\" fill=\"#f00\" stroke=\"#00f\" stroke-width=\"20\"";
    const a::Image fb = render(s + " clip-path=\"inset(0px) fill-box\"/>");
    JAGE_CHECK(is(fb, 40, 40, 255, 0, 0, 255, 0) && empty(fb, 25, 50) && empty(fb, 29, 50));
    const a::Image sb = render(s + " clip-path=\"inset(0px) stroke-box\"/>");
    JAGE_CHECK(is(sb, 25, 50, 0, 0, 255, 255, 0) && empty(sb, 15, 50) && is(sb, 20, 20, 0, 0, 255, 255, 0));
    const a::Image vb = render(s + " clip-path=\"circle(10px at 50% 50%) view-box\"/>");
    JAGE_CHECK(is(vb, 50, 50, 255, 0, 0, 255, 0) && empty(vb, 70, 50));
    // an invalid value is dropped by the cascade: no clipping
    JAGE_CHECK(red(render(r + " clip-path=\"circle(\"/>"), 5, 5) && red(render(r + " clip-path=\"bogus(10px)\"/>"), 5, 5));
}

// ---- CSS Masking 1 section 9 and 7.10: mask

JAGE_TEST(svg_mask, luminance_alpha_and_the_mask_region) {
    // white shows, black hides, a grey is its luminance (0.2125 R + 0.7154 G + 0.0721 B of the sRGB values: 7.10.1 names the SVG 1.1 coefficients)
    const std::string defs = "<defs><mask id=\"m\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect width=\"50\" height=\"100\" fill=\"#fff\"/><rect x=\"50\" width=\"25\" height=\"100\" fill=\"#808080\"/></mask></defs>";
    const a::Image img = render(defs + "<rect width=\"100\" height=\"100\" fill=\"#f00\" mask=\"url(#m)\"/>");
    JAGE_CHECK(is(img, 10, 50, 255, 0, 0, 255, 0) && is(img, 49, 50, 255, 0, 0, 255, 0) && is(img, 60, 50, 255, 0, 0, 128, 0) && empty(img, 80, 50));  // 128 / 255 = 0.50196
    // the luminance of a colour: green counts most
    const std::string lum = "<defs><mask id=\"m\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect width=\"30\" height=\"100\" fill=\"#f00\"/><rect x=\"30\" width=\"30\" height=\"100\" fill=\"#0f0\"/><rect x=\"60\" width=\"30\" height=\"100\" fill=\"#00f\"/></mask></defs>";
    const a::Image l = render(lum + "<rect width=\"100\" height=\"100\" fill=\"#000\" mask=\"url(#m)\"/>");
    JAGE_CHECK(is(l, 10, 50, 0, 0, 0, 54, 0) && is(l, 40, 50, 0, 0, 0, 182, 0) && is(l, 70, 50, 0, 0, 0, 18, 0));  // 0.2125, 0.7154, 0.0721 of 255: 54.2, 182.4, 18.4
    // the opacity of the mask content multiplies in: a half transparent white is half
    const a::Image op = render("<defs><mask id=\"m\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect width=\"100\" height=\"100\" fill=\"#fff\" fill-opacity=\"0.5\"/></mask></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" mask=\"url(#m)\"/>");
    JAGE_CHECK(is(op, 50, 50, 255, 0, 0, 128, 1));
    // mask-type alpha uses the alpha of the content: black at half opacity is a half mask
    const std::string a_ = "<defs><mask id=\"m\" mask-type=\"alpha\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect width=\"100\" height=\"100\" fill=\"#000\" fill-opacity=\"0.5\"/></mask></defs>";
    JAGE_CHECK(is(render(a_ + "<rect width=\"100\" height=\"100\" fill=\"#f00\" mask=\"url(#m)\"/>"), 50, 50, 255, 0, 0, 128, 1));
    std::string styled = a_;
    styled.replace(styled.find("mask-type=\"alpha\""), 17, "style=\"mask-type:alpha\"");
    JAGE_CHECK(is(render(styled + "<rect width=\"100\" height=\"100\" fill=\"#f00\" mask=\"url(#m)\"/>"), 50, 50, 255, 0, 0, 128, 1));
    // the same black mask with luminance hides everything
    JAGE_CHECK(empty(render("<defs><mask id=\"m\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect width=\"100\" height=\"100\" fill=\"#000\"/></mask></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" mask=\"url(#m)\"/>"), 50, 50));
    // color-interpolation linearRGB converts the sRGB colour first: 128 / 255 is 0.2159 in linearRGB, which is 55
    const a::Image lin = render("<defs><mask id=\"m\" color-interpolation=\"linearRGB\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect width=\"100\" height=\"100\" fill=\"#808080\"/></mask></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" mask=\"url(#m)\"/>");
    JAGE_CHECK(is(lin, 50, 50, 255, 0, 0, 55, 1));
    // a mask applies to the group that already carries the element's opacity: opacity 0.5 under a half mask is a quarter
    const a::Image both = render("<defs><mask id=\"m\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect width=\"100\" height=\"100\" fill=\"#808080\"/></mask></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" opacity=\"0.5\" mask=\"url(#m)\"/>");
    JAGE_CHECK(is(both, 50, 50, 255, 0, 0, 64, 1));
}

// ---- CSS Transforms 1: transform-origin, transform-box, percentages

JAGE_TEST(svg_mask, references_to_missing_masks_and_cycles) {
    // a reference to nothing, or to something that is not a mask, is a mask of transparent black: nothing is drawn (7.1)
    JAGE_CHECK(empty(render("<rect width=\"100\" height=\"100\" fill=\"#f00\" mask=\"url(#nothing)\"/>"), 50, 50));
    JAGE_CHECK(empty(render("<g id=\"g\"/><rect width=\"100\" height=\"100\" fill=\"#f00\" mask=\"url(#g)\"/>"), 50, 50));
    JAGE_CHECK(red(render("<rect width=\"100\" height=\"100\" fill=\"#f00\" mask=\"none\"/>"), 50, 50));
    // a mask that refers to itself is an error: the element is not drawn
    JAGE_CHECK(empty(render("<defs><mask id=\"m\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect width=\"100\" height=\"100\" fill=\"#fff\" mask=\"url(#m)\"/></mask></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" mask=\"url(#m)\"/>"), 50, 50));
    // other mask layer values (images, gradients) are not drawn: the element has no mask
    JAGE_CHECK(red(render("<rect width=\"100\" height=\"100\" fill=\"#f00\" style=\"mask:linear-gradient(red, blue)\"/>"), 50, 50));
}

JAGE_TEST(svg_transform, transform_origin_moves_the_centre_of_the_transform) {
    // rotate(90deg) about (20, 20): (x, y) -> (20 - (y - 20), 20 + (x - 20)); the square 0..20 lands on x 20..40, y 0..20
    const a::Image r = render("<rect width=\"20\" height=\"20\" fill=\"#f00\" style=\"transform: rotate(90deg); transform-origin: 20px 20px\"/>");
    JAGE_CHECK(red(r, 30, 10) && red(r, 20, 0) && red(r, 39, 19) && empty(r, 10, 10) && empty(r, 30, 25));
    // the attribute form works as well (transform-origin is a presentation attribute, 7.1)
    const a::Image attr = render("<rect width=\"20\" height=\"20\" fill=\"#f00\" transform=\"rotate(90)\" transform-origin=\"20 20\"/>");
    JAGE_CHECK(red(attr, 30, 10) && empty(attr, 10, 10));
    // the initial origin of an SVG element is 0 0
    const a::Image init = render("<rect x=\"20\" width=\"20\" height=\"20\" fill=\"#f00\" style=\"transform: scale(2)\"/>");
    JAGE_CHECK(red(init, 40, 0) && red(init, 79, 39) && empty(init, 39, 0) && empty(init, 40, 40));
    // percentages are of the view box (here 100 x 100): scale(0.5) about its centre
    const a::Image pct = render("<rect width=\"100\" height=\"100\" fill=\"#f00\" style=\"transform: scale(0.5); transform-origin: 50% 50%\"/>");
    JAGE_CHECK(red(pct, 25, 25) && red(pct, 74, 74) && empty(pct, 24, 50) && empty(pct, 75, 50));
    // keywords: center, left, right, top, bottom in either order, and one value
    for (const char* o : {"center", "50% 50%", "center center", "50% center", "center 50%", "50px 50px"}) {
        const a::Image k = render(std::string("<rect width=\"100\" height=\"100\" fill=\"#f00\" style=\"transform: scale(0.5); transform-origin: ") + o + "\"/>");
        JAGE_CHECK(red(k, 25, 25) && red(k, 74, 74) && empty(k, 24, 50) && empty(k, 75, 50));
    }
    const a::Image br = render("<rect width=\"100\" height=\"100\" fill=\"#f00\" style=\"transform: scale(0.5); transform-origin: bottom right\"/>");  // shrinks towards (100, 100)
    JAGE_CHECK(red(br, 50, 50) && red(br, 99, 99) && empty(br, 49, 70) && empty(br, 70, 49));
    const a::Image rb = render("<rect width=\"100\" height=\"100\" fill=\"#f00\" style=\"transform: scale(0.5); transform-origin: right bottom\"/>");
    JAGE_CHECK(red(rb, 50, 50) && empty(rb, 49, 70));
    const a::Image tl = render("<rect width=\"100\" height=\"100\" fill=\"#f00\" style=\"transform: scale(0.5); transform-origin: left top\"/>");
    JAGE_CHECK(red(tl, 0, 0) && red(tl, 49, 49) && empty(tl, 51, 51));
    const a::Image one = render("<rect width=\"100\" height=\"100\" fill=\"#f00\" style=\"transform: scale(0.5); transform-origin: top\"/>");  // 50% 0%
    JAGE_CHECK(red(one, 25, 0) && red(one, 74, 49) && empty(one, 24, 20) && empty(one, 50, 51));
    // the z offset is ignored; an invalid value is dropped (the origin stays 0 0)
    JAGE_CHECK(red(render("<rect width=\"100\" height=\"100\" fill=\"#f00\" style=\"transform: scale(0.5); transform-origin: 50px 50px 10px\"/>"), 25, 25));
    JAGE_CHECK(red(render("<rect width=\"100\" height=\"100\" fill=\"#f00\" style=\"transform: scale(0.5); transform-origin: left right\"/>"), 49, 49));
    // the origin applies to the whole list
    const a::Image list = render("<rect width=\"20\" height=\"20\" fill=\"#f00\" style=\"transform: translate(40px, 0) rotate(90deg); transform-origin: 10px 10px\"/>");
    JAGE_CHECK(red(list, 50, 10) && empty(list, 30, 10));
}

JAGE_TEST(svg_transform, percentages_translate_by_the_reference_box) {
    // a percentage translation is of the view box (100 wide): translate(50%, 25%) moves 50 and 25 units
    const a::Image v = render("<rect width=\"20\" height=\"20\" fill=\"#f00\" style=\"transform: translate(50%, 25%)\"/>");
    JAGE_CHECK(red(v, 60, 35) && red(v, 50, 25) && empty(v, 10, 10) && empty(v, 49, 25));
    // with fill-box it is of the width and height of the element
    const a::Image f = render("<rect width=\"20\" height=\"40\" fill=\"#f00\" style=\"transform: translate(50%, 25%); transform-box: fill-box\"/>");  // 10 and 10
    JAGE_CHECK(red(f, 10, 10) && red(f, 29, 49) && empty(f, 9, 20) && empty(f, 20, 9));
    // translateX, translateY, scaleX, scaleY, skew
    const std::string rect20 = "<rect width=\"20\" height=\"20\" fill=\"#f00\"";
    JAGE_CHECK(red(render(rect20 + " style=\"transform: translateX(50%)\"/>"), 60, 10) && empty(render(rect20 + " style=\"transform: translateX(50%)\"/>"), 10, 10));
    JAGE_CHECK(red(render(rect20 + " style=\"transform: translateY(30px)\"/>"), 10, 40) && empty(render(rect20 + " style=\"transform: translateY(30px)\"/>"), 10, 10));
    JAGE_CHECK(red(render("<rect width=\"10\" height=\"10\" fill=\"#f00\" style=\"transform: scaleX(3)\"/>"), 29, 5) && empty(render("<rect width=\"10\" height=\"10\" fill=\"#f00\" style=\"transform: scaleX(3)\"/>"), 5, 11));
    JAGE_CHECK(red(render("<rect width=\"10\" height=\"10\" fill=\"#f00\" style=\"transform: scaleY(3)\"/>"), 5, 29) && empty(render("<rect width=\"10\" height=\"10\" fill=\"#f00\" style=\"transform: scaleY(3)\"/>"), 11, 5));
    // skew(45deg) moves a point by its height: the bottom edge of the square 0..10 is shifted by 10
    const a::Image sk = render("<rect width=\"10\" height=\"10\" fill=\"#f00\" style=\"transform: skew(45deg)\"/>");
    JAGE_CHECK(red(sk, 14, 8) && empty(sk, 2, 8) && red(sk, 4, 1) && empty(sk, 12, 1));
    JAGE_CHECK(red(render(rect20 + " transform=\"translate(75 0)\"/>"), 80, 10));
}

}  // namespace
