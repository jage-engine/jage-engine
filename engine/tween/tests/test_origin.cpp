#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "internal.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/geo/geo.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace tw = jage::tween;
namespace e = jage::ecs;
namespace s = jage::schema;
namespace sc = jage::scene;
namespace g = jage::core::geo;
namespace sim = jage::sim;
using jage::core::Quatd;
using jage::core::Vec3d;

namespace {
constexpr sc::WorldSpace kSpaces[] = {sc::WorldSpace::Flat, sc::WorldSpace::Geodetic};

Vec3d start_of(sc::WorldSpace space) { return space == sc::WorldSpace::Flat ? Vec3d{700000.25, 10, -400000.5} : g::to_ecef({54.5, 10.5, 0}); }
double apart(const Vec3d& a, const Vec3d& b) { return g::length(g::sub(a, b)); }
double angle(const Quatd& a, const Quatd& b) {
    const double x = a.x - b.x, y = a.y - b.y, z = a.z - b.z, w = a.w - b.w, d = std::sqrt(x * x + y * y + z * z + w * w);
    return 4.0 * std::asin(std::min(1.0, std::min(d, std::sqrt(std::max(0.0, 4.0 - d * d))) / 2.0));
}
tw::Spec linear(double duration) {
    tw::Spec sp;
    sp.duration = duration;
    sp.ease = tw::Ease::Linear;
    return sp;
}

// A world with a floating origin and a set of tweened entities, 30 steps a second.
struct Tweened {
    e::World w;
    sim::Simulation s{w, 30};
    jage::geo::FloatingOrigin origin;
    bool placed = false;
    std::vector<e::Entity> all;

    Tweened(sc::WorldSpace space, bool with_position) : origin(s, start_of(space), 1e9, space), placed(with_position) {}
    e::Entity root(s::Vec3 at, s::Quat rotation = {}) {
        const e::Entity x = placed ? w.create<sc::Transform, sc::WorldPosition>() : w.create<sc::Transform>();
        JAGE_CHECK(sc::place_root_local(w, x, at, rotation));
        return x;
    }
    void shift(s::Vec3 to = {900, 0, -400}) { origin.request(sc::to_world(w, to)); }
    [[nodiscard]] sc::WorldPosition at(e::Entity x) const {
        sc::WorldPosition out;
        if (!w.has<e::Parent>(x)) JAGE_CHECK(sc::root_place(w, x, out));
        else out.ecef = sc::to_world(w, sc::world_matrix(w, x).transform_point({0, 0, 0}));
        return out;
    }
    // every lane whose track holds a place or a direction
    void start() {
        const auto add = [this](e::Entity x, const tw::Handle& h) {
            JAGE_CHECK(h.valid());
            if (all.empty() || all.back() != x) all.push_back(x);
        };
        const s::Quat leaning = tw::detail::euler_quat(20, 40, 0);
        const e::Entity whole = root({10, 1, 5});
        add(whole, tw::move(w, whole, {40, 5, -30}, linear(1)));
        const e::Entity axes = root({-3, 2, 60});
        add(axes, tw::move_x(w, axes, 12, linear(0.8)));
        add(axes, tw::move_z(w, axes, -20, linear(1)));
        const e::Entity turning = root({1, 0, 0});
        add(turning, tw::rotate(w, turning, tw::detail::euler_quat(10, 120, -5), linear(1)));
        const e::Entity spinning = root({2, 0, 0});
        add(spinning, tw::rotate_euler(w, spinning, {0, 450, 0}, linear(1)));
        const e::Entity heading = root({3, 0, 0}, leaning);
        tw::Spec yaw = linear(1);
        yaw.axis_mask = tw::kAxisY;
        add(heading, tw::rotate_euler(w, heading, {0, 100, 0}, yaw));
        tw::Spec roll = linear(0.9);
        roll.axis_mask = tw::kAxisZ;
        add(heading, tw::rotate_euler(w, heading, {0, 0, 35}, roll));
        const e::Entity field = root({4, 3, 2});
        add(field, tw::field(w, field, tw::bind(&sc::Transform::position), tw::value(-7, 2, 9), linear(1)));
        const e::Entity lift = root({5, 3, 200});
        tw::FieldBinding y;
        std::string error;
        JAGE_CHECK(tw::bind_field("Transform.position.y", y, error));
        add(lift, tw::field(w, lift, y, tw::value(16), linear(1)));
        const e::Entity parent = root({30, 0, 0}, leaning);
        const e::Entity child = w.create<sc::Transform>();
        JAGE_CHECK(e::set_parent(w, child, parent));
        tw::Spec world = linear(1);
        world.space = tw::Space::World;
        add(child, tw::move(w, child, {5, 1, 45}, world));
        const e::Entity seen = root({60, 0, 0});
        add(seen, tw::move(w, seen, {61, 8, 20}, world));
    }
};
}  // namespace

