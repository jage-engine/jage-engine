// water.fall, the waterfalls of a river's steep drops (manual 37, "Waterfalls"): where the water leaves, how it falls, what it lands in,
// what each setting changes, and the river without one.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

#include "jage/core/geo.hpp"
#include "jage/core/hash.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/test.hpp"
#include "jage/test/alloc.hpp"
#include "flow_asset.hpp"
#include "jage/water/dry.hpp"
#include "jage/water/fall.hpp"
#include "jage/water/river_current.hpp"
#include "jage/water/water.hpp"

namespace wa = jage::water;
namespace sp = jage::spline;
namespace e = jage::ecs;
using jage::scene::Transform;
using wa::Vec3;

namespace {
double wide(float v) { return static_cast<double>(v); }
// a river 6 m wide at 2 m/s through the points
e::Entity river(e::World& w, std::initializer_list<Vec3> points, float speed = 2) {
    wa::link_water_components();
    wa::link_fall_component();
    sp::link_spline_components();
    const e::Entity r = w.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
    sp::Spline& s = *w.get<sp::Spline>(r);
    s.points.clear();
    for (const Vec3 p : points) s.points.push_back(p);
    sp::SplineSweep& sweep = *w.get<sp::SplineSweep>(r);
    sweep.profile.clear();
    sweep.profile.push_back(jage::schema::Vec2{-3, 0});
    sweep.profile.push_back(jage::schema::Vec2{3, 0});
    w.get<wa::Water>(r)->kind = wa::WaterKind::River;
    w.get<wa::Water>(r)->flow_speed = speed;
    return r;
}
// along +z, 20 m high until z 40, over a cliff in a metre, on at 0 m
e::Entity cliff(e::World& w, float speed = 2) { return river(w, {{0, 20, 0}, {0, 20, 20}, {0, 20, 40}, {0, 0, 41}, {0, 0, 61}, {0, 0, 81}}, speed); }
e::Entity lake(e::World& w, Vec3 middle, Vec3 size) {
    const e::Entity l = w.create<Transform, wa::Water>();
    w.get<Transform>(l)->position = middle;
    w.get<wa::Water>(l)->size = size;
    return l;
}
void say(const char* name, const wa::Fall& f) {
    std::printf("%s: edge %.2f %.2f %.2f, landing %.2f %.2f %.2f, %.2f m in %.2f s, %.2f m/s over the edge, %.2f at the foot, %.3f m2/s, %zu steps\n", name, f.edge.x, f.edge.y, f.edge.z, f.landing.x, f.landing.y, f.landing.z,
                f.height, f.seconds, f.launch, f.impact, f.discharge, f.path.size());
}
}  // namespace

JAGE_TEST(fall, a_river_without_a_steep_drop_has_none) {
    e::World w;
    const e::Entity flat = river(w, {{0, 5, 0}, {0, 5, 40}, {40, 5, 80}});
    // half as steep as it is long, and a step of 30 cm
    const e::Entity slope = river(w, {{100, 20, 0}, {100, 10, 20}, {100, 0, 40}});
    const e::Entity step = river(w, {{200, 0.3f, 0}, {200, 0.3f, 20}, {200, 0, 20.2f}, {200, 0, 40}});
    const e::Entity off = cliff(w);
    w.add(off, e::type_id<wa::WaterFall>());
    w.get<wa::WaterFall>(off)->falls = false;
    for (const e::Entity r : {flat, slope, step, off}) JAGE_CHECK(wa::falls_of(w, r) == nullptr);
    JAGE_CHECK(wa::falls_of(w, lake(w, {300, 0, 0}, {10, 2, 10})) == nullptr);
    wa::FallPlace place;
    JAGE_CHECK(!wa::fall_place(w, flat, {0, 0, 0}, place));
    // the ribbon stays in one piece over the drop that is switched off
    wa::SurfaceSample s;
    JAGE_CHECK(wa::sample_water(w, {0, 10, 40.5f}, 30, 30, s));
    w.get<wa::WaterFall>(off)->falls = true;
    JAGE_CHECK(wa::falls_of(w, off) != nullptr);
    sp::release(w);
}

JAGE_TEST(fall, a_listener_finds_a_distant_landing_without_collecting_the_rivers_again) {
    e::World w;
    const auto river = cliff(w);
    wa::FallPlace near, far;
    JAGE_CHECK(wa::fall_place(w, river, {0, 0, 50}, near));
    jage::test_alloc::start();
    const bool heard = wa::fall_place(w, river, {0, 0, -10000}, far);
    const auto allocations = jage::test_alloc::stop();
    JAGE_CHECK(heard && far.position.y == near.position.y && far.loudness == near.loudness);
    JAGE_CHECK(!jage::test_alloc::counts() || allocations.thread_count == 0);
    w.set_enabled(river, false);
    JAGE_CHECK(!wa::fall_place(w, river, {0, 0, 50}, near));
    sp::release(w);
}

