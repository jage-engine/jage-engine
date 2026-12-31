// Records read under another floating origin than they were written under (manual 33, "Places in a record").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "jage/character/top_down.hpp"
#include "jage/core/geo.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/geo/geo.hpp"
#include "jage/persist/kv.hpp"
#include "jage/persist/records.hpp"
#include "jage/persist/saves.hpp"
#include "jage/navigation/navigation.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "jage/tween/components.hpp"
#include "jage/tween/tween.hpp"

using namespace jage::persist;
namespace ecs = jage::ecs;
namespace scene = jage::scene;
namespace tween = jage::tween;
namespace g = jage::core::geo;
using jage::core::Quatd;
using jage::core::Vec3d;
using jage::schema::Quat;
using jage::schema::Vec3;
using jage::test::check;

namespace {

constexpr scene::WorldSpace kSpaces[] = {scene::WorldSpace::Flat, scene::WorldSpace::Geodetic};
constexpr Vec3 kFirst{3000, 0, -1000}, kSecond{-2000, 0, 5000}, kAuthored{0, 0, 0};
constexpr Quat kLeaning{0.0f, 0.38268343f, 0.0f, 0.92387953f}, kTilted{0.25881905f, 0.0f, 0.0f, 0.96592583f};

double apart(const Vec3d& a, const Vec3d& b) { return g::length(g::sub(a, b)); }
// By the sine, so a quaternion of floats that is not quite of length one reads no turn into it.
double angle(const Quatd& a, const Quatd& b) {
    const double dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    const Vec3d turn{a.w * b.x - a.x * b.w - a.y * b.z + a.z * b.y, a.w * b.y - a.y * b.w - a.z * b.x + a.x * b.z, a.w * b.z - a.z * b.w - a.x * b.y + a.y * b.x};
    return 2.0 * std::atan2(g::length(turn), std::fabs(dot));
}
bool same_bits(const Vec3& a, const Vec3& b) { return std::memcmp(&a, &b, sizeof a) == 0; }
bool same_targets(const tween::TweenPosition& a, const tween::TweenPosition& b) { return same_bits(a.from, b.from) && same_bits(a.to, b.to); }
bool same_anchor(const jage::physics::Joint& a, const jage::physics::Joint& b) { return same_bits(a.anchor_b, b.anchor_b) && std::memcmp(&a.rotation_b, &b.rotation_b, sizeof a.rotation_b) == 0; }

// A world whose floating origin stands `off` metres, in the authored frame, from where its content is authored.
void stand(ecs::World& w, scene::WorldSpace space, Vec3 off) {
    const ecs::Entity o = w.create<jage::geo::WorldOrigin>();
    jage::geo::WorldOrigin& wo = *w.get<jage::geo::WorldOrigin>(o);
    wo.space = space;
    wo.ecef = wo.frame_ecef = space == scene::WorldSpace::Flat ? Vec3d{} : g::to_ecef({54.5, 10.5, 0});
    const Vec3d authored = wo.ecef;
    check(jage::geo::rebase_origin_immediate(w, authored), "the world gets its origin");
    if (off.x != 0 || off.y != 0 || off.z != 0) check(jage::geo::rebase_origin_immediate(w, scene::to_world(w, off)), "the origin moves");
}

// A ship with a WorldPosition and running tweens, a camera on its spring, and a post without one held by a joint to the world.
struct Bodies {
    ecs::Entity ship, post, camera;
};
Bodies make(ecs::World& w) {
    Bodies b;
    b.ship = w.create<scene::Transform, scene::WorldPosition>();
    check(scene::place_root_local(w, b.ship, {40, 2, -30}, {}), "the ship stands");
    tween::Spec spec;
    spec.duration = 10;
    check(tween::move(w, b.ship, {140, 2, -30}, spec).valid() && tween::rotate(w, b.ship, kLeaning, spec).valid(), "the ship's tweens start");
    b.post = w.create<scene::Transform, jage::physics::Joint>();
    w.get<scene::Transform>(b.post)->position = {55, 3, -20};
    jage::physics::Joint& j = *w.get<jage::physics::Joint>(b.post);
    j.anchor_b = {55, 4, -20};
    j.rotation_b = kTilted;
    b.camera = w.create<scene::Transform, jage::physics::FollowCamera>();
    w.get<scene::Transform>(b.camera)->position = {30, 6, -40};
    jage::physics::FollowCamera& f = *w.get<jage::physics::FollowCamera>(b.camera);
    f.velocity = {3, 0, 4};
    f.heading = 30;
    return b;
}
Bodies make_bare(ecs::World& w) { return {w.create<scene::Transform, scene::WorldPosition>(), w.create<scene::Transform>(), w.create<scene::Transform>()}; }

// Where the records' places are in the world's coordinates, whatever origin the world stands under.
struct Places {
    Vec3d ship, from, to, post, anchor, camera, velocity;
    Quatd turn_from, turn_to, anchor_turn;
    bool tweened = false;
};
Places places(const ecs::World& w, const Bodies& b) {
    Places p;
    const scene::SceneOrigin* o = scene::find_scene_origin(w);
    const auto place = [&](Vec3 local) { return o != nullptr ? scene::to_world(*o, local) : Vec3d{static_cast<double>(local.x), static_cast<double>(local.y), static_cast<double>(local.z)}; };
    const auto turn = [&](const Vec3d& at, Quat local) { return o != nullptr ? scene::to_world_rotation(*o, at, local) : Quatd{static_cast<double>(local.x), static_cast<double>(local.y), static_cast<double>(local.z), static_cast<double>(local.w)}; };
    p.ship = place(w.get_read<scene::Transform>(b.ship)->position);
    const tween::TweenPosition* tp = w.get_read<tween::TweenPosition>(b.ship);
    const tween::TweenRotation* tr = w.get_read<tween::TweenRotation>(b.ship);
    p.tweened = tp != nullptr && tr != nullptr;
    if (p.tweened) {
        p.from = place(tp->from);
        p.to = place(tp->to);
        p.turn_from = turn(p.ship, tr->from);
        p.turn_to = turn(p.ship, tr->to);
    }
    p.post = place(w.get_read<scene::Transform>(b.post)->position);
    if (const jage::physics::Joint* j = w.get_read<jage::physics::Joint>(b.post)) {
        p.anchor = place(j->anchor_b);
        p.anchor_turn = turn(p.anchor, j->rotation_b);
    }
    p.camera = place(w.get_read<scene::Transform>(b.camera)->position);
    if (const jage::physics::FollowCamera* f = w.get_read<jage::physics::FollowCamera>(b.camera)) p.velocity = scene::to_world_direction(w, f->velocity);
    return p;
}
// The largest distance in metres and the largest turn in radians between two sets of places.
std::pair<double, double> off(const Places& a, const Places& b) {
    const double metres = std::max({apart(a.ship, b.ship), apart(a.from, b.from), apart(a.to, b.to), apart(a.post, b.post), apart(a.anchor, b.anchor), apart(a.camera, b.camera), apart(a.velocity, b.velocity)});
    return {metres, std::max({angle(a.turn_from, b.turn_from), angle(a.turn_to, b.turn_to), angle(a.anchor_turn, b.anchor_turn)})};
}

std::vector<EntityRecord> capture(const ecs::World& w, const Bodies& b) {
    std::vector<EntityRecord> out;
    for (const ecs::Entity e : {b.ship, b.post, b.camera}) {
        EntityRecord r;
        std::string error, text;
        check(capture_entity(w, e, r, error), "a body is captured: " + error);
        r.key = "body/" + std::to_string(out.size());
        check(capture_text(w, e, r, text, error) && text == record_text(r), "the record's text is the same from the schema and from its tree");
        EntityRecord back;
        check(parse_record_text(text, back, error) && record_text(back) == text, "the record reads back as it was written: " + error);
        out.push_back(std::move(back));
    }
    return out;
}
MigrationReport apply(ecs::World& w, const Bodies& b, const std::vector<EntityRecord>& rs) {
    MigrationReport report;
    const ecs::Entity es[] = {b.ship, b.post, b.camera};
    for (std::size_t i = 0; i < rs.size(); ++i) check(apply_record(w, es[i], rs[i], report), "a record applies: " + (report.issues.empty() ? std::string() : report.issues.front()));
    return report;
}
bool names(const MigrationReport& r, std::string_view field) {
    return std::any_of(r.unmapped.begin(), r.unmapped.end(), [&](const std::string& n) { return n.ends_with(field); });
}

}  // namespace

