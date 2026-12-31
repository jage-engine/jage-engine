// Splines (manual 36): frames, sweeps, arrays, corridors, the follower and the components; one test per acceptance line.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

#include "detail.hpp"
#include "jage/core/hash.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/mouth.hpp"
#include "jage/spline/ground_patch.hpp"
#include "jage/spline/spline.hpp"
#include "jage/spline/steep.hpp"
#include "jage/test/test.hpp"

namespace sp = jage::spline;
namespace d = jage::spline::detail;
using namespace jage::spline::detail;
using sp::Vec3d;

namespace {

double angle_between(Vec3d a, Vec3d b) { return std::atan2(d::length(d::cross(a, b)), d::dot(a, b)); }

sp::Curve straight(double length, double tension = 0.5) {
    const Vec3d p[] = {{0, 0, 0}, {length / 2, 0, 0}, {length, 0, 0}};
    return sp::Curve::build(p, false, tension, 32);
}

// the S-curve of a road: two inflection points between a left and a right bend
sp::Curve road_s() { return sp::reference_s_curve(); }

}  // namespace

// Acceptance: frames carry zero twist across an inflection, where a frame from the curvature flips.
JAGE_TEST(frames, rotation_minimising_frames_do_not_flip_at_an_inflection) {
    const sp::Curve s = road_s();
    const std::vector<sp::Frame> frames = sp::build_frames(s, 0.25);
    JAGE_CHECK(frames.size() > 200);
    double worst = 0;
    for (const double t : sp::frame_twists(frames)) worst = std::max(worst, std::fabs(t));
    JAGE_CHECK(worst < 1e-9);
    for (const sp::Frame& f : frames) {
        JAGE_CHECK(std::fabs(d::length(f.normal) - 1) < 1e-12 && std::fabs(d::dot(f.normal, f.tangent)) < 1e-12);
        JAGE_CHECK(std::fabs(d::length(f.binormal) - 1) < 1e-12 && d::length(d::cross(f.tangent, f.normal) - f.binormal) < 1e-12);
    }
    // Frenet frames of the same samples: the normal from the change of the tangent turns round at each of the S-curve's inflection points
    std::vector<sp::Frame> frenet;
    for (std::size_t i = 1; i + 1 < frames.size(); ++i) {
        const Vec3d n = d::normalize(frames[i + 1].tangent - frames[i - 1].tangent);
        if (d::is_zero(n)) continue;
        frenet.push_back(d::make_frame(frames[i].distance, frames[i].position, frames[i].tangent, n));
    }
    double frenet_worst = 0;
    for (const double t : sp::frame_twists(frenet)) frenet_worst = std::max(frenet_worst, std::fabs(t));
    JAGE_CHECK(frenet_worst > 2.5);
}

// Bug: a curve without a frame table reported the caller's distance in its frame, not the clamped arc length
JAGE_TEST(frames, a_frame_without_a_table_reports_the_clamped_arc_length) {
    const std::vector<Vec3d> one = {{1, 2, 3}};
    const sp::Curve point = sp::Curve::build(one, false);
    const sp::FrameTable table = sp::build_frame_table(point);
    const sp::Frame past = sp::frame_at(point, table, 10.0), before = sp::frame_at(point, table, -5.0);
    std::printf("    length %g, %zu table frames: distance %g past the end, %g before the start\n", point.length(), table.frames.size(), past.distance, before.distance);
    JAGE_CHECK(table.frames.empty() && past.distance == point.length() && before.distance == 0);
}

// Acceptance (manual 36): the boxes over a table's rings change no answer: of points over, beside and far from a closed winding curve, one
// as near to two rings and one that is no number among them, the ring is the one a scan of them all finds
JAGE_TEST(frames, the_nearest_ring_is_the_one_a_full_scan_finds) {
    std::vector<Vec3d> points;
    for (int i = 0; i < 40; ++i) {
        const double a = 2 * 3.14159265358979 * i / 40, reach = 300 + 90 * std::sin(7 * a);
        points.push_back({reach * std::cos(a), 4 * std::sin(3 * a), reach * std::sin(a)});
    }
    const sp::FrameTable table = sp::build_frame_table(sp::Curve::build(points, true));
    const auto scan = [&](Vec3d p) {
        std::size_t best = 0;
        double least = 1e300;
        for (std::size_t i = 0; i < table.frames.size(); ++i) {
            const Vec3d d = p - table.frames[i].position;
            if (const double dd = d.x * d.x + d.y * d.y + d.z * d.z; dd < least) { least = dd; best = i; }
        }
        return best;
    };
    std::size_t asked = 0, wrong = 0;
    const auto ask = [&](Vec3d p) { ++asked; wrong += sp::nearest_ring(table, p) != scan(p); };
    for (int i = 0; i < 1500; ++i) ask({std::fmod(i * 61.803, 1100.0) - 550, std::fmod(i * 7.31, 30.0) - 15, std::fmod(i * 38.197, 1100.0) - 550});
    for (std::size_t i = 0; i < table.frames.size(); i += 97) ask(table.frames[i].position);
    for (std::size_t i = 63; i + 1 < table.frames.size(); i += 64) ask((table.frames[i].position + table.frames[i + 1].position) * 0.5);
    ask(table.frames.back().position);
    ask({std::nan(""), 0, 0});
    std::printf("    %zu rings in %zu boxes, %zu points asked, %zu answers differ\n", table.frames.size(), table.boxes.size(), asked, wrong);
    JAGE_CHECK(table.frames.size() > 4000 && table.boxes.size() == (table.frames.size() + 63) / 64 && wrong == 0);
    JAGE_CHECK(sp::nearest_ring({}, {1, 2, 3}) == 0);
}

// Acceptance: V is metres downstream over v_scale, and the ring tangents of an S-curve sweep span most of a right angle where a straight reach spans none.
JAGE_TEST(sweep, v_is_metres_downstream_and_the_flow_follows_the_curve) {
    sp::SweepParams p;
    (void)sp::profile_preset("river", p.profile, p.closed);
    p.step = 0.5;
    p.v_scale = 4;
    p.u_scale = 2;
    const sp::Curve s = road_s();
    const sp::SweepMesh m = sp::sweep_mesh(s, p);
    JAGE_CHECK(m.ring_count > 100 && m.ring_stride == 2);
    for (std::uint32_t r = 0; r < m.ring_count; ++r) {
        const double want = m.ring_distances[r] / 4;
        JAGE_CHECK(std::fabs(static_cast<double>(m.uvs[r * m.ring_stride].y) - want) < 1e-5);
        JAGE_CHECK(std::fabs(static_cast<double>(m.uvs[r * m.ring_stride + 1].y) - want) < 1e-5);
    }
    JAGE_CHECK(std::fabs(static_cast<double>(m.uvs[1].x) - 2.0) < 1e-6);  // 4 m across over 2 m per unit
    // every ring's flow (the constant UV direction along V) is its own tangent, so the world directions turn with the curve
    double widest = 0;
    for (std::uint32_t a = 0; a < m.ring_count; a += 4)
        for (std::uint32_t b = a; b < m.ring_count; b += 4) widest = std::max(widest, angle_between(m.frames[a].tangent, m.frames[b].tangent));
    JAGE_CHECK(widest > 0.78 * 1.5707963);
    for (std::uint32_t r = 0; r + 1 < m.ring_count; ++r) {
        const Vec3d chord = d::normalize(d::to_double(m.positions[(r + 1) * m.ring_stride]) - d::to_double(m.positions[r * m.ring_stride]));
        JAGE_CHECK(d::dot(chord, d::to_double(m.downstream[r * m.ring_stride])) > 0.98);
    }
    const sp::SweepMesh line = sp::sweep_mesh(straight(60), p);
    double flat = 0;
    for (std::uint32_t a = 0; a < line.ring_count; ++a) flat = std::max(flat, angle_between(line.frames[0].tangent, line.frames[a].tangent));
    JAGE_CHECK(flat < 1e-9);
}