JAGE_TEST(fall, water_over_a_cliff_falls_as_thrown_water_does) {
    e::World w;
    const e::Entity r = cliff(w);
    lake(w, {0, 0, 55}, {40, 4, 40});  // its surface at 2 m, from z 35 on
    const std::shared_ptr<const wa::RiverFalls> all = wa::falls_of(w, r);
    JAGE_CHECK(all != nullptr && all->falls.size() == 1);
    if (all == nullptr || all->falls.empty()) return;
    const wa::Fall& f = all->falls[0];
    say("into a lake", f);
    JAGE_CHECK(f.pool == wa::FallPool::Lake && std::fabs(f.landing.y - 2) < 1e-6 && std::fabs(f.edge.y - 20) < 0.05 && std::fabs(f.edge.z - 40) < 0.6);
    JAGE_CHECK(std::fabs(f.launch - 2) < 1e-6 && std::fabs(f.width - 6) < 1e-6 && f.along.z > 0.999);
    // without the air's drag 18 m take 1.92 s and end at 18.8 m/s: the drag costs a little of both
    const double fall = std::sqrt(2 * f.height / 9.81);
    JAGE_CHECK(f.seconds > fall && f.seconds < 1.2 * fall && f.impact < std::sqrt(4 + 2 * 9.81 * f.height) && f.impact > 0.75 * std::sqrt(2 * 9.81 * f.height));
    // it lands where its own speed carries it
    JAGE_CHECK(f.landing.z - f.edge.z > 0.8 * f.launch * f.seconds && f.landing.z - f.edge.z < f.launch * f.seconds + 0.6);
    for (std::size_t k = 1; k < f.path.size(); ++k) JAGE_CHECK(f.path[k].position.y <= f.path[k - 1].position.y + 1e-9 && f.path[k].seconds > f.path[k - 1].seconds);
    // twice as fast a river throws it twice as far
    w.get<wa::Water>(r)->flow_speed = 4;
    const std::shared_ptr<const wa::RiverFalls> fast = wa::falls_of(w, r);
    JAGE_CHECK(fast != nullptr && fast->falls.size() == 1 && fast->falls[0].landing.z - fast->falls[0].edge.z > 1.7 * (f.landing.z - f.edge.z) && fast->ribbon != all->ribbon);
    sp::release(w);
}

// 28 m of water, three tenths of a metre thick at 1.5 m/s: as long and as fast as gravity says, 3.6 m out, and as thin at the foot as its
// speed makes it.
JAGE_TEST(fall, a_high_fall_takes_the_time_gravity_does) {
    e::World w;
    const e::Entity r = river(w, {{0, 30, 0}, {0, 30, 20}, {0, 30, 40}, {0, 0, 41}, {0, 0, 61}, {0, 0, 81}}, 1.5f);
    w.get<wa::Water>(r)->depth = 1.2f;
    lake(w, {0, 0, 55}, {40, 4, 40});  // its surface at 2 m
    const std::shared_ptr<const wa::RiverFalls> all = wa::falls_of(w, r);
    JAGE_CHECK(all != nullptr && all->falls.size() == 1);
    if (all == nullptr || all->falls.empty()) return;
    const wa::Fall& f = all->falls[0];
    say("28 m", f);
    const double free = std::sqrt(2 * f.height / 9.81), speed = std::sqrt(2.25 + 2 * 9.81 * f.height), out = f.landing.z - f.edge.z;
    std::printf("    gravity alone %.2f s and %.2f m/s; %.2f m out; %.1f cm thick at the edge, %.1f cm at the foot, apart below %.1f cm\n", free, speed, out, 100 * f.discharge / f.launch, 100 * f.discharge / f.impact, 100 * f.breaks);
    JAGE_CHECK(std::fabs(f.height - 28) < 0.1 && std::fabs(f.discharge - 0.45) < 1e-6);
    JAGE_CHECK(f.seconds / free >= 1 && f.seconds / free < 1.06 && f.impact > 0.92 * speed && f.impact < speed);
    JAGE_CHECK(out > 3.2 && out < 3.9);
    JAGE_CHECK(f.breaks > 0.03 && f.breaks < 0.06);
    sp::release(w);
}


