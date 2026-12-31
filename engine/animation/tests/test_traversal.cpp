// Traversal (manual chapter 32, "Traversal"): a capsule runs at blocks and walls, steps, vaults or mantles onto them with the
// hand on the edge through motion warping, or is refused with the reason.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/animation/motion_matching.hpp"
#include "jage/character/third_person.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/persist/records.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "traversal_rig.hpp"

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace ph = jage::physics;
namespace sc = jage::scene;
using namespace traversal_rig;

namespace {

constexpr float kPi = 3.14159265f;
an::Quat yaw(float radians) { return an::qaxis_angle({0, 1, 0}, radians); }
float degrees(float radians) { return radians * 180.0f / kPi; }
double mm(float metres) { return static_cast<double>(metres) * 1000.0; }

// A capsule with the character motor and an animator beside it that moves it by root motion (Expose), on a floor at y 0.
struct Runner {
    ecs::World world;
    ecs::Entity capsule, animator;
    std::vector<ecs::Entity> solids;
    // `alone`: the animator stands on the capsule's own entity
    explicit Runner(bool alone = false, an::RootMotionMode mode = an::RootMotionMode::Expose) {
        solid({0, -0.25f, 0}, {40, 0.5f, 40});
        capsule = world.create<sc::Transform, ph::CharacterMotor>();
        if (alone) {
            animator = capsule;
            for (const ecs::TypeId t : {ecs::type_id<an::Animator>(), ecs::type_id<an::Traversal>(), ecs::type_id<an::MotionWarp>(), ecs::type_id<sc::LocalToWorld>()}) (void)world.add(capsule, t);
        } else animator = world.create<an::Animator, an::Traversal, an::MotionWarp, sc::Transform, sc::LocalToWorld>();
        an::Animator* a = world.get<an::Animator>(animator);
        a->graph.id = kGraph;
        a->avatar.id = kAvatar;
        a->root_motion_mode = mode;
        if (!alone) world.get<an::MotionWarp>(animator)->mover.id = capsule.id();
    }
    ~Runner() { ph::release(world); }
    ecs::Entity solid(an::Vec3 centre, an::Vec3 size, an::Quat rotation = {}) {
        const ecs::Entity x = world.create<sc::Transform, ph::Collider>();
        world.get<sc::Transform>(x)->position = centre;
        world.get<sc::Transform>(x)->rotation = rotation;
        world.get<ph::Collider>(x)->size = size;
        solids.push_back(x);
        return x;
    }
    // a block `h` high whose near face is `ahead` metres before the capsule's axis along +z, `depth` deep
    ecs::Entity block(float h, float ahead, float depth = 2, float width = 3) { return solid({0, h * 0.5f, ahead + depth * 0.5f}, {width, h, depth}); }
    sc::Transform& mover() { return *world.get<sc::Transform>(capsule); }
    void settle() {
        ph::sync(world);
        ph::MotorInput idle;
        idle.gait = ph::Gait::Idle;
        for (int k = 0; k < 10; ++k) (void)ph::motor_step(world, capsule, idle, 1.0f / 60.0f);
    }
    bool motor_moved = false;
    void tick(double dt) {
        ph::step(world, static_cast<float>(dt));
        an::traversal_before_tick(world);
        an::tick_world(world, dt);
        an::traversal_after_tick(world);
        ph::MotorInput idle;
        idle.gait = ph::Gait::Idle;
        motor_moved = ph::motor_step(world, capsule, idle, static_cast<float>(dt));
    }
    bool motor_on() { return world.component_enabled(capsule, ecs::type_id<ph::CharacterMotor>()); }
    bool cancelled() { return std::any_of(state().events.begin(), state().events.end(), [](const an::TraversalEvent& e) { return e.kind == an::TraversalEventKind::Cancelled; }); }
    const an::TraversalState& state() { return *world.get_read<an::TraversalState>(animator); }
    an::WarpTarget* target(const char* name) {
        for (an::WarpTarget& t : world.get<an::MotionWarp>(animator)->targets) if (t.name == jage::schema::intern(name)) return &t;
        return nullptr;
    }
    const an::Clip& clip(const char* name) {
        for (const an::Clip& c : an::definition_of(world, animator)->clips) if (c.name == name) return c;
        return an::definition_of(world, animator)->clips[0];
    }
    float clip_time(const char* name) {
        const auto d = an::definition_of(world, animator);
        const an::StateInfo info = an::current_state(*d, *world.get_read<an::AnimatorState>(animator), 0, std::span<const float>());
        return std::min(static_cast<float>(info.normalized_time), 1.0f) * clip(name).duration;
    }
    // the left hand in the world, the animator drawn at the capsule
    an::Vec3 hand() {
        const sc::Transform& t = mover();
        if (sc::LocalToWorld* l = world.get<sc::LocalToWorld>(animator)) l->value = sc::local_matrix(t);
        an::present_world(world, 1.0f, 1.0f / 60.0f);
        const an::Skeleton rig = biped();
        an::Pose model;
        rig.to_model(an::last_pose(world, animator), model);
        return an::drawn_world(world, animator).transform_point(model[static_cast<std::size_t>(rig.find("LeftHand"))].t);
    }
};

const char* clip_name(an::TraversalAction a) { return a == an::TraversalAction::Step ? "Step" : a == an::TraversalAction::Vault ? "Vault" : "Mantle"; }

struct Run {
    an::TraversalFind find;
    float hand = -1;        // the worst distance of the hand from its edge point over the pin's full weight; -1 without a pin
    int held = 0;           // frames measured
    float landing = 1e9f;   // the capsule from the last target, carried on by the clip after its window
    float turn = 1e9f;      // degrees, the same for the facing
    bool landed = false, handed_back = false, grounded = false;
    bool motor_held = true; // the motor left the capsule alone while the action ran
    an::Vec3 end{};
};

// Starts the action looking along `forward` and runs it at `hz` until the capsule is handed back, `each_tick` before every tick.
template <typename Moved>
Run traverse(Runner& r, an::Vec3 forward, double hz, Moved&& each_tick) {
    Run out;
    out.find = an::start_traversal(r.world, r.animator, forward);
    if (out.find.action == an::TraversalAction::None) return out;
    const char* name = clip_name(out.find.action);
    const an::Clip& clip = r.clip(name);
    const an::WarpWindow* pinned = nullptr;
    const an::WarpWindow* last = nullptr;
    for (const an::WarpWindow& w : clip.warp) {
        if (!w.pin.empty()) pinned = &w;
        if (last == nullptr || w.end > last->end) last = &w;
    }
    const double dt = 1.0 / hz;
    const auto goal_of = [&](const an::WarpTarget& t) { return sc::to_local(sc::find_scene_origin(r.world), {t.position, t.rotation}); };
    for (int k = 0; k < static_cast<int>(3.0 * hz) && r.state().active; ++k) {
        each_tick(r);
        r.tick(dt);
        out.motor_held = out.motor_held && (!r.state().active || !r.motor_moved);
        const float time = r.clip_time(name);
        if (pinned != nullptr && r.state().active) {
            const an::WarpTarget* t = r.target(pinned->target.c_str());
            if (t != nullptr && time >= pinned->pin_start + pinned->pin_blend + 1e-4f && time <= pinned->pin_end - pinned->pin_blend - 1e-4f) {
                const sc::Transform goal = goal_of(*t);
                const an::Vec3 edge = an::add(goal.position, an::qrotate(goal.rotation, an::Vec3{pinned->pin_offset[0], pinned->pin_offset[1], pinned->pin_offset[2]}));
                out.hand = std::max(out.hand, an::length(an::sub(r.hand(), edge)));
                ++out.held;
            }
        }
        const an::WarpTarget* t = r.target(last->target.c_str());
        if (t != nullptr && t->result == an::WarpResult::Landed && !out.landed) {
            out.landed = true;
            const an::RootDelta after = an::root_motion(clip, std::min(last->end, clip.duration), time);
            const sc::Transform goal = goal_of(*t);
            const an::Vec3 want = an::add(goal.position, an::qrotate(goal.rotation, after.position));
            const an::Quat facing = an::qmul(goal.rotation, after.rotation);
            out.landing = an::length(an::sub(r.mover().position, want));
            out.turn = degrees(an::qangle(an::qmul(an::qconj(facing), r.mover().rotation)));
        }
    }
    out.handed_back = !r.state().active;
    out.grounded = r.world.get_read<ph::CharacterMotor>(r.capsule)->grounded;
    out.end = r.mover().position;
    return out;
}
Run traverse(Runner& r, an::Vec3 forward, double hz) { return traverse(r, forward, hz, [](Runner&) {}); }

}  // namespace