// Bug: tween targets and a joint's world anchor kept the coordinates of the origin they were saved under, off by the origins' difference.
JAGE_TEST(places, a_record_written_after_a_shift_keeps_its_places_under_another_origin) {
    for (const scene::WorldSpace space : kSpaces)
        for (const Vec3 read_under : {kSecond, kAuthored, kFirst}) {
            ecs::World written, read;
            stand(written, space, kFirst);
            stand(read, space, read_under);
            const Bodies a = make(written), b = make_bare(read);
            const Places before = places(written, a);
            const std::vector<EntityRecord> rs = capture(written, a);
            check(std::all_of(rs.begin(), rs.end(), [](const EntityRecord& r) { return r.has_origin; }), "a record of a moved origin names it");
            const MigrationReport report = apply(read, b, rs);
            const Places after = places(read, b);
            const auto [metres, radians] = off(before, after);
            const std::string where = std::string(scene::world_space_name(space)) + ", read " + std::to_string(read_under.z) + ": ";
            check(after.tweened && metres < 5e-3, where + "tween targets, the world anchor and the roots are where they were, off by " + std::to_string(metres) + " m");
            check(radians < 1e-5, where + "the tween's rotations and the anchor's frame face as they did, off by " + std::to_string(radians) + " rad");
            check(report.unmapped.empty() && (report.mapped_places != 0) == !same_bits(read_under, kFirst), where + "fields are mapped only under another origin, none left: " + std::to_string(report.mapped_places));
            const scene::Transform now = *read.get_read<scene::Transform>(b.ship);
            const scene::Transform derived = scene::to_local(scene::find_scene_origin(read), *read.get_read<scene::WorldPosition>(b.ship));
            check(same_bits(read_under, kFirst) || same_bits(now.position, derived.position), where + "the ship's Transform is the one its WorldPosition names under the origin of now");
        }
}