JAGE_TEST(fall, the_river_ends_at_the_edge_and_goes_on_from_the_foot) {
    e::World w;
    const e::Entity r = cliff(w);
    const std::shared_ptr<const wa::RiverFalls> all = wa::falls_of(w, r);
    JAGE_CHECK(all != nullptr && all->falls.size() == 1);
    if (all == nullptr || all->falls.empty()) return;
    const wa::Fall& f = all->falls[0];
    say("into its own river", f);
    JAGE_CHECK(f.pool == wa::FallPool::River && f.pool_body == r && std::fabs(f.landing.y) < 0.1 && f.impact > 12);
    // water never climbs: level before the edge, level behind the foot
    double before = 1e9;
    for (const wa::RiverRing& ring : all->rings) {
        JAGE_CHECK(ring.frame.position.y <= before + 1e-9);
        before = ring.frame.position.y;
    }
    const std::vector<std::vector<sp::Frame>> stretches = wa::river_stretches(*all);
    JAGE_CHECK(stretches.size() == 2 && std::fabs(stretches[0].back().position.y - f.edge.y) < 1e-6 && std::fabs(stretches[1].front().position.y) < 0.1);
    wa::SurfaceSample s;
    JAGE_CHECK(wa::sample_water(w, {0, 19, 30}, 30, 30, s) && std::fabs(s.height - 20) < 0.01f && std::fabs(s.velocity.z - 2) < 0.05f);
    JAGE_CHECK(wa::sample_water(w, {0, 0, 60}, 30, 30, s) && std::fabs(s.height) < 0.01f);
    // nothing floats in the falling water
    JAGE_CHECK(!wa::sample_water(w, {0, 10, 40.5f}, 30, 30, s) || s.height < 1);
    sp::release(w);
}

JAGE_TEST(fall, water_stays_on_a_steep_face_and_runs_slower_there) {
    e::World w;
    // 60 degrees down for 20 m, from a rounded edge
    const e::Entity r = river(w, {{0, 20, 0}, {0, 20, 6}, {0, 20, 12}, {0, 20, 18}, {0, 17.5f, 22}, {0, 12.3f, 25}, {0, 7.1f, 28}, {0, 1.9f, 31}, {0, 0, 35}, {0, 0, 41}, {0, 0, 47}});
    const std::shared_ptr<const wa::RiverFalls> all = wa::falls_of(w, r);
    JAGE_CHECK(all != nullptr && all->falls.size() == 1);
    if (all == nullptr || all->falls.empty()) return;
    const wa::Fall& f = all->falls[0];
    say("down a face", f);
    double in_air = 0, fastest = 0;
    for (std::size_t k = 1; k < f.path.size(); ++k) {
        if (f.path[k].air) in_air += f.path[k].seconds - f.path[k - 1].seconds;
        const jage::core::Vec3d v = f.path[k].velocity;
        fastest = std::max(fastest, std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z));
    }
    std::printf("%.2f s of it in the air, at most %.1f m/s\n", in_air, fastest);
    JAGE_CHECK(in_air < 0.5 * f.seconds && fastest < 13 && fastest > 6 && f.along.z > 0.999 && f.landing.z > f.edge.z + 8);
    sp::release(w);
}

JAGE_TEST(fall, a_corridors_drop_is_a_fall_at_its_wall) {
    e::World w;
    const e::Entity r = river(w, {{0, 12, 0}, {0, 12, 20}, {0, 12, 40}, {0, 0, 60}, {0, 0, 80}, {0, 0, 100}});
    w.add(r, e::type_id<sp::SplineCorridor>());
    sp::SplineCorridor& c = *w.get<sp::SplineCorridor>(r);
    c.mode = sp::CorridorMode::Carve;
    for (const float d : {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f}) c.drops.push_back(d);
    const std::shared_ptr<const wa::RiverFalls> all = wa::falls_of(w, r);
    JAGE_CHECK(all != nullptr && all->falls.size() == 1);
    if (all == nullptr || all->falls.empty()) return;
    const wa::Fall& f = all->falls[0];
    say("over a drop", f);
    // the bed falls half way between the two points
    JAGE_CHECK(f.lip == f.foot && std::fabs(f.edge.z - 50) < 1.5 && std::fabs(f.height - 12) < 0.3 && f.landing.z > f.edge.z + 2);
    wa::SurfaceSample s;
    JAGE_CHECK(wa::sample_water(w, {0, 11, 45}, 30, 30, s) && std::fabs(s.height - 12) < 0.05f);
    JAGE_CHECK(wa::sample_water(w, {0, 0, 56}, 30, 30, s) && std::fabs(s.height) < 0.05f);
    sp::release(w);
}

