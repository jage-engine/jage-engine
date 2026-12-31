// Built sets of road arms, each about one hard place (manual 60, "Junctions").
#include <functional>
#include <limits>

#include "junction_draw.hpp"
#include "jage/test/test.hpp"

namespace {

constexpr Slope kGround{0.04, 0.07, 0, 0};

[[nodiscard]] Draw road(double x, double y, double degrees, double width, double length = 60, double walk_left = 3, double walk_right = 3, double curve = 0) {
    return {x, y, radians(degrees), curve, length, width, walk_left, walk_right};
}

// A place `off` metres left of an arm at metre `s`.
[[nodiscard]] XZ beside(const Arm& arm, double s, double off) {
    const auto p = std::ranges::min_element(arm.points, {}, [&](const ArmPoint& q) { return std::fabs(q.metre - s); });
    return {p->at.x + p->direction.z * off, p->at.z - p->direction.x * off};
}

[[nodiscard]] Thing foot(const Arm& arm, double s, double off, double radius, double clear, double lane, bool square) {
    Thing t;
    t.at = beside(arm, s, off);
    t.clear = clear;
    t.lane = lane;
    const auto p = std::ranges::min_element(arm.points, {}, [&](const ArmPoint& q) { return std::fabs(q.metre - s); });
    t.turn = dm::atan2(p->direction.x, p->direction.z) * 180 / kPi;
    if (square) t.box_across = t.box_along = radius * 1.772;
    else t.radius = radius;
    return t;
}

// An arm through corner points, its corners cut twice so they are round.
[[nodiscard]] Arm along(std::string id, std::vector<XZ> corners, double width, double walk, const Slope& slope) {
    for (int round = 0; round < 3; ++round) {
        std::vector<XZ> soft{corners.front()};
        for (std::size_t i = 0; i + 1 < corners.size(); ++i) {
            const XZ a = corners[i], b = corners[i + 1];
            if (i > 0) soft.push_back({a.x * 0.8 + b.x * 0.2, a.z * 0.8 + b.z * 0.2});
            if (i + 2 < corners.size()) soft.push_back({a.x * 0.2 + b.x * 0.8, a.z * 0.2 + b.z * 0.8});
        }
        soft.push_back(corners.back());
        corners = std::move(soft);
    }
    Arm arm;
    arm.id = std::move(id);
    arm.goes_on_end = true;
    arm.walk_left = arm.walk_right = walk;
    double metre = 0, left = 0;
    for (std::size_t i = 0; i + 1 < corners.size(); ++i) {
        const XZ a = corners[i], b = corners[i + 1];
        const double length = dm::hypot(b.x - a.x, b.z - a.z);
        const XZ d{(b.x - a.x) / length, (b.z - a.z) / length};
        for (double s = left; s < length; s += 1.2) arm.points.push_back({metre + s, {a.x + d.x * s, a.z + d.z * s}, d, width / 2, width / 2}), left = s + 1.2 - length;
        metre += length;
    }
    for (std::size_t i = 1; i + 1 < arm.points.size(); ++i) {
        const XZ a = arm.points[i - 1].at, b = arm.points[i + 1].at;
        const double length = dm::hypot(b.x - a.x, b.z - a.z);
        arm.points[i].direction = {(b.x - a.x) / length, (b.z - a.z) / length};
    }
    std::vector<double> metres, heights;
    for (const ArmPoint& p : arm.points) metres.push_back(p.metre), heights.push_back(slope.base + p.at.x * slope.east - p.at.z * slope.north);
    arm.height = [metres, heights](double m) {
        const auto next = std::clamp<std::ptrdiff_t>(std::upper_bound(metres.begin(), metres.end(), m) - metres.begin(), 1, static_cast<std::ptrdiff_t>(metres.size()) - 1);
        const auto i = static_cast<std::size_t>(next);
        const double climb = (heights[i] - heights[i - 1]) / (metres[i] - metres[i - 1]);
        return WantedHeight{heights[i - 1] + (m - metres[i - 1]) * climb, climb, false};
    };
    return arm;
}

// A ring that lies on the slope.
void on_ground(Arm& ring, const Slope& slope) {
    std::vector<ArmPoint> points = ring.points;
    ring.height = [points, slope](double m) {
        const auto p = std::ranges::min_element(points, {}, [&](const ArmPoint& q) { return std::fabs(q.metre - m); });
        return WantedHeight{slope.base + p->at.x * slope.east - p->at.z * slope.north, p->direction.x * slope.east - p->direction.z * slope.north, false};
    };
}

void name_all(Junction& in) {
    for (std::size_t i = 0; i < in.arms.size(); ++i)
        if (in.arms[i].id.empty()) in.arms[i].id = "arm " + std::to_string(i + 1);
    for (std::size_t i = 0; i < in.things.size(); ++i)
        if (in.things[i].id.empty()) in.things[i].id = "foot " + std::to_string(i + 1);
}

[[nodiscard]] std::size_t triangles(const JunctionSurface& s, SurfaceStrip strip) { return s.strips[static_cast<std::size_t>(strip)].count; }

// Builds a set and holds it against everything that is true of every surface.
[[nodiscard]] JunctionSurface built(const char* name, Junction& in, std::size_t faults = 0) {
    name_all(in);
    const JunctionSurface s = build_junction(in);
    if (const char* folder = std::getenv("JAGE_ROADS_PICTURES")) write_picture(s, in, std::string(folder) + "/" + name + ".svg");
    const SurfaceCheck c = check_surface(s);
    const Steepness steep = steepness(in, s);
    std::printf("    %s: %zu vertices, %zu triangles, %.0f KB, %.1f ms; twice %u gaps %u flat %u kerbs %u faces %u, above the bound %zu\n", name, s.vertices.size(), s.triangles.size() / 3,
                static_cast<double>(s.held_bytes()) / 1024, s.times.outline_ms + s.times.triangles_ms + s.times.heights_ms, c.twice, c.gaps, c.flat, c.crossing_kerbs, c.open_faces, steep.over);
    for (const Fault& f : s.faults) std::printf("      %s: %s\n", f.problem.item.c_str(), f.problem.sentence.c_str());
    JAGE_CHECK(!s.triangles.empty() && c.sound());
    JAGE_CHECK(s.faults.size() == faults);
    JAGE_CHECK(steep.unnamed == 0);
    for (const ArmSweep& w : s.sweeps) JAGE_CHECK(own_section(in, s, w) && own_height(in, s, w));
    // every edge of the border has its upper vertex, and the seams are the sweeps' own rows
    JAGE_CHECK(s.border_edges.size() == s.border.size());
    std::size_t wrong = 0, seams = 0;
    for (std::size_t r = 0; r < s.border_edges.size(); ++r)
        for (std::size_t i = 0; i < s.border_edges[r].size(); ++i) {
            const BorderEdge& e = s.border_edges[r][i];
            const SurfaceVertex& v = s.vertices[e.vertex];
            wrong += v.x != s.border[r][i][0] || v.z != s.border[r][i][1] || e.arm >= static_cast<std::int32_t>(in.arms.size());
            seams += e.kind == BorderKind::seam;
        }
    JAGE_CHECK(wrong == 0 && (seams >= 4 * s.sweeps.size()));
    for (std::size_t t = 0; t < in.things.size(); ++t) JAGE_CHECK(s.things[t].clear >= in.things[t].clear - 0.01);
    return s;
}

// The kerb's height at every point of its lines for which `at` holds: the least and the most.
[[nodiscard]] std::array<double, 2> kerbs_where(const JunctionSurface& s, const std::function<bool(XZ)>& at) {
    std::array<double, 2> out{1e9, -1e9};
    for (const KerbLine& line : s.kerbs)
        for (std::size_t i = 0; i < line.low.size(); ++i) {
            if (!at(s.world(line.low[i]))) continue;
            const double h = s.height(line.high[i]) - s.height(line.low[i]);
            out = {std::min(out[0], h), std::max(out[1], h)};
        }
    return out;
}

[[nodiscard]] double lane_of(const JunctionSurface& s) {
    double least = 1e9;
    for (const ThingAnswer& a : s.things) least = a.lane < 0 ? least : std::min(least, a.lane);
    return least;
}

}  // namespace