// A Flat world without an origin holds the world's coordinates in its Transforms: a record of a moved origin maps into them.
JAGE_TEST(places, a_record_of_a_moved_origin_reads_in_a_flat_world_without_one) {
    ecs::World written, read;
    stand(written, scene::WorldSpace::Flat, kFirst);
    scene::set_world_space(read, scene::WorldSpace::Flat);
    const Bodies a = make(written), b = make_bare(read);
    const Places before = places(written, a);
    const MigrationReport report = apply(read, b, capture(written, a));
    const auto [metres, radians] = off(before, places(read, b));
    check(metres < 5e-3 && radians < 1e-5 && report.unmapped.empty() && report.mapped_places != 0, "the places are where they were, off by " + std::to_string(metres) + " m");
}

JAGE_TEST(places, a_save_slot_written_after_a_shift_loads_under_another_origin) {
    for (const scene::WorldSpace space : kSpaces) {
        ecs::World written, read;
        stand(written, space, kFirst);
        stand(read, space, kSecond);
        const Bodies a = make(written), b = make_bare(read);
        const Places before = places(written, a);
        const jage::test::TempDir dir("places-slot");
        KvStore store;
        std::string error;
        check(store.open(dir.path(), error), "the store opens: " + error);
        SaveSystem saves(store, {});
        SavePayload p;
        p.entities = capture(written, a);
        check(saves.save(SlotId{SlotKind::Manual, 0}, p, 1000, error) == SaveResult::Saved, "the slot is saved: " + error);
        SavePayload loaded;
        SlotInfo info;
        MigrationReport lr;
        check(saves.load(SlotId{SlotKind::Manual, 0}, loaded, info, lr, error) && loaded.entities.size() == 3, "the slot loads: " + error);
        const MigrationReport report = apply(read, b, loaded.entities);
        const auto [metres, radians] = off(before, places(read, b));
        check(metres < 5e-3 && radians < 1e-5 && report.unmapped.empty(), std::string(scene::world_space_name(space)) + ": the slot's places are where they were, off by " + std::to_string(metres) + " m and " + std::to_string(radians) + " rad");
    }
}

namespace {

struct TopDownWalk {
    ecs::World world;
    ecs::Entity deck, walker;
    static constexpr Vec3d goal{3, 0, 10}, support{3, -0.5, 0};

    explicit TopDownWalk(Vec3 origin) {
        stand(world, scene::WorldSpace::Flat, origin);
        deck = world.create<scene::Transform, scene::WorldPosition, jage::physics::Collider, jage::physics::RigidBody, ecs::StableId>();
        world.get<ecs::StableId>(deck)->value = 42;
        world.get<jage::physics::Collider>(deck)->size = {40, 1, 40};
        world.get<jage::physics::RigidBody>(deck)->motion = jage::physics::MotionType::Kinematic;
        check(scene::place_root(world, deck, {support, {}}), "the deck stands at the same place in both worlds");
        walker = world.create<scene::Transform, scene::WorldPosition, jage::physics::CharacterMotor, jage::character::TopDown>();
        jage::physics::sync(world);
    }
    ~TopDownWalk() { jage::physics::release(world); }

    const jage::character::TopDown& state() const { return *world.get_read<jage::character::TopDown>(walker); }
    Vec3d position() const { return world.get_read<scene::WorldPosition>(walker)->ecef; }
    void step(const jage::character::TopDownControl* input = nullptr) {
        jage::character::step_top_down(world, walker, *world.get<scene::Transform>(walker), *world.get<jage::physics::CharacterMotor>(walker),
                                       *world.get<jage::character::TopDown>(walker), input, {}, 1.0f / 60);
    }
    void click() {
        check(scene::place_root(world, walker, {{3, 0.05, 0}, {}}), "the walker starts ten metres from the goal");
        jage::character::TopDownControl input;
        input.move_to = true;
        input.target_point = goal;
        step(&input);
        check(state().has_destination && state().carrier.id == deck.id(), "the walker takes the click on the deck");
    }
    void check_walk() {
        const Vec3d start = position();
        check(world.get_read<scene::Transform>(walker)->position.x == 3.0f - 1000.0f, "the walker stands under the new origin");
        check(state().has_destination && apart(state().destination, goal) == 0, "the walker remembers the click in world coordinates");
        check(state().carrier.id == deck.id() && apart(state().carrier_pos, support) == 0, "the walker remembers the deck in world coordinates");
        step();
        const Vec3d next = position();
        check(state().has_destination && apart(state().destination, goal) == 0, "the original click still steers the walker");
        check(state().carrier.id == deck.id() && apart(state().carrier_pos, support) == 0, "the origin move leaves the deck in place");
        check(next.z > start.z && std::abs(next.x - start.x) < 1e-5, "the first step goes straight ahead");
        for (int i = 0; i < 180 && state().has_destination; ++i) step();
        const double error = std::hypot(position().x - goal.x, position().z - goal.z);
        std::printf("    top-down first step (%.6f, %.6f) m, arrival %.6f m from the click\n", next.x - start.x, next.z - start.z, error);
        check(!state().has_destination && error <= static_cast<double>(state().arrival_radius), "the walker reaches the clicked place without a second click");
    }
};

}  // namespace

JAGE_TEST(places, a_top_down_walk_keeps_its_goal_and_carrier_across_an_immediate_origin_move) {
    TopDownWalk walk(kAuthored);
    walk.click();
    check(jage::geo::rebase_origin_immediate(walk.world, {1000, 0, 0}), "the origin moves one kilometre sideways");
    walk.check_walk();
}