JAGE_TEST(fall, two_drops_with_a_ledge_between_are_two_falls) {
    e::World w;
    const e::Entity r = river(w, {{0, 30, 0}, {0, 30, 20}, {0, 30, 40}, {0, 18, 41}, {0, 18, 61}, {0, 18, 81}, {0, 0, 82}, {0, 0, 102}, {0, 0, 122}});
    lake(w, {0, -1, 110}, {60, 2.4f, 60});  // its surface at 0.2 m, from z 80 on
    const std::shared_ptr<const wa::RiverFalls> all = wa::falls_of(w, r);
    JAGE_CHECK(all != nullptr && all->falls.size() == 2);
    if (all == nullptr || all->falls.size() < 2) return;
    for (const wa::Fall& f : all->falls) say("one of two", f);
    JAGE_CHECK(all->falls[0].pool == wa::FallPool::River && all->falls[1].pool == wa::FallPool::Lake && std::fabs(all->falls[0].landing.y - 18) < 0.1 && std::fabs(all->falls[1].landing.y - 0.2) < 1e-6);
    JAGE_CHECK(wa::river_stretches(*all).size() == 3);
    // the place of sound is the louder of the two as heard from beside each foot
    wa::FallPlace low, high;
    JAGE_CHECK(wa::fall_place(w, r, {4, 1, 84}, low) && low.position.y < 1 && wa::fall_place(w, r, {4, 19, 44}, high) && high.position.y > 17);
    sp::release(w);
}

JAGE_TEST(fall, each_point_sets_its_own_water_and_strands) {
    e::World w;
    const e::Entity r = cliff(w);
    const wa::Fall plain = wa::falls_of(w, r)->falls.at(0);
    w.add(r, e::type_id<wa::WaterFall>());
    JAGE_CHECK(wa::falls_of(w, r)->falls.at(0).discharge == plain.discharge && wa::falls_of(w, r)->falls.at(0).strands == 0.5);
    for (const float v : {1.0f, 1.0f, 3.0f, 3.0f, 1.0f, 1.0f}) w.get<wa::WaterFall>(r)->water.push_back(v);
    for (const float v : {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f}) w.get<wa::WaterFall>(r)->strands.push_back(v);
    const wa::Fall set = wa::falls_of(w, r)->falls.at(0);
    say("plain", plain);
    say("three times the water in threads", set);
    JAGE_CHECK(set.discharge > 2.9 * plain.discharge && set.strands > 0.95 && set.power > plain.power);
    // threads are finer, so the air holds them back more; the same water breaks up later as a closed sheet
    for (float& v : w.get<wa::WaterFall>(r)->water) v = 1;
    const wa::Fall threads = wa::falls_of(w, r)->falls.at(0);
    for (float& v : w.get<wa::WaterFall>(r)->strands) v = 0;
    const wa::Fall closed = wa::falls_of(w, r)->falls.at(0);
    JAGE_CHECK(threads.impact < plain.impact && threads.terminal < plain.terminal && closed.breaks < plain.breaks && plain.breaks < threads.breaks);
    for (float wa::WaterFall::* gain : {&wa::WaterFall::foam, &wa::WaterFall::spray, &wa::WaterFall::mist, &wa::WaterFall::wet}) w.get<wa::WaterFall>(r)->*gain = 0;
    const wa::Fall bare = wa::falls_of(w, r)->falls.at(0);
    JAGE_CHECK(plain.foam > 0.5 && plain.spray > 0.5 && plain.mist > 0.3 && plain.wet > 0.5 && bare.foam == 0 && bare.spray == 0 && bare.mist == 0 && bare.wet == 0);
    // a metre of drop foams, throws no spray and makes no mist
    const e::Entity low = river(w, {{100, 1, 0}, {100, 1, 20}, {100, 1, 39}, {100, 1, 40}, {100, 0, 40.5f}, {100, 0, 41.5f}, {100, 0, 60}, {100, 0, 80}});
    const std::shared_ptr<const wa::RiverFalls> small = wa::falls_of(w, low);
    JAGE_CHECK(small != nullptr && small->falls.size() == 1);
    if (small != nullptr && !small->falls.empty()) {
        say("a metre", small->falls[0]);
        JAGE_CHECK(small->falls[0].foam > 0 && small->falls[0].foam <= plain.foam && small->falls[0].spray < 0.8 * plain.spray && small->falls[0].mist == 0);
    }
    sp::release(w);
}