JAGE_TEST(places, feet_in_both_corners_of_a_junction) {
    Junction in;
    in.corner_radius = 5;
    in.arms = {arm_of("", road(0, 0, 176, 7), kGround), arm_of("", road(0, 0, -4, 7.5), kGround), arm_of("", road(3, 2, 27, 8), kGround), arm_of("", road(1, 0, -97, 6, 45, 1.5, 1.5, -0.006), kGround)};
    const std::array<std::array<double, 3>, 6> feet{{{1, 4, 4.6}, {1, 6.5, -4.7}, {1, 34, 4.7}, {1, 34, -4.6}, {0, 26, 4.5}, {0, 26, -4.5}}};
    for (const auto& [a, s, off] : feet) in.things.push_back(foot(in.arms[static_cast<std::size_t>(a)], s, off, .55, .25, 2.75, false));
    const JunctionSurface s = built("feet-in-both-corners", in);
    JAGE_CHECK(lane_of(s) >= 2.75 - 0.03 && s.sweeps.size() == 4);
}

JAGE_TEST(places, fork_with_a_pointed_island_and_a_foot_on_it) {
    Junction in;
    in.corner_radius = 5;
    in.arms = {arm_of("", road(0, 0, 211, 9), kGround), arm_of("", road(0, 0, 31, 9, 60, 3, 0), kGround), arm_of("", road(-26, -17.5, 0, 7, 80, 2, 2), kGround), arm_of("", road(6, 2, -88, 6, 18.6, 2, 2), kGround),
               arm_of("", road(5, -17.5, -92, 6, 40, 2, 2), kGround)};
    in.arms[3].goes_on_end = false;
    in.things = {foot(in.arms[0], 14, 8.2, .5, .3, 3, true), foot(in.arms[1], 12, -5.1, .5, .3, 3, true), foot(in.arms[1], 12, 5.2, .55, .3, 3, false), foot(in.arms[1], 41, 5.2, .55, .3, 3, false)};
    const JunctionSurface s = built("fork-with-an-island", in);
    JAGE_CHECK(std::ranges::count_if(s.kerbs, [](const KerbLine& k) { return k.closed; }) >= 1);
}

