#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "jage/assets/vector.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

namespace jage_assets_tests {
std::size_t largest_allocation(const std::function<void()>& fn);  // test_malformed_images.cpp: 0 when nothing is allocated
}

namespace {
constexpr double kPi = 3.14159265358979323846;
std::string fixtures() { std::string d; if (p::get_env("JAGE_ASSETS_FIXTURES", d)) return d; return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures")); }

// The integral of the coverage over the mesh: each triangle's area times its mean coverage (coverage is linear on it).
double covered(const a::VecMesh& m) {
    double sum = 0;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        const a::VecMeshVertex& p0 = m.vertices[m.indices[t]];
        const a::VecMeshVertex& p1 = m.vertices[m.indices[t + 1]];
        const a::VecMeshVertex& p2 = m.vertices[m.indices[t + 2]];
        const auto d = [](float f) { return static_cast<double>(f); };
        const double area = std::fabs((d(p1.x) - d(p0.x)) * (d(p2.y) - d(p0.y)) - (d(p2.x) - d(p0.x)) * (d(p1.y) - d(p0.y))) / 2;
        sum += area * (d(p0.coverage) + d(p1.coverage) + d(p2.coverage)) / 3;
    }
    return sum;
}

bool near(double value, double expected, double tolerance, const char* what) {
    std::printf("    %s: %.4f, expected %.4f +- %.4f\n", what, value, expected, tolerance);
    return std::fabs(value - expected) <= tolerance;
}

double fill_area(const a::VecPathBuilder& b, a::VecFillRule rule, float fringe = 0) {
    a::VecTessellator t;
    a::VecMesh m;
    if (!t.fill(b.contours(), rule, 0.001f, fringe, m)) return -1;
    return covered(m);
}

double stroke_area(const a::VecPathBuilder& b, const a::VecStrokeStyle& s, float fringe = 1) {
    a::VecTessellator t;
    a::VecMesh m;
    float alpha = 1;
    if (!t.stroke(b.contours(), s, 0.001f, fringe, m, alpha)) return -1;
    return covered(m) * static_cast<double>(alpha);
}

void rect(a::VecPathBuilder& b, float x, float y, float w, float h, bool reversed = false) {
    b.move_to(x, y);
    if (!reversed) { b.line_to(x + w, y); b.line_to(x + w, y + h); b.line_to(x, y + h); }
    else { b.line_to(x, y + h); b.line_to(x + w, y + h); b.line_to(x + w, y); }
    b.close();
}

void star(a::VecPathBuilder& b, float cx, float cy, float r) {
    for (int i = 0; i < 5; ++i) {
        const double ang = -kPi / 2 + i * 4 * kPi / 5;
        const float x = cx + static_cast<float>(static_cast<double>(r) * std::cos(ang)), y = cy + static_cast<float>(static_cast<double>(r) * std::sin(ang));
        if (i == 0) b.move_to(x, y); else b.line_to(x, y);
    }
    b.close();
}
}  // namespace

// Lines and moves: a square filled plain is its area; antialiased its coverage is its area too and falls to 0 outside it.
JAGE_TEST(vector_mesh, a_filled_square_covers_its_area_and_its_fringe_falls_to_zero_outside) {
    a::VecPathBuilder b;
    rect(b, 0, 0, 10, 10);
    JAGE_CHECK(near(fill_area(b, a::VecFillRule::NonZero), 100, 1e-4, "plain square"));
    a::VecTessellator t;
    a::VecMesh m;
    JAGE_CHECK(t.fill(b.contours(), a::VecFillRule::NonZero, 0.1f, 1, m));
    JAGE_CHECK(near(covered(m), 100, 0.4, "antialiased square"));  // a fringe corner adds about fringe^2 / 12
    bool ok = true;
    for (const a::VecMeshVertex& v : m.vertices) {
        const bool inside = v.x > 0 && v.x < 10 && v.y > 0 && v.y < 10;
        if (v.coverage == 0 && inside) ok = false;
        if (v.coverage == 1 && !inside) ok = false;
    }
    JAGE_CHECK(ok);
}