// Acceptance: rebuilding the rings an edit can change equals a full rebuild bit for bit and does a fraction of the work; an edit that moves what is downstream says full_rebuild.
JAGE_TEST(sweep, a_dirty_range_rebuild_equals_the_full_rebuild_bit_for_bit) {
    // straight chords: moving one point changes only its two chords, and mirroring it keeps both lengths, so the rings past it do not move
    std::vector<Vec3d> points;
    for (int i = 0; i <= 24; ++i) points.push_back({10.0 * i, 0, (i % 2) != 0 ? 3.0 : 0.0});
    const sp::Curve before = sp::Curve::build(points, false, 0.0, 32);
    sp::SweepParams p;
    (void)sp::profile_preset("road", p.profile, p.closed);
    p.step = 0.5;
    const sp::SweepMesh full = sp::sweep_mesh(before, p);
    points[11].z = -points[11].z;
    const sp::Curve after = sp::Curve::build(points, false, 0.0, 32);
    const auto [from, to] = sp::point_window(after, 11);
    const sp::SweepRebuild r = sp::rebuild_sweep_range(full, after, p, from, to);
    const sp::SweepMesh reference = sp::sweep_mesh(after, p);
    JAGE_CHECK(!r.full_rebuild);
    JAGE_CHECK(r.rings_rebuilt > 20 && r.rings_rebuilt < full.ring_count / 3);
    JAGE_CHECK(r.mesh.positions.size() == reference.positions.size() && std::memcmp(r.mesh.positions.data(), reference.positions.data(), reference.positions.size() * sizeof(sp::Vec3)) == 0);
    JAGE_CHECK(std::memcmp(r.mesh.normals.data(), reference.normals.data(), reference.normals.size() * sizeof(sp::Vec3)) == 0);
    JAGE_CHECK(std::memcmp(r.mesh.uvs.data(), reference.uvs.data(), reference.uvs.size() * sizeof(sp::Vec2)) == 0);
    JAGE_CHECK(r.mesh.hash() == reference.hash() && r.mesh.hash() != full.hash());
    // an edit that lengthens the curve moves every ring past it: the whole mesh is rebuilt and says so
    points[11].x += 4;
    const sp::Curve longer = sp::Curve::build(points, false, 0.0, 32);
    const auto [from2, to2] = sp::point_window(longer, 11);
    const sp::SweepRebuild whole = sp::rebuild_sweep_range(r.mesh, longer, p, from2, to2);
    JAGE_CHECK(whole.full_rebuild && whole.mesh.hash() == sp::sweep_mesh(longer, p).hash());
    // a catmull-rom edit moves the length before the rings that follow it
    std::vector<Vec3d> bends = {{0, 0, 0}, {10, 0, 6}, {20, 0, -6}, {30, 0, 6}, {40, 0, -6}, {50, 0, 6}, {60, 0, 0}};
    const sp::Curve c0 = sp::Curve::build(bends, false, 0.5, 32);
    const sp::SweepMesh m0 = sp::sweep_mesh(c0, p);
    bends[3].y += 5;
    const sp::Curve c1 = sp::Curve::build(bends, false, 0.5, 32);
    const auto [from3, to3] = sp::point_window(c1, 3);
    JAGE_CHECK(sp::rebuild_sweep_range(m0, c1, p, from3, to3).full_rebuild);
}

// Acceptance: a width per control point sets the ring width there within 1 cm, linear in arc length between; a dirty-range rebuild still equals the full one.
JAGE_TEST(sweep, widths_set_the_ring_width_at_every_control_point) {
    auto ring_width = [](const sp::SweepMesh& m, std::uint32_t r) {
        return d::length(d::to_double(m.positions[r * m.ring_stride + m.ring_stride - 1]) - d::to_double(m.positions[r * m.ring_stride]));
    };
    auto ring_at = [](const sp::SweepMesh& m, double distance) {
        for (std::uint32_t r = 0; r < m.ring_count; ++r) if (std::fabs(m.ring_distances[r] - distance) < 1e-6) return static_cast<std::int64_t>(r);
        return std::int64_t{-1};
    };
    // the river of the ticket: 4, 6, 8, 6 m on a straight 30 m spline, the flat ribbon
    const Vec3d river[] = {{0, 0, 0}, {10, 0, 0}, {20, 0, 0}, {30, 0, 0}};
    const sp::Curve line = sp::Curve::build(river, false, 0.5, 32);
    sp::SweepParams p;
    p.widths = {4, 6, 8, 6};
    JAGE_CHECK(sp::validate_sweep(line, p).empty());
    const sp::SweepMesh m = sp::sweep_mesh(line, p);
    for (std::size_t k = 0; k < 4; ++k) {
        const std::int64_t r = ring_at(m, line.distance_at_segment(k));
        JAGE_CHECK(r >= 0);
        if (r >= 0) std::printf("    point %zu at %.3f m: ring width %.4f m, authored %g\n", k, line.distance_at_segment(k), ring_width(m, static_cast<std::uint32_t>(r)), p.widths[k]);
        JAGE_CHECK(r >= 0 && std::fabs(ring_width(m, static_cast<std::uint32_t>(r)) - p.widths[k]) < 0.01);
    }
    const std::int64_t mid = ring_at(m, 15);
    JAGE_CHECK(mid >= 0 && std::fabs(ring_width(m, static_cast<std::uint32_t>(mid)) - 7) < 0.01);
    JAGE_CHECK(m.ring_widths.size() == m.ring_count && sp::sweep_mesh(line, sp::SweepParams{}).ring_widths.empty());
    // a curved road whose points fall between the 1 m rings gets a ring at each of them, its section scaled across
    std::vector<Vec3d> bends = {{0, 0, 0}, {10.3, 0, 6}, {20.7, 0, -6}, {31.1, 0, 6}, {40.9, 0, -6}, {50.2, 0, 6}, {60, 0, 0}};
    const sp::Curve s = sp::Curve::build(bends, false, 0.5, 32);
    sp::SweepParams road;
    (void)sp::profile_preset("road", road.profile, road.closed);
    road.widths = {9, 12, 15.1, 11.9, 9.8, 14, 22};
    const sp::SweepMesh rm = sp::sweep_mesh(s, road);
    for (std::size_t k = 0; k < bends.size(); ++k) {
        const std::int64_t r = ring_at(rm, s.distance_at_segment(k));
        JAGE_CHECK(r >= 0 && std::fabs(ring_width(rm, static_cast<std::uint32_t>(r)) - road.widths[k]) < 0.01);
    }
    // the dirty-range rebuild of a mirrored straight-chord point equals the full rebuild with widths too
    std::vector<Vec3d> chords;
    for (int i = 0; i <= 24; ++i) chords.push_back({10.0 * i, 0, (i % 2) != 0 ? 3.0 : 0.0});
    sp::SweepParams wide;
    (void)sp::profile_preset("road", wide.profile, wide.closed);
    wide.step = 0.5;
    for (int i = 0; i <= 24; ++i) wide.widths.push_back(8.0 + (i % 3));
    const sp::SweepMesh full = sp::sweep_mesh(sp::Curve::build(chords, false, 0.0, 32), wide);
    chords[11].z = -chords[11].z;
    const sp::Curve after = sp::Curve::build(chords, false, 0.0, 32);
    const auto [from, to] = sp::point_window(after, 11);
    const sp::SweepRebuild r = sp::rebuild_sweep_range(full, after, wide, from, to);
    JAGE_CHECK(!r.full_rebuild && r.mesh.hash() == sp::sweep_mesh(after, wide).hash() && r.mesh.hash() != full.hash());
    // a closed curve wraps to the first point's width at its end
    const Vec3d loop[] = {{0, 0, 0}, {20, 0, 0}, {20, 0, 20}, {0, 0, 20}};
    const sp::Curve closed = sp::Curve::build(loop, true, 0.5, 32);
    sp::SweepParams ring;
    ring.widths = {2, 4, 6, 4};
    const sp::SweepMesh cm = sp::sweep_mesh(closed, ring);
    JAGE_CHECK(std::fabs(ring_width(cm, cm.ring_count - 1) - 2) < 0.01 && std::fabs(ring_width(cm, static_cast<std::uint32_t>(ring_at(cm, closed.distance_at_segment(2)))) - 6) < 0.01);
    // widths that do not fit are named
    auto codes = [](const std::vector<sp::Validation>& v) { std::string c; for (const sp::Validation& x : v) c += x.code + " "; return c; };
    sp::SweepParams bad;
    bad.widths = {4, 0, 6};
    JAGE_CHECK(codes(sp::validate_sweep(line, bad)) == "widths-count width-not-positive ");
    bad.profile = {sp::Vec2{0, 0}, sp::Vec2{0, 1}};
    bad.widths = {4, 6, 8, 6};
    JAGE_CHECK(codes(sp::validate_sweep(line, bad)) == "profile-no-width ");
}