JAGE_TEST(places, two_mouths_from_nearly_the_same_direction) {
    Junction in;
    in.corner_radius = 5;
    in.arms = {arm_of("", road(0, 0, 82, 15), kGround), arm_of("", road(0, 0, 262, 15), kGround), arm_of("", road(0, 11, 196, 9, 75, 2.5, 2.5), kGround), arm_of("", road(0, -3, 207, 5, 75, 2, 2, .004), kGround),
               arm_of("", road(-46, -1.5, -75, 6, 40, 2, 2), kGround)};
    for (const auto& [s, off] : std::array<std::array<double, 2>, 4>{{{38, 2.4}, {38, -4.9}, {64, 4.9}, {64, -4.9}}}) in.things.push_back(foot(in.arms[2], s, off, .45, .3, 2.9, true));
    const JunctionSurface s = built("two-mouths", in);
    JAGE_CHECK(lane_of(s) >= 2.9 - 0.03);
}

JAGE_TEST(places, five_arms_that_do_not_meet_in_one_point) {
    Junction in;
    in.corner_radius = 5;
    in.arms = {arm_of("", road(0, 0, 36, 8), kGround), arm_of("", road(0, 0, 216, 8), kGround), arm_of("", road(11, 8, 128, 6), kGround), arm_of("", road(-5, -1, 173, 8), kGround), arm_of("", road(4, 3, 256, 7.5, 60, 2, 2), kGround)};
    JAGE_CHECK(built("five-arms-no-common-point", in).sweeps.size() == 5);
}

JAGE_TEST(places, pillar_pairs_at_both_kerbs) {
    Junction in;
    in.corner_radius = 5;
    in.arms = {arm_of("", road(0, 0, 30, 8.4, 75, 3.5, 3.5), kGround), arm_of("", road(0, 0, 210, 8.4, 75, 3.5, 3.5), kGround)};
    for (const std::size_t a : {std::size_t{0}, std::size_t{1}})
        for (const double s : {9.0, 37.0, 57.0})
            for (const double side : {1.0, -1.0}) in.things.push_back(foot(in.arms[a], s, side * (4.2 + (s == 37.0 ? .35 : .55)), .55, .2, 2.75, false));
    const JunctionSurface s = built("pillar-pairs", in);
    JAGE_CHECK(lane_of(s) >= 2 * 2.75 - 0.03);
}

JAGE_TEST(places, roundabout_with_a_street_that_joins_one_of_its_arms) {
    Junction in;
    in.corner_radius = 8;
    for (const auto& [degrees, width] : std::array<std::array<double, 2>, 4>{{{8, 7}, {104, 6}, {187, 7}, {262, 5.5}}})
        in.arms.push_back(arm_of("", road(13 * dm::cos(radians(degrees)), 13 * dm::sin(radians(degrees)), degrees, width, 55), kGround));
    in.arms.push_back(arm_of("", road(34, 4.8, 38, 5, 50, 2, 2), kGround));
    in.arms.push_back(ring_arm("ring", {0, 0}, 13, 6.5));
    on_ground(in.arms.back(), kGround);
    in.arms.back().walk_right = 2.5;
    JAGE_CHECK(built("roundabout", in).sweeps.size() == 5);
}