// Acceptance: in the air the water keeps the way it left the edge with. Under an overhang, and where the river turns at the foot, it
// lands ahead of the edge in the upright plane of that way and touches no rock on its way down.
JAGE_TEST(fall, water_in_the_air_keeps_the_edges_way_over_an_overhang_and_a_bend) {
    const auto flies_straight = [](const char* name, std::initializer_list<Vec3> points, Vec3 pool) {
        e::World w;
        const e::Entity r = river(w, points);
        (void)lake(w, pool, {80, 1, 80});
        const std::shared_ptr<const wa::RiverFalls> all = wa::falls_of(w, r);
        JAGE_CHECK(all != nullptr && all->falls.size() == 1);
        if (all == nullptr || all->falls.empty()) return;
        const wa::Fall& f = all->falls[0];
        say(name, f);
        const auto off = [&](const jage::core::Vec3d& p, const jage::core::Vec3d& axis) { return (p.x - f.edge.x) * axis.x + (p.y - f.edge.y) * axis.y + (p.z - f.edge.z) * axis.z; };
        JAGE_CHECK(f.pool == wa::FallPool::Lake && off(f.landing, f.along) > 2 && std::fabs(off(f.landing, f.across)) < 0.3);
        // gravity alone from 19.5 m takes 1.99 s; the air adds a little
        JAGE_CHECK(f.seconds > 1.9 && f.seconds < 2.3);
        bool left = false;
        for (std::size_t k = 0; k + 1 < f.path.size(); ++k) {
            left = left || f.path[k].air;
            if (!left) continue;
            JAGE_CHECK(f.path[k].air && std::fabs(off(f.path[k].position, f.across)) < 0.3 && off(f.path[k].position, f.along) > -0.05);
        }
        JAGE_CHECK(left);
    };
    // the rock goes back under the edge: the lower river runs the other way, 2 m behind it
    flies_straight("overhang", {{0, 20, 0}, {0, 20, 20}, {0, 20, 40}, {0, 0, 38}, {0, 0, 18}, {0, 0, -2}}, {0, 0, 40});
    // the river turns to its left at the foot
    flies_straight("bend", {{0, 20, 0}, {0, 20, 20}, {0, 20, 40}, {1, 0, 41}, {21, 0, 41}, {41, 0, 41}}, {0, 0, 40});
}

namespace {
// 10 m high until z 20, down 8 m within 5 m, on at 2 m
e::Entity chute(e::World& w) { return river(w, {{0, 10, 0}, {0, 10, 10}, {0, 10, 20}, {0, 2, 25}, {0, 2, 35}, {0, 2, 55}}); }
// The river's own bake along its curve, a section every 25 cm and no drop marked on its steep stretch; `step_at`: a marked step of 40 cm at that z.
bool bake(e::World& w, e::Entity r, float step_at = -1) {
    const sp::Curve* curve = sp::curve_of(w, r);
    if (curve == nullptr) return false;
    std::vector<wa::RiverSection> sections;
    float lower = 0;
    for (double d = 0; d <= curve->length(); d += 0.25) {
        const jage::core::Vec3d p = curve->evaluate(d).position;
        const float x = static_cast<float>(p.x), y = static_cast<float>(p.y), z = static_cast<float>(p.z);
        if (step_at >= 0 && lower == 0 && z >= step_at) {
            lower = 0.4f;
            sections.push_back({{x - 3, y, z}, {x + 3, y, z}});
            sections.push_back({{x - 3, y - lower, z}, {x + 3, y - lower, z}, wa::RiverStep{{x, y, z}, {x, y - lower, z}, 6, lower}});
            continue;
        }
        sections.push_back({{x - 3, y - lower, z}, {x + 3, y - lower, z}});
    }
    wa::RiverInput input;
    input.cell = 0.5f;
    input.speed = 2;
    input.infer_drops = false;
    input.fit_sheet = true;
    wa::RiverCurrent made;
    std::string error;
    if (!wa::river_current(sections, input, made, error)) { std::printf("    %s\n", error.c_str()); return false; }
    made.field.drops = std::move(made.drops);
    return wa::set_flow_field(w, r, std::move(made.field));
}
}  // namespace

// Bug: a baked river whose bake marked no drop kept its sheet down a steep stretch, and the fall was drawn over it.
JAGE_TEST(fall, a_baked_river_that_marks_no_drop_gives_its_steep_stretch_to_the_fall) {
    e::World w;
    const e::Entity r = chute(w);
    JAGE_CHECK(bake(w, r));
    const std::shared_ptr<const wa::RiverFalls> all = wa::falls_of(w, r);
    const sp::Curve* curve = sp::curve_of(w, r);
    JAGE_CHECK(all != nullptr && all->falls.size() == 1 && curve != nullptr);
    if (all == nullptr || all->falls.empty() || curve == nullptr) return;
    const wa::Fall& f = all->falls[0];
    say("chute", f);
    const auto wet = [&](double distance) {
        const jage::core::Vec3d p = curve->evaluate(distance).position;
        wa::SurfaceSample s;
        return wa::sample_water(w, {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)}, 30, 30, s) && s.surface == r;
    };
    // the river above the edge and from the foot on, none on the fall's own stretch
    JAGE_CHECK(f.foot - f.lip > 2 && wet(f.lip - 3) && wet(f.foot + 3));
    for (const double share : {0.25, 0.5, 0.75}) JAGE_CHECK(!wet(f.lip + (f.foot - f.lip) * share));
}