// A roll per control point turns each ring's section about the tangent, right side up, by the authored angle at the point.
JAGE_TEST(sweep, rolls_bank_the_section_at_every_control_point) {
    const Vec3d road[] = {{0, 0, 0}, {10.3, 0, 0}, {20.6, 0, 0}, {30.9, 0, 0}};
    const sp::Curve line = sp::Curve::build(road, false, 0.5, 32);
    sp::SweepParams p;
    p.rolls = {0, 10, -20, 0};
    JAGE_CHECK(sp::validate_sweep(line, p).empty());
    const sp::SweepMesh m = sp::sweep_mesh(line, p);
    JAGE_CHECK(m.ring_rolls.size() == m.ring_count);
    for (std::size_t k = 0; k < 4; ++k) {
        std::int64_t r = -1;
        for (std::uint32_t i = 0; i < m.ring_count; ++i) if (std::fabs(m.ring_distances[i] - line.distance_at_segment(k)) < 1e-6) r = i;
        JAGE_CHECK(r >= 0);
        if (r < 0) continue;
        const Vec3d a = d::to_double(m.positions[static_cast<std::size_t>(r) * m.ring_stride]), b = d::to_double(m.positions[static_cast<std::size_t>(r) * m.ring_stride + m.ring_stride - 1]);
        const double degrees = std::atan2(b.y - a.y, std::sqrt((b.x - a.x) * (b.x - a.x) + (b.z - a.z) * (b.z - a.z))) * 180 / 3.141592653589793;
        std::printf("    point %zu: bank %.4f degrees, authored %g\n", k, degrees, p.rolls[k]);
        JAGE_CHECK(std::fabs(degrees - p.rolls[k]) < 0.01);
    }
    // the dirty-range rebuild with rolls equals the full one; a list that does not fit is named
    std::vector<Vec3d> chords;
    for (int i = 0; i <= 24; ++i) chords.push_back({10.0 * i, 0, (i % 2) != 0 ? 3.0 : 0.0});
    sp::SweepParams banked;
    (void)sp::profile_preset("road", banked.profile, banked.closed);
    for (int i = 0; i <= 24; ++i) banked.rolls.push_back(static_cast<double>(i % 5) * 3);
    const sp::SweepMesh full = sp::sweep_mesh(sp::Curve::build(chords, false, 0.0, 32), banked);
    chords[11].z = -chords[11].z;
    const sp::Curve after = sp::Curve::build(chords, false, 0.0, 32);
    const auto [from, to] = sp::point_window(after, 11);
    const sp::SweepRebuild r = sp::rebuild_sweep_range(full, after, banked, from, to);
    JAGE_CHECK(!r.full_rebuild && r.mesh.hash() == sp::sweep_mesh(after, banked).hash());
    sp::SweepParams bad;
    bad.rolls = {0, 200, 0};
    std::string codes;
    for (const sp::Validation& v : sp::validate_sweep(line, bad)) codes += v.code + " ";
    JAGE_CHECK(codes == "rolls-count roll-out-of-range ");
}

// Acceptance: Count keeps exactly N under an edit and warns, by name, when the solved spacing leaves the authored band; Interval follows the length.
JAGE_TEST(array, count_keeps_exactly_n_under_an_edit_and_warns_outside_its_band) {
    sp::ArrayParams a;
    a.placement = sp::ArrayPlacement::Count;
    a.count = 17;
    a.min_spacing = 18;
    a.max_spacing = 28;
    const sp::Curve line = straight(412);
    const std::vector<sp::Placement> before = sp::array_placements(line, a);
    JAGE_CHECK(before.size() == 17 && sp::validate_array(line, a).empty());
    JAGE_CHECK(std::fabs(before[0].distance - 412.0 / 18) < 1e-9 && std::fabs(before[16].distance - 412.0 * 17 / 18) < 1e-9);
    const sp::Curve stretched = straight(700);
    const std::vector<sp::Placement> after = sp::array_placements(stretched, a);
    JAGE_CHECK(after.size() == 17);
    const std::vector<sp::Validation> issues = sp::validate_array(stretched, a);
    JAGE_CHECK(issues.size() == 1 && issues[0].code == "spacing-out-of-band" && issues[0].message.find("38.89") != std::string::npos);
    sp::ArrayParams by_interval;
    by_interval.interval = 24;
    JAGE_CHECK(sp::array_placements(line, by_interval).size() == 18 && sp::array_placements(stretched, by_interval).size() == 30);
    // surveyed positions: sorted, the ones off the curve dropped with a name
    sp::ArrayParams surveyed;
    surveyed.placement = sp::ArrayPlacement::Positions;
    surveyed.positions = {300, 100, 900, 200};
    JAGE_CHECK(sp::array_placements(line, surveyed).size() == 3 && sp::validate_array(line, surveyed).at(0).code == "position-out-of-range");
    // modules stand in frame space: an offset of one metre to the right stays on the right in a bend
    sp::ArrayParams offset;
    offset.interval = 5;
    offset.offset = {1, 0, 0};
    const sp::Curve s = road_s();
    for (const sp::Placement& pl : sp::array_placements(s, offset)) {
        const Vec3d centre = s.evaluate(pl.distance).position;
        JAGE_CHECK(std::fabs(d::length(d::to_double(pl.position) - centre) - 1) < 1e-4);
    }
}

namespace {

sp::HeightGrid noisy_grid(std::uint32_t size, double origin_x, double origin_z, double spacing) {
    sp::HeightGrid g;
    g.width = g.depth = size;
    g.origin_x = origin_x;
    g.origin_z = origin_z;
    g.spacing = spacing;
    g.height_scale = 200;
    g.u16.resize(g.size());
    for (std::size_t i = 0; i < g.size(); ++i) {
        // a hill rising across x with noise, from a hash of the world position so tiles agree where they overlap
        const double x = origin_x + static_cast<double>(i % size) * spacing, z = origin_z + static_cast<double>(i / size) * spacing;
        const std::int64_t key[2] = {static_cast<std::int64_t>(std::llround(x * 8)), static_cast<std::int64_t>(std::llround(z * 8))};
        const std::uint64_t noise = jage::core::xxh64(key, sizeof key) & 0x1FF;
        g.u16[i] = static_cast<std::uint16_t>(8000 + static_cast<std::int64_t>(x * 40) + static_cast<std::int64_t>(noise));
    }
    return g;
}

sp::SplineCorridor road_corridor() {
    sp::SplineCorridor c;
    c.width = 6;
    c.shoulder = 10;
    c.step = 1;
    return c;
}

}  // namespace

// Acceptance: a corridor applied twice is byte-identical, for every mode, and the bed is the curve's height.
JAGE_TEST(corridor, applying_twice_is_a_byte_identical_fixed_point) {
    const Vec3d pts[] = {{10, 14, 20}, {40, 16, 36}, {70, 15, 50}, {100, 18, 70}};
    const sp::Curve curve = sp::Curve::build(pts, false, 0.5, 32);
    const sp::HeightGrid base = noisy_grid(129, 0, 0, 1);
    for (const sp::CorridorMode mode : {sp::CorridorMode::Flatten, sp::CorridorMode::Carve, sp::CorridorMode::Raise}) {
        sp::SplineCorridor c = road_corridor();
        c.mode = mode;
        c.depth = 1.5f;
        for (const sp::CorridorShape shape : {sp::CorridorShape::Smooth, sp::CorridorShape::Linear, sp::CorridorShape::Sharp}) {
            c.shape = shape;
            const std::vector<sp::CorridorSample> centre = sp::corridor_centreline(curve, c);
            const sp::CorridorEdit first = sp::apply_corridor(std::span<const sp::HeightGrid>(&base, 1), centre, c);
            const sp::CorridorEdit second = sp::apply_corridor(first.grids, centre, c);
            JAGE_CHECK(first.changed > 500 && first.grids[0] != base);
            JAGE_CHECK(second.grids[0] == first.grids[0] && second.changed == 0);
        }
    }
    // the bed is set to the curve's height at every sample on it
    sp::SplineCorridor flat = road_corridor();
    const std::vector<sp::CorridorSample> centre = sp::corridor_centreline(curve, flat);
    const sp::CorridorEdit e = sp::apply_corridor(std::span<const sp::HeightGrid>(&base, 1), centre, flat);
    const Vec3d on_bed = curve.evaluate(curve.length() * 0.5).position;
    const std::size_t at = static_cast<std::size_t>(std::llround(on_bed.z)) * 129 + static_cast<std::size_t>(std::llround(on_bed.x));
    JAGE_CHECK(std::fabs(e.grids[0].height(at) - on_bed.y) < 0.05);
    JAGE_CHECK(e.grids[0].u16[0] == base.u16[0]);  // far from the road nothing moves
    // a float grid behaves the same way
    sp::HeightGrid f32;
    f32.format = sp::HeightGrid::Format::Float32;
    f32.width = f32.depth = 129;
    f32.spacing = 1;
    f32.f32.resize(f32.size());
    for (std::size_t i = 0; i < f32.size(); ++i) f32.f32[i] = static_cast<float>(base.height(i));
    const sp::CorridorEdit fa = sp::apply_corridor(std::span<const sp::HeightGrid>(&f32, 1), centre, flat);
    JAGE_CHECK(sp::apply_corridor(fa.grids, centre, flat).grids[0] == fa.grids[0]);
}