// The square of the drawings: a roundabout, two streets that meet its western arm, and pillars along a line of their own.
JAGE_TEST(places, a_square_with_a_row_of_pillars) {
    constexpr Slope ground{0.006, 0.020, 0, 0};
    constexpr double r = 9.75;
    const auto on = [&](double degrees, double width, double length, double walk, double curve) {
        return arm_of("", road(r * dm::cos(radians(degrees)), r * dm::sin(radians(degrees)), degrees, width, length, walk, walk, curve), ground);
    };
    Junction in;
    in.corner_radius = 8;
    in.arms = {on(183, 8, 120, 2.6, 0), along("east", {{r * dm::cos(radians(24)), -r * dm::sin(radians(24))}, {17.2, -10.6}, {25, -17.6}, {34, -21.9}, {60, -24.2}, {100, -27.7}, {150, -32.1}}, 8.4, 2.8, ground),
               on(98, 6.5, 110, 2.6, 0), on(272, 7, 60, 2.8, .001), arm_of("", road(-19.5, -1, 157, 7, 115, 2, 2), ground), arm_of("", road(-21, -1.2, 210, 5.5, 115, 2, 2, .0012), ground)};
    in.arms.push_back(ring_arm("ring", {0, 0}, r, 6.5));
    on_ground(in.arms.back(), ground);
    in.arms.back().walk_right = 2.6;
    std::vector<XZ> line;
    for (const double s : {112.0, 80.0, 56.0, 38.0, 25.0}) line.push_back({-19.5 + s * dm::cos(radians(157)), 1 - s * dm::sin(radians(157))});
    for (const XZ p : {XZ{-20, -11.6}, XZ{-8, -15}, XZ{4, -18.9}, XZ{20, -21.3}, XZ{60, -24.2}, XZ{150, -32.1}}) line.push_back(p);
    const Arm rail = along("rail", line, 3.6, 0, ground);
    std::vector<double> metres;
    for (const double x : {-98.0, -79.5, -61.0, -42.5, -20.0, 4.2, 35.5}) metres.push_back(std::ranges::min_element(rail.points, {}, [&](const ArmPoint& p) { return std::fabs(p.at.x - x); })->metre);
    for (int k = 1; k < 5; ++k) metres.push_back(metres[6] + 22 * k);
    for (const double m : metres)
        for (const double off : {5.0, -5.0}) in.things.push_back(foot(rail, m, off, .5, .35, 3.2, false));
    (void)built("square", in);
}

JAGE_TEST(places, five_arms_without_one_centre) {
    Junction in;
    in.arms = {arm_of("", road(0, 0, 10, 8), kGround), arm_of("", road(0, 0, 190, 8), kGround), arm_of("", road(0, 0, 100, 6), kGround)};
    for (const auto& [back, degrees] : std::array<std::array<double, 2>, 2>{{{4, 295}, {9, 245}}})
        in.arms.push_back(arm_of("", road(-back * dm::cos(radians(10)), -back * dm::sin(radians(10)), degrees, 6, 60, 2, 2), kGround));
    JAGE_CHECK(built("five-arms-no-centre", in).sweeps.size() == 5);
}

JAGE_TEST(places, a_crossing_cuts_the_island_at_a_mouth) {
    Junction in;
    in.arms = {arm_of("", road(0, 0, 0, 8, 50), kGround), arm_of("", road(0, 0, 180, 8, 50), kGround), arm_of("", road(0, 0, 270, 12, 70, 2.5, 2.5), kGround)};
    in.fields = {{"island", FieldUse::island, {{-1.1, 9}, {1.1, 9}, {1.1, 26}, {-1.1, 26}}, 1.0}};
    in.crossings = {{"crossing", {{-12, 16}, {12, 16}}, 4, 0.025, 1, true}};
    const JunctionSurface s = built("crossing-cuts-island", in);
    JAGE_CHECK(triangles(s, SurfaceStrip::passage) > 0 && triangles(s, SurfaceStrip::island) > 0);
    JAGE_CHECK(std::ranges::count_if(s.kerbs, [](const KerbLine& k) { return k.closed; }) == 2);
    // the ground of the cut has no kerb: no vertex of it lies above the road
    const auto low = kerbs_where(s, [](XZ p) { return std::fabs(p.x) > 5 && std::fabs(p.x) < 9 && p.z > 14.01 && p.z < 17.99; });
    const auto high = kerbs_where(s, [](XZ p) { return std::fabs(p.x) > 5 && std::fabs(p.x) < 9 && (std::fabs(p.z - 12.9) < 0.5 || std::fabs(p.z - 19.1) < 0.05); });
    JAGE_CHECK(std::fabs(low[0] - 0.025) < 1e-3 && std::fabs(low[1] - 0.025) < 1e-3);
    JAGE_CHECK(std::fabs(high[0] - 0.12) < 2e-3 && std::fabs(high[1] - 0.12) < 2e-3);
    const StripRange passage = s.strips[static_cast<std::size_t>(SurfaceStrip::passage)];
    for (std::uint32_t i = 3 * passage.first; i < 3 * (passage.first + passage.count); ++i) {
        const XZ p = s.world(s.triangles[i]);
        JAGE_CHECK(std::fabs(p.x) < 1.11 && std::fabs(p.z - 16) < 2.01);
    }
    in.crossings[0].cut = false;
    const JunctionSurface whole = built("crossing-stops-at-island", in);
    JAGE_CHECK(triangles(whole, SurfaceStrip::passage) == 0 && std::ranges::count_if(whole.kerbs, [](const KerbLine& k) { return k.closed; }) == 1);
    in.crossings[0].cut = true;
    // half a metre of an island is no island
    in.fields[0].line = {{-1.1, 13.5}, {1.1, 13.5}, {1.1, 26}, {-1.1, 26}};
    in.fields[0].round = 0;
    const JunctionSurface less = built("crossing-leaves-one-piece", in, 1);
    JAGE_CHECK(!less.faults.empty() && less.faults[0].kind == FaultKind::cut_off && std::ranges::count_if(less.kerbs, [](const KerbLine& k) { return k.closed; }) == 1);
}