// The rule's two sides on one river: the fall has the bands between its edge and its foot, the sheet every other and a marked step too low for a fall.
JAGE_TEST(fall, a_baked_drop_too_low_for_a_fall_stays_the_sheets) {
    e::World w;
    const e::Entity r = chute(w);
    JAGE_CHECK(bake(w, r, 45));
    for (const wa::detail::WaterRow& row : wa::detail::water_rows(w)) {
        if (row.entity != r) continue;
        JAGE_CHECK(row.falls != nullptr && row.falls->falls.size() == 1 && row.sheet.data != nullptr);
        if (row.falls == nullptr || row.falls->falls.size() != 1 || row.sheet.data == nullptr) return;
        const wa::Fall& f = row.falls->falls[0];
        const std::vector<wa::RiverBand>& bands = row.sheet.data->field.sheet;
        int taken = 0, marked = 0, marked_taken = 0, outside = 0;
        float lowest = 1e30f, highest = -1e30f;
        for (std::size_t k = 1; k < bands.size(); ++k) {
            const bool fall_has = wa::detail::fall_takes(row.sheet, *row.falls, row.transform, k);
            if (bands[k].fall > 0) { ++marked; marked_taken += fall_has ? 1 : 0; continue; }
            if (!fall_has) continue;
            ++taken;
            lowest = std::min(lowest, bands[k].left.y);
            highest = std::max(highest, bands[k - 1].left.y);
            outside += bands[k - 1].left.z < 19 || bands[k].left.z > 26.5f ? 1 : 0;
        }
        std::printf("    %zu bands: the fall has %d pairs from %.2f m down to %.2f m, the marked step has %d\n", bands.size(), taken, wide(highest), wide(lowest), marked);
        // the stretch of 8 m but for its rounded ends, at a section every 25 cm of the curve
        JAGE_CHECK(taken >= 20 && outside == 0 && wide(highest) <= f.edge.y + 0.3 && wide(lowest) >= 1.5 && wide(highest) - wide(lowest) > 5);
        JAGE_CHECK(marked >= 1 && marked_taken == 0);
        return;
    }
    JAGE_CHECK(false);
}

JAGE_TEST(fall, a_turned_river_falls_the_same_way) {
    e::World w;
    const e::Entity a = cliff(w), b = cliff(w);
    // a quarter turn about the vertical: +z becomes +x
    const float half = std::numbers::sqrt2_v<float> / 2;
    w.get<Transform>(b)->position = {500, 7, -30};
    w.get<Transform>(b)->rotation = {0, half, 0, half};
    const wa::Fall f = wa::falls_of(w, a)->falls.at(0), g = wa::falls_of(w, b)->falls.at(0);
    say("turned", g);
    JAGE_CHECK(std::fabs(g.edge.x - (500 + f.edge.z)) < 1e-4 && std::fabs(g.edge.y - (7 + f.edge.y)) < 1e-4 && std::fabs(g.edge.z - (-30 - f.edge.x)) < 1e-4);
    JAGE_CHECK(std::fabs(g.landing.x - (500 + f.landing.z)) < 1e-4 && std::fabs(g.height - f.height) < 1e-4 && std::fabs(g.seconds - f.seconds) < 1e-6 && g.along.x > 0.999);
    sp::release(w);
}

JAGE_TEST(fall, the_answer_is_kept_until_what_it_hangs_on_changes) {
    e::World w;
    const e::Entity r = cliff(w), l = lake(w, {0, 0, 55}, {40, 4, 40});
    const std::shared_ptr<const wa::RiverFalls> first = wa::falls_of(w, r);
    JAGE_CHECK(first != nullptr && wa::falls_of(w, r) == first);
    // the lake rises a metre: the water has a metre less to fall
    w.get<Transform>(l)->position.y = 1;
    const std::shared_ptr<const wa::RiverFalls> higher = wa::falls_of(w, r);
    JAGE_CHECK(higher != nullptr && higher != first && std::fabs(first->falls.at(0).landing.y + 1 - higher->falls.at(0).landing.y) < 1e-6);
    // a point of the curve above the edge moves up with its neighbours
    for (const std::size_t k : {0u, 1u, 2u}) w.get<sp::Spline>(r)->points[k].y += 5;
    const std::shared_ptr<const wa::RiverFalls> taller = wa::falls_of(w, r);
    JAGE_CHECK(taller != nullptr && taller->falls.at(0).height > higher->falls.at(0).height + 4.9);
    sp::release(w);
}