// Blocks 0.4 to 2.5 m at 30 and 60 Hz: a step at 0.4, mantles from 0.75 on with hand and landing within 1 mm, the motor still
// during the action and on the top after it; 2.8 m is refused TooHigh.
JAGE_TEST(traversal, blocks_from_0_4_to_2_5_metres_are_stepped_or_mantled_with_the_hand_on_the_edge_and_2_8_is_refused) {
    register_assets();
    constexpr float kAhead = 0.6f;
    float worst_hand = 0, worst_landing = 0;
    bool all = true;
    for (const double hz : {30.0, 60.0}) {
        for (const float h : {0.4f, 0.75f, 1.0f, 1.25f, 1.75f, 2.25f, 2.5f, 2.8f}) {
            Runner r;
            r.block(h, kAhead);
            r.settle();
            const Run run = traverse(r, {0, 0, 1}, hz);
            const an::TraversalAction want = h > 2.6f ? an::TraversalAction::None : h <= 0.6f ? an::TraversalAction::Step : an::TraversalAction::Mantle;
            const bool refused_ok = want != an::TraversalAction::None || run.find.refusal == an::TraversalRefusal::TooHigh;
            // the hand's edge point lies on the block's top edge
            const an::Vec3 edge = run.find.edge;
            const bool on_edge = std::abs(edge.y - h) < 1e-4f && std::abs(edge.z - kAhead) < 1e-4f;
            const bool pinned = want == an::TraversalAction::Mantle;
            const float top = run.end.y;
            std::printf("    %2.0f Hz %.2f m: %s%s%s height %.4f, hand %.4f mm over %d frames, landing %.4f mm %.4f deg, end y %.4f, grounded %d, motor held %d\n", hz, static_cast<double>(h),
                        std::string(an::traversal_action_name(run.find.action)).c_str(), run.find.action == an::TraversalAction::None ? " " : "",
                        run.find.action == an::TraversalAction::None ? std::string(an::traversal_refusal_name(run.find.refusal)).c_str() : "", static_cast<double>(run.find.height),
                        run.hand < 0 ? -1.0 : mm(run.hand), run.held, run.landed ? mm(run.landing) : -1.0, run.landed ? static_cast<double>(run.turn) : -1.0, static_cast<double>(top),
                        run.grounded ? 1 : 0, run.motor_held ? 1 : 0);
            bool ok = run.find.action == want && refused_ok;
            if (want != an::TraversalAction::None) {
                ok = ok && on_edge && run.landed && run.landing < 0.001f && run.turn < 0.01f && run.handed_back && run.grounded && run.motor_held && std::abs(top - h) < 0.03f;
                if (pinned) ok = ok && run.held > 0 && run.hand >= 0 && run.hand < 0.001f;
                worst_landing = std::max(worst_landing, run.landing);
                if (pinned) worst_hand = std::max(worst_hand, run.hand);
            }
            all = all && ok;
        }
    }
    std::printf("    worst hand %.4f mm, worst landing %.4f mm\n", mm(worst_hand), mm(worst_landing));
    JAGE_CHECK(all);
}

// A wall turned 30 degrees about the vertical: the action faces the edge's normal at the end, the hand on the slanted edge.
JAGE_TEST(traversal, a_wall_turned_30_degrees_is_mantled_facing_its_edge_normal) {
    register_assets();
    Runner r;
    const an::Quat turned = yaw(30 * kPi / 180);
    const an::Vec3 normal = an::qrotate(turned, {0, 0, -1});
    r.solid(an::add(an::Vec3{0, 0.75f, 0}, an::qrotate(turned, {0, 0, 0.6f + 1.0f})), {4, 1.5f, 2}, turned);
    r.settle();
    const Run run = traverse(r, {0, 0, 1}, 60);
    const an::Vec3 f = an::qrotate(r.mover().rotation, {0, 0, 1});
    const float off = degrees(std::acos(std::clamp(-an::dot(f, normal), -1.0f, 1.0f)));
    std::printf("    %s %s (axis %d asked %.4f), facing %.4f deg from the edge normal, hand %.4f mm over %d frames, landing %.4f mm\n", std::string(an::traversal_action_name(run.find.action)).c_str(),
                std::string(an::traversal_refusal_name(run.find.refusal)).c_str(), run.find.axis, static_cast<double>(run.find.asked), static_cast<double>(off), mm(run.hand), run.held, mm(run.landing));
    JAGE_CHECK(run.find.action == an::TraversalAction::Mantle && off < 0.01f && run.hand >= 0 && run.hand < 0.001f && run.landed && run.landing < 0.001f && run.grounded);
}

// A ceiling 1.2 m over a 1.5 m block leaves no room to stand: refused LowCeiling with the clearance it measured, nothing started.
JAGE_TEST(traversal, a_low_ceiling_over_a_block_is_refused_with_its_reason) {
    register_assets();
    Runner r;
    r.block(1.5f, 0.6f);
    r.solid({0, 1.5f + 1.2f + 0.1f, 1.6f}, {3, 0.2f, 2});
    r.settle();
    const an::TraversalFind f = an::start_traversal(r.world, r.animator, {0, 0, 1});
    const an::TraversalState& s = r.state();
    std::printf("    %s, clearance %.3f m, events %zu, active %d\n", std::string(an::traversal_refusal_name(f.refusal)).c_str(), static_cast<double>(f.clearance), s.events.size(), s.active ? 1 : 0);
    JAGE_CHECK(f.action == an::TraversalAction::None && f.refusal == an::TraversalRefusal::LowCeiling && std::abs(f.clearance - 1.2f) < 0.001f && !s.active && s.events.size() == 1 &&
               s.events[0].kind == an::TraversalEventKind::Refused && s.events[0].refusal == an::TraversalRefusal::LowCeiling &&
               r.world.component_enabled(r.capsule, ecs::type_id<ph::CharacterMotor>()));
}

// A wall 1 m high and 0.3 m thick is vaulted: the landing found behind it, the hand on its edge, the capsule on the landing.
JAGE_TEST(traversal, a_thin_wall_is_vaulted_onto_a_valid_far_landing) {
    register_assets();
    float worst_hand = 0, worst_landing = 0;
    bool all = true;
    for (const double hz : {30.0, 60.0}) {
        Runner r;
        r.block(1.0f, 0.6f, 0.3f);
        r.settle();
        const Run run = traverse(r, {0, 0, 1}, hz);
        std::printf("    %2.0f Hz: %s, depth %.4f, landing found %d at (%.3f, %.3f, %.3f), hand %.4f mm over %d frames, landing %.4f mm, end z %.3f\n", hz,
                    std::string(an::traversal_action_name(run.find.action)).c_str(), static_cast<double>(run.find.depth), run.find.landing_found ? 1 : 0,
                    static_cast<double>(run.find.landing.x), static_cast<double>(run.find.landing.y), static_cast<double>(run.find.landing.z), mm(run.hand), run.held, mm(run.landing),
                    static_cast<double>(run.end.z));
        all = all && run.find.action == an::TraversalAction::Vault && run.find.landing_found && std::abs(run.find.depth - 0.3f) < 0.001f && std::abs(run.find.landing.z - 1.5f) < 0.001f &&
              run.hand >= 0 && run.hand < 0.001f && run.landed && run.landing < 0.001f && run.grounded && run.end.z > 0.9f + 0.28f && std::abs(run.end.y) < 0.03f;
        worst_hand = std::max(worst_hand, run.hand);
        worst_landing = std::max(worst_landing, run.landing);
    }
    std::printf("    worst hand %.4f mm, worst landing %.4f mm\n", mm(worst_hand), mm(worst_landing));
    JAGE_CHECK(all);
}