// Bug: a running track kept the coordinates of the old origin, so its entity jumped by the shift; with a WorldPosition it never moved.
JAGE_TEST(origin, a_running_tween_passes_an_origin_move_at_its_world_place) {
    for (const sc::WorldSpace space : kSpaces)
        for (const bool placed : {false, true}) {
            Tweened still(space, placed), moved(space, placed);
            still.start();
            moved.start();
            const Vec3d first = still.at(still.all[0]).ecef, last = sc::to_world(still.w, {40, 5, -30});
            double off = 0, turned = 0, beyond = 0;
            // a track of some axes goes along the new frame's: `lean` is the way beside the old line that gives, in the first frame's metres
            constexpr std::size_t kAxes = 1, kLift = 6;
            const Vec3d base = sc::find_scene_origin(still.w)->ecef;
            const auto metres = [&](const Vec3d& p) { return space == sc::WorldSpace::Flat ? g::sub(p, base) : g::to_local(g::enu_frame_at(base), p); };
            std::vector<Vec3d> lean(still.all.size()), stood;
            double leant = 0;
            for (const e::Entity x : still.all) stood.push_back(metres(still.at(x).ecef));
            for (int k = 1; k <= 36; ++k) {
                if (k == 11) moved.shift();
                if (k == 21) moved.shift({-2500, 0, 1200});
                // the origin moves at the end of the step that asked for it
                const sc::OriginMap m = sc::origin_map(space, base, sc::find_scene_origin(moved.w)->ecef);
                still.s.run(1);
                moved.s.run(1);
                for (std::size_t i = 0; i < still.all.size(); ++i) {
                    const sc::WorldPosition a = still.at(still.all[i]), b = moved.at(moved.all[i]);
                    const Vec3d here = metres(a.ecef), way = g::sub(here, stood[i]);
                    const Vec3d along{g::mul(m.axes, Vec3d{way.x, 0, 0}).x, g::mul(m.axes, Vec3d{0, way.y, 0}).y, g::mul(m.axes, Vec3d{0, 0, way.z}).z};
                    lean[i] = g::add(lean[i], g::sub(g::mul_transposed(m.axes, along), way));
                    stood[i] = here;
                    if (i == kAxes || i == kLift) {
                        beyond = std::max(beyond, apart(g::sub(metres(b.ecef), here), lean[i]));
                        leant = std::max(leant, g::length(lean[i]));
                    } else {
                        off = std::max(off, apart(a.ecef, b.ecef));
                    }
                    turned = std::max(turned, angle(a.rotation, b.rotation));
                }
                if (k == 15) JAGE_CHECK(std::fabs(apart(first, still.at(still.all[0]).ecef) - apart(first, last) / 2) < 1e-3);
            }
            JAGE_CHECK(moved.origin.state().shifts == 2 && still.origin.state().shifts == 0);
            std::printf("  space %d placed %d: whole tracks %.4f mm apart, tracks of some axes at most %.4f mm beyond the lean of %.4f mm\n", static_cast<int>(space), placed ? 1 : 0, off * 1e3, beyond * 1e3, leant * 1e3);
            JAGE_CHECK(off < 1e-3);
            JAGE_CHECK(beyond < 1e-3);
            JAGE_CHECK(turned < 2e-3);
            JAGE_CHECK(apart(moved.at(moved.all[0]).ecef, last) < 1e-3);
            for (const std::size_t i : {std::size_t{2}, std::size_t{3}}) JAGE_CHECK(angle(still.at(still.all[i]).rotation, moved.at(moved.all[i]).rotation) < 1e-4);
        }
}