namespace {
sp::HeightGrid level_ground(std::uint32_t n, double spacing, float height) {
    sp::HeightGrid g;
    g.format = sp::HeightGrid::Format::Float32;
    g.width = g.depth = n;
    g.spacing = spacing;
    g.f32.assign(g.size(), height);
    return g;
}
sp::HeightGrid carved(const sp::HeightGrid& ground, const sp::Curve& curve, const sp::SplineCorridor& c, const sp::SplineSweep* sweep = nullptr) {
    return sp::apply_corridor(std::span<const sp::HeightGrid>(&ground, 1), sp::corridor_centreline(curve, c, sweep), c).grids[0];
}
}  // namespace

// Acceptance: width, depth, shoulder, slope and cross section per control point, between them linear; lists of one value are the plain corridor bit for bit.
JAGE_TEST(corridor, each_control_point_has_its_own_section) {
    const Vec3d pts[] = {{10, 20, 64}, {60, 20, 64}, {110, 20, 64}};
    const sp::Curve curve = sp::Curve::build(pts, false, 0.5, 32);
    const sp::HeightGrid ground = level_ground(257, 0.5, 20);
    sp::SplineCorridor c;
    c.width = 6; c.shoulder = 6; c.mode = sp::CorridorMode::Carve; c.depth = 2; c.step = 1;
    sp::SplineCorridor same = c;
    for (int i = 0; i < 3; ++i) { same.widths.push_back(6); same.depths.push_back(2); same.shoulders.push_back(6); same.side_slopes.push_back(1); same.bowls.push_back(0); same.leans.push_back(0); same.drops.push_back(0); }
    JAGE_CHECK(carved(ground, curve, same) == carved(ground, curve, c));
    sp::SplineCorridor own = c;
    own.widths.push_back(4); own.widths.push_back(12); own.widths.push_back(4);
    own.depths.push_back(1); own.depths.push_back(3); own.depths.push_back(1);
    const sp::HeightGrid g = carved(ground, curve, own);
    const auto at = [&](double x, double z) { return g.height(static_cast<std::size_t>(std::llround(z * 2)) * 257 + static_cast<std::size_t>(std::llround(x * 2))); };
    JAGE_CHECK(std::fabs(at(10.5, 64) - 19) < 0.05 && std::fabs(at(60, 64) - 17) < 1e-4 && std::fabs(at(35, 64) - 18) < 0.05);
    JAGE_CHECK(std::fabs(at(60, 69.5) - 17) < 1e-4 && at(60, 70.5) > 17.4);  // 12 m wide in the middle
    JAGE_CHECK(at(12, 67) > 19.5);                                            // about 4 m at the end
    // a round bed reaches the curve's height at its edges, and a lean moves its deepest line
    sp::SplineCorridor round = c;
    round.width = 12;
    for (int i = 0; i < 3; ++i) { round.bowls.push_back(1); round.leans.push_back(0.5f); }
    const sp::HeightGrid b = carved(ground, curve, round);
    const auto deep = [&](double z) { return b.height(static_cast<std::size_t>(std::llround(z * 2)) * 257 + 120); };
    JAGE_CHECK(std::fabs(deep(67) - 18) < 1e-4 && deep(64) > 18.2 && deep(61) > deep(64) && std::fabs(deep(70) - 20) < 1e-4 && std::fabs(deep(58) - 20) < 1e-4);  // along +x the right side is +z
}

// Water is built on this list: one entry per segment that really falls, wherever the corridor begins, and none for a level wall.
JAGE_TEST(corridor, a_drop_is_named_once_and_only_where_the_ground_falls) {
    const Vec3d pts[] = {{10, 24, 64}, {50, 22, 64}, {90, 18, 64}, {130, 18, 64}, {170, 12, 64}};
    const sp::Curve curve = sp::Curve::build(pts, false, 0.5, 32);
    sp::SplineCorridor c;
    c.width = 6; c.shoulder = 6; c.mode = sp::CorridorMode::Carve; c.depth = 1; c.step = 1;
    for (int i = 0; i < 5; ++i) c.drops.push_back(i > 0 && i < 4 ? 1.0f : 0.0f);
    const auto points = [&](const sp::SplineCorridor& k) { std::vector<std::size_t> out; for (const sp::CorridorDrop& d : sp::corridor_drops(curve, k)) out.push_back(d.point); return out; };
    JAGE_CHECK(points(c) == (std::vector<std::size_t>{1, 3}));  // 2 to 3 is level on both sides
    // a corridor that begins on a sample, at the wall, or behind it
    const std::vector<sp::CorridorSample> centre = sp::corridor_centreline(curve, c);
    std::size_t twice = 0;
    for (std::size_t i = 1; i < centre.size(); ++i) {
        sp::SplineCorridor cut = c;
        cut.start = static_cast<float>(centre[i].distance);
        const std::vector<std::size_t> named = points(cut);
        if (static_cast<double>(cut.start) + 0.01 < sp::corridor_drops(curve, c).front().distance) twice += named == std::vector<std::size_t>{1, 3} ? 0u : 1u;
        else twice += named.size() <= 1 || named == std::vector<std::size_t>{1, 3} ? 0u : 1u;
        for (const std::size_t p : named) twice += p == 2 ? 1u : 0u;
    }
    std::printf("    %zu of %zu starts name another list\n", twice, centre.size() - 1);
    JAGE_CHECK(twice == 0);
    // the bed alone falls where the curve stays level
    sp::SplineCorridor deeper = c;
    for (int i = 0; i < 5; ++i) deeper.depths.push_back(i < 3 ? 1.0f : 3.0f);
    JAGE_CHECK(points(deeper) == (std::vector<std::size_t>{1, 2, 3}));
}

// Acceptance: a drop between two points stands as a wall one sample wide, level above and below it, and is told to who builds water on it.
JAGE_TEST(corridor, a_drop_is_a_wall_between_two_level_beds) {
    const Vec3d pts[] = {{10, 24, 64}, {50, 22, 64}, {80, 18, 64}, {118, 17, 64}};
    const sp::Curve curve = sp::Curve::build(pts, false, 0.5, 32);
    const sp::HeightGrid ground = level_ground(257, 0.5, 26);
    sp::SplineCorridor c;
    c.width = 6; c.shoulder = 6; c.mode = sp::CorridorMode::Carve; c.depth = 1; c.step = 1;
    c.drops.push_back(0); c.drops.push_back(1); c.drops.push_back(0); c.drops.push_back(0);
    const sp::HeightGrid g = carved(ground, curve, c);
    const std::vector<sp::CorridorDrop> drops = sp::corridor_drops(curve, c);
    JAGE_CHECK(drops.size() == 1 && drops[0].point == 1 && std::fabs(drops[0].before - 21) < 1e-6 && std::fabs(drops[0].after - 17) < 1e-6 && drops[0].width == 6 && drops[0].width_after == 6 &&
               std::fabs(drops[0].surface_before - 22) < 1e-6 && std::fabs(drops[0].surface_after - 18) < 1e-6 && sp::corridor_drops(curve, [&] { sp::SplineCorridor plain = c; plain.drops.clear(); return plain; }()).empty());
    if (drops.size() != 1) return;
    std::uint32_t between = 0, upper = 0, lower = 0;
    for (std::uint32_t x = 101; x < 160; ++x) {
        const double h = g.height(std::size_t{128} * 257 + x), wx = x * 0.5;
        if (wx < drops[0].position.x - 1e-6) { upper += std::fabs(h - 21) < 1e-4 ? 1u : 0u; between += std::fabs(h - 21) < 1e-4 ? 0u : 1u; }
        else if (wx > drops[0].position.x + 1e-6) { lower += std::fabs(h - 17) < 1e-4 ? 1u : 0u; between += std::fabs(h - 17) < 1e-4 ? 0u : 1u; }
    }
    std::printf("    wall at %.3f m, %u samples level above, %u below, %u between\n", drops[0].position.x, upper, lower, between);
    JAGE_CHECK(upper > 20 && lower > 20 && between == 0);
    // built again it is the same ground, and the stretches beside it do not know of the drop
    JAGE_CHECK(carved(g, curve, c) == g);
    sp::SplineCorridor plain = c;
    plain.drops.clear();
    const sp::HeightGrid p = carved(ground, curve, plain);
    JAGE_CHECK(p.height(std::size_t{128} * 257 + 60) == g.height(std::size_t{128} * 257 + 60) && p.height(std::size_t{128} * 257 + 200) == g.height(std::size_t{128} * 257 + 200));
}