// A block on a platform moving 0.8 m/s sideways: the targets ride with its body, the capsule lands on the moved target with the
// hand on the moved edge, and the motor stands on the platform afterwards, carried by it.
JAGE_TEST(traversal, a_moving_platform_carries_the_targets_and_the_capsule_lands_on_the_moved_one) {
    register_assets();
    Runner r;
    const ecs::Entity deck = r.block(1.25f, 0.6f);
    r.world.add(deck, ecs::type_id<ph::RigidBody>());
    r.world.get<ph::RigidBody>(deck)->motion = ph::MotionType::Kinematic;
    r.settle();
    const double dt = 1.0 / 60.0;
    const float x0 = r.world.get_read<sc::Transform>(deck)->position.x;
    bool stood = true;
    const Run run = traverse(r, {0, 0, 1}, 60, [&](Runner& x) {
        if (x.state().active) stood = stood && x.world.get_read<ph::CharacterMotor>(x.capsule)->ground.id == deck.id();
        x.world.get<sc::Transform>(deck)->position.x += static_cast<float>(0.8 * dt);
    });
    const float moved = r.world.get_read<sc::Transform>(deck)->position.x - x0;
    const ph::CharacterMotor& m = *r.world.get_read<ph::CharacterMotor>(r.capsule);
    for (int k = 0; k < 30; ++k) { r.world.get<sc::Transform>(deck)->position.x += static_cast<float>(0.8 * dt); r.tick(dt); }
    const float rode = r.mover().position.x - r.world.get_read<sc::Transform>(deck)->position.x;
    std::printf("    %s, platform moved %.3f m, hand %.4f mm over %d frames, landing %.4f mm, ground the deck %d, capsule against the deck after 30 more ticks %.4f m\n",
                std::string(an::traversal_action_name(run.find.action)).c_str(), static_cast<double>(moved), mm(run.hand), run.held, mm(run.landing), m.ground.id == deck.id() ? 1 : 0,
                static_cast<double>(rode - (run.end.x - (x0 + moved))));
    JAGE_CHECK(stood && run.find.action == an::TraversalAction::Mantle && moved > 0.5f && run.hand >= 0 && run.hand < 0.001f && run.landed && run.landing < 0.001f && run.grounded &&
               std::abs(rode - (run.end.x - (x0 + moved))) < 0.01f);
}

// every member of two finds, byte for byte
bool same_find(const an::TraversalFind& a, const an::TraversalFind& b) {
    auto eq = [](const auto& x, const auto& y) { return std::memcmp(&x, &y, sizeof x) == 0; };
    bool same = a.action == b.action && a.refusal == b.refusal && a.hit == b.hit && eq(a.face_point, b.face_point) && eq(a.face_normal, b.face_normal) && eq(a.face_distance, b.face_distance) &&
                a.obstacle == b.obstacle && a.body == b.body && a.stable_id == b.stable_id && eq(a.direction, b.direction) && eq(a.height, b.height) && eq(a.depth, b.depth) && eq(a.edge, b.edge) &&
                eq(a.top_normal, b.top_normal) && eq(a.clearance, b.clearance) && a.landing_found == b.landing_found && eq(a.landing, b.landing) && a.target_count == b.target_count;
    for (std::uint32_t i = 0; i < a.target_count; ++i) same = same && a.targets[i].name == b.targets[i].name && eq(a.targets[i].position, b.targets[i].position) && eq(a.targets[i].rotation, b.targets[i].rotation);
    return same;
}

// The mantle onto 1.75 m at 30 and 60 Hz ends at the same place; the same inputs give the same decision and targets bit for bit.
JAGE_TEST(traversal, thirty_and_sixty_hertz_agree_and_the_query_is_bit_identical) {
    register_assets();
    Runner a, b;
    a.block(1.75f, 0.6f);
    b.block(1.75f, 0.6f);
    a.settle();
    b.settle();
    const Run x = traverse(a, {0, 0, 1}, 30), y = traverse(b, {0, 0, 1}, 60);
    const float apart = an::length(an::sub(x.end, y.end));
    Runner c;
    c.block(1.75f, 0.6f);
    c.settle();
    const an::TraversalFind f1 = an::find_traversal(c.world, c.animator, {0, 0, 1}), f2 = an::find_traversal(c.world, c.animator, {0, 0, 1});
    std::printf("    30 against 60 Hz: %.4f mm apart; two queries equal %d\n", mm(apart), same_find(f1, f2) ? 1 : 0);
    JAGE_CHECK(apart < 0.001f && same_find(f1, f2) && f1.action == an::TraversalAction::Mantle && f1.target_count == 2);
}

// A solid object that hangs below the character is no face to climb and takes no room from the way over one.
JAGE_TEST(traversal, what_hangs_below_the_character_is_no_obstacle) {
    register_assets();
    Runner r;
    r.block(1.75f, 0.6f);
    r.settle();
    const an::TraversalFind bare = an::find_traversal(r.world, r.animator, {0, 0, 1});
    const ecs::Entity part = r.solid({0, 0.9f, 0}, {0.7f, 1.8f, 0.7f});
    ph::sync(r.world);
    const an::TraversalFind shut = an::find_traversal(r.world, r.animator, {0, 0, 1});
    JAGE_CHECK(ecs::set_parent(r.world, part, r.capsule));
    ph::sync(r.world);
    const an::TraversalFind carried = an::find_traversal(r.world, r.animator, {0, 0, 1});
    std::printf("    a box around him: action %d, below him: action %d, bare: action %d\n", static_cast<int>(shut.action), static_cast<int>(carried.action), static_cast<int>(bare.action));
    JAGE_CHECK(bare.action == an::TraversalAction::Mantle && !same_find(bare, shut) && same_find(bare, carried));
}

// A client that rolls back three ticks every tick, across the start too, restores what the engine restores (AnimatorState,
// MotionWarp, TraversalState, the capsule's Transform and CharacterMotor with its bit), never the Animator, and ends as the server.
JAGE_TEST(traversal, predicted_and_authoritative_traversals_end_the_same_bit_for_bit) {
    register_assets();
    const double dt = 1.0 / 60.0;
    constexpr int kStart = 10, kTicks = 190;
    Runner server, client;
    for (Runner* r : {&server, &client}) {
        r->block(1.75f, 0.6f);
        r->settle();
        (void)r->world.add(r->animator, ecs::type_id<an::TraversalState>());
        (void)r->world.add(r->animator, ecs::type_id<an::AnimatorState>());
    }
    const auto step = [&](Runner& r, int n) {
        if (n == kStart) (void)an::start_traversal(r.world, r.animator, {0, 0, 1});
        r.tick(dt);
    };
    for (int n = 0; n < kTicks; ++n) step(server, n);
    struct Saved { an::AnimatorState state; an::MotionWarp warp; an::TraversalState traversal; sc::Transform transform; ph::CharacterMotor motor; bool on; };
    std::vector<Saved> history;
    int rollbacks = 0, across = 0;
    ecs::World& w = client.world;
    const ecs::Entity e = client.animator, c = client.capsule;
    for (int n = 0; n < kTicks; ++n) {
        step(client, n);
        history.push_back(Saved{*w.get<an::AnimatorState>(e), *w.get<an::MotionWarp>(e), *w.get<an::TraversalState>(e), *w.get<sc::Transform>(c), *w.get<ph::CharacterMotor>(c),
                                w.component_enabled(c, ecs::type_id<ph::CharacterMotor>())});
        if (n < 3) continue;
        const Saved& s = history[static_cast<std::size_t>(n - 3)];
        *w.get<an::AnimatorState>(e) = s.state;
        *w.get<an::MotionWarp>(e) = s.warp;
        *w.get<an::TraversalState>(e) = s.traversal;
        *w.get<sc::Transform>(c) = s.transform;
        *w.get<ph::CharacterMotor>(c) = s.motor;
        w.set_component_enabled(c, ecs::type_id<ph::CharacterMotor>(), s.on);
        for (int k = n - 2; k <= n; ++k) step(client, k);
        ++rollbacks;
        if (n - 3 < kStart && kStart <= n) ++across;
    }
    const bool same = std::memcmp(&server.mover(), &client.mover(), sizeof(sc::Transform)) == 0;
    const bool root_server = an::root_motion_on(server.world, server.animator, *server.world.get_read<an::Animator>(server.animator));
    const bool root_client = an::root_motion_on(w, e, *w.get_read<an::Animator>(e));
    std::printf("    %d rollbacks, %d across the start; capsules equal %d at (%.6f, %.6f, %.6f); root motion after: server %d client %d\n", rollbacks, across, same ? 1 : 0,
                static_cast<double>(server.mover().position.x), static_cast<double>(server.mover().position.y), static_cast<double>(server.mover().position.z), root_server ? 1 : 0,
                root_client ? 1 : 0);
    JAGE_CHECK(rollbacks == kTicks - 3 && across == 3 && same && !client.state().active && !server.state().active && client.state().landed && !root_server && !root_client &&
               !w.get_read<an::Animator>(e)->apply_root_motion && server.mover().position.y > 1.7f);
}