// Bug: the place, level and flow of every lake and the sea stood in each fall's key, so a lake far off that changed made every fall anew.
JAGE_TEST(fall, only_water_in_its_reach_makes_a_fall_anew) {
    e::World w;
    const e::Entity r = cliff(w), pool = lake(w, {0, 0, 55}, {40, 4, 40}), far = lake(w, {500, 0, 55}, {40, 4, 40});
    const e::Entity sea = w.create<Transform, wa::Ocean>();
    w.get<Transform>(sea)->position.y = -50;
    const std::shared_ptr<const wa::RiverFalls> all = wa::falls_of(w, r);
    JAGE_CHECK(all != nullptr && all->falls.size() == 1 && all->falls[0].pool_body == pool);
    if (all == nullptr || all->falls.empty()) return;
    w.get<wa::Water>(far)->flow = {1, 0.5f};
    JAGE_CHECK(wa::falls_of(w, r) == all);
    w.get<Transform>(far)->position.y = 3;
    JAGE_CHECK(wa::falls_of(w, r) == all);
    w.get<Transform>(sea)->position.y = -60;
    JAGE_CHECK(wa::falls_of(w, r) == all);
    // the flow of the lake it lands in is read as it is now
    JAGE_CHECK(wa::pool_drift(w, all->falls[0]).x == 0);
    w.get<wa::Water>(pool)->flow = {0.5f, 0};
    JAGE_CHECK(wa::falls_of(w, r) == all && wa::pool_drift(w, all->falls[0]).x == 0.5);
    // the lake it lands in rises by a metre: another landing, the same way until there
    w.get<Transform>(pool)->position.y = 1;
    const std::shared_ptr<const wa::RiverFalls> higher = wa::falls_of(w, r);
    JAGE_CHECK(higher != nullptr && higher != all && higher->falls.size() == 1);
    if (higher == nullptr || higher->falls.empty()) return;
    JAGE_CHECK(std::fabs(higher->falls[0].landing.y - 3) < 1e-6 && higher->falls[0].way == all->falls[0].way && higher->ribbon == all->ribbon);
    sp::release(w);
}

// Bug: with a dry volume at the foot the fall was solved again under its old key, so foam and sampler moved and the sheet did not.
JAGE_TEST(fall, a_dry_volume_at_the_foot_moves_the_landing) {
    e::World w;
    const e::Entity r = cliff(w), sea = w.create<Transform, wa::Ocean>();
    w.get<Transform>(sea)->position.y = 2;
    const std::shared_ptr<const wa::RiverFalls> wet = wa::falls_of(w, r);
    JAGE_CHECK(wet != nullptr && wet->falls.size() == 1 && wet->falls[0].pool == wa::FallPool::Sea && std::fabs(wet->falls[0].landing.y - 2) < 1e-6);
    if (wet == nullptr || wet->falls.empty()) return;
    const auto volume = [&w](Vec3 at) {
        const e::Entity b = w.create<Transform, wa::WaterExcluder>();
        w.get<Transform>(b)->position = at;
        w.get<wa::WaterExcluder>(b)->size = {20, 10, 20};
        return b;
    };
    // one that comes and goes 500 m off
    const e::Entity box = volume({500, 1, 44});
    JAGE_CHECK(wa::dry_volumes(w) != nullptr && wa::falls_of(w, r) == wet);
    w.get<Transform>(box)->position.x = 510;
    JAGE_CHECK(wa::falls_of(w, r) == wet);
    // at the foot: the fall goes on down to its river
    w.get<Transform>(box)->position.x = 0;
    const std::shared_ptr<const wa::RiverFalls> dry = wa::falls_of(w, r);
    JAGE_CHECK(dry != nullptr && dry != wet && dry->falls.size() == 1);
    if (dry == nullptr || dry->falls.empty()) return;
    const wa::Fall &a = wet->falls[0], &b = dry->falls[0];
    say("into the sea", a);
    say("into the dry", b);
    JAGE_CHECK(b.pool == wa::FallPool::River && b.landing.y < 0.1 && b.height > a.height + 1.8 && a.way != b.way);
    // another that moves far off moves the index's own origin, not this fall
    const e::Entity other = volume({-500, 1, 44});
    JAGE_CHECK(wa::falls_of(w, r) == dry);
    w.get<Transform>(other)->position.x = -700;
    JAGE_CHECK(wa::falls_of(w, r) == dry);
    w.get<Transform>(box)->position.x = 500;
    const std::shared_ptr<const wa::RiverFalls> back = wa::falls_of(w, r);
    JAGE_CHECK(back != nullptr && back->falls.size() == 1 && back->falls[0].pool == wa::FallPool::Sea && back->falls[0].way == a.way);
    sp::release(w);
}