// A smooth curve bulges above an edge and below a foot; water does neither, and the bed under it follows the water.
JAGE_TEST(steep, the_line_is_level_to_the_edge_and_from_the_foot) {
    const Vec3d pts[] = {{10, 40, 64}, {24, 40, 64}, {38, 40, 64}, {44, 37.5, 64}, {47, 32.3, 64}, {50, 27.1, 64}, {53, 21.9, 64}, {59, 20, 64}, {73, 20, 64}, {87, 20, 64}};
    const sp::Curve curve = sp::Curve::build(pts, false, 0.5, 32);
    const sp::LevelLine line = sp::LevelLine::of(curve);
    JAGE_CHECK(line.steep().size() == 1);
    if (line.steep().size() != 1) return;
    const sp::SteepStretch& s = line.steep()[0];
    double highest = -1e9, lowest = 1e9, before = 1e9, off = 0;
    bool climbs = false;
    for (double at = 0; at <= curve.length(); at += 0.1) {
        const double y = curve.evaluate(at).position.y, h = line.height(at, y);
        highest = std::max(highest, y);
        lowest = std::min(lowest, y);
        climbs = climbs || h > before + 0.005;
        before = h;
        if (at < s.lip - 5) off = std::max(off, std::fabs(h - 40));
        if (at > s.foot + 5) off = std::max(off, std::fabs(h - 20));
    }
    std::printf("    curve from %.2f to %.2f m, edge at %.2f m of %.2f, foot at %.2f, line off its levels by %.4f m\n", highest, lowest, s.lip, curve.length(), s.foot, off);
    JAGE_CHECK(!climbs && highest > 40.05 && lowest < 19.95 && off < 0.02 && !s.wall && std::fabs(s.top - 40) < 0.5 && std::fabs(s.bottom - 20) < 0.5);
    // the bed keeps its depth under the level line
    const sp::HeightGrid ground = level_ground(257, 0.5, 45);
    sp::SplineCorridor c;
    c.width = 6; c.shoulder = 6; c.mode = sp::CorridorMode::Carve; c.depth = 1; c.step = 1;
    const sp::HeightGrid g = carved(ground, curve, c);
    double bed = 0;
    for (std::uint32_t x = 30; x < 74; ++x) bed = std::max(bed, std::fabs(g.height(std::size_t{128} * 257 + x) - 39));
    for (std::uint32_t x = 124; x < 170; ++x) bed = std::max(bed, std::fabs(g.height(std::size_t{128} * 257 + x) - 19));
    std::printf("    bed off its levels by %.4f m\n", bed);
    JAGE_CHECK(bed < 0.03);
}

JAGE_TEST(steep, a_curve_without_a_steep_drop_keeps_its_heights) {
    const Vec3d pts[] = {{10, 24, 64}, {50, 14, 70}, {80, 16, 58}, {118, 7, 64}};
    const sp::Curve curve = sp::Curve::build(pts, false, 0.5, 32);
    const sp::LevelLine line = sp::LevelLine::of(curve);
    JAGE_CHECK(line.empty() && line.height(20, 1.2345) == 1.2345);
    // a closed curve has no edge water could leave for good
    const Vec3d ring[] = {{0, 0, 0}, {20, 0, 0}, {21, 15, 0}, {21, 15, 20}, {0, 0, 20}};
    JAGE_CHECK(sp::LevelLine::of(sp::Curve::build(ring, true, 0.5, 32)).empty());
}

// Acceptance: with no width of its own the bed lies under the river's: its banks reach the curve's height where the sweep's edge is.
JAGE_TEST(corridor, a_bed_without_a_width_takes_the_rivers_width_at_the_curves_height) {
    const Vec3d pts[] = {{10, 20, 64}, {60, 20, 64}, {110, 20, 64}};
    const sp::Curve curve = sp::Curve::build(pts, false, 0.5, 32);
    const sp::HeightGrid ground = level_ground(1025, 0.125, 30);
    sp::SplineSweep river;
    river.widths.push_back(8); river.widths.push_back(16); river.widths.push_back(8);
    sp::SplineCorridor c;
    c.width = 0; c.shoulder = 10; c.mode = sp::CorridorMode::Carve; c.depth = 1.5f; c.step = 1;
    const sp::HeightGrid g = carved(ground, curve, c, &river);
    for (const auto& [x, wide] : {std::pair{60.0, 16.0}, std::pair{35.0, 12.0}}) {
        const std::size_t col = static_cast<std::size_t>(std::llround(x * 8));
        std::size_t under = 0;
        for (std::size_t z = 0; z < 1025; ++z) under += g.height(z * 1025 + col) < 20 ? 1u : 0u;
        const double metres = static_cast<double>(under) * 0.125;
        std::printf("    at x %.0f the river is %.1f m wide, the ground below its surface %.3f m\n", x, wide, metres);
        JAGE_CHECK(std::fabs(metres - wide) < 0.4);
        JAGE_CHECK(std::fabs(g.height(std::size_t{512} * 1025 + col) - 18.5) < 1e-4);
    }
    const auto refused = sp::validate_corridor(sp::corridor_centreline(curve, c), {}, c);
    JAGE_CHECK(std::any_of(refused.begin(), refused.end(), [](const sp::Validation& v) { return v.code == "width-not-positive"; }));
    c.width = 4;  // its own number again
    JAGE_CHECK(sp::corridor_centreline(curve, c, &river)[5].section.width == 4);
}

// Acceptance: no hard edge and no ruler line: the slope across the bank changes in small steps, and the bed's edge wanders.
JAGE_TEST(corridor, softness_rounds_the_edges_and_noise_moves_them_by_place) {
    const Vec3d pts[] = {{10, 20, 64}, {60, 20, 64}, {110, 20, 64}};
    const sp::Curve curve = sp::Curve::build(pts, false, 0.5, 32);
    const sp::HeightGrid ground = level_ground(513, 0.25, 21);
    sp::SplineCorridor c;
    c.width = 8; c.shoulder = 10; c.mode = sp::CorridorMode::Carve; c.depth = 2; c.step = 1; c.side_slope = 0.8f;
    // the sharpest kink of the section at x = 60 and where its bed ends
    const auto kink = [](const sp::HeightGrid& g) { double most = 0; for (std::size_t z = 257; z < 320; ++z) most = std::max(most, std::fabs(g.height((z + 1) * 513 + 240) - 2 * g.height(z * 513 + 240) + g.height((z - 1) * 513 + 240))); return most; };
    const auto edge = [](const sp::HeightGrid& g, std::size_t x) { std::size_t z = 256; while (z < 400 && g.height(z * 513 + x) < 18.2) ++z; return (static_cast<double>(z) - 256) * 0.25; };
    const sp::HeightGrid hard = carved(ground, curve, c);
    sp::SplineCorridor s = c;
    s.softness = 2;
    const sp::HeightGrid soft = carved(ground, curve, s);
    std::printf("    sharpest kink %.3f m hard, %.3f m soft\n", kink(hard), kink(soft));
    JAGE_CHECK(kink(soft) < 0.4 * kink(hard) && std::fabs(soft.height(std::size_t{256} * 513 + 240) - 18) < 1e-4);
    s.noise = 1.5f;
    const sp::HeightGrid wild = carved(ground, curve, s);
    double low = 1e9, high = 0, step = 0;
    for (std::size_t x = 80; x < 400; ++x) { const double e = edge(wild, x); low = std::min(low, e); high = std::max(high, e); step = std::max(step, std::fabs(edge(wild, x + 1) - e)); }
    std::printf("    the bed's edge wanders between %.2f and %.2f m from the curve, %.2f m at most between two samples\n", low, high, step);
    JAGE_CHECK(high - low > 1 && high - low < 2 * 1.5 + 0.5 && step <= 0.75 && kink(wild) < 0.8 * kink(hard));
    // by place: part of the ground built alone is the same ground
    sp::HeightGrid part = level_ground(513, 0.25, 21);
    part.origin_x = 40; part.width = 65; part.f32.resize(std::size_t{65} * 513);
    const sp::HeightGrid alone = carved(part, curve, s);
    std::size_t other = 0;
    for (std::size_t z = 0; z < 513; ++z) for (std::size_t x = 0; x < 65; ++x) other += alone.f32[z * 65 + x] != wild.f32[z * 513 + 160 + x] ? 1u : 0u;
    JAGE_CHECK(other == 0);
    // under a river's own width the ground at the sheet's edge is never below the water
    sp::SplineSweep river;
    river.widths.push_back(12); river.widths.push_back(12); river.widths.push_back(12);
    s.width = 0;
    const sp::HeightGrid wet = carved(ground, curve, s, &river);
    for (std::size_t x = 80; x < 400; ++x) JAGE_CHECK(wet.height(std::size_t{256 + 24} * 513 + x) > 20 - 0.05);
    s.noise = -1;
    JAGE_CHECK(!sp::validate_corridor_points(3, s, &river).empty());
}