// Two characters in one archetype, the second with its own mantle state: starting the first reads the first's settings, though
// the components the start adds move both rows.
JAGE_TEST(traversal, a_start_reads_its_own_settings_when_its_adds_move_the_rows_of_others) {
    register_assets();
    Runner r;
    const ecs::Entity other = r.world.create<an::Animator, an::Traversal, an::MotionWarp, sc::Transform, sc::LocalToWorld>();
    r.world.get<an::Animator>(other)->graph.id = kGraph;
    r.world.get<an::Traversal>(other)->mantle_state = jage::schema::intern("Climb");
    r.block(1.75f, 0.6f);
    r.settle();
    const Run run = traverse(r, {0, 0, 1}, 60);
    std::printf("    %s %s, hand %.4f mm, landing %.4f mm, the other's mantle state still Climb %d\n", std::string(an::traversal_action_name(run.find.action)).c_str(),
                std::string(an::traversal_refusal_name(run.find.refusal)).c_str(), mm(run.hand), mm(run.landing),
                r.world.get_read<an::Traversal>(other)->mantle_state == jage::schema::intern("Climb") ? 1 : 0);
    JAGE_CHECK(run.find.action == an::TraversalAction::Mantle && run.landed && run.landing < 0.001f && run.hand >= 0 && run.hand < 0.001f && run.handed_back && run.grounded);
}

// A mantle, then a vault by the same character: the mantle's warp targets leave MotionWarp at its end, so the vault's three find
// their room, land and finish grounded.
JAGE_TEST(traversal, a_vault_after_a_mantle_lands_with_all_its_targets) {
    register_assets();
    Runner r;
    r.block(1.25f, 0.6f);
    r.solid({10, 0.5f, 0.75f}, {3, 1, 0.3f});
    r.settle();
    const Run mantle = traverse(r, {0, 0, 1}, 60);
    const std::size_t after_mantle = r.world.get_read<an::MotionWarp>(r.animator)->targets.size();
    r.mover().position = {10, 0, 0};
    r.mover().rotation = {};
    r.world.get<ph::CharacterMotor>(r.capsule)->ground = {};
    r.world.get<ph::CharacterMotor>(r.capsule)->grounded = false;
    r.settle();
    const Run vault = traverse(r, {0, 0, 1}, 60);
    bool finished = false, cancelled = false;
    for (const an::TraversalEvent& ev : r.state().events) {
        finished = finished || ev.kind == an::TraversalEventKind::Finished;
        cancelled = cancelled || ev.kind == an::TraversalEventKind::Cancelled;
    }
    std::printf("    mantle landed %d, %zu targets after it; vault %s landed %d, landing %.4f mm, hand %.4f mm, finished %d cancelled %d grounded %d\n", mantle.landed ? 1 : 0, after_mantle,
                std::string(an::traversal_action_name(vault.find.action)).c_str(), vault.landed ? 1 : 0, mm(vault.landing), mm(vault.hand), finished ? 1 : 0, cancelled ? 1 : 0,
                vault.grounded ? 1 : 0);
    JAGE_CHECK(mantle.landed && after_mantle == 0 && vault.find.action == an::TraversalAction::Vault && vault.landed && vault.landing < 0.001f && vault.hand >= 0 && vault.hand < 0.001f &&
               finished && !cancelled && vault.grounded);
}

// A railing 1 m high and 0.3 m thick under a ceiling 2.6 m up: the body crosses it bent, so it is vaulted; with the ceiling 1.95 m
// up the bent body does not fit over it: LowCeiling.
JAGE_TEST(traversal, a_railing_under_a_ceiling_is_vaulted_bent_and_refused_under_a_lower_one) {
    register_assets();
    bool all = true;
    for (const float ceiling : {2.6f, 1.95f}) {
        Runner r;
        r.block(1.0f, 0.6f, 0.3f);
        r.solid({0, ceiling + 0.1f, 1}, {6, 0.2f, 6});
        r.settle();
        const Run run = traverse(r, {0, 0, 1}, 60);
        std::printf("    ceiling %.2f m: %s %s, clearance %.3f m, landing %.4f mm, hand %.4f mm\n", static_cast<double>(ceiling), std::string(an::traversal_action_name(run.find.action)).c_str(),
                    std::string(an::traversal_refusal_name(run.find.refusal)).c_str(), static_cast<double>(run.find.clearance), mm(run.landing), mm(run.hand));
        if (ceiling > 2) all = all && run.find.action == an::TraversalAction::Vault && run.landed && run.landing < 0.001f && run.hand >= 0 && run.hand < 0.001f && run.grounded;
        else all = all && run.find.refusal == an::TraversalRefusal::LowCeiling && std::abs(run.find.clearance - 0.95f) < 0.001f;
    }
    JAGE_CHECK(all);
}

// A level whose floor and thin wall are one static body (a compound, as one mesh for a whole level is): the drop behind the wall
// ends the top, so the wall is vaulted rather than refused NoRoom.
JAGE_TEST(traversal, a_thin_wall_of_the_floors_own_body_is_vaulted) {
    register_assets();
    Runner r;
    const ecs::Entity level = r.solid({30, -0.25f, 0}, {10, 0.5f, 10});
    const ecs::Entity wall = r.solid({0, 0.75f, 0.75f}, {3, 1, 0.3f});
    JAGE_CHECK(ecs::set_parent(r.world, wall, level));
    (void)r.world.add(level, ecs::type_id<ph::RigidBody>());
    r.world.get<ph::RigidBody>(level)->motion = ph::MotionType::Static;
    r.mover().position = {30, 0, 0};
    r.settle();
    ph::Hit top, floor;
    const bool one = ph::raycast(r.world, {30, 3, 0.75f}, {0, -1, 0}, 5, top) && ph::raycast(r.world, {30, 3, -2}, {0, -1, 0}, 5, floor) && top.body == floor.body &&
                     std::abs(top.point.y - 1) < 0.001f;
    const Run run = traverse(r, {0, 0, 1}, 60);
    std::printf("    one body %d; %s %s, depth %.4f, landing found %d, landing %.4f mm, hand %.4f mm\n", one ? 1 : 0, std::string(an::traversal_action_name(run.find.action)).c_str(),
                std::string(an::traversal_refusal_name(run.find.refusal)).c_str(), static_cast<double>(run.find.depth), run.find.landing_found ? 1 : 0, mm(run.landing), mm(run.hand));
    JAGE_CHECK(one && run.find.action == an::TraversalAction::Vault && std::abs(run.find.depth - 0.3f) < 0.001f && run.landed && run.landing < 0.001f && run.hand >= 0 &&
               run.hand < 0.001f && run.grounded);
}

// Cancel mid-climb, and a game that plays another state: the capsule goes back to its motor where it is, airborne, the warp
// targets off, the root-motion switch restored and a Cancelled event; a second start while one runs is refused Busy.
JAGE_TEST(traversal, a_cancel_or_another_state_hands_the_capsule_back_airborne) {
    register_assets();
    for (const bool by_state : {false, true}) {
        Runner r;
        r.block(1.75f, 0.6f);
        r.settle();
        const an::TraversalFind f = an::start_traversal(r.world, r.animator, {0, 0, 1});
        const an::TraversalFind busy = an::start_traversal(r.world, r.animator, {0, 0, 1});
        for (int k = 0; k < 20; ++k) r.tick(1.0 / 60.0);
        const float y_before = r.mover().position.y;
        if (by_state) {
            JAGE_CHECK(an::play(*an::definition_of(r.world, r.animator), *r.world.get<an::AnimatorState>(r.animator), 0, "Idle", 0));
            an::traversal_before_tick(r.world);
            an::tick_world(r.world, 1.0 / 60.0);
            an::traversal_after_tick(r.world);
        } else JAGE_CHECK(an::cancel_traversal(r.world, r.animator));
        const an::TraversalState& s = r.state();
        const ph::CharacterMotor& m = *r.world.get_read<ph::CharacterMotor>(r.capsule);
        bool cancelled = false;
        for (const an::TraversalEvent& ev : s.events) cancelled = cancelled || ev.kind == an::TraversalEventKind::Cancelled;
        const bool targets_off = r.target("ledge") == nullptr && r.target("ledge_reach") == nullptr;
        std::printf("    %s: active %d, motor on %d grounded %d, root motion %d, targets off %d, cancelled %d, busy %s, capsule %.3f m up\n", by_state ? "another state" : "cancel", s.active ? 1 : 0,
                    r.world.component_enabled(r.capsule, ecs::type_id<ph::CharacterMotor>()) ? 1 : 0, m.grounded ? 1 : 0, an::root_motion_on(r.world, r.animator, *r.world.get_read<an::Animator>(r.animator)) ? 1 : 0,
                    targets_off ? 1 : 0, cancelled ? 1 : 0, std::string(an::traversal_refusal_name(busy.refusal)).c_str(), static_cast<double>(y_before));
        JAGE_CHECK(f.action == an::TraversalAction::Mantle && busy.refusal == an::TraversalRefusal::Busy && !s.active && cancelled && targets_off && !m.grounded &&
                   r.world.component_enabled(r.capsule, ecs::type_id<ph::CharacterMotor>()) && !an::root_motion_on(r.world, r.animator, *r.world.get_read<an::Animator>(r.animator)) && y_before > 0.05f);
    }
}