JAGE_TEST(origin, a_paused_track_and_an_endless_turn_pass_an_origin_move) {
    for (const sc::WorldSpace space : kSpaces) {
        Tweened still(space, true), moved(space, true);
        tw::Handle walk[2];
        e::Entity who[2], wheel[2];
        for (int i = 0; i < 2; ++i) {
            Tweened& t = i == 0 ? still : moved;
            who[i] = t.root({10, 1, 5});
            walk[i] = tw::move(t.w, who[i], {40, 5, -30}, linear(1));
            wheel[i] = t.root({3, 0, 0});
            tw::Spec turns = linear(0.5);
            turns.loop = tw::Loop::Incremental;
            turns.loops = -1;
            JAGE_CHECK(tw::rotate_euler(t.w, wheel[i], {0, 90, 0}, turns).valid());
        }
        double turned = 0;
        for (int k = 1; k <= 300; ++k) {
            if (k == 5) for (int i = 0; i < 2; ++i) JAGE_CHECK(tw::control(i == 0 ? still.w : moved.w, walk[i], tw::Control::Pause));
            if (k == 10) moved.shift();
            if (k == 20) for (int i = 0; i < 2; ++i) JAGE_CHECK(tw::control(i == 0 ? still.w : moved.w, walk[i], tw::Control::Resume));
            still.s.run(1);
            moved.s.run(1);
            turned = std::max(turned, angle(still.at(wheel[0]).rotation, moved.at(wheel[1]).rotation));
        }
        JAGE_CHECK(apart(still.at(who[0]).ecef, moved.at(who[1]).ecef) < 1e-3 && apart(moved.at(who[1]).ecef, sc::to_world(still.w, {40, 5, -30})) < 1e-3);
        JAGE_CHECK(turned < 2e-3);
    }
}

// Bug: a move mapped the track of a template too, whose Transform stays as authored: every move made its copies new ones.
JAGE_TEST(origin, an_origin_move_leaves_a_templates_track_as_authored) {
    for (const sc::WorldSpace space : kSpaces) {
        Tweened t(space, false);
        const e::Entity authored = t.root({10, 1, 5}), stands = t.root({10, 1, 5});
        for (const e::Entity x : {authored, stands}) JAGE_CHECK(tw::move(t.w, x, {40, 5, -30}, linear(1)).valid());
        t.w.add(authored, e::type_id<sc::PrefabTemplate>());
        t.w.set_enabled(authored, false);
        const auto from = [&](e::Entity x) { return t.w.get_read<tw::TweenPosition>(x)->from; };
        const s::Vec3 was = from(authored);
        t.shift();
        t.s.run(1);
        const s::Vec3 now = from(authored);
        JAGE_CHECK(now.x == was.x && now.y == was.y && now.z == was.z && std::fabs(from(stands).x - was.x) > 100);
    }
}

// Bug: the short moves above turn the level frame by less than their bounds, so a turning track left in the old frame passed them.
JAGE_TEST(origin, a_turning_track_passes_an_origin_move_of_100_km_without_a_jump) {
    for (const bool placed : {false, true}) {
        Tweened still(sc::WorldSpace::Geodetic, placed), moved(sc::WorldSpace::Geodetic, placed);
        for (Tweened* t : {&still, &moved}) {
            const auto add = [t](e::Entity x, const tw::Handle& h) {
                JAGE_CHECK(h.valid());
                t->all.push_back(x);
            };
            const e::Entity whole = t->root({1, 0, 0});
            add(whole, tw::rotate(t->w, whole, tw::detail::euler_quat(10, 120, -5), linear(1)));
            tw::Spec turns = linear(0.5), yaw = linear(1);
            turns.loop = tw::Loop::Incremental;
            turns.loops = -1;
            yaw.axis_mask = tw::kAxisY;
            const e::Entity wheel = t->root({2, 0, 0}), heading = t->root({3, 0, 0}, tw::detail::euler_quat(20, 40, 0));
            add(wheel, tw::rotate_euler(t->w, wheel, {0, 90, 0}, turns));
            add(heading, tw::rotate_euler(t->w, heading, {0, 100, 0}, yaw));
        }
        const Vec3d before = sc::find_scene_origin(moved.w)->ecef;
        still.s.run(2);
        moved.s.run(2);
        moved.shift({100000, 0, 0});
        still.s.run(1);
        moved.s.run(1);
        JAGE_CHECK(moved.origin.state().shifts == 1);
        const sc::OriginMap m = sc::origin_map(sc::WorldSpace::Geodetic, before, sc::find_scene_origin(moved.w)->ecef);
        const double tilt = angle(m.turn, Quatd{0, 0, 0, 1});
        JAGE_CHECK(tilt > 0.015);
        still.s.run(1);
        moved.s.run(1);
        double off[3] = {};
        for (std::size_t i = 0; i < 3; ++i) off[i] = angle(still.at(still.all[i]).rotation, moved.at(moved.all[i]).rotation);
        std::printf("  placed %d: the frame turned by %.5f, the whole turn is off by %.6f, the wheel by %.6f, the heading by %.6f\n", placed ? 1 : 0, tilt, off[0], off[1], off[2]);
        JAGE_CHECK(off[0] < 1e-4);
        // a turn about one axis goes on about the new frame's: beside the old one by the tilt times what it has turned since its loop began
        JAGE_CHECK(off[1] < 0.25 * tilt && off[2] < 0.25 * tilt);
        still.s.run(20);
        moved.s.run(20);
        JAGE_CHECK(angle(still.at(still.all[0]).rotation, moved.at(moved.all[0]).rotation) < 1e-4);
    }
}