// Bug: under a river with gentle banks the bed shrank to a slot narrower than a ground sample, so a swamp stream was a row of pits
JAGE_TEST(corridor, a_river_with_gentle_banks_keeps_a_wide_bed_without_pits) {
    const Vec3d pts[] = {{20, 20, 20}, {60, 20, 89.282}, {80, 20, 123.923}};  // across the grid's rows and columns
    const sp::Curve curve = sp::Curve::build(pts, false, 0.5, 32);
    const sp::HeightGrid ground = level_ground(289, 0.5, 21);
    sp::SplineSweep river;
    sp::SplineCorridor c;
    c.width = 0; c.shoulder = 9; c.side_slope = 0.12f; c.depth = 0.7f; c.mode = sp::CorridorMode::Carve; c.step = 1; c.softness = 3; c.noise = 1.8f; c.noise_scale = 11;
    for (int i = 0; i < 3; ++i) { river.widths.push_back(3.4f); c.bowls.push_back(0.85f); c.leans.push_back(0.7f); }
    const sp::HeightGrid g = carved(ground, curve, c, &river);
    const auto at = [&](double x, double z) {
        const std::size_t i = static_cast<std::size_t>(x * 2), k = static_cast<std::size_t>(z * 2);
        const double u = x * 2 - static_cast<double>(i), v = z * 2 - static_cast<double>(k);
        const auto h = [&](std::size_t a, std::size_t b) { return g.height(b * 289 + a); };
        return (h(i, k) * (1 - u) + h(i + 1, k) * u) * (1 - v) + (h(i, k + 1) * (1 - u) + h(i + 1, k + 1) * u) * v;
    };
    double before = 0, change = 0, shallowest = -1, driest = 1;
    for (int s = 0; s <= 200; ++s) {
        const double x = 30 + 0.125 * s, z = 37.3205 + 0.2165064 * s;  // a quarter of a metre a step
        double deepest = 0;
        int wet = 0;
        for (int o = -20; o <= 20; ++o) {
            const double h = at(x - 0.8660254 * o * 0.085, z + 0.5 * o * 0.085) - 20;
            deepest = std::min(deepest, h);
            wet += h < -0.05 ? 1 : 0;
        }
        if (s > 0) change = std::max(change, std::fabs(deepest - before));
        before = deepest;
        shallowest = std::max(shallowest, deepest);
        driest = std::min(driest, wet / 41.0);
    }
    std::printf("    the deepest line is at least %.2f m under the water and changes by %.2f m at most in 0.25 m; %.0f %% of the sheet at least has 5 cm of water\n", -shallowest, change, driest * 100);
    JAGE_CHECK(shallowest < -0.5 && change < 0.1 && driest > 0.6);
}

// Acceptance: a river ends on the wetted edge of the river, lake or sea it flows into, at that water's height.
JAGE_TEST(corridor, a_mouth_lies_on_the_receivers_edge_at_its_height) {
    const Vec3d main_points[] = {{60, 9, 0}, {60, 8, 60}, {60, 7, 120}};
    const sp::Curve big = sp::Curve::build(main_points, false, 0.5, 32);
    sp::SplineSweep wide;
    for (int i = 0; i < 3; ++i) wide.widths.push_back(12);
    std::string error;
    sp::MouthEnd m;
    // square on, from the left and from the right
    for (const double side : {-1.0, 1.0}) {
        const Vec3d side_points[] = {{60 + side * 50, 12, 60}, {60 + side * 25, 10, 60}, {60 + side * 3, 11, 60}};
        const sp::Curve small = sp::Curve::build(side_points, false, 0.5, 32);
        JAGE_CHECK(sp::river_mouth(small, 4, big, wide, m, error));
        JAGE_CHECK(std::fabs(m.end.x - (60 + side * 6)) < 1e-6 && std::fabs(m.end.z - 60) < 1e-3 && std::fabs(m.level - 8) < 1e-3 && m.end.y == m.level);
        JAGE_CHECK(m.downstream.x * side < -0.99 && std::fabs(std::fabs(m.left.z - m.right.z) - 4) < 1e-3);
        // left and right are seen looking downstream: the river from the left comes along +x, its right bank is at +z
        JAGE_CHECK((m.right.z - m.left.z) * side < 0 && (m.edge_right.z - m.edge_left.z) * side < 0);
        // ended there it ends there again
        sp::MouthEnd again;
        JAGE_CHECK(sp::river_mouth(sp::with_end(small, m.end), 4, big, wide, again, error) && std::fabs(again.end.x - m.end.x) < 1e-6 && std::fabs(again.end.z - m.end.z) < 1e-4);
    }
    // oblique: the bank lines meet the edge farther apart than the river is wide, on the edge
    const Vec3d oblique_points[] = {{0, 12, 0}, {24, 11, 24}, {50, 10, 50}};
    const sp::Curve oblique = sp::Curve::build(oblique_points, false, 0.5, 32);
    JAGE_CHECK(sp::river_mouth(oblique, 4, big, wide, m, error));
    const double span = std::fabs(m.edge_right.z - m.edge_left.z);
    std::printf("    an oblique river of 4 m opens %.2f m of the edge\n", span);
    JAGE_CHECK(span > 5 && span < 8 && std::fabs(m.edge_left.x - 54) < 1e-6 && std::fabs(m.edge_right.x - 54) < 1e-6);
    // a lake's sheet: the way in, and from outside the nearest place of its edge
    const Vec3d sheet[4] = {{40, 5, -20}, {90, 5, -20}, {90, 5, 90}, {40, 5, 90}};
    JAGE_CHECK(sp::lake_mouth(oblique, 4, sheet, m, error) && std::fabs(m.end.x - 40) < 1e-9 && std::fabs(m.end.z - 40) < 1e-9 && m.level == 5);
    const Vec3d short_points[] = {{0, 7, 30}, {20, 6, 30}, {36, 6, 30}};
    const sp::Curve stops = sp::Curve::build(short_points, false, 0.5, 32);
    JAGE_CHECK(sp::lake_mouth(stops, 4, sheet, m, error) && std::fabs(m.end.x - 40) < 1e-9 && std::fabs(m.end.z - 30) < 1e-9 && std::fabs(std::fabs(m.edge_left.z - m.edge_right.z) - 4) < 1e-6);
    const Vec3d deep_points[] = {{0, 7, 30}, {50, 6, 30}, {60, 6, 30}};
    JAGE_CHECK(!sp::lake_mouth(sp::Curve::build(deep_points, false, 0.5, 32), 4, sheet, m, error) && error.find("beyond its edge") != std::string::npos);
    JAGE_CHECK(sp::sea_mouth(oblique, 6, 2, m, error) && m.end.x == 50 && m.end.y == 2 && m.level == 2);
}

// The search for the nearest place of a river skips what cannot be nearer, and finds what looking at every metre finds.
JAGE_TEST(corridor, the_nearest_place_of_a_winding_river_is_the_one_every_metre_gives) {
    std::vector<Vec3d> points;
    for (int i = 0; i < 40; ++i) points.push_back({i * 30.0, 5.0 - i * 0.1, i % 4 == 1 ? 60.0 : i % 4 == 3 ? -60.0 : 0.0});
    const sp::Curve river = sp::Curve::build(points, false, 0.5, 32);
    const auto apart = [&](double d, double x, double z) { const Vec3d p = river.evaluate(d).position; return std::sqrt((p.x - x) * (p.x - x) + (p.z - z) * (p.z - z)); };
    for (int k = 0; k < 60; ++k) {
        const double x = k * 21.0 - 20, z = (k * 37) % 160 - 80.0, found = sp::nearest_distance(river, x, z);
        double least = 1e300;
        for (double d = 0; d <= river.length(); d += 0.5) least = std::min(least, apart(d, x, z));
        JAGE_CHECK(apart(found, x, z) < least + 1e-6);
    }
}