// A motion matched runner (its clip travels 4.5 m/s) mantles by the action's clip alone and is matched again after the hand-back.
JAGE_TEST(traversal, a_motion_matched_character_mantles_by_the_actions_clip_and_is_matched_again) {
    register_assets();
    const an::Skeleton rig = biped();
    const an::Clip running = travel_clip(rig, "Run", 4.5f);
    an::PoseDbDocument doc;
    doc.name = "traversal";
    doc.clips = {{"0000000000000001", 1u, true, 0.0f, 0.0f, 0.0f}};
    const an::Clip* clips[] = {&running};
    an::PoseDatabase db;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(an::build_pose_database(doc, rig, nullptr, clips, db, warnings, error));
    an::register_pose_database(kDatabase, db);
    Runner r;
    r.block(1.25f, 0.6f);
    r.settle();
    (void)r.world.add(r.animator, ecs::type_id<an::MotionMatcher>());
    r.world.get<an::MotionMatcher>(r.animator)->database.id = kDatabase;
    r.tick(1.0 / 60.0);
    const auto matched = [&] { return r.world.get_read<an::MotionMatchState>(r.animator)->active; };
    const bool before = matched();
    int during = -1;
    const Run run = traverse(r, {0, 0, 1}, 60, [&](Runner&) { during = during < 0 ? 0 : during + (matched() ? 1 : 0); });
    const an::Vec3 top = r.mover().position;
    r.tick(1.0 / 60.0);
    std::printf("    matched before %d, in %d ticks of the action, after %d; landing %.4f mm, hand %.4f mm, %.4f m from the top a tick later\n", before ? 1 : 0, during, matched() ? 1 : 0, mm(run.landing),
                mm(run.hand), static_cast<double>(an::length(an::sub(r.mover().position, top))));
    JAGE_CHECK(before && during == 0 && matched() && run.landed && run.landing < 0.001f && run.hand >= 0 && run.hand < 0.001f && run.grounded && an::length(an::sub(r.mover().position, top)) < 0.01f);
}

// Whatever stops the animator mid-mantle, or fells the character, ends the action in that tick: the motor drops the capsule to the
// floor in front of the block, and no left-over root motion moves it on.
JAGE_TEST(traversal, an_action_ends_when_its_animator_stops_or_its_character_falls) {
    register_assets();
    for (const char* why : {"animator off", "animator removed", "graph without an asset", "limp body", "entity disabled"}) {
        const std::string_view how = why;
        Runner r;
        r.block(1.75f, 0.6f);
        r.settle();
        JAGE_CHECK(an::start_traversal(r.world, r.animator, {0, 0, 1}).action == an::TraversalAction::Mantle);
        for (int k = 0; k < 20; ++k) r.tick(1.0 / 60.0);
        const an::Vec3 at = r.mover().position;
        if (how == "animator off") r.world.get<an::Animator>(r.animator)->enabled = false;
        else if (how == "animator removed") r.world.remove(r.animator, ecs::type_id<an::Animator>());
        else if (how == "graph without an asset") r.world.get<an::Animator>(r.animator)->graph.id = 0x7dff;
        else if (how == "entity disabled") r.world.set_enabled(r.animator, false);
        else {
            (void)r.world.add(r.animator, ecs::type_id<an::PhysicalAnimation>());
            r.world.get<an::PhysicalAnimation>(r.animator)->limp = true;
        }
        r.tick(1.0 / 60.0);
        const bool ended = !r.state().active && r.cancelled() && r.motor_on();
        for (int k = 0; k < 90; ++k) r.tick(1.0 / 60.0);
        const an::Vec3 now = r.mover().position;
        std::printf("    %s: ended %d, from (%.3f, %.3f) to (%.3f, %.3f), grounded %d\n", why, ended ? 1 : 0, static_cast<double>(at.z), static_cast<double>(at.y), static_cast<double>(now.z), static_cast<double>(now.y),
                    r.world.get_read<ph::CharacterMotor>(r.capsule)->grounded ? 1 : 0);
        JAGE_CHECK(ended && at.y > 0.05f && std::abs(now.y) < 0.03f && std::abs(now.z - at.z) < 0.05f && r.world.get_read<ph::CharacterMotor>(r.capsule)->grounded);
        const an::TraversalFind again = an::start_traversal(r.world, r.animator, {0, 0, 1});
        JAGE_CHECK(how == "graph without an asset" ? again.action == an::TraversalAction::None : again.refusal == an::TraversalRefusal::Disabled);
    }
}

// A crate far from the world's origin that is disabled, or loses its Collider, mid-mantle has no body to carry the targets: the
// action ends and the capsule stays by it.
JAGE_TEST(traversal, an_obstacle_without_its_body_ends_the_action_where_the_capsule_is) {
    register_assets();
    for (const bool disable : {true, false}) {
        Runner r;
        r.solid({200, -0.25f, 50}, {10, 0.5f, 10});
        const ecs::Entity crate = r.solid({200, 0.875f, 51.6f}, {3, 1.75f, 2});
        r.mover().position = {200, 0, 50};
        r.settle();
        JAGE_CHECK(an::start_traversal(r.world, r.animator, {0, 0, 1}).action == an::TraversalAction::Mantle);
        for (int k = 0; k < 20; ++k) r.tick(1.0 / 60.0);
        if (disable) r.world.set_enabled(crate, false);
        else r.world.remove(crate, ecs::type_id<ph::Collider>());
        float worst = 0;
        int ran = 0;
        for (int k = 0; k < 90; ++k) {
            const an::Vec3 was = r.mover().position;
            r.tick(1.0 / 60.0);
            ran += r.state().active ? 1 : 0;
            worst = std::max(worst, an::length(an::sub(r.mover().position, was)));
        }
        std::printf("    %s: %d ticks on, the longest tick %.3f m, capsule at (%.2f, %.2f, %.2f)\n", disable ? "disabled" : "without a Collider", ran, static_cast<double>(worst),
                    static_cast<double>(r.mover().position.x), static_cast<double>(r.mover().position.y), static_cast<double>(r.mover().position.z));
        JAGE_CHECK(ran <= 1 && worst < 0.2f && r.motor_on() && an::length(an::sub(r.mover().position, {200, 0, 50})) < 1);
    }
}

// The default root-motion mode: a capsule with its animator on another entity moves the capsule alone, one entity moves once.
JAGE_TEST(traversal, the_default_root_motion_mode_moves_the_character_once) {
    register_assets();
    for (const bool alone : {false, true}) {
        Runner r(alone, an::RootMotionMode::Apply);
        r.block(1.25f, 0.6f);
        r.settle();
        const Run run = traverse(r, {0, 0, 1}, 60);
        const an::Vec3 body = r.world.get_read<sc::Transform>(r.animator)->position;
        std::printf("    %s: landing %.4f mm, hand %.4f mm, the animator's own transform at (%.3f, %.3f)\n", alone ? "one entity" : "capsule and body", mm(run.landing), mm(run.hand),
                    static_cast<double>(body.z), static_cast<double>(body.y));
        JAGE_CHECK(run.landed && run.landing < 0.001f && run.hand >= 0 && run.hand < 0.001f && run.grounded && (alone || an::length(body) == 0));
    }
}