JAGE_TEST(places, a_top_down_walk_resumes_from_a_save_slot_under_another_origin) {
    TopDownWalk written(kFirst);
    written.click();
    SavePayload payload;
    EntityRecord& record = payload.entities.emplace_back();
    record.key = "walker";
    std::string error;
    check(capture_entity(written.world, written.walker, record, error) && record.has_origin, "the walk is captured with its origin");
    const jage::test::TempDir dir("places-walk");
    KvStore store;
    check(store.open(dir.path(), error), "the store opens: " + error);
    SaveSystem saves(store, {});
    check(saves.save({}, payload, 1000, error) == SaveResult::Saved, "the walk is saved: " + error);
    SavePayload loaded;
    SlotInfo info;
    MigrationReport report;
    check(saves.load({}, loaded, info, report, error) && loaded.entities.size() == 1, "the walk loads: " + error);
    if (loaded.entities.size() != 1) return;
    TopDownWalk read({1000, 0, 0});
    check(apply_record(read.world, read.walker, loaded.entities.front(), report) && report.unmapped.empty(), "the walk restores under the new origin");
    read.check_walk();
}

// A world without an origin writes no key, and what it wrote is read as it is: byte for byte what builds before the key did.
JAGE_TEST(places, a_world_without_an_origin_writes_its_records_as_before) {
    for (int kind = 0; kind < 2; ++kind) {
        ecs::World w, read;
        if (kind == 1) scene::set_world_space(w, scene::WorldSpace::Flat);
        if (kind == 1) scene::set_world_space(read, scene::WorldSpace::Flat);
        const Bodies b = make(w);
        const std::vector<EntityRecord> rs = capture(w, b);
        check(std::none_of(rs.begin(), rs.end(), [](const EntityRecord& r) { return r.has_origin || r.child || record_text(r).find("\"origin\"") != std::string::npos; }), "a record of a world without an origin names none");
        // the post's and the camera's text, for a compare with what a build before the key prints here; a tween holds a serial of the process
        for (const std::size_t i : {std::size_t{1}, std::size_t{2}}) std::printf("places.unmoved %d %s\n", kind, record_text(rs[i]).c_str());
        const Bodies c = make_bare(read);
        const MigrationReport report = apply(read, c, rs);
        check(report.mapped_places == 0 && report.unmapped.empty(), "nothing is mapped between two worlds without an origin");
        check(same_targets(*w.get_read<tween::TweenPosition>(b.ship), *read.get_read<tween::TweenPosition>(c.ship)) &&
                  same_anchor(*w.get_read<jage::physics::Joint>(b.post), *read.get_read<jage::physics::Joint>(c.post)) &&
                  std::memcmp(w.get_read<scene::Transform>(b.post), read.get_read<scene::Transform>(c.post), sizeof(scene::Transform)) == 0,
              "the tween, the joint and the root have the bits that were saved");
    }
}

// A world with an origin names it in every record, also where it never moved: the reader needs no rule about where an origin started.
JAGE_TEST(places, a_world_with_an_origin_names_it_wherever_it_stands) {
    for (const scene::WorldSpace space : kSpaces) {
        ecs::World w;
        stand(w, space, kAuthored);
        const Bodies b = make(w);
        const scene::SceneOrigin* o = scene::find_scene_origin(w);
        for (const EntityRecord& r : capture(w, b)) check(r.has_origin && !r.child && o != nullptr && r.origin.x == o->ecef.x && r.origin.y == o->ecef.y && r.origin.z == o->ecef.z, "the record names the world's origin");
    }
}

// A record without the key is one of a build before it or of a world without an origin: nothing says where its origin stood, so it is
// read as written. A Flat world that starts off zero and a game that restores its origin before it loads read such a save right.
JAGE_TEST(places, a_record_without_the_key_stays_as_written) {
    for (const scene::WorldSpace space : kSpaces)
        for (const Vec3 read_under : {kFirst, kSecond}) {
            ecs::World written, read;
            stand(written, space, kFirst);
            stand(read, space, read_under);
            const Bodies a = make(written), b = make_bare(read);
            const Places before = places(written, a);
            std::vector<EntityRecord> rs = capture(written, a);
            for (EntityRecord& r : rs) {
                r.has_origin = false;
                EntityRecord old;
                std::string error;
                check(record_text(r).find("\"origin\"") == std::string::npos && parse_record_text(record_text(r), old, error) && !old.has_origin, "the form without the key reads: " + error);
                r = old;
            }
            const MigrationReport report = apply(read, b, rs);
            check(report.mapped_places == 0 && report.unmapped.empty(), "nothing is mapped and nothing reported");
            check(same_targets(*written.get_read<tween::TweenPosition>(a.ship), *read.get_read<tween::TweenPosition>(b.ship)) &&
                      same_anchor(*written.get_read<jage::physics::Joint>(a.post), *read.get_read<jage::physics::Joint>(b.post)),
                  "the tween and the joint have the bits that were saved");
            // the post's record holds a Transform alone, as an older build's record of a body without a WorldPosition does
            check(std::memcmp(written.get_read<scene::Transform>(a.post), read.get_read<scene::Transform>(b.post), sizeof(scene::Transform)) == 0, "a Transform alone has the bits that were saved");
            jage::schema::Vec3d stands;
            check(record_place(read, rs[1], stands) && apart(stands, scene::to_world(read, written.get_read<scene::Transform>(a.post)->position)) == 0, "and its place is read through the world's origin of now, as before");
            if (same_bits(read_under, kFirst)) {
                const auto [metres, radians] = off(before, places(read, b));
                check(metres < 5e-3 && radians < 1e-5, "under the origin it was written under, a start off zero, everything is where it was: " + std::to_string(metres) + " m");
            }
        }
}