// Fill rules: a pentagram's centre is inside under non-zero and outside under even-odd; a reversed inner square is a hole under both.
JAGE_TEST(vector_mesh, non_zero_and_even_odd_fill_a_star_and_holes) {
    a::VecPathBuilder b;
    star(b, 50, 50, 40);
    // the inner pentagon's circumradius is cos(72) / cos(36) of the star's
    const double ri = 40 * std::cos(2 * kPi / 5) / std::cos(kPi / 5);
    const double pentagon = 2.5 * ri * ri * std::sin(2 * kPi / 5);
    const double nonzero = fill_area(b, a::VecFillRule::NonZero), evenodd = fill_area(b, a::VecFillRule::EvenOdd);
    JAGE_CHECK(near(nonzero - evenodd, pentagon, 0.05, "star: non-zero less even-odd is the pentagon"));
    JAGE_CHECK(evenodd > 0 && nonzero > evenodd);
    a::VecPathBuilder holes;
    rect(holes, 0, 0, 20, 20);
    rect(holes, 5, 5, 10, 10, true);
    JAGE_CHECK(near(fill_area(holes, a::VecFillRule::NonZero), 300, 1e-3, "reversed inner square, non-zero"));
    a::VecPathBuilder same;
    rect(same, 0, 0, 20, 20);
    rect(same, 5, 5, 10, 10);
    JAGE_CHECK(near(fill_area(same, a::VecFillRule::NonZero), 400, 1e-3, "same-winding inner square, non-zero"));
    JAGE_CHECK(near(fill_area(same, a::VecFillRule::EvenOdd), 300, 1e-3, "same-winding inner square, even-odd"));
    JAGE_CHECK(near(fill_area(same, a::VecFillRule::EvenOdd, 1), 300, 0.6, "even-odd antialiased"));
}

// Arcs: a full turn is a circle, a sweep beyond it too; clockwise and counter-clockwise pies of 0 to 90 degrees are a quarter and three quarters.
JAGE_TEST(vector_mesh, arcs_make_circles_and_pies_in_both_directions) {
    a::VecPathBuilder b;
    b.set_tolerance(0.001f);
    b.arc(0, 0, 20, 0, static_cast<float>(2 * kPi), false);
    JAGE_CHECK(near(fill_area(b, a::VecFillRule::NonZero), kPi * 400, 0.5, "circle"));
    JAGE_CHECK(b.contours().size() == 1 && b.contours()[0].segments.size() >= 4);
    b.clear();
    b.arc(0, 0, 20, 0, static_cast<float>(5 * kPi), false);
    JAGE_CHECK(near(fill_area(b, a::VecFillRule::NonZero), kPi * 400, 0.5, "a sweep over a full turn"));
    b.clear();
    b.move_to(0, 0);
    b.arc(0, 0, 20, 0, static_cast<float>(kPi / 2), false);
    b.close();
    JAGE_CHECK(near(fill_area(b, a::VecFillRule::NonZero), kPi * 100, 0.2, "clockwise quarter pie"));
    b.clear();
    b.move_to(0, 0);
    b.arc(0, 0, 20, 0, static_cast<float>(kPi / 2), true);
    b.close();
    JAGE_CHECK(near(fill_area(b, a::VecFillRule::NonZero), kPi * 300, 0.5, "counter-clockwise three quarter pie"));
    // a large radius splits into more cubics, so the circle keeps the tolerance
    b.clear();
    b.set_tolerance(0.1f);
    b.arc(0, 0, 2000, 0, static_cast<float>(2 * kPi), false);
    JAGE_CHECK(b.contours()[0].segments.size() > 4);
    // a negative radius or a non-finite value adds nothing
    b.clear();
    b.arc(0, 0, -1, 0, 1, false);
    b.line_to(std::nanf(""), 0);
    JAGE_CHECK(b.contours().empty());
}

// arc_to: a 40 x 40 square with corners of radius 10 rounded by arc_to.
JAGE_TEST(vector_mesh, arc_to_rounds_corners) {
    a::VecPathBuilder b;
    b.set_tolerance(0.001f);
    b.move_to(10, 0);
    b.arc_to(40, 0, 40, 40, 10);
    b.arc_to(40, 40, 0, 40, 10);
    b.arc_to(0, 40, 0, 0, 10);
    b.arc_to(0, 0, 40, 0, 10);
    b.close();
    JAGE_CHECK(near(fill_area(b, a::VecFillRule::NonZero), 1600 - 4 * (100 - 25 * kPi), 0.3, "rounded square"));
    // collinear points or a zero radius: a line to the corner
    b.clear();
    b.move_to(0, 0);
    b.arc_to(10, 0, 20, 0, 5);
    b.arc_to(20, 10, 20, 20, 0);
    JAGE_CHECK(b.contours().size() == 1 && b.contours()[0].segments.size() == 2 && b.contours()[0].segments[1].end.x == 20 && b.contours()[0].segments[1].end.y == 10);
}