// A streamed static block has no body to carry the targets: a floating origin's move 20 ticks into the mantle takes them along, so
// the capsule lands where it lands without the move.
JAGE_TEST(traversal, a_floating_origin_move_takes_a_static_blocks_targets_along) {
    register_assets();
    ph::StaticRecord record;
    record.stable_id = 0x4000'0001;
    record.size = {3, 1.25f, 2};
    record.matrix[10] = 0.625f;
    record.matrix[11] = 1.6f;
    ph::StaticBlockDesc desc;
    desc.records = std::span<const ph::StaticRecord>(&record, 1);
    an::Vec3 landed[2];
    bool finished[2] = {false, false};
    for (const bool move : {false, true}) {
        Runner r;
        const ecs::Entity origin = r.world.create<sc::SceneOrigin>();
        r.world.get<sc::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
        sc::OriginWatch watch(r.world);
        (void)watch.moved();
        ph::PreparedBlock prepared;
        std::string error;
        JAGE_CHECK(ph::reserve_static_blocks(r.world, 1, 1, error) && ph::prepare_static_block(desc, prepared, error) &&
                   ph::commit_static_blocks(r.world, std::span<ph::PreparedBlock>(&prepared, 1), error));
        r.settle();
        jage::sim::Simulation sim(r.world, 60);
        const an::TraversalFind f = an::start_traversal(r.world, r.animator, {0, 0, 1});
        JAGE_CHECK(f.action == an::TraversalAction::Mantle && f.stable_id == record.stable_id && r.state().body.id == 0);
        (void)sim.run(20);
        if (move) {
            // the origin 1 km east and every root in the new frame, as geo-origin writes them
            r.world.get<sc::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
            (void)watch.moved();
            for (const ecs::Entity e : {r.solids[0], r.capsule, r.animator}) {
                sc::Transform& t = *r.world.get<sc::Transform>(e);
                t.position = watch.map(t.position);
                t.rotation = watch.map_rotation(t.rotation);
            }
        }
        for (int k = 0; k < 180 && r.state().active; ++k) {
            (void)sim.run(1);
            for (const an::TraversalEvent& e : r.state().events) finished[move ? 1 : 0] = finished[move ? 1 : 0] || e.kind == an::TraversalEventKind::Finished;
        }
        landed[move ? 1 : 0] = r.mover().position;
        if (move) landed[0] = watch.map(landed[0]);
    }
    const float apart = an::length(an::sub(landed[0], landed[1]));
    std::printf("    finished %d without and %d with the move, %.3f mm apart\n", finished[0] ? 1 : 0, finished[1] ? 1 : 0, mm(apart));
    JAGE_CHECK(finished[0] && finished[1] && apart < 0.002f);
}

// A character with a WorldPosition, its Transform written from that position before every step as geo-transforms does, climbs by clip
// to where it climbs without an origin, and a move of the origin by 1 km in the middle changes nothing in the world.
JAGE_TEST(traversal, a_character_with_a_world_position_climbs_by_clip_in_every_space_and_over_an_origins_move) {
    register_assets();
    struct Way { const char* name; sc::WorldSpace space; bool moves; };
    an::Vec3 plain{};
    for (const Way& way : {Way{"no origin", sc::WorldSpace::Local, false}, Way{"flat", sc::WorldSpace::Flat, false}, Way{"flat, moved", sc::WorldSpace::Flat, true},
                           Way{"geodetic", sc::WorldSpace::Geodetic, false}, Way{"geodetic, moved", sc::WorldSpace::Geodetic, true}}) {
        const bool placed = way.space != sc::WorldSpace::Local;
        const jage::core::Vec3d from = way.space == sc::WorldSpace::Geodetic ? jage::core::Vec3d{6378137.0, 0, 0} : jage::core::Vec3d{700'000.0, 0, 400'000.0};
        Runner r;
        r.block(1.25f, 0.6f);
        ecs::Entity origin{};
        if (placed) {
            origin = r.world.create<sc::SceneOrigin>();
            r.world.get<sc::SceneOrigin>(origin)->ecef = from;
            r.world.get<sc::SceneOrigin>(origin)->space = way.space;
            (void)r.world.add(r.capsule, ecs::type_id<sc::WorldPosition>());
            *r.world.get<sc::WorldPosition>(r.capsule) = sc::to_world(sc::find_scene_origin(r.world), r.mover().position, r.mover().rotation);
        }
        sc::OriginWatch watch(r.world);
        (void)watch.moved();
        r.settle();
        jage::sim::Simulation sim(r.world, 60);
        JAGE_CHECK(an::start_traversal(r.world, r.animator, {0, 0, 1}).action == an::TraversalAction::Mantle);
        bool finished = false;
        for (int k = 0; k < 200 && r.state().active; ++k) {
            if (way.moves && k == 20) {
                r.world.get<sc::SceneOrigin>(origin)->ecef = {from.x, from.y + (way.space == sc::WorldSpace::Geodetic ? 1000.0 : 0.0), from.z + 1000.0};
                (void)watch.moved();
                for (const ecs::Entity e : {r.solids[0], r.solids[1], r.animator}) {
                    sc::Transform& t = *r.world.get<sc::Transform>(e);
                    t.position = watch.map(t.position);
                    t.rotation = watch.map_rotation(t.rotation);
                }
            }
            sc::sync_world_transforms(r.world);
            (void)sim.run(1);
            for (const an::TraversalEvent& e : r.state().events) finished = finished || e.kind == an::TraversalEventKind::Finished;
        }
        an::Vec3 end = r.mover().position;
        if (placed) {
            sc::SceneOrigin first;
            first.ecef = from;
            first.space = way.space;
            end = sc::to_local(first, r.world.get_read<sc::WorldPosition>(r.capsule)->ecef);
        } else plain = end;
        const float apart = an::length(an::sub(end, plain));
        std::printf("    %-16s finished %d at height %.4f m, %.3f mm from the climb without an origin\n", way.name, finished ? 1 : 0, static_cast<double>(end.y), mm(apart));
        JAGE_CHECK(finished && std::abs(end.y - 1.25f) < 0.05f && apart < 0.005f);
    }
}

// A capsule put elsewhere mid-mantle stays there; a motor the game had switched off stays off after the action.
JAGE_TEST(traversal, a_teleport_ends_the_action_and_a_switched_off_motor_stays_off) {
    register_assets();
    Runner r;
    r.block(1.75f, 0.6f);
    r.settle();
    JAGE_CHECK(an::start_traversal(r.world, r.animator, {0, 0, 1}).action == an::TraversalAction::Mantle);
    for (int k = 0; k < 20; ++k) r.tick(1.0 / 60.0);
    r.mover().position = {10, 0, 0};
    r.tick(1.0 / 60.0);
    const float off = an::length(an::sub(r.mover().position, {10, 0, 0}));
    std::printf("    teleported: active %d, %.3f m from where it was put\n", r.state().active ? 1 : 0, static_cast<double>(off));
    JAGE_CHECK(!r.state().active && r.cancelled() && off < 0.05f && r.motor_on());

    Runner still;
    still.block(1.25f, 0.6f);
    still.settle();
    still.world.set_component_enabled(still.capsule, ecs::type_id<ph::CharacterMotor>(), false);
    const Run run = traverse(still, {0, 0, 1}, 60);
    std::printf("    a motor off before the start: landed %d, on after it %d\n", run.landed ? 1 : 0, still.motor_on() ? 1 : 0);
    JAGE_CHECK(run.landed && run.landing < 0.001f && run.handed_back && !still.motor_on());
}

// The capsule and its animator are two entities, and the action ends with neither of them told: the capsule falls by its motor again,
// and another body put on it climbs from the same place.
JAGE_TEST(traversal, a_capsule_gets_its_motor_back_when_its_animator_no_longer_moves_it) {
    register_assets();
    for (const char* why : {"body destroyed", "body exchanged", "warp removed", "another capsule named", "the capsule's record alone"}) {
        const std::string_view how = why;
        Runner r;
        r.block(1.75f, 0.6f);
        r.settle();
        JAGE_CHECK(an::start_traversal(r.world, r.animator, {0, 0, 1}).action == an::TraversalAction::Mantle);
        for (int k = 0; k < 20; ++k) r.tick(1.0 / 60.0);
        const bool off = !r.motor_on();
        const float high = r.mover().position.y;
        const ecs::Entity first = r.capsule;
        if (how == "body destroyed" || how == "body exchanged") r.world.destroy(r.animator);
        if (how == "warp removed") r.world.remove(r.animator, ecs::type_id<an::MotionWarp>());
        if (how == "another capsule named") {
            const ecs::Entity other = r.world.create<sc::Transform, ph::CharacterMotor>();
            r.world.get<sc::Transform>(other)->position = {5, 0, 0};
            r.world.get<an::MotionWarp>(r.animator)->mover.id = other.id();
        }
        if (how == "the capsule's record alone") {
            jage::persist::EntityRecord record;
            jage::persist::MigrationReport report;
            std::string error;
            JAGE_CHECK(jage::persist::capture_entity(r.world, r.capsule, record, error));
            r.world.destroy(r.animator);
            r.world.destroy(r.capsule);
            r.capsule = r.world.create<sc::Transform>();
            JAGE_CHECK(jage::persist::apply_record(r.world, r.capsule, record, report) && r.world.has<ph::CharacterMotor>(r.capsule) && !r.motor_on());
        }
        bool climbed = true;
        if (how == "body exchanged") {
            r.animator = r.world.create<an::Animator, an::Traversal, an::MotionWarp, sc::Transform, sc::LocalToWorld>();
            r.world.get<an::Animator>(r.animator)->graph.id = kGraph;
            r.world.get<an::Animator>(r.animator)->avatar.id = kAvatar;
            r.world.get<an::MotionWarp>(r.animator)->mover.id = r.capsule.id();
            r.mover().position = {};
            const Run run = traverse(r, {0, 0, 1}, 60);
            climbed = run.landed && run.landing < 0.001f && run.handed_back;
        } else r.tick(1.0 / 60.0);
        const bool on = r.motor_on();
        for (int k = 0; k < 90; ++k) r.tick(1.0 / 60.0);
        const ph::CharacterMotor& m = *r.world.get_read<ph::CharacterMotor>(r.capsule);
        const float low = r.mover().position.y;
        std::printf("    %s: off %d, on again %d, from %.3f to %.3f m, grounded %d\n", why, off ? 1 : 0, on ? 1 : 0, static_cast<double>(high), static_cast<double>(low), m.grounded ? 1 : 0);
        JAGE_CHECK(off && on && climbed && m.grounded && high > 0.05f && std::abs(low - (how == "body exchanged" ? 1.75f : 0.0f)) < 0.03f && !r.world.get_read<an::TraversalHold>(r.capsule)->held);
        JAGE_CHECK(how == "the capsule's record alone" || r.capsule == first);
    }
}