// Acceptance: two abutting tiles agree on their shared edge byte for byte, whatever the order, and match one big grid.
JAGE_TEST(corridor, abutting_tiles_agree_on_their_shared_edge) {
    const Vec3d pts[] = {{10, 14, 20}, {50, 16, 40}, {90, 15, 30}, {120, 18, 50}};
    const sp::Curve curve = sp::Curve::build(pts, false, 0.5, 32);
    const sp::SplineCorridor c = road_corridor();
    const std::vector<sp::CorridorSample> centre = sp::corridor_centreline(curve, c);
    // two 65 x 65 tiles of 1 m samples share the column at x = 64; the second's origin is a hair off, as a computed world position can be
    const sp::HeightGrid a = noisy_grid(65, 0, 0, 1), b = noisy_grid(65, 64 + 1e-9, 0, 1);
    sp::HeightGrid big = noisy_grid(129, 0, 0, 1);
    const sp::HeightGrid tiles[] = {a, b};
    const sp::CorridorEdit ab = sp::apply_corridor(tiles, centre, c);
    const sp::HeightGrid swapped[] = {b, a};
    const sp::CorridorEdit ba = sp::apply_corridor(swapped, centre, c);
    const sp::CorridorEdit one = sp::apply_corridor(std::span<const sp::HeightGrid>(&big, 1), centre, c);
    std::uint32_t crossed = 0;
    for (std::uint32_t z = 0; z < 65; ++z) {
        JAGE_CHECK(ab.grids[0].u16[z * 65 + 64] == ab.grids[1].u16[z * 65]);
        JAGE_CHECK(ba.grids[0].u16[z * 65] == ba.grids[1].u16[z * 65 + 64]);
        JAGE_CHECK(ab.grids[0].u16[z * 65 + 64] == one.grids[0].u16[z * 129 + 64]);
        crossed += ab.grids[0].u16[z * 65 + 64] != a.u16[z * 65 + 64] ? 1u : 0u;
    }
    JAGE_CHECK(crossed > 3);  // the road crosses the seam
    for (std::uint32_t z = 0; z < 65; ++z)
        for (std::uint32_t x = 0; x < 65; ++x) {
            JAGE_CHECK(ab.grids[0].u16[z * 65 + x] == one.grids[0].u16[z * 129 + x]);
            JAGE_CHECK(ab.grids[1].u16[z * 65 + x] == one.grids[0].u16[z * 129 + 64 + x]);
        }
    const sp::CorridorEdit again = sp::apply_corridor(ab.grids, centre, c);
    JAGE_CHECK(again.grids[0] == ab.grids[0] && again.grids[1] == ab.grids[1]);
    // the rectangles cover every sample that changed, the reconciled edge included
    for (std::size_t g = 0; g < 2; ++g) {
        const sp::GridRect& r = ab.dirty[g];
        const sp::HeightGrid& in = tiles[g];
        for (std::uint32_t z = 0; z < 65; ++z)
            for (std::uint32_t x = 0; x < 65; ++x)
                if (in.u16[z * 65 + x] != ab.grids[g].u16[z * 65 + x]) JAGE_CHECK(static_cast<std::int32_t>(x) >= r.x0 && static_cast<std::int32_t>(x) <= r.x1 && static_cast<std::int32_t>(z) >= r.z0 && static_cast<std::int32_t>(z) <= r.z1);
    }
}

namespace {

struct Run {
    jage::ecs::World world;
    jage::ecs::Entity spline, follower;
};

void build_run(Run& r, sp::LoopMode loop, float speed, bool orient) {
    sp::link_spline_components();
    r.spline = r.world.create<jage::scene::Transform, sp::Spline>();
    sp::Spline& s = *r.world.get<sp::Spline>(r.spline);
    // the curve is named: clang 18 does not extend a temporary's lifetime through a range-for initialiser (P2718)
    const sp::Curve road = road_s();
    for (const Vec3d& p : road.points()) s.points.push_back({static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)});
    r.follower = r.world.create<jage::scene::Transform, sp::SplineFollower>();
    sp::SplineFollower& f = *r.world.get<sp::SplineFollower>(r.follower);
    f.spline.id = r.spline.id();
    f.speed = speed;
    f.loop = loop;
    f.orient = orient;
}

}  // namespace

// Acceptance: a follower rides its curve deterministically: the same bits from two runs, the loop modes as named, the facing from detmath.
JAGE_TEST(follower, rides_the_curve_deterministically_in_every_loop_mode) {
    auto run = [](sp::LoopMode loop, float speed, std::uint32_t steps, jage::scene::Transform& tr, sp::SplineFollower& f) {
        Run r;
        build_run(r, loop, speed, true);
        jage::sim::Simulation s(r.world, 60);
        JAGE_CHECK(s.run(steps) == steps);
        tr = *r.world.get_read<jage::scene::Transform>(r.follower);
        f = *r.world.get_read<sp::SplineFollower>(r.follower);
        sp::release(r.world);
    };
    jage::scene::Transform a, b;
    sp::SplineFollower fa, fb;
    run(sp::LoopMode::Loop, 9, 600, a, fa);
    run(sp::LoopMode::Loop, 9, 600, b, fb);
    JAGE_CHECK(std::memcmp(&a, &b, sizeof a) == 0 && fa.distance == fb.distance);
    const sp::Curve s = road_s();
    JAGE_CHECK(std::fabs(fa.distance - std::fmod(9.0 * 10, s.length())) < 1e-6);  // 600 steps of 1/60 s at 9 m/s, wrapped
    const Vec3d at = s.evaluate(fa.distance).position;
    JAGE_CHECK(std::fabs(static_cast<double>(a.position.x) - at.x) < 1e-4 && std::fabs(static_cast<double>(a.position.z) - at.z) < 1e-4);
    // facing: -z along the tangent, so the rotated -z is the tangent
    const Vec3d t = s.evaluate(fa.distance).tangent;
    const double qx = static_cast<double>(a.rotation.x), qy = static_cast<double>(a.rotation.y), qz = static_cast<double>(a.rotation.z), qw = static_cast<double>(a.rotation.w);
    const Vec3d forward = d::normalize(Vec3d{-2 * (qx * qz + qw * qy), -2 * (qy * qz - qw * qx), -(1 - 2 * (qx * qx + qy * qy))});
    JAGE_CHECK(d::dot(forward, t) > 0.999);
    jage::scene::Transform end;
    sp::SplineFollower fe;
    run(sp::LoopMode::Clamp, 50, 600, end, fe);
    JAGE_CHECK(fe.distance == s.length());
    run(sp::LoopMode::PingPong, 30, 600, end, fe);
    const sp::Advance ping = sp::advance_follower(s.length() - 1, true, 4, sp::LoopMode::PingPong, s.length(), false);
    JAGE_CHECK(!ping.forward && ping.arrived_end && std::fabs(ping.distance - (s.length() - 3)) < 1e-9);
    JAGE_CHECK(fe.distance >= 0 && fe.distance <= s.length());
}

// Acceptance: the components round-trip through the schema's JSON with their buffers, past the inline capacity, and the validations name what is wrong.
// A ground patch lies across its curve: as wide as it says or as the corridor's bed, its length in metres, close cuts in a bend.
JAGE_TEST(corridor, a_ground_patch_follows_its_curve_and_takes_the_beds_width) {
    const Vec3d line[] = {{0, 2, 0}, {10, 2, 0}, {20, 2, 0}};
    const sp::Curve straight = sp::Curve::build(line, false, 0.5, 32);
    sp::GroundPatch patch;
    patch.width = 3;
    bool closed = true;
    // a slip of the hand in the Inspector asks for no ten kilometres of ground
    int bounded = 0;
    if (const jage::schema::Type* t = jage::schema::find_type("GroundPatch")) for (const auto& f : t->fields) bounded += (f.name == "width" || f.name == "length") && f.has_min && f.min == 0.0 && f.has_max && f.max == 512.0 ? 1 : 0;
    JAGE_CHECK(bounded == 2);
    const std::vector<sp::PatchCut> cuts = sp::ground_patch_cuts(straight, patch, nullptr, nullptr, closed);
    JAGE_CHECK(!closed && cuts.size() == 41 && cuts.front().along == 0 && std::fabs(cuts.back().along - 20) < 1e-6);
    for (const sp::PatchCut& c : cuts) JAGE_CHECK(std::fabs(c.side.x) < 1e-6 && std::fabs(std::fabs(c.side.z) - 1.5) < 1e-6 && std::fabs(c.middle.x - c.along) < 1e-6);
    // the bed's width at its points, linear between them, and a window of the curve
    sp::SplineCorridor bed;
    bed.widths.push_back(2); bed.widths.push_back(4); bed.widths.push_back(2);
    patch.width = 0; patch.start = 5; patch.end = 15;
    const std::vector<sp::PatchCut> window = sp::ground_patch_cuts(straight, patch, &bed, nullptr, closed);
    const auto half = [&](std::size_t k) { return std::fabs(window[k].side.z); };
    JAGE_CHECK(window.size() == 21 && std::fabs(window.front().middle.x - 5) < 1e-6 && window.front().along == 0);
    if (window.size() != 21) return;
    std::printf("    half as wide as %.3f, %.3f and %.3f m at 5, 10 and 15 m\n", half(0), half(10), half(20));
    JAGE_CHECK(std::fabs(half(0) - 1.5) < 0.05 && std::fabs(half(10) - 2) < 0.05 && std::fabs(half(20) - 1.5) < 0.05);
    const Vec3d corner[] = {{0, 0, 0}, {4, 0, 0}, {5, 0, 1}, {5, 0, 5}};
    patch = {};
    patch.width = 2;
    const std::vector<sp::PatchCut> bent = sp::ground_patch_cuts(sp::Curve::build(corner, false, 0.1, 32), patch, nullptr, nullptr, closed);
    double widest = 1;
    for (std::size_t k = 1; k < bent.size(); ++k) widest = std::min(widest, (bent[k].side.x * bent[k - 1].side.x + bent[k].side.z * bent[k - 1].side.z));
    std::printf("    %zu cuts around a corner, neighbours at most %.1f degrees apart\n", bent.size(), std::acos(std::min(widest, 1.0)) * 57.2957795);
    JAGE_CHECK(bent.size() > 20 && widest > 0.98);
}