JAGE_TEST(places, a_parking_strip_broken_by_six_feet) {
    Junction in;
    in.arms = {arm_of("", road(0, 0, 0, 10, 100), {0.02, 0, 0, 0})};
    in.arms[0].goes_on_start = true;
    in.arms[0].strips = {{"bays", SurfaceStrip::parking, 10, 90, -5, -3}, {"cycle", SurfaceStrip::cycle, 10, 90, 3.4, 5}};
    for (const double s : {18.0, 32.0, 46.0, 60.0}) in.things.push_back(foot(in.arms[0], s, -4.4, .4, .25, 2.75, false));
    in.things[2].turn += 30, in.things[2].radius = 0, in.things[2].box_across = 0.8, in.things[2].box_along = 1.6;
    // half rings, open toward the walk
    for (const double s : {72.0, 82.0}) {
        Thing half = foot(in.arms[0], s, -4.6, .4, .25, 2.75, false);
        half.radius = 0;
        for (int k = 0; k <= 12; ++k) half.line.push_back({-1.0 * dm::sin(kPi * k / 12), -1.0 * dm::cos(kPi * k / 12)});
        for (int k = 12; k >= 0; --k) half.line.push_back({-0.6 * dm::sin(kPi * k / 12), -0.6 * dm::cos(kPi * k / 12)});
        in.things.push_back(half);
    }
    const JunctionSurface s = built("parking-strip", in);
    JAGE_CHECK(triangles(s, SurfaceStrip::parking) > 0 && triangles(s, SurfaceStrip::cycle) > 0);
    std::size_t bays = 0;
    double ground = 0;
    for (const Bay& b : s.bays) bays += b.strip == 0, ground += b.strip == 0 ? b.to - b.from : 0;
    std::printf("      %zu bays, %.2f m of 80 m\n", bays, ground);
    JAGE_CHECK(bays == 7 && ground > 60 && ground < 72);
}

JAGE_TEST(places, a_yard_without_a_kerb_between_high_kerbs) {
    Junction in;
    in.arms = {arm_of("", road(0, 0, 0, 7, 120), {0.03, 0, 0, 0})};
    in.arms[0].goes_on_start = true;
    in.arms[0].kerbs = {{false, 40, 80, 0, 1}, {true, 20, 24, 0.025, 1}};
    in.fields = {{"yard", FieldUse::pavement, {{38, 5}, {82, 5}, {82, 20}, {38, 20}}, 0}};
    const JunctionSurface s = built("yard-without-kerb", in);
    const auto flat = kerbs_where(s, [](XZ p) { return p.z > 0 && p.x > 40.01 && p.x < 79.99; });
    const auto high = kerbs_where(s, [](XZ p) { return p.z > 0 && (p.x < 39.001 || p.x > 80.999); });
    // the drive lies where the arm is alone, so its own sweep carries the low kerb
    std::array<double, 2> drive{1e9, -1e9};
    for (const ArmSweep& w : s.sweeps)
        for (const ArmRow& row : w.rows)
            if (row.metre > 19.99 && row.metre < 24.01) {
                const double h = static_cast<double>(row.points[5].y - row.points[4].y);
                drive = {std::min(drive[0], h), std::max(drive[1], h)};
            }
    std::printf("      yard %.4f %.4f, beside it %.4f %.4f, drive %.4f %.4f\n", flat[0], flat[1], high[0], high[1], drive[0], drive[1]);
    JAGE_CHECK(std::fabs(flat[0]) < 1e-4 && std::fabs(flat[1]) < 1e-4);
    JAGE_CHECK(std::fabs(high[0] - 0.12) < 1e-3 && std::fabs(high[1] - 0.12) < 1e-3);
    JAGE_CHECK(std::fabs(drive[0] - 0.025) < 1e-3 && std::fabs(drive[1] - 0.025) < 1e-3);
}