// A capsule in the air off a moving deck keeps the deck's motion until it lands; once an action took it, nothing of it is left.
JAGE_TEST(traversal, an_action_ends_the_ride_of_a_capsule_that_left_a_moving_deck) {
    register_assets();
    Runner r;
    const ecs::Entity deck = r.solid({20, 0, 0}, {2, 1, 2});
    r.block(1.25f, 0.6f);
    r.settle();
    ph::CharacterMotor& m = *r.world.get<ph::CharacterMotor>(r.capsule);
    m.carrier.id = deck.id();
    m.carried_velocity = {2, 0, 0};
    const Run run = traverse(r, {0, 0, 1}, 60);
    const float x = r.mover().position.x;
    const ph::CharacterMotor& now = *r.world.get_read<ph::CharacterMotor>(r.capsule);
    std::printf("    landed %d, carrier %d, %.4f m aside\n", run.landed ? 1 : 0, now.carrier.id != 0 ? 1 : 0, static_cast<double>(x));
    JAGE_CHECK(run.landed && run.landing < 0.001f && run.handed_back && now.carrier.id == 0 && an::length(now.carried_velocity) == 0 && std::abs(x) < 0.001f);
}

// Two bodies name one capsule: the second waits for the first, and the motor comes back once.
JAGE_TEST(traversal, a_second_body_on_a_climbing_capsule_is_busy) {
    register_assets();
    Runner r;
    r.block(1.75f, 0.6f);
    r.settle();
    const ecs::Entity second = r.world.create<an::Animator, an::Traversal, an::MotionWarp, sc::Transform, sc::LocalToWorld>();
    r.world.get<an::Animator>(second)->graph.id = kGraph;
    r.world.get<an::Animator>(second)->avatar.id = kAvatar;
    r.world.get<an::MotionWarp>(second)->mover.id = r.capsule.id();
    JAGE_CHECK(an::start_traversal(r.world, r.animator, {0, 0, 1}).action == an::TraversalAction::Mantle);
    for (int k = 0; k < 20; ++k) r.tick(1.0 / 60.0);
    JAGE_CHECK(an::start_traversal(r.world, second, {0, 0, 1}).refusal == an::TraversalRefusal::Busy && !r.motor_on() && r.state().active);
    for (int k = 0; k < 120 && r.state().active; ++k) r.tick(1.0 / 60.0);
    JAGE_CHECK(!r.state().active && r.motor_on() && !r.cancelled());
}

// A pause of half a second is waited out; a clip that no longer runs, or runs backwards, ends the action after 120 ticks.
JAGE_TEST(traversal, a_clip_that_stands_still_ends_the_action) {
    register_assets();
    for (const float speed : {0.0f, -1.0f}) {
        Runner r;
        r.block(1.75f, 0.6f);
        r.settle();
        JAGE_CHECK(an::start_traversal(r.world, r.animator, {0, 0, 1}).action == an::TraversalAction::Mantle);
        for (int k = 0; k < 20; ++k) r.tick(1.0 / 60.0);
        r.world.get<an::Animator>(r.animator)->speed = 0;
        for (int k = 0; k < 30; ++k) r.tick(1.0 / 60.0);
        const bool waits = r.state().active;
        r.world.get<an::Animator>(r.animator)->speed = 1;
        r.tick(1.0 / 60.0);
        r.world.get<an::Animator>(r.animator)->speed = speed;
        int ran = 0;
        for (; ran < 400 && r.state().active; ++ran) r.tick(1.0 / 60.0);
        std::printf("    at speed %.0f: ended after %d ticks\n", static_cast<double>(speed), ran);
        JAGE_CHECK(waits && ran == 120 && r.cancelled() && r.motor_on());
    }
}

// The warp divides by the mover's scale, so the start's check does too: a character at half size is refused what its clip cannot
// reach, one at double size climbs a block that asks twice the clip's range of a normal one.
JAGE_TEST(traversal, a_scaled_character_is_refused_or_lands_as_its_clip_reaches) {
    register_assets();
    for (const float scale : {0.5f, 2.0f}) {
        Runner r;
        r.mover().scale = {scale, scale, scale};
        r.world.get<an::Traversal>(r.animator)->mantle_max = 6;
        r.block(scale < 1 ? 2.25f : 4.0f, 0.6f);
        r.settle();
        const Run run = traverse(r, {0, 0, 1}, 60);
        std::printf("    scale %.1f: %s %s (axis %d asked %.3f), landing %.4f mm\n", static_cast<double>(scale), std::string(an::traversal_action_name(run.find.action)).c_str(),
                    std::string(an::traversal_refusal_name(run.find.refusal)).c_str(), run.find.axis, static_cast<double>(run.find.asked), run.landed ? mm(run.landing) : -1.0);
        if (scale < 1) JAGE_CHECK(run.find.action == an::TraversalAction::None && run.find.refusal == an::TraversalRefusal::OutOfReach);
        else JAGE_CHECK(run.find.action == an::TraversalAction::Mantle && run.landed && run.landing < 0.001f && run.grounded);
    }
}

// A vault from the floor over a fixed wall onto a deck: the hand-back stands the capsule on the deck, not on the wall.
JAGE_TEST(traversal, a_vault_hands_the_capsule_to_the_ground_it_landed_on) {
    register_assets();
    Runner r;
    r.block(1.0f, 0.6f, 0.3f);
    const ecs::Entity deck = r.solid({0, 0, 2.1f}, {3, 0.2f, 2});
    (void)r.world.add(deck, ecs::type_id<ph::RigidBody>());
    r.world.get<ph::RigidBody>(deck)->motion = ph::MotionType::Kinematic;
    r.settle();
    JAGE_CHECK(an::start_traversal(r.world, r.animator, {0, 0, 1}).action == an::TraversalAction::Vault);
    for (int k = 0; k < 180 && r.state().active; ++k) {
        ph::step(r.world, 1.0f / 60.0f);
        an::traversal_before_tick(r.world);
        an::tick_world(r.world, 1.0 / 60.0);
        an::traversal_after_tick(r.world);
    }
    const ph::CharacterMotor& m = *r.world.get_read<ph::CharacterMotor>(r.capsule);
    std::printf("    grounded %d on the deck %d, at y %.4f\n", m.grounded ? 1 : 0, m.ground.id == deck.id() ? 1 : 0, static_cast<double>(r.mover().position.y));
    JAGE_CHECK(!r.state().active && m.grounded && m.ground.id == deck.id() && std::abs(r.mover().position.y - 0.1f) < 0.01f);
}

// The motor goes on at the horizontal speed the capsule had in the action's last whole tick, times the animator's speed.
JAGE_TEST(traversal, a_crossing_hands_its_speed_to_the_motor) {
    register_assets();
    an::Vec3 first{};
    for (const float height : {0.4f, 1.0f, 1.3f}) for (const float rate : {1.0f, 1.4f}) {
        Runner r;
        r.world.get<an::Animator>(r.animator)->speed = rate;
        r.solid({0.6f + (height == 1.0f ? 0.15f : 1.0f), height / 2, 0}, {height == 1.0f ? 0.3f : 2.0f, height, 3});
        r.mover().rotation = yaw(kPi / 2);
        r.world.get<ph::CharacterMotor>(r.capsule)->yaw = 90;
        r.settle();
        const auto action = an::start_traversal(r.world, r.animator, {1, 0, 0}).action;
        an::Vec3 before = r.mover().position, last{}, way{};
        for (int k = 0; k < 180 && r.state().active; ++k) {
            ph::step(r.world, 1.0f / 60.0f);
            an::traversal_before_tick(r.world);
            an::tick_world(r.world, 1.0 / 60.0);
            an::traversal_after_tick(r.world);
            way = last;
            last = an::mul(an::sub(r.mover().position, before), 60);
            before = r.mover().position;
        }
        const ph::CharacterMotor& m = *r.world.get_read<ph::CharacterMotor>(r.capsule);
        std::printf("    %s at rate %.1f: the capsule crossed at %.2f m/s, the motor goes on at %.2f %.2f\n", clip_name(action), static_cast<double>(rate), static_cast<double>(way.x),
                    static_cast<double>(m.planar_velocity.x), static_cast<double>(m.planar_velocity.z));
        if (rate == 1.0f) first = way;
        JAGE_CHECK(action != an::TraversalAction::None && m.grounded && an::length(an::sub(m.planar_velocity, an::mul({first.x, 0, first.z}, rate))) < 0.05f && m.planar_velocity.x > 0.2f && m.vertical_velocity == 0);
    }
}