// Bug: a Transform-only record was placed through the reader's origin, so an arrival held the wrong chunk.
JAGE_TEST(places, a_records_place_is_read_through_the_origin_it_names) {
    for (const scene::WorldSpace space : kSpaces) {
        ecs::World written, read;
        stand(written, space, kFirst);
        stand(read, space, kAuthored);
        const Bodies a = make(written);
        const std::vector<EntityRecord> rs = capture(written, a);
        const Places before = places(written, a);
        jage::schema::Vec3d post, ship;
        check(record_place(read, rs[1], post) && record_place(read, rs[0], ship), "the records have places");
        check(apart(post, before.post) < 5e-3 && apart(ship, before.ship) < 5e-3, std::string(scene::world_space_name(space)) + ": a Transform alone and a WorldPosition name where the bodies stood, off by " + std::to_string(apart(post, before.post)) + " m");
    }
}

// Bug: a child applied before the load links it was mapped as a root and ended kilometres from its parent.
JAGE_TEST(places, a_child_applied_before_it_is_linked_keeps_its_place_under_its_parent) {
    for (const scene::WorldSpace space : kSpaces) {
        ecs::World written, read;
        stand(written, space, kFirst);
        stand(read, space, kSecond);
        const Bodies a = make(written), b = make_bare(read);
        const ecs::Entity mast = written.create<scene::Transform>();
        written.get<scene::Transform>(mast)->position = {1, 12, -2};
        check(ecs::set_parent(written, mast, a.ship), "the mast is the ship's child");
        tween::Spec spec;
        spec.duration = 10;
        check(tween::move(written, mast, {1, 14, -2}, spec).valid(), "the mast's tween starts");
        EntityRecord r;
        std::string error;
        check(capture_entity(written, mast, r, error) && r.has_origin && r.child, "the mast's record says that it was a child");
        EntityRecord back;
        check(parse_record_text(record_text(r), back, error) && back.child, "and says so when read back: " + error);
        const ecs::Entity loaded = read.create<scene::Transform>();
        MigrationReport report;
        check(apply_record(read, loaded, back, report), "the mast's record applies before it has a parent");
        (void)apply(read, b, capture(written, a));
        check(ecs::set_parent(read, loaded, b.ship), "the load links it");
        check(std::memcmp(written.get_read<scene::Transform>(mast), read.get_read<scene::Transform>(loaded), sizeof(scene::Transform)) == 0 &&
                  same_targets(*written.get_read<tween::TweenPosition>(mast), *read.get_read<tween::TweenPosition>(loaded)),
              std::string(scene::world_space_name(space)) + ": its Transform and its tween are its parent's coordinates, bit for bit");
    }
}

// Bug: a joint a record brought after a move of the origin outside a step was mapped again by the next step.
JAGE_TEST(places, a_joint_applied_after_a_move_between_two_steps_is_mapped_once) {
    for (const scene::WorldSpace space : kSpaces) {
        ecs::World written, read;
        stand(written, space, kFirst);
        stand(read, space, kAuthored);
        const Bodies a = make(written), b = make_bare(read);
        const Places before = places(written, a);
        const std::vector<EntityRecord> rs = capture(written, a);
        // a post of the reading world's own, which the move itself has to map once
        const ecs::Entity own = read.create<scene::Transform, jage::physics::Joint>();
        read.get<jage::physics::Joint>(own)->anchor_b = {7, 8, 9};
        const Vec3d own_at = scene::to_world(read, Vec3{7, 8, 9});
        jage::physics::step(read, 1.0f / 60);
        check(jage::geo::rebase_origin_immediate(read, scene::to_world(read, kSecond)), "the origin moves between two steps");
        (void)apply(read, b, rs);
        jage::physics::step(read, 1.0f / 60);
        jage::physics::step(read, 1.0f / 60);
        const Places after = places(read, b);
        const double own_off = apart(scene::to_world(read, read.get_read<jage::physics::Joint>(own)->anchor_b), own_at);
        const std::string where = std::string(scene::world_space_name(space)) + ": ";
        check(apart(before.anchor, after.anchor) < 5e-3 && angle(before.anchor_turn, after.anchor_turn) < 1e-5, where + "the record's anchor is where it was after the steps, off by " + std::to_string(apart(before.anchor, after.anchor)) + " m");
        check(apart(before.velocity, after.velocity) < 1e-4, where + "the camera's spring keeps its direction");
        check(own_off < 5e-3, where + "the world's own anchor was mapped once, off by " + std::to_string(own_off) + " m");
        jage::physics::release(read);
    }
}