JAGE_TEST(places, a_street_ends_at_a_models_edge) {
    for (const double askew : {0.03, 0.577}) {
        Junction in;
        in.arms = {arm_of("street", road(0, 0, 0, 7, 60, 2, 2), {0.02, 0, 0, 0}), arm_of("other", road(0, 0, 90, 6, 50, 2, 2), {0.02, 0, 0, 0})};
        Arm& arm = in.arms[0];
        arm.goes_on_end = false;
        // seven points from left to right, 0.4 m wider than the street; the left is north, at smaller z
        const double level = 1.31;
        const auto point = [&](double off, double height, SurfaceStrip strip) { arm.edge_end.points.push_back({{60 + askew * off, -off}, level + 0.01 * off + height, strip}); };
        point(6.1, .13, SurfaceStrip::pavement);
        point(3.7, .13, SurfaceStrip::kerb_face);
        point(3.7, 0, SurfaceStrip::road);
        point(0.2, .02, SurfaceStrip::road);
        point(-3.7, 0, SurfaceStrip::kerb_face);
        point(-3.7, .13, SurfaceStrip::pavement);
        point(-6.0, .13, SurfaceStrip::pavement);
        const JunctionSurface s = built(askew < 0.1 ? "model-edge" : "model-edge-askew", in);
        std::vector<std::uint32_t> found;
        for (const EdgePoint& p : arm.edge_end.points)
            for (std::uint32_t v = 0; v < s.vertices.size(); ++v) {
                const XZ at = s.world(v);
                if (std::fabs(at.x - p.at.x) <= 0.5001 / 1024 && std::fabs(at.z - p.at.z) <= 0.5001 / 1024 && std::fabs(s.height(v) - p.height) < 1e-4) found.push_back(v);
            }
        JAGE_CHECK(found.size() == 7);
        std::size_t model = 0;
        for (const std::vector<BorderEdge>& ring : s.border_edges) model += static_cast<std::size_t>(std::ranges::count_if(ring, [](const BorderEdge& e) { return e.kind == BorderKind::model && e.arm == 0; }));
        JAGE_CHECK(model == 4);
        if (found.size() != 7) continue;
        // each two neighbours of the edge are joined by one edge of the surface, which no triangle continues
        for (std::size_t i = 0; i + 1 < found.size(); ++i) {
            int forth = 0, back = 0;
            for (std::size_t t = 0; t < s.triangles.size(); ++t) {
                const std::uint32_t a = s.triangles[t], b = s.triangles[t % 3 == 2 ? t - 2 : t + 1];
                forth += a == found[i] && b == found[i + 1];
                back += a == found[i + 1] && b == found[i];
            }
            JAGE_CHECK(forth + back == 1);
        }
    }
}

// Its middle lies 5 m above the road, so they part behind the first mouth and are one again at the second.
JAGE_TEST(places, a_crescent_meets_the_same_road_twice) {
    Junction in;
    in.arms = {arm_of("road", road(-90, 0, 0, 7, 180), {}, {}), along("crescent", {{-52, 0}, {-46, -11}, {46, -11}, {52, 0}}, 5.5, 2, {})};
    in.arms[0].goes_on_start = true;
    in.arms[1].goes_on_end = false;
    const double length = in.arms[1].points.back().metre;
    in.arms[1].height = [length](double m) {
        const double t = 2 * kPi * m / length;
        return WantedHeight{2.5 - 2.5 * dm::cos(t), 2.5 * 2 * kPi / length * dm::sin(t), false};
    };
    const JunctionSurface s = built("crescent", in, 1);
    JAGE_CHECK(!s.faults.empty() && s.faults[0].kind == FaultKind::step && s.kerbs.size() == 3);
    // the wall ends inside the island at both mouths
    double least = 1e9;
    const StripRange& wall = s.strips[static_cast<std::size_t>(SurfaceStrip::wall)];
    for (std::uint32_t i = 3 * wall.first; i < 3 * (wall.first + wall.count); ++i)
        for (const KerbLine& k : s.kerbs)
            for (const std::uint32_t v : k.low) {
                const XZ p = s.world(s.triangles[i]), q = s.world(v);
                least = std::min(least, dm::hypot(p.x - q.x, p.z - q.z));
            }
    JAGE_CHECK(wall.count > 0 && least > 0.5);
}

// Two arms at 30 degrees that climb alike keep their own height where they part: each asks the other one at its own edge.
JAGE_TEST(places, a_fork_on_a_slope_keeps_its_heights) {
    const Slope slope{0.05, 0, 0, 0};
    Junction in;
    in.arms = {arm_of("left", road(0, 0, 15, 6, 60, 0, 0), slope), arm_of("right", road(0, 0, -15, 6, 60, 0, 0), slope)};
    const JunctionSurface s = built("fork-on-a-slope", in);
    double off = 0;
    std::size_t found = 0;
    for (const Arm& arm : in.arms)
        for (const ArmPoint& p : arm.points)
            for (std::uint32_t v = 0; v < s.vertices.size() && p.metre > 1; ++v)
                if (const XZ q = s.world(v); dm::hypot(q.x - p.at.x, q.z - p.at.z) < 0.01) ++found, off = std::max(off, std::fabs(s.height(v) - arm.height(p.metre).height));
    std::printf("      %zu points of the middle lines, up to %.4f m off\n", found, off);
    JAGE_CHECK(found > 6 && off < 0.02);
}