// A track takes along only what it writes: the rest of the place is the game's, and a neighbour of the chunk keeps every bit.
JAGE_TEST(origin, a_tween_leaves_what_the_game_writes_into_a_world_position) {
    for (const sc::WorldSpace space : kSpaces) {
        Tweened t(space, true);
        const e::Entity turning = t.root({1, 0, 0}), beside = t.root({2, 0, 0});
        JAGE_CHECK(tw::control(t.w, tw::rotate_euler(t.w, beside, {0, 90, 0}, linear(1)), tw::Control::Pause));
        t.w.get<sc::WorldPosition>(beside)->ecef.y += 1.0 / 1024 / 1024;
        const sc::WorldPosition was = *t.w.get_read<sc::WorldPosition>(beside);
        const Vec3d from = t.at(turning).ecef;
        const tw::Handle h = tw::rotate_euler(t.w, turning, {0, 90, 0}, linear(1));
        for (int k = 0; k < 15; ++k) {
            t.w.get<sc::WorldPosition>(turning)->ecef.x += 0.5;
            t.s.run(1);
        }
        JAGE_CHECK(apart(t.at(turning).ecef, {from.x + 7.5, from.y, from.z}) < 1e-3);
        const sc::WorldPosition now = *t.w.get_read<sc::WorldPosition>(beside);
        JAGE_CHECK(now.ecef.x == was.ecef.x && now.ecef.y == was.ecef.y && now.ecef.z == was.ecef.z && now.rotation.y == was.rotation.y && now.rotation.w == was.rotation.w);
        // a control between two steps writes the end place at once
        JAGE_CHECK(tw::control(t.w, h, tw::Control::Complete));
        sc::WorldPosition want;
        const e::Entity turned = t.root({1, 0, 0}, tw::detail::euler_quat(0, 90, 0));
        JAGE_CHECK(sc::root_place(t.w, turned, want) && angle(t.at(turning).rotation, want.rotation) < 1e-5);
        // and a start begins where the game put the root since the last step
        t.w.get<sc::WorldPosition>(turning)->ecef.z += 40;
        const Vec3d put = t.at(turning).ecef;
        tw::Spec stay = linear(0.1);
        stay.relative = true;
        JAGE_CHECK(tw::move_y(t.w, turning, 0, stay).valid());
        t.s.run(1);
        JAGE_CHECK(apart(t.at(turning).ecef, put) < 1e-3);
    }
}

// Restored tracks stand in the restored origin's frame: they are not mapped a second time.
JAGE_TEST(origin, a_restored_tween_goes_on_from_its_own_frame) {
    for (const sc::WorldSpace space : kSpaces) {
        Tweened t(space, true);
        t.start();
        t.s.run(8);
        std::vector<std::uint8_t> bytes;
        std::string error;
        JAGE_CHECK(sim::capture(t.s, nullptr, bytes, error));
        const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
        JAGE_CHECK(snap != nullptr);
        if (snap == nullptr) return;
        const Vec3d last = sc::to_world(t.w, {40, 5, -30});
        t.shift();
        t.s.run(4);
        JAGE_CHECK(sim::restore(snap, t.s, nullptr, error));
        t.s.run(3);
        t.shift({-700, 0, 300});
        t.s.run(24);
        JAGE_CHECK(apart(t.at(t.all[0]).ecef, last) < 1e-3);
    }
}