JAGE_TEST(components, round_trip_through_json_and_validate_by_name) {
    sp::link_spline_components();
    const jage::schema::Type* type = jage::schema::find_type("Spline");
    JAGE_CHECK(type != nullptr && jage::schema::find_type("SplineSweep") != nullptr && jage::schema::find_type("SplineArray") != nullptr && jage::schema::find_type("SplineCorridor") != nullptr && jage::schema::find_type("SplineFollower") != nullptr);
    if (type == nullptr) return;
    // a client's chunk keeps them; a corridor comes along beside a river or a ground patch alone, so its type is not marked
    for (const char* name : {"Spline", "SplineSweep", "SplineArray"}) JAGE_CHECK(jage::schema::find_type(name)->client_chunk);
    JAGE_CHECK(!jage::schema::find_type("SplineCorridor")->client_chunk);
    sp::Spline s;
    for (int i = 0; i < 40; ++i) s.points.push_back({static_cast<float>(i), static_cast<float>(i % 3), static_cast<float>(i * 2)});
    s.closed = true;
    s.tension = 0.25f;
    const jage::core::json::Value json = jage::schema::to_json(*type, &s);
    sp::Spline back;
    std::vector<jage::schema::Issue> issues;
    JAGE_CHECK(jage::schema::from_json(*type, json, &back, issues) && issues.empty());
    JAGE_CHECK(back.points.size() == 40 && back.points[39].z == 78 && back.closed && back.tension == 0.25f && back.points.on_heap());
    // the validations
    sp::Spline two;
    two.points.push_back({0, 0, 0});
    sp::EntityComponents c;
    c.spline = &two;
    sp::SplineSweep sweep;
    sweep.colliders = sp::SweepColliders::Static;
    c.sweep = &sweep;
    std::vector<std::string> codes;
    for (const sp::Validation& v : sp::validate_components(c)) codes.push_back(v.code);
    JAGE_CHECK(std::find(codes.begin(), codes.end(), "spline-points") != codes.end() && std::find(codes.begin(), codes.end(), "spline-empty") != codes.end() && std::find(codes.begin(), codes.end(), "collider-missing") != codes.end());
}

// Acceptance: a sweep with Static colliders is the shape of the entity's Mesh collider, so a ray down onto the ribbon hits it.
JAGE_TEST(components, a_static_sweep_is_the_shape_of_its_mesh_collider) {
    sp::link_spline_components();
    jage::physics::link_physics_components();
    jage::ecs::World w;
    const jage::ecs::Entity e = w.create<jage::scene::Transform, sp::Spline, sp::SplineSweep, jage::physics::Collider>();
    sp::Spline& s = *w.get<sp::Spline>(e);
    const sp::Curve line = straight(40);
    for (const Vec3d& p : line.points()) s.points.push_back({static_cast<float>(p.x), 2.0f, static_cast<float>(p.z)});
    sp::SplineSweep& sweep = *w.get<sp::SplineSweep>(e);
    sweep.colliders = sp::SweepColliders::Static;
    sweep.step = 2;
    w.get<jage::physics::Collider>(e)->shape = jage::physics::ShapeKind::Mesh;
    jage::sim::Simulation sim(w, 60);
    JAGE_CHECK(sim.run(2) == 2);
    jage::physics::Hit hit;
    JAGE_CHECK(jage::physics::raycast(w, {20, 10, 0}, {0, -1, 0}, 20, hit) && hit.entity == e && std::fabs(hit.distance - 8) < 1e-3f);
    JAGE_CHECK(sp::stats(w).collider_builds == 1);
    JAGE_CHECK(sim.run(3) == 3 && sp::stats(w).collider_builds == 1);  // nothing changed, nothing rebuilt
    sp::Spline& moved = *w.get<sp::Spline>(e);
    for (jage::schema::Vec3& p : moved.points) p.y = 5;
    JAGE_CHECK(sim.run(1) == 1 && sp::stats(w).collider_builds == 2);
    JAGE_CHECK(jage::physics::raycast(w, {20, 10, 0}, {0, -1, 0}, 20, hit) && std::fabs(hit.distance - 5) < 1e-3f);
    jage::physics::release(w);
    sp::release(w);
}

// Bug: update_colliders built the mesh collider of a sweep whose entity was disabled.
JAGE_TEST(components, a_disabled_sweep_builds_no_collider_until_it_is_enabled_again) {
    sp::link_spline_components();
    jage::physics::link_physics_components();
    jage::ecs::World w;
    const jage::ecs::Entity e = w.create<jage::scene::Transform, sp::Spline, sp::SplineSweep, jage::physics::Collider>();
    const sp::Curve road = straight(40);
    for (const Vec3d& p : road.points()) w.get<sp::Spline>(e)->points.push_back({static_cast<float>(p.x), 2.0f, static_cast<float>(p.z)});
    w.get<sp::SplineSweep>(e)->colliders = sp::SweepColliders::Static;
    w.get<sp::SplineSweep>(e)->step = 2;
    w.get<jage::physics::Collider>(e)->shape = jage::physics::ShapeKind::Mesh;
    w.set_enabled(e, false);
    jage::sim::Simulation sim(w, 60);
    JAGE_CHECK(sim.run(3) == 3 && sp::stats(w).collider_builds == 0);
    jage::physics::Hit hit;
    JAGE_CHECK(!jage::physics::raycast(w, {20, 10, 0}, {0, -1, 0}, 20, hit));
    w.set_enabled(e, true);
    JAGE_CHECK(sim.run(2) == 2 && sp::stats(w).collider_builds == 1);
    JAGE_CHECK(jage::physics::raycast(w, {20, 10, 0}, {0, -1, 0}, 20, hit) && hit.entity == e);
    jage::physics::release(w);
    sp::release(w);
}

// Bug: the spline tables were keyed by the world's address and never released with the world, so a world built there kept its collider hashes and built no collider.
JAGE_TEST(components, a_world_built_at_a_destroyed_worlds_address_starts_without_its_tables) {
    sp::link_spline_components();
    jage::physics::link_physics_components();
    auto ribbon = [](jage::ecs::World& w) {
        const jage::ecs::Entity e = w.create<jage::scene::Transform, sp::Spline, sp::SplineSweep, jage::physics::Collider>();
        const sp::Curve road = straight(40);
        for (const Vec3d& p : road.points()) w.get<sp::Spline>(e)->points.push_back({static_cast<float>(p.x), 2.0f, static_cast<float>(p.z)});
        w.get<sp::SplineSweep>(e)->colliders = sp::SweepColliders::Static;
        w.get<sp::SplineSweep>(e)->step = 2;
        w.get<jage::physics::Collider>(e)->shape = jage::physics::ShapeKind::Mesh;
        return e;
    };
    alignas(jage::ecs::World) unsigned char storage[sizeof(jage::ecs::World)];
    jage::ecs::World* first = new (storage) jage::ecs::World;
    (void)ribbon(*first);
    sp::update_colliders(*first);
    JAGE_CHECK(sp::stats(*first).collider_builds == 1);
    first->~World();
    jage::ecs::World* second = new (storage) jage::ecs::World;
    const jage::ecs::Entity again = ribbon(*second);
    JAGE_CHECK(sp::stats(*second).collider_builds == 0);
    sp::update_colliders(*second);
    jage::physics::step(*second, 1.0f / 60);
    jage::physics::Hit hit;
    JAGE_CHECK(sp::stats(*second).collider_builds == 1);
    JAGE_CHECK(jage::physics::raycast(*second, {20, 10, 0}, {0, -1, 0}, 20, hit) && hit.entity == again && std::fabs(hit.distance - 8) < 1e-3f);
    second->~World();
}

// The determinism pins: the frames and the sweep of the reference curves hash the same on every platform (the numbers CI holds Linux and Windows to).
JAGE_TEST(frames, the_reference_frames_and_sweep_hash_the_same_everywhere) {
    const std::uint64_t s = sp::frames_hash(sp::build_frames(sp::reference_s_curve(), 0.5));
    const std::uint64_t loop = sp::frames_hash(sp::build_frames(sp::reference_loop(), 0.5));
    sp::SweepParams p;
    (void)sp::profile_preset("road", p.profile, p.closed);
    const std::uint64_t sweep = sp::sweep_mesh(sp::reference_s_curve(), p).hash();
    const bool pinned = s == 0x697629fedc8eaab9ull && loop == 0x0f2fc41aa13117e7ull && sweep == 0xd104af6e35c9471dull;
    if (!pinned) std::printf("    pins: s %016llx loop %016llx sweep %016llx\n", static_cast<unsigned long long>(s), static_cast<unsigned long long>(loop), static_cast<unsigned long long>(sweep));
    JAGE_CHECK(pinned);
}