// Bug: the step after a move outside a step took the moved origin for one written by hand and mapped roots, tweens and anchors again.
JAGE_TEST(places, a_move_outside_a_step_is_mapped_once_under_a_floating_origin) {
    struct Heard {
        int moves = 0, restores = 0;
        static void on(const jage::geo::OriginShift& s, void* user) { ++(s.restored ? static_cast<Heard*>(user)->restores : static_cast<Heard*>(user)->moves); }
    };
    for (const scene::WorldSpace space : kSpaces) {
        // two worlds through the same steps: one's origin moves, the twin's stays, and the tweens run alike in both
        struct Run {
            ecs::World w;
            std::unique_ptr<jage::sim::Simulation> sim;
            std::unique_ptr<jage::geo::FloatingOrigin> origin;
            Heard heard;
            Bodies b;
            explicit Run(scene::WorldSpace space) {
                scene::link_builtin_components();
                sim = std::make_unique<jage::sim::Simulation>(w, 60);
                origin = space == scene::WorldSpace::Flat ? jage::geo::FloatingOrigin::flat(*sim) : std::make_unique<jage::geo::FloatingOrigin>(*sim, g::to_ecef({54.5, 10.5, 0}));
                check(origin->valid(), "the floating origin stands: " + origin->error());
                origin->sync_transforms();
                (void)origin->add_listener(&Heard::on, &heard);
                b = make(w);
                steps(1);
            }
            ~Run() { jage::physics::release(w); }
            void steps(std::uint64_t n) {
                (void)sim->run(n);
                jage::physics::step(w, 1.0f / 60);
            }
        };
        Run moved(space), twin(space);
        check(jage::geo::rebase_origin_immediate(moved.w, scene::to_world(moved.w, kFirst)), "the origin moves outside a step");
        moved.steps(2);
        twin.steps(2);
        const std::string where = std::string(scene::world_space_name(space)) + ": ";
        const auto [metres, radians] = off(places(twin.w, twin.b), places(moved.w, moved.b));
        check(metres < 5e-3 && radians < 1e-5, where + "the root, the tween and the anchor are where the twin's are, off by " + std::to_string(metres) + " m and " + std::to_string(radians) + " rad");
        check(moved.heard.moves == 1 && moved.heard.restores == 0, where + "the listeners heard the move once, not " + std::to_string(moved.heard.moves) + " times");
        moved.origin->request(scene::to_world(moved.w, kSecond));
        moved.steps(2);
        twin.steps(2);
        const auto [metres_then, radians_then] = off(places(twin.w, twin.b), places(moved.w, moved.b));
        check(metres_then < 5e-3 && radians_then < 1e-5 && moved.heard.moves == 2, where + "a requested move after it is mapped once as well, off by " + std::to_string(metres_then) + " m");
    }
}

// Bug: the origin entity's record brought its SceneOrigin along, and the step took the origin it wrote for a move already mapped.
JAGE_TEST(places, the_origins_own_record_moves_a_running_world_and_its_roots_follow) {
    for (const scene::WorldSpace space : kSpaces) {
        ecs::World w;
        scene::link_builtin_components();
        jage::sim::Simulation sim(w, 60);
        const std::unique_ptr<jage::geo::FloatingOrigin> origin = space == scene::WorldSpace::Flat ? jage::geo::FloatingOrigin::flat(sim) : std::make_unique<jage::geo::FloatingOrigin>(sim, g::to_ecef({54.5, 10.5, 0}));
        check(origin->valid(), "the floating origin stands: " + origin->error());
        origin->sync_transforms();
        const ecs::Entity ship = w.create<scene::Transform, scene::WorldPosition>(), crate = w.create<scene::Transform>();
        check(scene::place_root_local(w, ship, {40, 2, -30}, {}), "the ship stands");
        w.get<scene::Transform>(crate)->position = {55, 3, -20};
        (void)sim.run(1);
        EntityRecord r;
        std::string error;
        check(capture_entity(w, origin->entity(), r, error), "the origin's entity is captured: " + error);
        const Vec3d first = origin->state().ecef;
        origin->request(scene::to_world(w, kFirst));
        (void)sim.run(2);
        const Vec3d ship_at = scene::to_world(w, w.get_read<scene::Transform>(ship)->position), crate_at = scene::to_world(w, w.get_read<scene::Transform>(crate)->position);
        MigrationReport report;
        check(apply_record(w, origin->entity(), r, report), "the origin's record applies");
        (void)sim.run(2);
        const std::string where = std::string(scene::world_space_name(space)) + ": ";
        check(apart(origin->state().ecef, first) == 0 && apart(scene::find_scene_origin(w)->ecef, first) == 0, where + "the origin is the record's again");
        const double ship_off = apart(scene::to_world(w, w.get_read<scene::Transform>(ship)->position), ship_at), crate_off = apart(scene::to_world(w, w.get_read<scene::Transform>(crate)->position), crate_at);
        check(ship_off < 5e-3 && crate_off < 5e-3, where + "the ship and the crate are where they were, off by " + std::to_string(ship_off) + " m and " + std::to_string(crate_off) + " m");
    }
}