// Curves: the area under a quadratic and a cubic closed by their chord.
JAGE_TEST(vector_mesh, quadratic_and_cubic_curves_fill_their_area) {
    a::VecPathBuilder b;
    b.move_to(0, 0);
    b.quad_to(20, 40, 40, 0);
    b.close();
    JAGE_CHECK(near(fill_area(b, a::VecFillRule::NonZero), 2.0 / 3.0 * 40 * 20, 0.2, "quadratic"));
    b.clear();
    b.move_to(0, 0);
    b.cubic_to(0, 40, 40, 40, 40, 0);
    b.close();
    // the area by the shoelace over a fine sampling of the curve
    double area = 0, px = 0, py = 0;
    for (int i = 1; i <= 20000; ++i) {
        const double t = i / 20000.0, u = 1 - t;
        const double x = 3 * u * t * t * 40 + t * t * t * 40, y = 3 * u * u * t * 40 + 3 * u * t * t * 40;
        area += px * y - x * py;
        px = x;
        py = y;
    }
    JAGE_CHECK(near(fill_area(b, a::VecFillRule::NonZero), std::fabs(area) / 2, 0.2, "cubic"));
    // a curve without a current point starts at its control point
    b.clear();
    b.quad_to(5, 5, 10, 0);
    JAGE_CHECK(b.contours().size() == 1 && b.contours()[0].start.x == 5 && b.contours()[0].start.y == 5);
}

// Close: an open path fills as closed; a closed square's stroke joins at its start where an open one has caps.
JAGE_TEST(vector_mesh, close_fills_and_strokes_a_closed_contour) {
    a::VecPathBuilder open;
    open.move_to(0, 0); open.line_to(40, 0); open.line_to(40, 40); open.line_to(0, 40);
    JAGE_CHECK(near(fill_area(open, a::VecFillRule::NonZero), 1600, 1e-3, "open path filled"));
    a::VecPathBuilder closed;
    rect(closed, 0, 0, 40, 40);
    a::VecStrokeStyle s;
    s.width = 4;
    JAGE_CHECK(near(stroke_area(closed, s), 44.0 * 44 - 36.0 * 36, 1.0, "closed square stroke"));
    JAGE_CHECK(stroke_area(open, s) < stroke_area(closed, s) - 10);
    // after close the next segment starts at the closed contour's start
    closed.line_to(0, 20);
    JAGE_CHECK(closed.contours().size() == 2 && closed.contours()[1].start.x == 0 && closed.contours()[1].start.y == 0);
}

// Stroke width and caps: butt, square and round ends of a line 50 long and 4 wide; the stroke of a lone move draws nothing.
JAGE_TEST(vector_mesh, stroke_caps_and_width) {
    a::VecPathBuilder b;
    b.move_to(0, 0);
    b.line_to(50, 0);
    a::VecStrokeStyle s;
    s.width = 4;
    s.cap = a::VecCap::Butt;
    JAGE_CHECK(near(stroke_area(b, s), 200, 0.5, "butt"));
    s.cap = a::VecCap::Square;
    JAGE_CHECK(near(stroke_area(b, s), 216, 0.5, "square"));
    s.cap = a::VecCap::Round;
    JAGE_CHECK(near(stroke_area(b, s), 200 + kPi * 4, 0.5, "round"));
    s.width = 8;
    s.cap = a::VecCap::Butt;
    JAGE_CHECK(near(stroke_area(b, s), 400, 0.5, "width 8"));
    a::VecPathBuilder lone;
    lone.move_to(5, 5);
    a::VecTessellator t;
    a::VecMesh m;
    float alpha = 1;
    JAGE_CHECK(t.stroke(lone.contours(), s, 0.1f, 1, m, alpha) && m.indices.empty());
    // a zero-length segment with round caps is a dot
    a::VecPathBuilder dot;
    dot.move_to(5, 5);
    dot.line_to(5, 5);
    s.cap = a::VecCap::Round;
    JAGE_CHECK(near(stroke_area(dot, s), kPi * 16, 0.6, "dot"));
}