// A game changes the character's controller once he landed: the traversal ends, the motor has him, and the speed he goes on with is
// not read from the state that has the old one's number now, nor from none.
JAGE_TEST(traversal, a_controller_swapped_after_the_landing_ends_the_traversal) {
    register_assets();
    constexpr std::uint64_t kOther = 0x5a11;
    for (const std::size_t states : {4u, 1u, 0u}) {
        an::Graph other = graph();
        if (states == 0) other.layers.clear();
        else {
            auto& l = other.layers[0];
            l.states[3].motion = l.states[1].motion;  // the mantle's number is a clip that travels here
            l.states[3].name = "Run";
            l.states.resize(states);
            l.machines[0].states.resize(states);
        }
        an::register_graph(kOther, other);
        Runner r;
        r.block(1.25f, 0.6f);
        r.settle();
        JAGE_CHECK(an::start_traversal(r.world, r.animator, {0, 0, 1}).action == an::TraversalAction::Mantle);
        for (int k = 0; k < 300 && r.state().active; ++k) {
            r.tick(1.0 / 60);
            if (r.state().landed) r.world.get<an::Animator>(r.animator)->graph.id = kOther;
        }
        const ph::CharacterMotor& m = *r.world.get_read<ph::CharacterMotor>(r.capsule);
        std::printf("    %zu states: the motor goes on at %.3f m/s\n", states, static_cast<double>(an::length(m.planar_velocity)));
        JAGE_CHECK(r.state().landed && !r.state().active && r.world.component_enabled(r.capsule, ecs::type_id<ph::CharacterMotor>()) && an::length(m.planar_velocity) == 0);
    }
}

// The pin on the ledge goes through limb_ik: an elbow limited to 40 degrees never bends further, the free one does. Ground placement
// rests while the clip's windows hold the contacts: the mantle's pose is the same with and without FootPlacement.
JAGE_TEST(traversal, the_pinned_hand_keeps_its_joint_limits_and_ground_placement_rests) {
    register_assets();
    constexpr float kBend = 40;
    float worst[2] = {0, 0};
    an::Pose poses[2];
    const an::Skeleton rig = biped();
    const auto elbow = static_cast<std::size_t>(rig.find("LeftLowerArm"));
    for (const bool limited : {false, true}) {
        Runner r;
        r.block(1.25f, 0.6f);
        r.settle();
        if (limited) {
            (void)r.world.add(r.animator, ecs::type_id<an::RotationLimits>());
            r.world.get<an::RotationLimits>(r.animator)->joints.push_back(an::RotationLimit{jage::schema::intern("LeftLowerArm"), {1, 0, 0}, 0, -kBend, kBend});
        }
        (void)traverse(r, {0, 0, 1}, 60, [&](Runner& x) {
            (void)x.hand();
            const an::Quat q = an::last_pose(x.world, x.animator)[elbow].r;
            worst[limited ? 1 : 0] = std::max(worst[limited ? 1 : 0], degrees(2 * std::atan2(std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z), std::abs(q.w))));
        });
    }
    an::set_ground_probe([](an::Vec3 from, an::Vec3, an::Vec3& hit, an::Vec3& normal) {
        hit = {from.x, from.y - 0.35f, from.z};
        normal = {0, 1, 0};
        return true;
    });
    for (const bool placed : {false, true}) {
        Runner r;
        r.block(1.25f, 0.6f);
        r.settle();
        if (placed) (void)r.world.add(r.animator, ecs::type_id<an::FootPlacement>());
        (void)an::start_traversal(r.world, r.animator, {0, 0, 1});
        for (int k = 0; k < 30; ++k) { r.tick(1.0 / 60.0); (void)r.hand(); }
        poses[placed ? 1 : 0] = an::last_pose(r.world, r.animator);
    }
    an::set_ground_probe({});
    float apart = 0;
    for (std::size_t i = 0; i < poses[0].size(); ++i) apart = std::max(apart, degrees(an::qangle(an::qmul(an::qconj(poses[0][i].r), poses[1][i].r))));
    std::printf("    elbow at most %.2f degrees free, %.2f limited; %.4f degrees between the poses with and without FootPlacement\n", static_cast<double>(worst[0]), static_cast<double>(worst[1]),
                static_cast<double>(apart));
    JAGE_CHECK(worst[0] > kBend + 5 && worst[1] < kBend + 0.1f && poses[0].size() == rig.size() && apart < 0.01f);
}

// A third-person character with a Traversal crosses by its clips on a forward jump and shows the crossing in ThirdPerson; what the
// settings refuse is an ordinary jump, never the built-in crossing.
JAGE_TEST(traversal, a_third_person_character_with_clips_crosses_by_them) {
    register_assets();
    namespace c = jage::character;
    for (const bool allowed : {true, false}) {
        Runner r(true, an::RootMotionMode::Expose);
        (void)r.world.add(r.capsule, ecs::type_id<c::ThirdPerson>());
        r.world.get<an::Traversal>(r.capsule)->mantle_max = allowed ? 2.6f : 1.0f;
        r.block(1.31f, 0.6f);
        r.settle();
        ph::MotorInput in;
        in.y = 1;
        in.gait = ph::Gait::Run;
        in.jump = true;
        const bool started = c::start_crossing(r.world, r.capsule, {}, in);
        if (!allowed) {
            c::step(r.world, r.capsule, r.mover(), *r.world.get<ph::CharacterMotor>(r.capsule), *r.world.get<c::ThirdPerson>(r.capsule), {}, in, 1.0f / 60);
            const auto& s = *r.world.get_read<c::ThirdPerson>(r.capsule);
            std::printf("    refused: started %d, crossing %d, in the air %d\n", started ? 1 : 0, s.traversal != c::TraversalKind::None ? 1 : 0, s.air == c::AirPhase::Jump ? 1 : 0);
            JAGE_CHECK(!started && r.motor_on() && s.traversal == c::TraversalKind::None && s.air == c::AirPhase::Jump);
            continue;
        }
        bool shown = true, rising = true;
        float phase = -1, speed = 0;
        for (int k = 0; k < 180 && r.state().active; ++k) {
            ph::step(r.world, 1.0f / 60);
            an::traversal_before_tick(r.world);
            an::tick_world(r.world, 1.0 / 60);
            an::traversal_after_tick(r.world);
            if (!r.state().active) break;
            shown = c::follow_crossing(r.world, r.capsule, 1.0f / 60) && shown && r.world.get_read<c::ThirdPerson>(r.capsule)->traversal == c::TraversalKind::Mantle;
            const auto& s = *r.world.get_read<c::ThirdPerson>(r.capsule);
            rising = rising && s.phase >= phase;
            phase = s.phase;
            speed = std::max(speed, an::length(s.velocity));
        }
        ph::MotorInput idle;
        idle.gait = ph::Gait::Idle;
        c::step(r.world, r.capsule, r.mover(), *r.world.get<ph::CharacterMotor>(r.capsule), *r.world.get<c::ThirdPerson>(r.capsule), {}, idle, 1.0f / 60);
        const auto& s = *r.world.get_read<c::ThirdPerson>(r.capsule);
        std::printf("    started %d, shown %d to phase %.2f at up to %.2f m/s, then at y %.3f grounded %d\n", started ? 1 : 0, shown ? 1 : 0, static_cast<double>(phase), static_cast<double>(speed),
                    static_cast<double>(r.mover().position.y), s.air == c::AirPhase::Ground ? 1 : 0);
        JAGE_CHECK(started && shown && rising && phase > 0.9f && speed > 0.5f && s.traversal == c::TraversalKind::None && s.air == c::AirPhase::Ground && std::abs(r.mover().position.y - 1.31f) < 0.03f);
    }
}