// A body's velocities are directions of the local frame: a Geodetic record's turn with the origins' frames.
JAGE_TEST(places, a_bodys_velocities_keep_their_direction_under_another_origin) {
    ecs::World written, read;
    stand(written, scene::WorldSpace::Geodetic, kFirst);
    stand(read, scene::WorldSpace::Geodetic, Vec3{-200000, 0, 500000});
    const ecs::Entity ball = written.create<scene::Transform, jage::physics::RigidBody>();
    written.get<scene::Transform>(ball)->position = {5, 1, -3};
    jage::physics::RigidBody& body = *written.get<jage::physics::RigidBody>(ball);
    body.linear_velocity = {30, 0, 40};
    body.angular_velocity = {0, 2, 1};
    const Vec3d linear = scene::to_world_direction(written, body.linear_velocity), angular = scene::to_world_direction(written, body.angular_velocity);
    EntityRecord r;
    std::string error;
    check(capture_entity(written, ball, r, error), "the ball is captured: " + error);
    const ecs::Entity loaded = read.create<scene::Transform>();
    MigrationReport report;
    check(apply_record(read, loaded, r, report), "the ball's record applies");
    const jage::physics::RigidBody* now = read.get_read<jage::physics::RigidBody>(loaded);
    check(now != nullptr, "the ball has its body");
    if (now == nullptr) return;
    const double linear_off = apart(scene::to_world_direction(read, now->linear_velocity), linear), angular_off = apart(scene::to_world_direction(read, now->angular_velocity), angular);
    const double unturned = apart(scene::to_world_direction(read, body.linear_velocity), linear);
    check(linear_off < 1e-3 && angular_off < 1e-4, "the velocities point where they pointed, off by " + std::to_string(linear_off) + " m/s and " + std::to_string(angular_off) + " rad/s");
    check(unturned > 1.0, "and the frames differ enough to show it: unturned it is off by " + std::to_string(unturned) + " m/s");
}

// An AffineTransform is saved and wins over the Transform: a root's is mapped with it.
JAGE_TEST(places, a_roots_affine_transform_is_mapped_with_its_transform) {
    for (const scene::WorldSpace space : kSpaces) {
        ecs::World written, read;
        stand(written, space, kFirst);
        stand(read, space, kSecond);
        const ecs::Entity crate = written.create<scene::Transform, scene::AffineTransform>();
        written.get<scene::Transform>(crate)->position = {12, 3, -7};
        scene::AffineTransform& sheared = *written.get<scene::AffineTransform>(crate);
        sheared.matrix[3] = 0.5;
        sheared.matrix[9] = 12;
        sheared.matrix[10] = 3;
        sheared.matrix[11] = -7;
        const Vec3d at = scene::to_world(written, Vec3{12, 3, -7});
        const Vec3d axis = scene::to_world_direction(written, Vec3{0.5f, 1, 0});
        EntityRecord r;
        std::string error;
        check(capture_entity(written, crate, r, error), "the crate is captured: " + error);
        const ecs::Entity loaded = read.create<scene::Transform>();
        MigrationReport report;
        check(apply_record(read, loaded, r, report), "the crate's record applies");
        const scene::AffineTransform now = *read.get_read<scene::AffineTransform>(loaded);
        const Vec3d now_at = scene::to_world(read, Vec3{static_cast<float>(now.matrix[9]), static_cast<float>(now.matrix[10]), static_cast<float>(now.matrix[11])});
        const Vec3d now_axis = scene::to_world_direction(read, Vec3{static_cast<float>(now.matrix[3]), static_cast<float>(now.matrix[4]), static_cast<float>(now.matrix[5])});
        check(apart(now_at, at) < 5e-3 && apart(now_axis, axis) < 1e-5, std::string(scene::world_space_name(space)) + ": the matrix stands and leans where it did, off by " + std::to_string(apart(now_at, at)) + " m");
        check(apart(scene::to_world(read, read.get_read<scene::Transform>(loaded)->position), at) < 5e-3, "and so does the Transform");
    }
}

// A Geodetic world without an origin has no frame to map into: the places stay and are named.
JAGE_TEST(places, a_world_without_an_origin_names_the_places_it_cannot_map) {
    ecs::World written, read;
    stand(written, scene::WorldSpace::Geodetic, kFirst);
    scene::set_world_space(read, scene::WorldSpace::Geodetic);
    const Bodies a = make(written);
    const ecs::Entity post = read.create<scene::Transform>();
    const std::vector<EntityRecord> rs = capture(written, a);
    MigrationReport report;
    check(apply_record(read, post, rs[1], report), "the post's record applies");
    check(same_bits(read.get_read<jage::physics::Joint>(post)->anchor_b, written.get_read<jage::physics::Joint>(a.post)->anchor_b) && report.mapped_places == 0, "the anchor stays as written");
    check(names(report, "body/1: Joint.anchor_b") && names(report, "body/1: Joint.rotation_b"), "the anchor and its frame are named");
}

JAGE_TEST(places, a_record_whose_origin_is_no_place_is_refused) {
    for (const std::string_view origin : {R"([1,2])", R"("here")", R"([1,2,"3"])", R"([1,2,null])"}) {
        const std::string text = R"({"format":"jage-save","version":1,"key":"k","prefab":"","stable":"0","saved":0,"build":"","components":[],"origin":)" + std::string(origin) + "}";
        EntityRecord r;
        std::string error;
        check(!parse_record_text(text, r, error) && error == "the record's origin is no place of three numbers", "an origin of " + std::string(origin) + " is refused: " + error);
    }
    EntityRecord r;
    std::string error;
    check(!parse_record_text(R"({"format":"jage-save","version":1,"key":"k","prefab":"","stable":"0","saved":0,"build":"","components":[],"origin":[1,2,3],"child":1})", r, error) && error == "the record's child mark is no boolean", "a child mark that is no boolean is refused: " + error);
}