// Joins at a right angle, width 6: the union of the two segments plus the outer corner as a miter square, a bevel triangle or a round quarter.
JAGE_TEST(vector_mesh, stroke_joins_and_miter_limit) {
    a::VecPathBuilder b;
    b.move_to(0, 0);
    b.line_to(40, 0);
    b.line_to(40, 40);
    a::VecStrokeStyle s;
    s.width = 6;
    s.join = a::VecJoin::Miter;
    JAGE_CHECK(near(stroke_area(b, s), 480, 0.6, "miter"));
    s.join = a::VecJoin::Bevel;
    JAGE_CHECK(near(stroke_area(b, s), 475.5, 0.6, "bevel"));
    s.join = a::VecJoin::Round;
    JAGE_CHECK(near(stroke_area(b, s), 471 + kPi * 9 / 4, 0.6, "round"));
    // a sharp corner of 20 degrees: miter within a limit of 10, a bevel past a limit of 2
    a::VecPathBuilder sharp;
    sharp.move_to(0, 0);
    sharp.line_to(40, 0);
    sharp.line_to(static_cast<float>(40 - 40 * std::cos(kPi / 9)), static_cast<float>(40 * std::sin(kPi / 9)));
    s.join = a::VecJoin::Miter;
    s.miter_limit = 10;
    const double mitered = stroke_area(sharp, s);
    s.miter_limit = 2;
    const double limited = stroke_area(sharp, s);
    s.join = a::VecJoin::Bevel;
    const double bevel = stroke_area(sharp, s);
    std::printf("    sharp corner: miter %.3f, limited %.3f, bevel %.3f\n", mitered, limited, bevel);
    JAGE_CHECK(mitered > limited + 10 && std::fabs(limited - bevel) < 0.05);
}

// A stroke thinner than the fringe is drawn one fringe wide with its alpha scaled: its coverage is its area. A fill sliver is bounded.
JAGE_TEST(vector_mesh, thin_strokes_and_slivers) {
    a::VecPathBuilder b;
    b.move_to(0, 0);
    b.line_to(50, 0);
    a::VecStrokeStyle s;
    s.width = 0.25f;
    a::VecTessellator t;
    a::VecMesh m;
    float alpha = 1;
    JAGE_CHECK(t.stroke(b.contours(), s, 0.1f, 1, m, alpha) && alpha == 0.25f);
    JAGE_CHECK(near(covered(m) * static_cast<double>(alpha), 12.5, 0.4, "thin stroke"));
    // a sliver 0.3 wide and a ring 0.3 wide (many vertices, a hole near the edge): their coverage is their area, never twice it
    a::VecPathBuilder sliver;
    rect(sliver, 0, 0, 50, 0.3f);
    const double c = fill_area(sliver, a::VecFillRule::NonZero, 1);
    JAGE_CHECK(near(c, 15, 1.0, "sliver 0.3 by 50") && c <= 30);
    a::VecPathBuilder ring;
    ring.arc(0, 0, 20, 0, static_cast<float>(2 * kPi), false);
    ring.close();
    ring.arc(0, 0, 19.7f, 0, static_cast<float>(2 * kPi), true);
    ring.close();
    const double ring_area = kPi * (400.0 - 19.7 * 19.7);
    const double r = fill_area(ring, a::VecFillRule::NonZero, 1);
    JAGE_CHECK(near(r, ring_area, ring_area * 0.1, "ring 0.3 wide") && r <= 2 * ring_area);
    // two 10 by 20 squares joined by a 50 by 0.3 bar: the bar's long edges have no vertex of their own
    a::VecPathBuilder bell;
    const float pts[12][2] = {{0, 0}, {10, 0}, {10, 9.85f}, {60, 9.85f}, {60, 0}, {70, 0}, {70, 20}, {60, 20}, {60, 10.15f}, {10, 10.15f}, {10, 20}, {0, 20}};
    for (int i = 0; i < 12; ++i) { if (i == 0) bell.move_to(pts[i][0], pts[i][1]); else bell.line_to(pts[i][0], pts[i][1]); }
    bell.close();
    const double d = fill_area(bell, a::VecFillRule::NonZero, 1);
    JAGE_CHECK(near(d, 415, 1.5, "two squares and a bar 0.3 wide") && d <= 400 + 2 * 15);
    // an outline longer than the extra vertices allow keeps its own and is still drawn
    a::VecPathBuilder longer;
    longer.move_to(0, 0); longer.line_to(600000, 0); longer.line_to(600000, 0.3f); longer.line_to(0, 0.3f); longer.close();
    const double l = fill_area(longer, a::VecFillRule::NonZero, 1);
    JAGE_CHECK(near(l, 180000, 18000, "sliver 0.3 by 600000") && l <= 2 * 180000);
}