// A lane field reaches past both sides of the road, so its edge meets the road with neither an end nor its middle.
JAGE_TEST(places, a_fields_edge_across_the_whole_road_is_a_line) {
    Junction in;
    in.arms = {arm_of("street", road(0, 0, 0, 6, 40, 0, 0), {}, {})};
    in.arms[0].goes_on_end = false;
    in.fields = {{"lane", FieldUse::lane, {{-10, -30}, {20.25, -30}, {20.25, 6}, {-10, 6}}, 0}};
    const JunctionSurface s = built("field-across", in);
    double lane = -1e9, rest = 1e9;
    const auto reach = [&](SurfaceStrip strip, auto&& take) {
        const StripRange& r = s.strips[static_cast<std::size_t>(strip)];
        for (std::uint32_t i = 3 * r.first; i < 3 * (r.first + r.count); ++i) take(s.world(s.triangles[i]).x);
    };
    reach(SurfaceStrip::lane, [&](double x) { lane = std::max(lane, x); });
    reach(SurfaceStrip::road, [&](double x) { rest = std::min(rest, x); });
    std::printf("      the lane ends at %.3f, the road begins at %.3f\n", lane, rest);
    JAGE_CHECK(std::fabs(lane - 20.25) < 0.002 && std::fabs(rest - 20.25) < 0.002);
}

// An arm of exactly 25 percent is not steeper than 25 percent, so the bound stays there.
JAGE_TEST(places, a_quarter_is_the_bound_itself) {
    Junction in;
    in.arms = {arm_of("steep", road(0, 0, 0, 6, 40, 0, 0), {0.25, 0, 0, 0})};
    in.arms[0].fall = 0.1;
    in.arms[0].goes_on_start = true;
    name_all(in);
    const JunctionSurface s = build_junction(in);
    const Steepness steep = steepness(in, s);
    std::printf("      %zu triangles above the bound, %zu without a name\n", steep.over, steep.unnamed);
    JAGE_CHECK(steep.over > 0 && steep.unnamed == 0);
}

JAGE_TEST(places, numbers_beyond_all_measure_are_refused_or_counted_right) {
    // without a guard 200 km ask for 50 MB of points, enough to see and too little to hurt
    for (const double radius : {2e5, -4.0, std::numeric_limits<double>::quiet_NaN()}) {
        Junction in;
        in.arms = {arm_of("street", road(0, 0, 0, 6), {})};
        in.arms.push_back(ring_arm("ring", {0, 0}, radius, 6));
        JAGE_CHECK(in.arms[1].points.empty());
        const JunctionSurface s = build_junction(in);
        JAGE_CHECK(s.triangles.empty() && !s.faults.empty() && s.faults[0].kind == FaultKind::input && s.faults[0].problem.item == "ring");
    }
    // four ranks apart is as far as ranks count
    const auto ranked = [](int street, int lane) {
        Junction in;
        in.arms = {arm_of("street", road(-30, 0, 0, 7, 60), {0.06, 0, 0, 0}), arm_of("lane", road(0, 0, 70, 5), {0, -0.06, 0, 1})};
        in.arms[0].goes_on_start = true;
        in.arms[0].rank = street, in.arms[1].rank = lane;
        return build_junction(in).digest();
    };
    JAGE_CHECK(ranked(0, std::numeric_limits<int>::min()) == ranked(4, 0) && ranked(4, 0) != ranked(0, 0));
}

JAGE_TEST(places, the_digest_covers_things_and_sweeps) {
    Junction in;
    in.arms = {arm_of("street", road(-40, 0, 0, 6.5, 80), kGround, {})};
    in.things.push_back(foot(in.arms[0], 40, 0, 0.6, 0.5, 3, false));
    JunctionSurface s = built("one-pillar", in);
    const std::uint64_t whole = s.digest();
    const auto moves = [&](double& v) {
        const double old = v;
        v += 0.001;
        const bool other = s.digest() != whole;
        v = old;
        return other;
    };
    JAGE_CHECK(s.sweeps.size() == 1 && moves(s.things[0].clear) && moves(s.things[0].lane) && moves(s.sweeps[0].metre));
}

JAGE_TEST(places, a_foot_crosses_the_edge_once_per_answer) {
    Junction in;
    in.arms = {arm_of("street", road(-45, 0, 0, 6.5, 90), {}, {})};
    std::vector<RoadAnswer> changes;
    std::vector<std::pair<double,double>> far;
    for (double offset : {3.25, 3.0, 2.9, 2.3, 2.1, 1.0, 0.0}) {
        in.things = {foot(in.arms.front(), 45, offset, 0.5, 0.25, 2.75, false)};
        const auto surface = build_junction(in);
        JAGE_CHECK(!surface.triangles.empty() && surface.things.size() == 1);
        const auto answer = surface.things.front().done;
        if (changes.empty() || changes.back() != answer) changes.push_back(answer);
        std::vector<std::pair<double,double>> here;
        for (const auto& kerb : surface.kerbs) for (auto index : kerb.low) {
            const auto p = surface.world(index);
            if (std::abs(p.x) > 24) here.emplace_back(p.x,p.z);
        }
        std::sort(here.begin(),here.end());
        if (far.empty()) far = here;
        JAGE_CHECK(!far.empty() && here == far);
    }
    const std::vector expected{RoadAnswer::Round,RoadAnswer::Narrow,RoadAnswer::Island};
    JAGE_CHECK(changes == expected);
    auto& house = in.things.front();
    house = foot(in.arms.front(), 45, 3.1, 0.5, 0.25, 2.75, true);
    house.building = true;
    JAGE_CHECK(build_junction(in).things.front().done == RoadAnswer::StepBack);
    house.answer = RoadAnswer::Round;
    JAGE_CHECK(build_junction(in).things.front().done == RoadAnswer::Round);
}