// A walking NavAgent and its NavPath saved under one origin and read under another keep their world places and arrive.
JAGE_TEST(places, a_walking_nav_agent_record_maps_its_places_under_another_origin) {
    namespace nav = jage::navigation;
    nav::NavSettings settings;
    nav::BakeTriangles floor;
    floor.vertices = {{-10, 0, -10}, {-10, 0, 110}, {110, 0, 110}, {110, 0, -10}};
    floor.indices = {0, 1, 2, 0, 2, 3};
    nav::TileSet tiles;
    tiles.settings_hash = nav::settings_hash(settings);
    tiles.profiles.resize(1);
    tiles.profiles[0].profile = nav::profile_of(settings, 0);
    std::string error;
    check(nav::bake_tiles(settings, 0, floor, nav::tiles_touched(tiles.profiles[0].profile, floor), tiles.profiles[0].tiles, error), "nav floor bakes: " + error);
    for (const scene::WorldSpace space : kSpaces) {
        ecs::World written, read;
        stand(written, space, kFirst);
        stand(read, space, kSecond);
        check(nav::load_tile_set(written, tiles, error) && nav::load_tile_set(read, tiles, error), "nav tiles load: " + error);
        jage::sim::Simulation sim_w(written, 30), sim_r(read, 30);
        const scene::GridFrame gw(written);
        const Vec3d start_world = gw.to_world({10, 0, 10}), goal_world = gw.to_world({80, 0, 10});
        const ecs::Entity aw = written.create<scene::Transform, scene::WorldPosition, nav::NavAgent, nav::NavPath>();
        check(scene::place_root_local(written, aw, scene::to_local(written, start_world), {}), "agent stands");
        check(nav::set_destination(written, aw, scene::to_local(written, goal_world)), "destination sets");
        int steps = 0;
        for (; steps < 180; ++steps) {
            sim_w.step_once();
            const nav::NavAgent& a = *written.get_read<nav::NavAgent>(aw);
            if (a.state == nav::NavAgentState::Moving && !a.corridor.empty() && apart(scene::to_world(written, written.get_read<scene::Transform>(aw)->position), start_world) >= 8.0) break;
        }
        check(steps < 180, "agent walks before capture");
        const nav::NavAgent& before_a = *written.get_read<nav::NavAgent>(aw);
        const nav::NavPath& before_p = *written.get_read<nav::NavPath>(aw);
        const Vec3d saved_dest = scene::to_world(written, before_a.destination);
        const Vec3d saved_goal = scene::to_world(written, before_a.path_goal);
        const Vec3d saved_mesh = scene::to_world(written, before_a.mesh_position);
        const Vec3d saved_corner = scene::to_world(written, before_a.corner);
        const Vec3d saved_from = scene::to_world(written, before_p.from);
        const Vec3d saved_to = scene::to_world(written, before_p.to);
        EntityRecord rec, parsed;
        check(capture_entity(written, aw, rec, error), "agent record captures: " + error);
        rec.key = "nav/0";
        check(parse_record_text(record_text(rec), parsed, error), "agent record round-trips: " + error);
        const ecs::Entity ar = read.create<scene::Transform, scene::WorldPosition, nav::NavAgent, nav::NavPath>();
        MigrationReport report;
        check(apply_record(read, ar, parsed, report), "agent record applies under second origin");
        check(report.mapped_places >= 6 && report.unmapped.empty(), "navigation places were mapped");
        const nav::NavAgent& after_a = *read.get_read<nav::NavAgent>(ar);
        const nav::NavPath& after_p = *read.get_read<nav::NavPath>(ar);
        check(apart(scene::to_world(read, after_a.destination), saved_dest) < 5e-3, "destination maps to same world place");
        check(apart(scene::to_world(read, after_a.path_goal), saved_goal) < 5e-3, "path_goal maps to same world place");
        check(apart(scene::to_world(read, after_a.mesh_position), saved_mesh) < 5e-3, "mesh_position maps to same world place");
        check(apart(scene::to_world(read, after_a.corner), saved_corner) < 5e-3, "corner maps to same world place");
        check(apart(scene::to_world(read, after_p.from), saved_from) < 5e-3 && apart(scene::to_world(read, after_p.to), saved_to) < 5e-3, "NavPath endpoints map");
        int rest = 0;
        for (; rest < 1200; ++rest) {
            sim_r.step_once();
            if (read.get_read<nav::NavAgent>(ar)->state == nav::NavAgentState::Arrived) break;
        }
        const double end_err = apart(scene::to_world(read, read.get_read<scene::Transform>(ar)->position), goal_world);
        check(read.get_read<nav::NavAgent>(ar)->state == nav::NavAgentState::Arrived && end_err < 0.15, "loaded agent arrives at same world destination, off by " + std::to_string(end_err) + " m");
        if (space == scene::WorldSpace::Geodetic) {
            ecs::World no_origin;
            scene::set_world_space(no_origin, scene::WorldSpace::Geodetic);
            const ecs::Entity bare = no_origin.create<scene::Transform, nav::NavAgent, nav::NavPath>();
            MigrationReport unmapped;
            check(apply_record(no_origin, bare, parsed, unmapped), "record applies without origin");
            check(unmapped.mapped_places == 0 && names(unmapped, "nav/0: NavAgent.destination") && names(unmapped, "nav/0: NavAgent.path_goal"), "unmapped navigation places are named");
        }
    }
}