// The HTML canvas's rules for a path without a current point and for an arc after one.
JAGE_TEST(vector_mesh, paths_follow_the_canvas_rules_for_the_current_point) {
    a::VecStrokeStyle s;
    s.width = 2;
    a::VecPathBuilder line;
    line.line_to(10, 10);
    line.line_to(20, 10);
    JAGE_CHECK(near(stroke_area(line, s), 20, 0.5, "line_to without a current point moves"));
    a::VecPathBuilder joined;
    joined.move_to(0, 0);
    joined.arc(40, 0, 10, static_cast<float>(kPi), static_cast<float>(2 * kPi), false);
    JAGE_CHECK(near(stroke_area(joined, s), 2 * (30 + 10 * kPi), 1.0, "arc after a point joins it with a line"));
    a::VecPathBuilder dot;
    dot.arc_to(5, 5, 9, 5, 3);
    s.width = 4;
    s.cap = a::VecCap::Round;
    JAGE_CHECK(near(stroke_area(dot, s), 4 * kPi, 0.6, "arc_to without a current point draws its round-capped point"));
}

// A star of float points: two pairs of edges cross exactly at a band's top, one pair apart by rounding there; both fill by their rule.
JAGE_TEST(vector_mesh, crossings_at_a_band_top_keep_the_fill_rule) {
    a::VecPathBuilder sf;
    for (int i = 0; i < 5; ++i) {
        const float ang = -1.5707964f + static_cast<float>(i) * 2.5132742f;
        const float x = 110.0f + 24 * std::cos(ang), y = 212.0f + 24 * std::sin(ang);
        if (i == 0) sf.move_to(x, y); else sf.line_to(x, y);
    }
    sf.close();
    a::VecPathBuilder exact;
    star(exact, 110, 212, 24);
    const double even_odd = fill_area(exact, a::VecFillRule::EvenOdd), non_zero = fill_area(exact, a::VecFillRule::NonZero);
    JAGE_CHECK(near(fill_area(sf, a::VecFillRule::EvenOdd), even_odd, 0.01, "even-odd, plain"));
    JAGE_CHECK(near(fill_area(sf, a::VecFillRule::EvenOdd, 1), even_odd, 3.5, "even-odd, antialiased"));
    JAGE_CHECK(near(fill_area(sf, a::VecFillRule::NonZero), non_zero, 0.01, "non-zero, plain"));
}

// Finely flattened curves leave short outline edges beside their corners: the fringe adds only the corners' share, no folds.
JAGE_TEST(vector_mesh, antialiased_curves_cover_their_area) {
    a::VecStrokeStyle s;
    s.width = 2;
    a::VecPathBuilder half;
    half.arc(40, 0, 10, static_cast<float>(kPi), static_cast<float>(2 * kPi), false);
    JAGE_CHECK(near(stroke_area(half, s), 20 * kPi, 0.5, "stroked half circle"));
    a::VecPathBuilder band;
    band.arc(40, 0, 11, static_cast<float>(kPi), static_cast<float>(2 * kPi), false);
    band.arc(40, 0, 9, static_cast<float>(2 * kPi), static_cast<float>(kPi), true);
    band.close();
    JAGE_CHECK(near(fill_area(band, a::VecFillRule::NonZero, 1), 20 * kPi, 0.5, "filled half annulus"));
}