JAGE_TEST(places, what_cannot_be_had_is_named_with_both_items) {
    const auto say = [](RoadAnswer answer, bool wall, bool measured) {
        Junction in;
        in.arms = {arm_of("street", road(-40, 0, 0, 6.5, 80), kGround, {})};
        if (measured)
            for (ArmPoint& p : in.arms[0].points) p.left_fixed = p.right_fixed = true;
        in.things.push_back(foot(in.arms[0], 40, 0, 0.6, 0.5, 3, false));
        in.things.back().id = "pillar";
        in.things.back().answer = answer;
        if (wall)
            for (const double off : {4.2, -4.2}) {
                Thing house = foot(in.arms[0], 40, off, 0.3, 0.3, 3, true);
                house.id = off > 0 ? "house" : "shed";
                in.things.push_back(std::move(house));
            }
        std::string all;
        for (const Fault& f : build_junction(in).faults)
            if (f.kind == FaultKind::no_lane) all += f.problem.sentence;
        return all;
    };
    const auto has = [](const std::string& s, const char* text) { return s.find(text) != std::string::npos; };
    JAGE_CHECK(say(RoadAnswer::Auto, false, false).empty());
    const std::string walls = say(RoadAnswer::Island, true, false), fixed = say(RoadAnswer::Island, false, true), round = say(RoadAnswer::Round, false, false);
    std::printf("      %s\n      %s\n      %s\n", walls.c_str(), fixed.c_str(), round.c_str());
    JAGE_CHECK(has(walls, "pillar") && has(walls, "left edge stops before thing house") && has(walls, "right edge stops before thing shed"));
    JAGE_CHECK(has(fixed, "left edge keeps its measured width"));
    JAGE_CHECK(has(round, "pillar") && has(round, "less than the lane"));
}

JAGE_TEST(places, a_models_edge_that_cannot_be_reached_is_named) {
    const auto with = [](std::vector<XZ> points) {
        Junction in;
        in.arms = {arm_of("street", road(0, 0, 0, 7, 60, 2, 2))};
        in.arms[0].goes_on_start = true;
        in.arms[0].goes_on_end = false;
        for (const XZ p : points) in.arms[0].edge_end.points.push_back({p, 0, SurfaceStrip::road});
        return build_junction(in);
    };
    const auto says = [](const JunctionSurface& s, const char* words) {
        return std::ranges::any_of(s.faults, [&](const Fault& f) { return f.kind == FaultKind::input && f.problem.item == "street" && f.problem.sentence.find(words) != std::string::npos; });
    };
    JAGE_CHECK(says(with({{60, -3.5}, {60, 1}, {60, -1}, {60, 3.5}}), "turns back on itself at point 3"));
    JAGE_CHECK(says(with({{60, -13}, {60, 3.5}}), "off the arm's left edge"));
    JAGE_CHECK(says(with({{63, -3.5}, {63, 3.5}}), "has its middle 3.00 m off"));
    JAGE_CHECK(says(with({{56, -3.5}, {64, 3.5}}), "more than 45 degrees"));
    JAGE_CHECK(says(with({{60, -3.5}}), "2 to 1000 points"));
    JAGE_CHECK(with({{60, -3.6}, {60, 3.4}}).faults.empty());
}

// A deck names triangles and moves no line.
JAGE_TEST(places, a_deck_marks_the_ground_on_a_bridge) {
    Junction in;
    in.arms = {arm_of("", road(0, 0, 0, 8, 50), kGround), arm_of("", road(0, 0, 180, 8, 50), kGround), arm_of("", road(0, 0, 270, 6, 50, 2, 2), kGround)};
    const JunctionSurface plain = built("no-deck", in);
    in.fields = {{"bridge", FieldUse::deck, {{-8, -9}, {10, -9}, {10, 9}, {-8, 9}}, 0}};
    const JunctionSurface s = built("deck", in);
    JAGE_CHECK(plain.deck.empty() && s.deck.size() == s.triangles.size() / 3);
    std::size_t wrong = 0, on = 0;
    for (std::size_t t = 0; t < s.deck.size(); ++t) {
        XZ middle{};
        for (std::size_t i = 0; i < 3; ++i) middle.x += s.world(s.triangles[3 * t + i]).x / 3, middle.z += s.world(s.triangles[3 * t + i]).z / 3;
        const bool in_deck = middle.x > -8 && middle.x < 10 && middle.z > -9 && middle.z < 9;
        on += s.deck[t];
        wrong += (s.deck[t] != 0) != in_deck;
    }
    JAGE_CHECK(on > 0 && wrong == 0);
}