// Bug: a moved origin leaves every body a small tilt, and a river with one lost its falls. They lie where the world has been carried to.
JAGE_TEST(fall, a_moved_origin_keeps_the_fall) {
    for (const bool into_lake : {false, true}) {
        e::World w;
        const e::Entity origin = w.create<jage::scene::SceneOrigin>();
        w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
        w.get<jage::scene::SceneOrigin>(origin)->frame_ecef = {6378137.0, 0, 0};
        const e::Entity r = cliff(w), pool = lake(w, {0, 0, into_lake ? 55.0f : 5000.0f}, {40, 4, 40});
        jage::scene::OriginWatch watch(w);
        (void)watch.moved();
        const std::shared_ptr<const wa::RiverFalls> was = wa::falls_of(w, r);
        w.advance_tick();
        const jage::core::geo::GeodesicDirect east = jage::core::geo::geodesic_direct(0, 0, 90, 10000);
        const jage::core::Vec3d there = jage::core::geo::to_ecef({east.lat2, east.lon2, 0});
        w.get<jage::scene::SceneOrigin>(origin)->ecef = {there.x, there.y, there.z};
        JAGE_CHECK(watch.moved());
        for (const e::Entity body : {r, pool}) {
            Transform& t = *w.get<Transform>(body);
            t.position = watch.map(t.position);
            t.rotation = watch.map_rotation(t.rotation);
        }
        const std::shared_ptr<const wa::RiverFalls> is = wa::falls_of(w, r);
        JAGE_CHECK(was != nullptr && is != nullptr && was->falls.size() == 1 && is->falls.size() == 1);
        if (was == nullptr || is == nullptr || was->falls.empty() || is->falls.empty()) return;
        const wa::Fall &a = was->falls[0], &b = is->falls[0];
        say("before the move", a);
        say("after it", b);
        JAGE_CHECK(a.path.size() == b.path.size() && a.pool == b.pool && a.pool == (into_lake ? wa::FallPool::Lake : wa::FallPool::River) && a.seed == b.seed);
        double worst = 0;
        for (std::size_t k = 0; k < std::min(a.path.size(), b.path.size()); ++k) worst = std::max(worst, jage::core::geo::length(jage::core::geo::sub(watch.map(a.path[k].position), b.path[k].position)));
        std::printf("    %zu steps, the farthest %.4f m from where it was\n", b.path.size(), worst);
        JAGE_CHECK(worst < 0.01 && std::fabs(a.height - b.height) < 0.001 && std::fabs(a.impact - b.impact) < 0.001);
        // two degrees are the end of upright
        w.get<Transform>(r)->rotation = {0.0262f, 0, 0, 0.99966f};
        JAGE_CHECK(wa::falls_of(w, r) == nullptr);
        sp::release(w);
    }
}

JAGE_TEST(fall, it_sounds_from_the_line_it_lands_on) {
    e::World w;
    const e::Entity r = cliff(w);
    lake(w, {0, 0, 55}, {40, 4, 40});
    const std::shared_ptr<const wa::RiverFalls> all = wa::falls_of(w, r);
    JAGE_CHECK(all != nullptr);
    if (all == nullptr) return;
    const wa::Fall& f = all->falls.at(0);
    const wa::FallPlace middle = wa::fall_place(f, {1, 2, 80}), left = wa::fall_place(f, {-50, 2, 50}), right = wa::fall_place(f, {50, 2, 50});
    std::printf("loudness %.3f of %.0f kW\n", wide(middle.loudness), f.power / 1000);
    JAGE_CHECK(std::fabs(middle.position.x - 1) < 0.01f && std::fabs(std::fabs(left.position.x) - 3) < 0.01f && std::fabs(left.position.x + right.position.x) < 0.01f);
    JAGE_CHECK(std::fabs(wide(middle.position.y) - f.landing.y) < 0.01 && middle.loudness > 0.2f && middle.loudness < 1.6f);
    // more water is louder
    w.add(r, e::type_id<wa::WaterFall>());
    w.get<wa::WaterFall>(r)->water.push_back(3.0f);
    wa::FallPlace more;
    JAGE_CHECK(wa::fall_place(w, r, {1, 2, 80}, more) && more.loudness > middle.loudness);
    sp::release(w);
}