// A path whose sweep would outgrow the limits is refused at once, leaves the mesh as it was and its memory goes; a warm fill allocates nothing.
JAGE_TEST(vector_mesh, an_oversized_sweep_is_refused_its_memory_goes_and_a_warm_fill_allocates_nothing) {
    a::VecPathBuilder b;
    b.set_tolerance(0.01f);
    constexpr int kPoints = 1001;
    for (int i = 0; i < kPoints; ++i) {
        const double ang = 2 * kPi * static_cast<double>((i * 500) % kPoints) / kPoints;
        const float x = static_cast<float>(400 * std::cos(ang)), y = static_cast<float>(400 * std::sin(ang));
        if (i == 0) b.move_to(x, y); else b.line_to(x, y);
    }
    b.close();
    a::VecTessellator t;
    a::VecMesh m;
    m.vertices.push_back(a::VecMeshVertex{1, 2, 0.5f});
    m.indices.push_back(0);
    const auto start = std::chrono::steady_clock::now();
    const bool ok = t.fill(b.contours(), a::VecFillRule::EvenOdd, 0.01f, 1, m);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("    {1001/500} star, even-odd: %s in %.1f ms\n", ok ? "drawn" : "refused", ms);
    JAGE_CHECK(!ok && m.vertices.size() == 1 && m.indices.size() == 1 && m.vertices[0].coverage == 0.5f);
    std::printf("    kept after the refusal: %zu bytes (at most %zu)\n", t.kept_bytes(), a::kVecKeptBytes);
    JAGE_CHECK(t.kept_bytes() <= a::kVecKeptBytes);
    a::VecPolylines flat_star;
    a::flatten_contours(b.contours(), 0.01f, flat_star);
    JAGE_CHECK(!t.fill_polylines(flat_star, a::VecFillRule::EvenOdd, 1, m));
    std::printf("    kept after the refusal through fill_polylines: %zu bytes\n", t.kept_bytes());
    JAGE_CHECK(t.kept_bytes() <= a::kVecKeptBytes);
    // a warm fill of a star (sweep, fringe, thin pass) allocates nothing
    a::VecPathBuilder s;
    star(s, 50, 50, 40);
    a::VecMesh warm;
    JAGE_CHECK(t.fill(s.contours(), a::VecFillRule::EvenOdd, 0.01f, 1, warm));
    warm.clear();
    bool again = false;
    const std::size_t largest = jage_assets_tests::largest_allocation([&] { again = t.fill(s.contours(), a::VecFillRule::EvenOdd, 0.01f, 1, warm); });
    std::printf("    warm fill: largest allocation %zu bytes\n", largest);
    JAGE_CHECK(again && largest == 0);
    // a stroke past the stroker's budget is refused and lets its memory go
    a::VecPathBuilder zig;
    for (int i = 0; i < 600000; ++i) { const float x = static_cast<float>(i), y = (i & 1) != 0 ? 10.0f : 0.0f; if (i == 0) zig.move_to(x, y); else zig.line_to(x, y); }
    a::VecStrokeStyle round;
    round.width = 4;
    round.join = a::VecJoin::Round;
    a::VecMesh zm;
    float alpha = 1;
    const bool zok = t.stroke(zig.contours(), round, 0.01f, 1, zm, alpha);
    std::printf("    600000-point zigzag stroke: %s, kept %zu bytes\n", zok ? "drawn" : "refused", t.kept_bytes());
    JAGE_CHECK(!zok && t.kept_bytes() <= a::kVecKeptBytes);
    // a million lone moves before one segment: the capsule path lets the subpath arrays go too
    std::vector<a::VecContour> lone(1000001);
    for (std::size_t i = 0; i < lone.size(); ++i) lone[i].start = a::VecPoint{static_cast<float>(i % 100), 0};
    lone.back().segments.push_back(a::VecSegment{a::VecSegKind::Line, {}, {}, a::VecPoint{50, 0}});
    a::VecStrokeStyle thin;
    thin.width = 2;
    a::VecMesh lm;
    JAGE_CHECK(t.stroke(lone, thin, 0.01f, 1, lm, alpha) && !lm.indices.empty());
    std::printf("    a million lone moves and a segment: kept %zu bytes\n", t.kept_bytes());
    JAGE_CHECK(t.kept_bytes() <= a::kVecKeptBytes);
    lm.clear();
    const std::size_t regrow = jage_assets_tests::largest_allocation([&] { (void)t.stroke(lone, thin, 0.01f, 1, lm, alpha); });
    static std::vector<char> probe;
    if (jage_assets_tests::largest_allocation([] { probe.assign(64, 1); }) == 0) std::printf("    no allocation hook in this build: the release is not measured\n");
    else JAGE_CHECK(regrow >= lone.size() * sizeof(std::vector<a::VecPoint>));
    std::printf("    the next such stroke allocates %zu bytes at once (its subpath arrays were let go)\n", regrow);
}

// A self-overlapping translucent stroke covers each point once: the coverage of a stroke crossing itself is its union's area.
JAGE_TEST(vector_mesh, a_self_crossing_stroke_covers_each_point_once) {
    a::VecPathBuilder b;
    b.move_to(0, 20);
    b.line_to(40, 20);
    b.move_to(20, 0);
    b.line_to(20, 40);
    a::VecStrokeStyle s;
    s.width = 4;
    JAGE_CHECK(near(stroke_area(b, s), 160 + 160 - 16, 0.6, "two crossing strokes"));
}

// The same path gives the same triangles every time and on every machine: a committed vertex buffer within 1e-4.
JAGE_TEST(vector_mesh, tessellation_is_deterministic) {
    a::VecPathBuilder b;
    star(b, 20, 20, 16);
    b.move_to(4, 36);
    b.quad_to(20, 26, 36, 36);
    b.arc(30, 8, 5, 0, 4, true);
    a::VecTessellator t;
    a::VecMesh one, two;
    JAGE_CHECK(t.fill(b.contours(), a::VecFillRule::EvenOdd, 0.1f, 1, one));
    a::VecStrokeStyle s;
    s.width = 3;
    s.join = a::VecJoin::Round;
    s.cap = a::VecCap::Square;
    float alpha = 1;
    JAGE_CHECK(t.stroke(b.contours(), s, 0.25f, 1, one, alpha));
    a::VecTessellator fresh;
    JAGE_CHECK(fresh.fill(b.contours(), a::VecFillRule::EvenOdd, 0.1f, 1, two) && fresh.stroke(b.contours(), s, 0.25f, 1, two, alpha));
    JAGE_CHECK(one.indices == two.indices && one.vertices.size() == two.vertices.size() &&
               std::memcmp(one.vertices.data(), two.vertices.data(), one.vertices.size() * sizeof(a::VecMeshVertex)) == 0);
    std::vector<std::uint8_t> bytes(one.vertices.size() * sizeof(a::VecMeshVertex) + one.indices.size() * 4);
    std::memcpy(bytes.data(), one.vertices.data(), one.vertices.size() * sizeof(a::VecMeshVertex));
    std::memcpy(bytes.data() + one.vertices.size() * sizeof(a::VecMeshVertex), one.indices.data(), one.indices.size() * 4);
    std::vector<std::uint8_t> ref;
    const std::string file = p::join(p::join(fixtures(), "vector"), "mesh-star.bin");
    if (jage::test::load_reference(file, bytes, ref, true)) {
        JAGE_CHECK(ref.size() == bytes.size());
        if (ref.size() != bytes.size()) return;
        std::size_t off = 0;
        for (std::size_t i = 0; i < one.vertices.size() * 3; ++i) {
            float x = 0, y = 0;
            std::memcpy(&x, ref.data() + i * 4, 4);
            std::memcpy(&y, bytes.data() + i * 4, 4);
            if (std::fabs(x - y) > 1e-4f) ++off;
        }
        const bool same_indices = std::memcmp(ref.data() + one.vertices.size() * sizeof(a::VecMeshVertex), bytes.data() + one.vertices.size() * sizeof(a::VecMeshVertex), one.indices.size() * 4) == 0;
        std::printf("    %zu vertices, %zu indices, %zu values off by more than 1e-4\n", one.vertices.size(), one.indices.size(), off);
        JAGE_CHECK(off == 0 && same_indices);
    }
}

// Clipping: a square's mesh clipped to its left half covers half, the fringe's coverage interpolated along the cut.
JAGE_TEST(vector_mesh, clip_mesh_cuts_triangles_exactly) {
    a::VecPathBuilder b;
    rect(b, 0, 0, 10, 10);
    a::VecTessellator t;
    a::VecMesh m, c;
    JAGE_CHECK(t.fill(b.contours(), a::VecFillRule::NonZero, 0.1f, 0, m));
    a::clip_mesh(m, -5, -5, 5, 20, c);
    JAGE_CHECK(near(covered(c), 50, 1e-4, "clipped square"));
    bool inside = true;
    for (const a::VecMeshVertex& v : c.vertices) inside = inside && v.x >= -5 && v.x <= 5;
    JAGE_CHECK(inside);
}

